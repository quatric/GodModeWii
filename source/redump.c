/*
 * Redump verification. See redump.h. The datfile (redump.info/datfile/<system>/) is a zip with one Logiqx XML in
 * it: <datafile><header>..<version>..</header><game name=".."><rom name size crc md5 sha1/></game>...
 * It is read with mxml, the way a datfile should be, and each <rom> is compared by size and SHA-1.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <malloc.h>
#include <sys/stat.h>
#include <mxml.h>
#include <ogc/lwp_watchdog.h>

#include "redump.h"
#include "app.h"
#include "wiiupdate.h"
#include "ftp.h"
#include "archive.h"
#include "vfs.h"
#include "ui.h"
#include "netget.h"
#include "input.h"

#define T       "REDUMP"
#define DAT_MAX (24u * 1024 * 1024)

static const char *system_slug(const char *kind, const char **label)
{
    if (!strcmp(kind, "Wii") || !strcmp(kind, "Wii (dual layer)")) {
        *label = "Nintendo Wii";
        return "wii";
    }
    if (!strcmp(kind, "GameCube")) {
        *label = "Nintendo GameCube";
        return "gc";
    }
    if (!strcmp(kind, "DVD")) {
        *label = "DVD-Video";
        return "dvd-video";
    }
    return NULL;
}

static int dl_pg(void *ctx, long long done, long long total)
{
    static u64 last;
    (void)ctx;
    u64 t = ticks_to_millisecs(gettime());
    if (t - last >= 250) {
        last = t;
        char l[96];
        snprintf(l, sizeof(l), total > 0 ? "%lld of %lld KB   (hold B to stop)" : "%lld KB   (hold B to stop)",
                 done / 1024, total / 1024);
        int r = ui_rows() / 2 + 1, cols = ui_cols();
        ui_splash(T);
        ui_field(r, 0, cols - 1, "%*sDownloading the database", (cols - 24) / 2, "");
        ui_field(r + 1, 0, cols - 1, "%*s%s", (cols - (int)strlen(l)) / 2, "", l);
        ui_bar(r + 2, (cols - 50) / 2, 50, total > 0 ? (int)(done * 100 / total) : 0, C_GREEN);
    }
    return input_cancel_held();
}

static u8 *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    u8 *b = n > 0 && (size_t)n <= DAT_MAX ? malloc((size_t)n) : NULL;
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) {
        free(b);
        b = NULL;
    }
    fclose(f);
    *len = b ? (size_t)n : 0;
    return b;
}

/* The XML text of the first file in the zip (consumes zip). */
static char *dat_text(u8 *zip, size_t zl)
{
    archive_t *a = archive_open_memory(zip, zl, "redump.zip");
    if (!a) return NULL;
    char *text = NULL;
    for (int i = 0; i < a->tree.count && !text; i++) {
        const tnode *n = &a->tree.n[i];
        if (n->is_dir || n->size < 64 || n->size > DAT_MAX) continue;
        char *b = calloc(1, (size_t)n->size + 1);
        if (b && a->read(a, n, 0, b, (uint32_t)n->size) == (int32_t)n->size)
            text = b;
        else
            free(b);
    }
    archive_close(a);
    return text;
}

/* 1 match (name filled in), 0 none, -1 unreadable. version gets the datfile's version. */
static int lookup(char *xml, u64 size, const char *sha1, char *name, size_t nn, char *version, size_t vn, int *games)
{
    mxml_node_t *root = mxmlLoadString(NULL, xml, MXML_NO_CALLBACK);
    if (!root) return -1;
    mxml_node_t *df = mxmlFindElement(root, root, "datafile", NULL, NULL, MXML_DESCEND_FIRST);
    if (!df) {
        mxmlDelete(root);
        return -1;
    }
    version[0] = '\0';
    mxml_node_t *v = mxmlFindElement(df, df, "version", NULL, NULL, MXML_DESCEND);
    const char *vt = v ? mxmlGetText(v, NULL) : NULL;
    if (vt) snprintf(version, vn, "%s", vt);
    int res = 0;
    *games = 0;
    for (mxml_node_t *g = mxmlFindElement(df, df, "game", NULL, NULL, MXML_DESCEND_FIRST); g;
         g = mxmlFindElement(g, df, "game", NULL, NULL, MXML_NO_DESCEND)) {
        (*games)++;
        if (res) continue;
        for (mxml_node_t *r = mxmlFindElement(g, g, "rom", NULL, NULL, MXML_DESCEND_FIRST); r;
             r = mxmlFindElement(r, g, "rom", NULL, NULL, MXML_NO_DESCEND)) {
            const char *s = mxmlElementGetAttr(r, "size"), *h = mxmlElementGetAttr(r, "sha1");
            if (s && h && strtoull(s, NULL, 10) == size && !strcasecmp(h, sha1)) {
                const char *gn = mxmlElementGetAttr(g, "name");
                snprintf(name, nn, "%s", gn ? gn : "(unnamed)");
                res = 1;
                break;
            }
        }
    }
    mxmlDelete(root);
    return res;
}

void redump_verify_offer(const char *kind, u64 size, const char *sha1, const char *root)
{
    const char *label;
    const char *slug = system_slug(kind, &label);
    if (!slug) return;
    char dir[VFS_PATH_MAX], path[VFS_PATH_MAX], file[32];
    snprintf(dir, sizeof(dir), "%sGodModeWii/redump", root);
    snprintf(file, sizeof(file), "%s.zip", slug);
    vfs_join(path, sizeof(path), dir, file);
    struct stat st;
    bool cached = stat(path, &st) == 0;
    char q[500];
    if (cached)
        snprintf(q, sizeof(q),
                 "Check this dump against Redump's database (redump.info)?\n\nThe saved copy of the %s "
                 "datfile is used.",
                 label);
    else
        snprintf(q, sizeof(q),
                 "Check this dump against Redump's database (redump.info)?\n\nThe %s datfile (a few hundred KB) "
                 "is downloaded first and kept in GodModeWii/redump/.",
                 label);
    if (!ui_confirm(T, C_CYAN, q)) return;

    for (int attempt = 0; attempt < 2; attempt++) {
        u8 *zip = NULL;
        size_t zl = 0;
        if (cached) zip = read_file(path, &zl);
        if (!zip) {
            ui_splash("Connecting...");
            if (!ftp_net_start()) return;
            WIIUPDATE_Wait(15000);
            char url[96];
            snprintf(url, sizeof(url), "https://redump.info/datfile/%s/", slug);
            char *d = NULL;
            if (net_get_retry(url, NULL, &d, &zl, DAT_MAX, dl_pg, NULL) < 0) {
                app_redraw();
                ui_alert_window(true);
                ui_message(T, input_cancel_held() ? C_YELLOW : C_RED,
                           input_cancel_held() ? "Stopped."
                                               : "Couldn't download the database from redump.info. Is the network up?");
                ui_alert_window(false);
                return;
            }
            zip = (u8 *)d;
            if (!vfs_exists(dir)) {
                char up[VFS_PATH_MAX];
                snprintf(up, sizeof(up), "%sGodModeWii", root);
                if (!vfs_exists(up)) vfs_mkdir(up);
                vfs_mkdir(dir);
            }
            FILE *f = fopen(path, "wb"); /* kept for next time; not fatal when it can't be */
            if (f) {
                fwrite(zip, 1, zl, f);
                fclose(f);
            }
            cached = false;
        }
        ui_splash("Reading the database...");
        char *xml = dat_text(zip, zl);
        free(zip);
        zip = NULL;
        char name[200], version[48];
        int games = 0;
        int r = xml ? lookup(xml, size, sha1, name, sizeof(name), version, sizeof(version), &games) : -1;
        free(xml);
        if (r < 0) {
            app_redraw();
            ui_alert_window(true);
            ui_message(T, C_RED, "The database isn't a datfile this can read.");
            ui_alert_window(false);
            if (cached) remove(path);
            return;
        }
        if (r == 1) {
            char m[500];
            snprintf(m, sizeof(m), "MATCH: this is Redump's\n\n%s\n\n(SHA-1 %s, %llu bytes. Database %s.)", name, sha1,
                     (unsigned long long)size, version);
            app_redraw();
            ui_message("REDUMP: VERIFIED", C_GREEN, m);
            return;
        }
        char m[600];
        snprintf(m, sizeof(m),
                 "No match among Redump's %d %s entries (database %s).\n\nNot a dump in the database: the disc may be "
                 "damaged, modified or trimmed, a homebrew or backup disc, or a game Redump hasn't added yet.",
                 games, label, version);
        if (cached) {
            snprintf(m + strlen(m), sizeof(m) - strlen(m),
                     "\n\nThis was the saved copy. Download the latest database and check again?");
            app_redraw();
            if (ui_confirm(T, C_YELLOW, m)) {
                cached = false;
                continue;
            }
            return;
        }
        app_redraw();
        ui_message(T, C_YELLOW, m);
        return;
    }
}
