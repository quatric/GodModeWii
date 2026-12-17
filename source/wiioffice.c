#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <malloc.h>

#include "wiioffice.h"
#include "ui.h"
#include "netget.h"
#include "input.h"
#include "colors.h"
#include "vfs.h"
#include "ftp.h"
#include "archive.h"
#include "wiiupdate.h"

#define WO_TITLE "WIIOFFICE"
#define WO_URL   "https://github.com/quatric/WiiOffice/releases/latest/download/WiiOffice-hbc.zip"
#define WO_DIR   "sd:/apps/WiiOffice"
#define WO_CAP   (12u << 20)

static const char *const WO_EXTS[] = {
    /* Word */ ".doc",       ".docx", ".docm", ".dot",  ".dotx", ".dotm",
    /* Excel */ ".xls",      ".xlsx", ".xlsm", ".xlsb", ".xlt",  ".xltx", ".xltm",
    /* PowerPoint */ ".ppt", ".pptx", ".pptm", ".pps",  ".ppsx", ".ppsm", ".pot",  ".potx", ".potm",
};

bool wiioffice_is_name(const char *name)
{
    const char *dot = name ? strrchr(name, '.') : NULL;
    if (!dot) return false;
    for (size_t i = 0; i < sizeof(WO_EXTS) / sizeof(WO_EXTS[0]); i++)
        if (!strcasecmp(dot, WO_EXTS[i])) return true;
    return false;
}

static int wo_progress(void *ctx, long long done, long long total)
{
    (void)ctx;
    ui_busy_progress((u64)done, total > 0 ? (u64)total : 0);
    return input_cancel_held();
}

/* The path of a tree node inside the zip, below WO_DIR's parent ("apps/WiiOffice/fonts/sans.ttf"). */
static bool node_path(const archive_t *a, int i, char *out, size_t outsz)
{
    char tmp[VFS_PATH_MAX];
    size_t n = 0;
    tmp[0] = '\0';
    while (i > 0) {
        const char *nm = a->tree.n[i].name;
        size_t l = strlen(nm);
        if (n + l + 1 >= sizeof(tmp)) return false;
        memmove(tmp + l + 1, tmp, n + 1);
        memcpy(tmp, nm, l);
        tmp[l] = '/';
        n += l + 1;
        i = a->tree.n[i].parent;
    }
    if (n) tmp[n - 1] = '\0';
    return snprintf(out, outsz, "sd:/%s", tmp) < (int)outsz;
}

static bool extract_all(archive_t *a)
{
    vfs_mkdir("sd:/apps");
    for (int i = 1; i < a->tree.count; i++) {
        const tnode *nd = &a->tree.n[i];
        char path[VFS_PATH_MAX];
        if (!node_path(a, i, path, sizeof(path))) return false;
        if (nd->is_dir) {
            if (!vfs_exists(path) && !vfs_mkdir(path)) return false;
            continue;
        }
        vfs_file f;
        if (!vfs_open_write(&f, path)) return false;
        u8 *buf = memalign(32, 64 * 1024);
        bool ok = buf != NULL;
        for (uint64_t off = 0; ok && off < nd->size;) {
            uint32_t n = nd->size - off > 64 * 1024 ? 64 * 1024 : (uint32_t)(nd->size - off);
            ok = a->read(a, nd, off, buf, n) == (int32_t)n && vfs_write(&f, buf, n) == (s32)n;
            off += n;
        }
        free(buf);
        if (!vfs_close_checked(&f)) ok = false;
        if (!ok) return false;
    }
    return true;
}

static void download(void)
{
    ui_splash("Connecting...");
    if (!ftp_net_start()) {
        ui_message(
            WO_TITLE, C_RED,
            "The network isn't up, so WiiOffice can't be downloaded. Check the Wi-Fi or Ethernet settings and try again.");
        return;
    }
    WIIUPDATE_Wait(15000);

    char *zip = NULL;
    size_t zl = 0;
    ui_busy_begin("Downloading WiiOffice  (hold B to stop)");
    int r = net_get_retry(WO_URL, NULL, &zip, &zl, WO_CAP, wo_progress, NULL);
    ui_busy_end();
    if (r < 0 || !zip) {
        ui_message(WO_TITLE, C_RED, "Couldn't download WiiOffice from GitHub (quatric/WiiOffice). Is the network up?");
        free(zip);
        return;
    }

    archive_t *a = archive_open_memory((uint8_t *)zip, zl, "WiiOffice-hbc.zip"); /* takes the data */
    if (!a) {
        ui_message(WO_TITLE, C_RED, "The downloaded WiiOffice release isn't a zip file this can read.");
        return;
    }
    ui_busy_begin("Installing WiiOffice");
    bool ok = extract_all(a);
    ui_busy_end();
    archive_close(a);
    if (ok)
        ui_message(
            WO_TITLE, C_GREEN,
            "WiiOffice is installed in sd:/apps/WiiOffice. Start it from the Homebrew Channel to open your document.");
    else
        ui_message(WO_TITLE, C_RED, "Couldn't write WiiOffice to the SD card. Is it full, locked or read-only?");
}

void wiioffice_offer(const char *name)
{
    char msg[300];
    if (vfs_exists(WO_DIR "/boot.dol")) {
        snprintf(msg, sizeof(msg),
                 "%s needs WiiOffice to open. It is already installed in " WO_DIR
                 ": start it from the Homebrew Channel.",
                 name);
        ui_message(WO_TITLE, C_CYAN, msg);
        return;
    }
    snprintf(msg, sizeof(msg),
             "You need WiiOffice to open %s (Word, Excel and PowerPoint documents).\n\nDownload WiiOffice now?", name);
    if (ui_confirm(WO_TITLE, C_CYAN, msg)) download();
}
