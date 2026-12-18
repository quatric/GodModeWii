/*
 * Quick install of a few well-known homebrew apps from the Open Shop Channel catalog or a GitHub release: the app's zip
 * is downloaded, checked against the MD5 the catalog lists for it, and unpacked onto the SD card or a USB drive.
 * Nothing is bundled.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ogc/lwp_watchdog.h>

#include "quickinstall.h"
#include "app.h"
#include "netget.h"
#include "wiiupdate.h"
#include "ftp.h"
#include "ui.h"
#include "vfs.h"
#include "input.h"
#include "archive.h"
#include "md5.h"

extern int hbc_pick_drive(void);

typedef struct {
    const char *name, *slug, *about, *repo; /* repo: a GitHub "owner/name", for an app not on the catalog */
    const char *zip;    /* GitHub: the release's zip, by name or as a glob with one "*" (MinivMacWii-*-hbc.zip) */
    const char *strip;  /* GitHub: the zip folder whose contents are kept; the rest of the zip is left out */
    const char *into;   /* GitHub: the drive folder the kept contents go into, e.g. "apps/" */
    const char *sha256; /* GitHub: a SHA-256 (hex) to check by when the release lists no digest, for pin_tag only */
    const char *pin_tag;
    size_t zip_max;  /* GitHub: the most the zip may be, read into memory whole; 0 is ZIP_MAX */
    bool drive_dirs; /* GitHub: the zip has sd-card/ and usb-drive/ folders, one of them for the drive (RiftWii) */
} qapp_t;

/* From the Open Shop Channel catalog (hbb1.oscwii.org): its zip and the MD5 it lists for it. */
static const qapp_t APPS[] = {
    {"Priiloader", "priiloader", "The installer for Priiloader, a boot menu with hacks."},
    {"BootMii Configuration Editor", "BootMiiConfigurationEditor", "Edits BootMii's boot settings."},
    {"WiiLink Mail Patcher", "Mail-Patcher", "Patches the Wii Mail channel for WiiLink."},
    {"Homebrew Browser", "homebrew_browser", "Browse and download homebrew from the Wii."},
    {"LibreShop", "libreshop", "An app store for homebrew."},
    {"SysCheck ModMii Edition", "SysCheckME", "Checks the console's IOS and system titles."},
    {"InspectMii", "InspectMii", "Shows what's installed on the console."},
    {"Settings Editor GUI", "Settings-Editor-GUI", "Edits the Wii's settings files."},
    {.name = "RiftWii",
     .about = "A USB loader and Riivolution replacement for the Wii.",
     .repo = "KakarottoCake/RiftWii",
     .zip = "riftwii-*.zip",
     .drive_dirs = true},
};
#define NAPPS ((int)(sizeof(APPS) / sizeof(APPS[0])))

/* More: finished homebrew from the author's GitHub release, each zip read into memory whole (ZIP_MAX unless an app sets
 * zip_max), so the bigger ones are not here. The zip's contents go onto the drive as they are, or as strip and into
 * say. */
static const qapp_t MORE[] = {
    {.name = "ACToolkit Wii",
     .about = "An Animal Crossing save editor for the Wii.",
     .repo = "quatric/actoolkit-wii",
     .zip = "actoolkit-wii.zip"},
    {.name = "ASCII Odyssey",
     .about = "Generative tracker music and ASCII visuals for the Wii.",
     .repo = "cmyksoda/ASCII-Odyssey",
     .zip = "ASCII-Odyssey.zip"},
    {.name = "BabySmash",
     .about = "Lets a baby smash the buttons and see shapes and hear sounds.",
     .repo = "quatric/babysmash",
     .zip = "babysmash-wii.zip",
     .zip_max = 40u << 20},
    {.name = "Bird & Beans",
     .about = "A native Wii port of Bird & Beans (DSiWare).",
     .repo = "cmyksoda/Bird-and-Beans-GX",
     .zip = "Bird-and-Beans-GX.zip"},
    {.name = "DS-WiFi-Assistant",
     .about = "Shares this Wii's internet connection with a Nintendo DS.",
     .repo = "quatric/DS-WiFi-Assistant",
     .zip = "DS-WiFi-Assistant-Wii.zip"},
    {.name = "Empty Slot Creator",
     .about = "Makes invisible forwarder channels that look like empty slots.",
     .repo = "cmyksoda/empty-slot-creator",
     .zip = "EmptySlotCreator-*.zip"},
    {.name = "FidgetWii",
     .about = "A fidget spinner for the Wii.",
     .repo = "quatric/FidgetWii",
     .zip = "FidgetWii.zip"},
    {.name = "GlowWii",
     .about = "Makes the Wii's disc drive light glow.",
     .repo = "larsenv/GlowWii",
     .zip = "GlowWii-*.zip",
     .sha256 = "e03d14dad6da645fad5083038801dcccbfa212a0d50c96fee0355850b8158024",
     .pin_tag = "v1.1"},
    {.name = "GodModeWii",
     .about = "A GodMode9-style file manager for the Wii.",
     .repo = "quatric/GodModeWii",
     .zip = "GodModeWii.zip"},
    {.name = "Kid Pix",
     .about = "Kid Pix for the Wii, a port of jskidpix.",
     .repo = "quatric/kidpix",
     .zip = "kidpix-wii.zip"},
    {.name = "Little Alchemy 2",
     .about = "Combines elements to discover the world.",
     .repo = "quatric/LittleAlchemy2",
     .zip = "LittleAlchemy2-*.zip",
     .zip_max = 32u << 20},
    {.name = "Mighty Mike",
     .about = "Pangea Software's Mighty Mike for the Wii.",
     .repo = "quatric/mightymike-wii",
     .zip = "mightymike-wii.zip"},
    {.name = "Mini vMac Wii",
     .about = "Macintosh Plus and II emulation for the Wii.",
     .repo = "quatric/minivmac-wii",
     .zip = "MinivMacWii-*-hbc.zip"},
    {.name = "NetSurf Wii",
     .about = "The NetSurf web browser for the Wii (experimental).",
     .repo = "quatric/netsurf-wii",
     .zip = "netsurf-wii.zip"},
    {.name = "Pac the Man X",
     .about = "A maze game with a level editor.",
     .repo = "quatric/PactheManX",
     .zip = "pacx-wii.zip",
     .strip = "pacx-wii/pacx/",
     .into = "apps/pacx/",
     .zip_max = 24u << 20},
    {.name = "Paper Airplane Chase",
     .about = "A native Wii port of Paper Airplane Chase (DSiWare).",
     .repo = "cmyksoda/Paper-Airplane-Chase-GX",
     .zip = "Paper-Airplane-Chase-GX.zip"},
    {.name = "PictoCard",
     .about = "The PictoCard client for the Wii.",
     .repo = "larsenv/PictoCard-Client",
     .zip = "PictoCard-Wii.zip"},
    {.name = "PictoChat",
     .about = "Chats on PictoChat Online from the Wii.",
     .repo = "quatric/PictoChat-Client",
     .zip = "PictoChat-Wii.zip"},
    {.name = "RecordMii",
     .about = "Records WAV audio with Wii Speak.",
     .repo = "quatric/RecordMii",
     .zip = "RecordMii-wii.zip"},
    {.name = "VBoy Color",
     .about = "A Virtual Boy emulator for the Wii, in full color.",
     .repo = "cmyksoda/vbcgx",
     .zip = "vbcgx.zip",
     .strip = "apps/",
     .into = "apps/"},
    {.name = "Vecx",
     .about = "A Vectrex emulator for the Wii.",
     .repo = "cmyksoda/vectrexwii",
     .zip = "vecxwii.zip",
     .strip = "vecxwii/",
     .into = "apps/vecxwii/"},
    {.name = "Wii Mobiclip Player",
     .about = "Plays Mobiclip, THP and Flipnote videos.",
     .repo = "quatric/wii-mobiclip-player",
     .zip = "wii-mobiclip-player.zip"},
    {.name = "WiiEAS",
     .about = "An Emergency Alert System viewer for the Wii.",
     .repo = "cmyksoda/WiiEAS",
     .zip = "WiiEAS.zip",
     .strip = "WiiEAS/",
     .into = "apps/WiiEAS/"},
    {.name = "ZType", .about = "A typing shooter for the Wii.", .repo = "quatric/ZType", .zip = "typeshot-wii.zip"},
};
#define NMORE    ((int)(sizeof(MORE) / sizeof(MORE[0])))
#define CATALOG  "https://hbb1.oscwii.org/api/v4/contents"
#define ZIP_MAX  (16u << 20)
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
    while (*++s == ' ') {
    }
    if (*s != '"') return NULL;
    size_t i = 0;
    for (s++; *s && *s != '"' && i + 1 < n; s++)
        out[i++] = *s;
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
    app_redraw(); /* the box sits over the drive list, not a splash */
    ui_alert_window(true);
    ui_message(title, color, text);
    ui_alert_window(false);
}

/* The catalog, after bringing the network up; NULL (and a message said) when it couldn't be fetched. */
static bool qi_net(void)
{
    ui_splash("Connecting...");
    if (!ftp_net_start()) return false;
    WIIUPDATE_Wait(15000);
    return true;
}

static char *qi_catalog(const char *T)
{
    if (!qi_net()) return NULL;
    ui_splash("Asking the Open Shop Channel for its app list...");
    char *json = NULL;
    if (net_get_retry(CATALOG, "application/json", &json, NULL, 1u << 20, NULL, NULL) < 0) {
        say(T, C_RED, "Couldn't get the Open Shop Channel's app list. Is the network up?");
        return NULL;
    }
    return json;
}

/* The archive's url, MD5 and the version of the catalog entry that starts at e. */
static bool qi_entry(const char *e, char *url, size_t un, u8 sum[16], char *ver, size_t vn)
{
    char hex[48] = "";
    const char *ar = e ? strstr(e, "\"archive\"") : NULL;
    bool found = ar && json_str(ar, "url", url, un) && json_str(ar, "hash", hex, sizeof(hex)) && strlen(hex) == 32 &&
                 !strncmp(url, "https://", 8);
    for (int i = 0; found && i < 16; i++) {
        unsigned v = 0;
        found = sscanf(hex + i * 2, "%2x", &v) == 1;
        sum[i] = (u8)v;
    }
    ver[0] = '\0';
    if (found) json_str(e, "version", ver, vn);
    return found;
}

/* Whether a release's asset name is the zip an app means: the name itself, or a glob with one "*" in it. */
static bool zip_match(const char *name, const char *pat)
{
    const char *star = strchr(pat, '*');
    if (!star) return !strcasecmp(name, pat);
    size_t pl = (size_t)(star - pat), sl = strlen(star + 1), nl = strlen(name);
    return nl >= pl + sl && !strncasecmp(name, pat, pl) && !strcasecmp(name + nl - sl, star + 1);
}

/* n bytes from n*2 hex digits; false when one isn't a hex pair. */
static bool hex_bytes(const char *hex, u8 *out, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        unsigned v = 0;
        if (sscanf(hex + 2 * i, "%2x", &v) != 1) return false;
        out[i] = (u8)v;
    }
    return true;
}

/* The latest release of an app's GitHub repo: its tag, and the zip that app->zip matches, with its url and the SHA-256
 * GitHub lists for it (or the one pinned for the release, when it lists none). False (and a message said) when there is
 * no such zip or the release can't be read. */
static bool gh_zip(const char *T, const qapp_t *app, char *tag, size_t tn, char *url, size_t un, u8 sum[32])
{
    char api[160];
    char *json = NULL;
    snprintf(api, sizeof(api), "https://api.github.com/repos/%s/releases/latest", app->repo);
    ui_splash("Asking GitHub for the latest release...");
    if (net_get_retry(api, "application/vnd.github+json", &json, NULL, 512u << 10, NULL, NULL) < 0) {
        say(T, C_RED, "Couldn't get the latest release from GitHub. Is the network up?");
        return false;
    }
    json_str(json, "tag_name", tag, tn);
    bool found = false;
    const char *p = json;
    while (!found && (p = strstr(p, "\"browser_download_url\""))) {
        char burl[300] = "";
        json_str(p, "browser_download_url", burl, sizeof(burl));
        p++;
        const char *sl = strrchr(burl, '/');
        if (!sl || !zip_match(sl + 1, app->zip) || strncmp(burl, "https://", 8)) continue;
        /* the asset's "digest" sits between its name and its download URL */
        char hex[80] = "";
        const char *q = strstr(json, sl + 1);
        const char *dg = q ? strstr(q, "\"digest\"") : NULL;
        const char *end = q ? strstr(q, "\"browser_download_url\"") : NULL;
        bool digest = dg && end && dg < end && json_str(dg, "digest", hex, sizeof(hex)) &&
                      !strncmp(hex, "sha256:", 7) && strlen(hex + 7) == 64 && hex_bytes(hex + 7, sum, 32);
        if (!digest) {
            /* no digest on the release: the SHA-256 pinned for it, when this is that release */
            if (!app->sha256 || !app->pin_tag || strcmp(tag, app->pin_tag) || strlen(app->sha256) != 64 ||
                !hex_bytes(app->sha256, sum, 32))
                continue;
        }
        snprintf(url, un, "%s", burl);
        found = true;
    }
    free(json);
    if (!found)
        say(T, C_RED, "The latest GitHub release has no zip with a SHA-256 checksum, so nothing was installed.");
    return found;
}

/* Downloads, checks and unpacks one app onto the drive; says what went wrong. The number of files written, or -1.
 * sl is the sum's length (16 for MD5, 32 for SHA-256). strip, when set, is the folder of the zip whose contents are
 * kept ("sd-card/" maps onto the drive's root); other entries are left out. into, when set, is the drive folder the
 * kept contents go into ("apps/"). max is the biggest zip taken, 0 for ZIP_MAX. */
static int qi_unpack(const char *T, const char *name, const char *url, const u8 *sum, size_t sl, const char *strip,
                     const char *into, size_t max, int dev)
{
    char *zip = NULL;
    size_t zl = 0;
    if (net_get_retry(url, NULL, &zip, &zl, max ? max : ZIP_MAX, progress, (void *)name) < 0) {
        say(T, input_cancel_held() ? C_YELLOW : C_RED,
            input_cancel_held() ? "Stopped. Nothing was installed." : "Couldn't download the zip.");
        return -1;
    }
    u8 got[32];
    if (sl == 32)
        WIIUPDATE_Sha256((u8 *)zip, zl, got);
    else
        md5(zip, zl, got);
    if (memcmp(got, sum, sl)) {
        free(zip);
        say(T, C_RED, "The download doesn't match the checksum its host lists for it, so nothing was installed.");
        return -1;
    }
    archive_t *za = archive_open_memory((uint8_t *)zip, zl, "app.zip"); /* owns zip from here */
    if (!za) {
        say(T, C_RED, "The download isn't a zip this can read.");
        return -1;
    }

    const char *root = g_devs[dev].root;
    int files = 0, bad = 0;
    for (int i = 0; i < za->tree.count; i++) {
        const tnode *n = &za->tree.n[i];
        char rel[400];
        if (n->is_dir || !node_path(za, i, rel, sizeof(rel))) continue;
        /* a relative path with no way out of the drive */
        if (rel[0] == '/' || strstr(rel, "..") || n->size > FILE_MAX) continue;
        const char *dst = rel;
        if (strip) {
            if (strncmp(rel, strip, strlen(strip))) continue;
            dst = rel + strlen(strip);
        }
        char out[VFS_PATH_MAX];
        snprintf(out, sizeof(out), "%s%s", into ? into : "", dst);
        ui_splash(out);
        make_dirs(root, out);
        char path[VFS_PATH_MAX];
        snprintf(path, sizeof(path), "%s%s", root, out);
        u8 *buf = n->size ? malloc(n->size) : NULL;
        vfs_file f;
        bool ok = (!n->size || (buf && za->read(za, n, 0, buf, (u32)n->size) == (int32_t)n->size)) &&
                  vfs_open_write(&f, path);
        if (ok) {
            ok = (!n->size || vfs_write(&f, buf, (u32)n->size) == (s32)n->size);
            ok = vfs_close_checked(&f) && ok;
        }
        free(buf);
        if (ok)
            files++;
        else
            bad++;
    }
    archive_close(za);

    if (!files || bad) {
        char msg[200];
        snprintf(msg, sizeof(msg), "%s: %d file%s written, %d failed. Is the card full or write-protected?", name,
                 files, files == 1 ? "" : "s", bad);
        say(T, C_RED, msg);
        return -1;
    }
    return files;
}

void quickinstall_run(void)
{
    const char *T = "QUICK INSTALL";
    const char *items[NAPPS + 1];
    for (int i = 0; i < NAPPS; i++)
        items[i] = APPS[i].name;
    items[NAPPS] = "More";
    int sel = ui_menu(T, items, NULL, NAPPS + 1, 0);
    if (sel < 0) return;
    const qapp_t *app;
    if (sel == NAPPS) {
        const char *mitems[NMORE];
        for (int i = 0; i < NMORE; i++)
            mitems[i] = MORE[i].name;
        int msel = ui_menu("MORE", mitems, NULL, NMORE, 0);
        if (msel < 0) return;
        app = &MORE[msel];
    } else {
        app = &APPS[sel];
    }

    int dev = hbc_pick_drive();
    if (dev < 0) {
        say(T, C_RED, "There is no writable SD card or USB drive to install to.");
        return;
    }

    char url[300] = "", ver[40] = "";
    u8 sum[32];
    size_t sl;
    const char *strip = NULL, *into = NULL;
    if (app->repo) {
        /* a GitHub release: its zip's folders for the SD card or USB drive map onto the drive's root, or the zip's
         * contents are kept as the app says */
        if (!qi_net()) {
            say(T, C_RED, "Couldn't bring the network up, so nothing was installed.");
            return;
        }
        if (!gh_zip(T, app, ver, sizeof(ver), url, sizeof(url), sum)) return;
        sl = 32;
        if (app->drive_dirs) {
            strip = dev == DEV_SD ? "sd-card/" : "usb-drive/";
        } else {
            strip = app->strip;
            into = app->into;
        }
    } else {
        char *json = qi_catalog(T);
        if (!json) return;

        /* the app's entry: "slug":"<slug>", then its archive's url and MD5 */
        char key[80];
        u8 md[16];
        snprintf(key, sizeof(key), "\"slug\":\"%s\"", app->slug);
        bool found = qi_entry(strstr(json, key), url, sizeof(url), md, ver, sizeof(ver));
        free(json);
        if (!found) {
            say(T, C_RED,
                "The Open Shop Channel's list has no zip or checksum for this app, so nothing was installed.");
            return;
        }
        memcpy(sum, md, 16);
        sl = 16;
    }

    char q[600];
    snprintf(
        q, sizeof(q),
        "Install %s %s?\n\n%s It is downloaded from %s, checked against the %s it lists, and unpacked onto the %s. "
        "Files of an older copy are overwritten.",
        app->name, ver, app->about, app->repo ? "GitHub" : "the Open Shop Channel", sl == 32 ? "SHA-256" : "MD5",
        dev == DEV_SD ? "SD card" : "USB drive");
    app_redraw();
    if (!ui_confirm(T, C_YELLOW, q)) return;

    int files = qi_unpack(T, app->name, url, sum, sl, strip, into, app->zip_max, dev);
    if (files > 0) {
        char msg[200];
        snprintf(msg, sizeof(msg), "%s %s is installed: %d files.", app->name, ver, files);
        app_redraw();
        ui_message("INSTALLED", C_GREEN, msg);
    }
}

/* ---------------------------------------------------------------- Priiloader's installer, for the set-up wizard (#15)
 */

/* Puts the Priiloader installer on a drive the way Quick install does, then finds its program. */
bool quickinstall_priiloader(char *dol, size_t n)
{
    const char *T = "PRIILOADER";
    dol[0] = '\0';
    int dev = hbc_pick_drive();
    if (dev < 0) {
        say(T, C_RED, "There is no writable SD card or USB drive to put the installer on.");
        return false;
    }
    char *json = qi_catalog(T);
    if (!json) return false;
    char url[300] = "", ver[40] = "";
    u8 sum[16];
    bool found = qi_entry(strstr(json, "\"slug\":\"priiloader\""), url, sizeof(url), sum, ver, sizeof(ver));
    free(json);
    if (!found) {
        say(T, C_RED, "The Open Shop Channel's list has no zip or checksum for Priiloader, so nothing was downloaded.");
        return false;
    }
    if (qi_unpack(T, "Priiloader", url, sum, 16, NULL, NULL, 0, dev) <= 0) return false;

    const char *root = g_devs[dev].root;
    static const char *const progs[] = {"apps/priiloader/boot.dol", "apps/priiloader/boot.elf"};
    for (size_t i = 0; i < sizeof(progs) / sizeof(progs[0]); i++) {
        vfs_file f;
        char path[VFS_PATH_MAX];
        snprintf(path, sizeof(path), "%s%s", root, progs[i]);
        if (vfs_open_read(&f, path)) {
            vfs_close(&f);
            snprintf(dol, n, "%s", path);
            break;
        }
    }
    return true;
}

/* ---------------------------------------------------------------- WiiLink's homebrew (#15) */

/* The homebrew the WiiLink Patcher also sets up (its Mail Patcher and other tools), from the Open Shop Channel and not
 * from anyone else's copy, as WiiLink asked. An entry counts when its slug or name has one of these, case aside, or
 * its author is WiiLink. */
static const char *const WL_KEYS[] = {"mail-patcher", "mail patcher",   "anyglobe",      "wsr-patcher",
                                      "wsr patcher",  "account linker", "account-linker"};

static bool has_ci(const char *hay, size_t n, const char *needle)
{
    size_t l = strlen(needle);
    for (size_t i = 0; i + l <= n; i++)
        if (!strncasecmp(hay + i, needle, l)) return true;
    return false;
}

#define WL_MAX 8
void quickinstall_wiilink_apps(void)
{
    const char *T = "WIILINK'S HOMEBREW";
    char *json = qi_catalog(T);
    if (!json) return;

    const char *ent[WL_MAX];
    char names[WL_MAX][64], authors[WL_MAX][48];
    int n = 0;
    for (const char *e = strstr(json, "\"slug\":\""); e && n < WL_MAX;) {
        const char *next = strstr(e + 8, "\"slug\":\"");
        size_t len = next ? (size_t)(next - e) : strlen(e);
        char nm[64] = "", au[48] = "";
        /* the entry's own fields: its name and author may come before its slug, so look back a little too */
        const char *from = e - (e - json > 400 ? 400 : e - json);
        const char *prev = from;
        for (const char *q = from; q < e; q++)
            if (!strncmp(q, "},{", 3)) prev = q + 3;
        size_t span = (size_t)(e - prev) + len;
        char *seg = malloc(span + 1);
        if (seg) {
            memcpy(seg, prev, span);
            seg[span] = '\0';
            json_str(seg, "name", nm, sizeof(nm));
            json_str(seg, "author", au, sizeof(au));
            bool hit = has_ci(au, strlen(au), "wiilink");
            for (size_t k = 0; !hit && k < sizeof(WL_KEYS) / sizeof(WL_KEYS[0]); k++)
                hit = has_ci(e, 8 + 64 < len ? 8 + 64 : len, WL_KEYS[k]) || has_ci(nm, strlen(nm), WL_KEYS[k]);
            free(seg);
            if (hit && nm[0]) {
                ent[n] = e;
                snprintf(names[n], sizeof(names[n]), "%s", nm);
                snprintf(authors[n], sizeof(authors[n]), "%s", au);
                n++;
            }
        }
        e = next;
    }
    if (!n) {
        free(json);
        say(T, C_YELLOW,
            "The Open Shop Channel's list has none of WiiLink's homebrew right now (Mail Patcher, AnyGlobe "
            "Changer, WSR-Patcher, WiiLink Account Linker), so there is nothing to install.");
        return;
    }

    bool tick[WL_MAX];
    char label[WL_MAX + 1][120];
    const char *items[WL_MAX + 1];
    for (int i = 0; i < n; i++)
        tick[i] = true;
    int sel = 0;
    for (;;) {
        int c = 0;
        for (int i = 0; i < n; i++) {
            snprintf(label[i], sizeof(label[i]), "[%c] %s%s%s", tick[i] ? 'x' : ' ', names[i],
                     authors[i][0] ? " by " : "", authors[i]);
            items[i] = label[i];
            c += tick[i];
        }
        snprintf(label[n], sizeof(label[n]), "Install the %d ticked", c);
        items[n] = label[n];
        app_redraw();
        sel = ui_menu_ex(T, items, NULL, n + 1, sel, "A Tick   B Back");
        if (sel < 0) {
            free(json);
            return;
        }
        if (sel < n) {
            tick[sel] = !tick[sel];
            continue;
        }
        if (c) break;
    }

    int dev = hbc_pick_drive();
    if (dev < 0) {
        free(json);
        say(T, C_RED, "There is no writable SD card or USB drive to install to.");
        return;
    }
    char done[400] = "";
    size_t dl = 0;
    int ok = 0, tried = 0;
    for (int i = 0; i < n; i++) {
        if (!tick[i]) continue;
        tried++;
        char url[300], ver[40];
        u8 sum[16];
        if (!qi_entry(ent[i], url, sizeof(url), sum, ver, sizeof(ver))) {
            char m[160];
            snprintf(m, sizeof(m), "The Open Shop Channel's list has no zip or checksum for %s, so it was skipped.",
                     names[i]);
            say(T, C_RED, m);
            continue;
        }
        int files = qi_unpack(T, names[i], url, sum, 16, NULL, NULL, 0, dev);
        if (files > 0) {
            ok++;
            if (dl + 80 < sizeof(done))
                dl += snprintf(done + dl, sizeof(done) - dl, "\n%s %s (%d files)", names[i], ver, files);
        }
        if (input_cancel_held()) break;
    }
    free(json);
    if (ok) {
        char msg[520];
        snprintf(msg, sizeof(msg), "%d of %d installed onto the %s, from the Open Shop Channel:\n%s", ok, tried,
                 dev == DEV_SD ? "SD card" : "USB drive", done);
        app_redraw();
        ui_message("INSTALLED", C_GREEN, msg);
    }
}
