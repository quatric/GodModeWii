/*
 * Quick install of a few well-known homebrew apps from the Open Shop Channel catalog: the app's zip is downloaded,
 * checked against the MD5 the catalog lists for it, and unpacked onto the SD card or a USB drive. Nothing is bundled.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ogc/lwp_watchdog.h>

#include "quickinstall.h"
#include "wiiupdate.h"
#include "ftp.h"
#include "ui.h"
#include "vfs.h"
#include "input.h"
#include "archive.h"
#include "md5.h"

extern int hbc_pick_drive(void);

typedef struct {
    const char *name, *slug, *about;
} qapp_t;

/* From the Open Shop Channel catalog (hbb1.oscwii.org): its zip and the MD5 it lists for it. */
static const qapp_t APPS[] = {
    { "Priiloader", "priiloader", "The installer for Priiloader, a boot menu with hacks." },
    { "BootMii Configuration Editor", "BootMiiConfigurationEditor", "Edits BootMii's boot settings." },
    { "WiiLink Mail Patcher", "Mail-Patcher", "Patches the Wii Mail channel for WiiLink." },
    { "Homebrew Browser", "homebrew_browser", "Browse and download homebrew from the Wii." },
    { "LibreShop", "libreshop", "An app store for homebrew." },
    { "SysCheck ModMii Edition", "SysCheckME", "Checks the console's IOS and system titles." },
    { "InspectMii", "InspectMii", "Shows what's installed on the console." },
    { "Settings Editor GUI", "Settings-Editor-GUI", "Edits the Wii's settings files." },
};
#define NAPPS ((int)(sizeof(APPS) / sizeof(APPS[0])))
#define CATALOG "https://hbb1.oscwii.org/api/v4/contents"
#define ZIP_MAX (16u << 20)
#define FILE_MAX (8u << 20)

/* A string value after "key": in GitHub's JSON, from p on; copied to out. NULL when there is none. */
static const char *json_str(const char *p, const char *key, char *out, size_t n)
{
    char k[40];
    snprintf(k, sizeof(k), "\"%s\"", key);
    const char *s = strstr(p, k);
    if (!s) return NULL;
    s = strchr(s + strlen(k), ':');
    if (!s) return NULL;
    while (*++s == ' ') {}
    if (*s != '"') return NULL;
    size_t i = 0;
    for (s++; *s && *s != '"' && i + 1 < n; s++) out[i++] = *s;
    out[i] = '\0';
    return *s == '"' ? s + 1 : NULL;
}

static int progress(void *ctx, long long done, long long total)
{
    static u64 last;
    u64 t = ticks_to_millisecs(gettime());
    if (t - last >= 200) {
        last = t;
        char l1[96];
        snprintf(l1, sizeof(l1), "%s: %lld of %lld KB   (hold B to stop)", (const char *)ctx, done / 1024,
                 total > 0 ? total / 1024 : done / 1024);
        ui_splash(l1);
        ui_bar(ui_rows() / 2 + 3, (ui_cols() - 50) / 2, 50, total > 0 ? (int)(done * 100 / total) : 0, C_GREEN);
    }
    return input_cancel_held();
}

/* A flaky connection drops a transfer now and then: up to three tries, none after B was held. */
static int get_retry(const char *url, const char *accept, char **data, size_t *len, size_t max,
                     int (*prog)(void *, long long, long long), void *ctx)
{
    int r = -1;
    for (int t = 0; t < 3 && r < 0; t++) {
        if (t) {
            ui_splash("The connection dropped. Trying again...");
            WIIUPDATE_Wait(2000);
        }
        *data = NULL;
        r = WIIUPDATE_Get(url, accept, NULL, data, len, max, prog, ctx);
        if (r < 0 && input_cancel_held()) break;
    }
    return r;
}

/* The path of a node inside the zip ("apps/x/boot.dol"), from its parents' names. */
static bool node_path(const archive_t *a, int i, char *out, size_t n)
{
    char tmp[512];
    size_t len = 0;
    tmp[0] = '\0';
    for (; i >= 0; i = a->tree.n[i].parent) {
        const char *nm = a->tree.n[i].name;
        if (!nm || !nm[0]) continue;
        size_t l = strlen(nm);
        if (len + l + 2 > sizeof(tmp)) return false;
        memmove(tmp + l + (len ? 1 : 0), tmp, len + 1);
        memcpy(tmp, nm, l);
        if (len) tmp[l] = '/';
        len += l + (len ? 1 : 0);
    }
    snprintf(out, n, "%s", tmp);
    return len > 0;
}

/* mkdir for each folder of root + rel up to the last slash */
static void make_dirs(const char *root, const char *rel)
{
    char p[VFS_PATH_MAX];
    for (const char *s = strchr(rel, '/'); s; s = strchr(s + 1, '/')) {
        snprintf(p, sizeof(p), "%s%.*s", root, (int)(s - rel), rel);
        if (!vfs_exists(p)) vfs_mkdir(p);
    }
}

static void say(const char *title, int color, const char *text)
{
    ui_alert_window(true);
    ui_message(title, color, text);
    ui_alert_window(false);
}

void quickinstall_run(void)
{
    const char *T = "QUICK INSTALL";
    const char *items[NAPPS];
    for (int i = 0; i < NAPPS; i++) items[i] = APPS[i].name;
    int sel = ui_menu(T, items, NULL, NAPPS, 0);
    if (sel < 0) return;
    const qapp_t *app = &APPS[sel];

    int dev = hbc_pick_drive();
    if (dev < 0) {
        say(T, C_RED, "There is no writable SD card or USB drive to install to.");
        return;
    }

    ui_splash("Connecting...");
    if (!ftp_net_start()) return;
    WIIUPDATE_Wait(15000);
    ui_splash("Asking the Open Shop Channel for its app list...");
    char *json = NULL;
    if (get_retry(CATALOG, "application/json", &json, NULL, 1u << 20, NULL, NULL) < 0) {
        say(T, C_RED, "Couldn't get the Open Shop Channel's app list. Is the network up?");
        return;
    }

    /* the app's entry: "slug":"<slug>", then its archive's url and MD5 */
    char key[80], url[300] = "", hex[48] = "", ver[40] = "";
    snprintf(key, sizeof(key), "\"slug\":\"%s\"", app->slug);
    const char *e = strstr(json, key);
    const char *ar = e ? strstr(e, "\"archive\"") : NULL;
    bool found = ar && json_str(ar, "url", url, sizeof(url)) && json_str(ar, "hash", hex, sizeof(hex)) &&
                 strlen(hex) == 32 && !strncmp(url, "https://", 8);
    u8 sum[16];
    for (int i = 0; found && i < 16; i++) {
        unsigned v = 0;
        found = sscanf(hex + i * 2, "%2x", &v) == 1;
        sum[i] = (u8)v;
    }
    if (found) json_str(e, "version", ver, sizeof(ver));
    free(json);
    if (!found) {
        say(T, C_RED, "The Open Shop Channel's list has no zip or checksum for this app, so nothing was installed.");
        return;
    }

    char q[420];
    snprintf(q, sizeof(q), "Install %s %s?\n\n%s It is downloaded from the Open Shop Channel, checked against the "
             "MD5 it lists, and unpacked onto the %s. Files of an older copy are overwritten.",
             app->name, ver, app->about, dev == DEV_SD ? "SD card" : "USB drive");
    if (!ui_confirm(T, C_YELLOW, q)) return;

    char *zip = NULL;
    size_t zl = 0;
    if (get_retry(url, NULL, &zip, &zl, ZIP_MAX, progress, (void *)app->name) < 0) {
        say(T, input_cancel_held() ? C_YELLOW : C_RED,
            input_cancel_held() ? "Stopped. Nothing was installed." : "Couldn't download the zip.");
        return;
    }
    u8 got[16];
    md5(zip, zl, got);
    if (memcmp(got, sum, 16)) {
        free(zip);
        say(T, C_RED, "The download doesn't match the checksum the Open Shop Channel lists for it, so nothing was installed.");
        return;
    }
    archive_t *za = archive_open_memory((uint8_t *)zip, zl, "app.zip");   /* owns zip from here */
    if (!za) {
        say(T, C_RED, "The download isn't a zip this can read.");
        return;
    }

    const char *root = g_devs[dev].root;
    int files = 0, bad = 0;
    for (int i = 0; i < za->tree.count; i++) {
        const tnode *n = &za->tree.n[i];
        char rel[400];
        if (n->is_dir || !node_path(za, i, rel, sizeof(rel))) continue;
        /* a relative path with no way out of the drive */
        if (rel[0] == '/' || strstr(rel, "..") || n->size > FILE_MAX) continue;
        ui_splash(rel);
        make_dirs(root, rel);
        char path[VFS_PATH_MAX];
        snprintf(path, sizeof(path), "%s%s", root, rel);
        u8 *buf = n->size ? malloc(n->size) : NULL;
        vfs_file f;
        bool ok = (!n->size || (buf && za->read(za, n, 0, buf, (u32)n->size) == (int32_t)n->size)) &&
                  vfs_open_write(&f, path);
        if (ok) {
            ok = (!n->size || vfs_write(&f, buf, (u32)n->size) == (s32)n->size);
            ok = vfs_close_checked(&f) && ok;
        }
        free(buf);
        if (ok) files++;
        else bad++;
    }
    archive_close(za);

    char msg[200];
    if (!files || bad) {
        snprintf(msg, sizeof(msg), "%d file%s written, %d failed. Is the card full or write-protected?", files,
                 files == 1 ? "" : "s", bad);
        say(T, C_RED, msg);
    } else {
        snprintf(msg, sizeof(msg), "%s %s is installed: %d files.", app->name, ver, files);
        ui_message("INSTALLED", C_GREEN, msg);
    }
}
