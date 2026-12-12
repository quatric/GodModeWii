/*
 * Quick install of a few well-known homebrew apps: each app's latest GitHub release zip is downloaded, checked
 * against the SHA-256 GitHub lists for it, and the zip's apps/ folder is unpacked on the SD card or a USB drive.
 * Nothing is bundled with GodModeWii.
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

extern int hbc_pick_drive(void);

typedef struct {
    const char *name, *repo, *prefix, *about;   /* the release asset is prefix*.zip */
} qapp_t;

static const qapp_t APPS[] = {
    { "USB Loader GX", "wiidev/usbloadergx", "usbloadergx_", "A game loader for USB drives and SD cards." },
    { "WiiFlow Lite", "Fledge68/WiiFlow_Lite", "wiiflow_v", "A game loader with cover browsing." },
};
#define NAPPS ((int)(sizeof(APPS) / sizeof(APPS[0])))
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
    ui_splash("Asking GitHub for the latest release...");
    char api[160], *json = NULL;
    snprintf(api, sizeof(api), "https://api.github.com/repos/%s/releases/latest", app->repo);
    if (WIIUPDATE_Get(api, "application/vnd.github+json", NULL, &json, NULL, 512 * 1024, NULL, NULL) < 0) {
        say(T, C_RED, "Couldn't get the latest release from GitHub. Is the network up?");
        return;
    }

    /* the zip asset: its name starts with the prefix, ends in .zip, and isn't a source or optional pack */
    char tag[40] = "", url[400] = "", name[120] = "", hex[96] = "";
    json_str(json, "tag_name", tag, sizeof(tag));
    bool found = false, have_sum = false;
    u8 sum[32];
    for (const char *p = json; (p = json_str(p, "browser_download_url", url, sizeof(url)));) {
        const char *sl = strrchr(url, '/');
        size_t nl = sl ? strlen(sl + 1) : 0;
        if (!sl || nl < 5 || strncmp(sl + 1, app->prefix, strlen(app->prefix)) || strcmp(sl + 1 + nl - 4, ".zip") ||
            strstr(sl + 1, "source") || strstr(sl + 1, "optional"))
            continue;
        snprintf(name, sizeof(name), "%s", sl + 1);
        const char *q = strstr(json, name);
        const char *end = q ? strstr(q, "browser_download_url") : NULL;
        const char *dg = q ? strstr(q, "\"digest\"") : NULL;
        if (dg && end && dg < end && json_str(dg, "digest", hex, sizeof(hex)) && !strncmp(hex, "sha256:", 7) &&
            strlen(hex + 7) == 64) {
            have_sum = true;
            for (int i = 0; i < 32; i++) {
                unsigned v = 0;
                sscanf(hex + 7 + i * 2, "%2x", &v);
                sum[i] = (u8)v;
            }
        }
        found = true;
        break;
    }
    free(json);
    if (!found || !have_sum) {
        say(T, C_RED, found ? "GitHub lists no checksum for the release's zip, so nothing was installed."
                            : "The release has no zip this can use.");
        return;
    }

    char q[400];
    snprintf(q, sizeof(q), "Install %s %s?\n\n%s It is downloaded from GitHub (%s), checked against the checksum GitHub "
             "lists, and unpacked into apps/ on the %s. Files of an older copy are overwritten.",
             app->name, tag, app->about, app->repo, dev == DEV_SD ? "SD card" : "USB drive");
    if (!ui_confirm(T, C_YELLOW, q)) return;

    char *zip = NULL;
    size_t zl = 0;
    if (WIIUPDATE_Get(url, NULL, NULL, &zip, &zl, ZIP_MAX, progress, (void *)app->name) < 0) {
        say(T, input_cancel_held() ? C_YELLOW : C_RED,
            input_cancel_held() ? "Stopped. Nothing was installed." : "Couldn't download the zip.");
        return;
    }
    u8 got[32];
    WIIUPDATE_Sha256(zip, zl, got);
    if (memcmp(got, sum, 32)) {
        free(zip);
        say(T, C_RED, "The download doesn't match the checksum GitHub lists for it, so nothing was installed.");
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
        /* only apps/..., and no way out of it */
        if (strncmp(rel, "apps/", 5) || strstr(rel, "..") || n->size > FILE_MAX) continue;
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
        snprintf(msg, sizeof(msg), "%s %s is installed: %d files in apps/.", app->name, tag, files);
        ui_message("INSTALLED", C_GREEN, msg);
    }
}
