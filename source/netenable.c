/*
 * GodModeWii - mark the internet connection as tested, like Offline Network Enabler.
 * Copyright (C) 2026-2027 quatric. GPL-3.0-or-later, see LICENSE.
 *
 * Wii Settings keeps three connection slots in /shared2/sys/net/02/config.dat: an 8-byte header, then 0x91C bytes per
 * connection, whose first byte is its flags. A slot that was never set up is all zeros. Bit 0x20 says the connection
 * test passed, which some channels and games check before they go online; Offline Network Enabler sets it without
 * running the test. This does the same for every slot that is set up, after copying the file to the SD card or a
 * USB drive, and reads it back. Nothing else in the file changes.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <time.h>
#include <gccore.h>
#include <ogc/isfs.h>

#include "netenable.h"
#include "ui.h"
#include "vfs.h"
#include "risk.h"

#define T          "CONNECTION TEST"
#define NETCFG     "/shared2/sys/net/02/config.dat"
#define HDR        8
#define CONN       0x91C
#define NCONN      3
#define CFG_SIZE   (HDR + CONN * NCONN)
#define F_TESTED   0x20
#define F_SELECTED 0x80

static u8 cfg[(CFG_SIZE + 31) & ~31] ATTRIBUTE_ALIGN(32);
static u8 back[(CFG_SIZE + 31) & ~31] ATTRIBUTE_ALIGN(32);

/* The whole file into buf; false when it is missing or not the size Wii Settings writes. */
static bool read_cfg(u8 *buf)
{
    static fstats st ATTRIBUTE_ALIGN(32);
    s32 fd = ISFS_Open(NETCFG, ISFS_OPEN_READ);
    if (fd < 0) return false;
    bool ok = ISFS_GetFileStats(fd, &st) >= 0 && st.file_length == CFG_SIZE && ISFS_Read(fd, buf, CFG_SIZE) == CFG_SIZE;
    ISFS_Close(fd);
    return ok;
}

static bool mkdirs(const char *dir)
{
    bool is_dir;
    if (vfs_stat(dir, &is_dir, NULL)) return is_dir;
    char parent[VFS_PATH_MAX];
    if (!vfs_parent(dir, parent, sizeof(parent))) return false;
    if (!vfs_is_root(parent) && !mkdirs(parent)) return false;
    return vfs_mkdir(dir) || (vfs_stat(dir, &is_dir, NULL) && is_dir);
}

/* The file as it is, to <drive>/GodModeWii/net-backups/<date-time>/config.dat. */
static bool backup(char *where, size_t wsz)
{
    int dev = -1;
    if (g_devs[DEV_SD].mounted && !vfs_is_readonly("sd:/")) dev = DEV_SD;
    for (int d = DEV_USB0; d <= DEV_USB7 && dev < 0; d++)
        if (g_devs[d].mounted && !vfs_is_readonly(g_devs[d].root)) dev = d;
    if (dev < 0) return false;
    time_t now = time(NULL);
    struct tm *tm = localtime(&now);
    struct tm zero_tm = {0};
    if (!tm) tm = &zero_tm;
    if (snprintf(where, wsz, "%sGodModeWii/net-backups/%04d%02d%02d-%02d%02d%02d", g_devs[dev].root, tm->tm_year + 1900,
                 tm->tm_mon + 1, tm->tm_mday, tm->tm_hour, tm->tm_min, tm->tm_sec) >= (int)wsz)
        return false;
    if (!mkdirs(where)) return false;
    char path[VFS_PATH_MAX];
    vfs_file f;
    if (!vfs_join(path, sizeof(path), where, "config.dat") || !vfs_open_write(&f, path)) return false;
    bool good = vfs_write(&f, cfg, CFG_SIZE) == CFG_SIZE;
    return vfs_close_checked(&f) && good;
}

void netenable_run(void)
{
    if (g_is_dolphin) {
        ui_message(T, C_RED, "There is no NAND network setting to change under an emulator.");
        return;
    }
    ISFS_Initialize();
    if (!read_cfg(cfg)) {
        ui_message(T, C_RED,
                   "The Wii's connection settings (" NETCFG ") can't be read, or aren't the size Wii "
                   "Settings writes. Nothing was changed.");
        return;
    }

    char list[300] = "";
    int set_up = 0, todo = 0;
    for (int i = 0; i < NCONN; i++) {
        const u8 *c = cfg + HDR + CONN * i;
        bool used = false;
        for (int k = 0; k < CONN && !used; k++)
            used = c[k] != 0;
        char one[96];
        if (!used) {
            snprintf(one, sizeof(one), "Connection %d: not set up\n", i + 1);
        } else {
            set_up++;
            if (!(c[0] & F_TESTED)) todo++;
            snprintf(one, sizeof(one), "Connection %d: set up, test %s%s\n", i + 1,
                     c[0] & F_TESTED ? "passed" : "not passed", c[0] & F_SELECTED ? ", in use" : "");
        }
        strncat(list, one, sizeof(list) - strlen(list) - 1);
    }

    char q[900];
    if (!set_up) {
        snprintf(q, sizeof(q),
                 "No connection is set up, so there is nothing to mark. Set one up in Wii Settings "
                 "> Internet first.\n\n%s",
                 list);
        ui_message(T, C_YELLOW, q);
        return;
    }
    if (!todo) {
        snprintf(q, sizeof(q), "Every connection that is set up is already marked as tested. Nothing to do.\n\n%s",
                 list);
        ui_message(T, C_GREEN, q);
        return;
    }
    snprintf(q, sizeof(q),
             "Mark the %d connection%s whose test hasn't passed as tested, like Offline Network Enabler?\n\n%s\n"
             "Only the \"test passed\" flag changes. The file is copied to GodModeWii/net-backups/ on the SD card "
             "or a USB drive first. Running the connection test in Wii Settings sets the flag again from a real "
             "test.",
             todo, todo == 1 ? "" : "s", list);
    if (!ui_confirm(T, C_YELLOW, q) || !risk_ensure_unlocked()) return;

    char where[VFS_PATH_MAX];
    if (!backup(where, sizeof(where))) {
        ui_message(T, C_RED, "The settings couldn't be copied to the SD card or a USB drive, so nothing was changed.");
        return;
    }
    for (int i = 0; i < NCONN; i++) {
        u8 *c = cfg + HDR + CONN * i;
        bool used = false;
        for (int k = 0; k < CONN && !used; k++)
            used = c[k] != 0;
        if (used) c[0] |= F_TESTED;
    }
    s32 fd = ISFS_Open(NETCFG, ISFS_OPEN_WRITE);
    s32 w = fd >= 0 ? ISFS_Write(fd, cfg, CFG_SIZE) : -1;
    if (fd >= 0) ISFS_Close(fd);
    if (w != CFG_SIZE || !read_cfg(back) || memcmp(back, cfg, CFG_SIZE)) {
        snprintf(q, sizeof(q), "The write didn't go through or reads back different. The file as it was is in:\n\n%s",
                 where);
        ui_message(T, C_RED, q);
        return;
    }
    snprintf(q, sizeof(q), "Done: every connection that is set up is marked as tested.\n\nThe old file is in:\n%s",
             where);
    ui_message(T, C_GREEN, q);
}
