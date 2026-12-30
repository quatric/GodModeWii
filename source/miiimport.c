/*
 * Mii import: files and folders of Miis into the Wii's Mii database. See miiimport.h.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <malloc.h>

#include "miiimport.h"
#include "miikit/mii.h"
#include "mii3ds.h"
#include "ui.h"
#include "vfs.h"
#include "ops.h"
#include "risk.h"

#define RFL_PATH  "nand:/shared2/menu/FaceLib/RFL_DB.dat"
#define MAX_DEPTH 4
#define MAX_FILES 20000

enum { DEST_PARADE, DEST_PLAZA };

static const char *const EXTS[] = {".miigx", ".mii", ".rcd", ".rsd", ".cfsd", ".ffsd", NULL};

bool miiimport_is_name(const char *name)
{
    size_t n = strlen(name);
    for (int i = 0; EXTS[i]; i++) {
        size_t e = strlen(EXTS[i]);
        if (n > e && !strcasecmp(name + n - e, EXTS[i])) return true;
    }
    return false;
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

static int backup_device(void)
{
    if (g_devs[DEV_SD].mounted && !vfs_is_readonly("sd:/")) return DEV_SD;
    for (int d = DEV_USB0; d <= DEV_USB7; d++)
        if (g_devs[d].mounted && !vfs_is_readonly(g_devs[d].root)) return d;
    return -1;
}

/* Copies the Mii database to <drive>:/GodModeWii/mii-backups/<date-time>/. 0 if it was copied,
 * -1 if there is no drive to copy to or the copy failed. `where` gets the folder. */
static int backup_db(char *where, size_t wsz)
{
    int dev = backup_device();
    if (dev < 0) return -1;
    time_t now = time(NULL);
    struct tm *tm = localtime(&now);
    struct tm zero_tm = {0};
    if (!tm) tm = &zero_tm;
    if (snprintf(where, wsz, "%sGodModeWii/mii-backups/%04d%02d%02d-%02d%02d%02d", g_devs[dev].root, tm->tm_year + 1900,
                 tm->tm_mon + 1, tm->tm_mday, tm->tm_hour, tm->tm_min, tm->tm_sec) >= (int)wsz)
        return -1;
    if (!mkdirs(where)) return -1;
    char *src = (char *)RFL_PATH;
    if (!ops_paste(&src, 1, false, where)) return -1;
    char copy[VFS_PATH_MAX];
    return vfs_join(copy, sizeof(copy), where, "RFL_DB.dat") && vfs_exists(copy) ? 0 : -1;
}

/* A Mii from a file, checked the way the Wii checks it. 0, or a negative MII_E_* (why: the reason). */
static int read_mii(const char *path, mii *m, const char **why)
{
    u8 buf[96] __attribute__((aligned(32)));
    vfs_file f;
    *why = NULL;
    if (!vfs_open_read(&f, path)) return MII_E_IO;
    s32 got = vfs_read(&f, buf, sizeof(buf));
    vfs_close(&f);
    if (got < 0) return MII_E_IO;
    int r;
    if (mii3ds_is_name(path)) { /* a 3DS / Wii U Mii: converted to the nearest Wii Mii */
        if (got < MII3DS_SIZE) return MII_E_ARG;
        if (mii_from_ver3(buf, m) < 0) return MII_E_CRC;
    } else {
        /* a Mii file is 74 bytes, or 76 with its CRC; anything longer (padding) is read as 74 */
        if (got < MII_SIZE) return MII_E_ARG;
        size_t n = f.size == MII_STORE_SIZE ? MII_STORE_SIZE : MII_SIZE;
        r = mii_import(buf, n, m);
        if (r < 0) return r;
    }
    if (mii_id_empty(m->id) && (r = mii_make_id(m)) < 0) return r;
    return mii_check(m, why);
}

typedef struct {
    int files, added, duplicate, invalid, bad, full;
    char first_bad[VFS_PATH_MAX];
    const char *first_why;
} tally_t;

static int add_one(mii_db *db, const char *path, int dest, tally_t *t)
{
    mii m;
    const char *why = NULL;
    t->files++;
    int r = read_mii(path, &m, &why);
    if (r == MII_OK) {
        if (dest == DEST_PARADE) {
            m.local_only = 0; /* the Parade holds Miis that others can see */
            r = mii_hidden_put(db, &m);
        } else {
            r = mii_db_add(db, &m);
        }
    }
    if (r >= 0) {
        t->added++;
        return 0;
    }
    if (r == MII_E_EXISTS) {
        t->duplicate++;
    } else if (r == MII_E_FULL) {
        t->full++;
        return -1;
    } else {
        if (r == MII_E_INVALID || r == MII_E_CRC || r == MII_E_ARG)
            t->invalid++;
        else
            t->bad++;
        if (!t->first_bad[0]) {
            snprintf(t->first_bad, sizeof(t->first_bad), "%s", path);
            t->first_why = why ? why : mii_strerror(r);
        }
    }
    return 0;
}

static int count_files(const char *dir, int depth)
{
    vfs_entry *e;
    int cnt, total = 0;
    if (!vfs_list(dir, &e, &cnt)) return 0;
    for (int i = 0; i < cnt && total < MAX_FILES; i++) {
        char p[VFS_PATH_MAX];
        if (!vfs_join(p, sizeof(p), dir, e[i].name)) continue;
        if (e[i].is_dir) {
            if (depth < MAX_DEPTH) total += count_files(p, depth + 1);
        } else if (miiimport_is_name(e[i].name)) {
            total++;
        }
    }
    free(e);
    return total;
}

static void walk(mii_db *db, const char *dir, int depth, int dest, int total, tally_t *t)
{
    vfs_entry *e;
    int cnt;
    if (!vfs_list(dir, &e, &cnt)) return;
    for (int i = 0; i < cnt && t->files < MAX_FILES && !t->full; i++) {
        char p[VFS_PATH_MAX];
        if (!vfs_join(p, sizeof(p), dir, e[i].name)) continue;
        if (e[i].is_dir) {
            if (depth < MAX_DEPTH) walk(db, p, depth + 1, dest, total, t);
        } else if (miiimport_is_name(e[i].name)) {
            if (!(t->files % 8)) {
                char s[64];
                snprintf(s, sizeof(s), "Reading Miis... %d of %d", t->files + 1, total);
                ui_splash(s);
            }
            if (add_one(db, p, dest, t) < 0) break;
        }
    }
    free(e);
}

static int pick_dest(const char *title, bool parade_first)
{
    const char *items[2];
    items[0] = parade_first ? "Mii Parade (Miis your Wii has met)" : "Mii Channel plaza (100 slots)";
    items[1] = parade_first ? "Mii Channel plaza (100 slots)" : "Mii Parade (Miis your Wii has met)";
    int r = ui_menu(title, items, NULL, 2, 0);
    if (r < 0) return -1;
    return (r == 0) == parade_first ? DEST_PARADE : DEST_PLAZA;
}

/* The shared part: confirm, unlock, back up, load the database, add the Miis, save. */
static void run_import(const char *what, int total, int dest, const char *single, const char *dir)
{
    char q[300];
    snprintf(q, sizeof(q),
             "Add %s to the %s?\n\nThe Wii's Mii database is changed. It is copied to GodModeWii/mii-backups/ on "
             "the SD card or a USB drive first. Close the Mii Channel and games first: they would write their own "
             "copy over it.",
             what, dest == DEST_PARADE ? "Mii Parade" : "Mii Channel plaza");
    if (!ui_confirm("IMPORT MIIS", C_YELLOW, q)) return;
    if (!risk_ensure_unlocked()) return;

    ui_splash("Backing up the Mii database...");
    char where[VFS_PATH_MAX] = "";
    if (backup_db(where, sizeof(where)) < 0) {
        ui_message("IMPORT MIIS", C_RED,
                   "Couldn't back up the Mii database (no writable SD card or USB drive, or the database can't be "
                   "read), so nothing was changed.");
        return;
    }

    mii_db db = {0};
    ui_splash("Reading the Mii database...");
    int r = mii_db_load(&db);
    if (r < 0) {
        char msg[200];
        snprintf(msg, sizeof(msg), "Couldn't read the Mii database: %s.%s", mii_strerror(r),
                 r == MII_E_DENIED ? " Start GodModeWii from the Homebrew Channel." : "");
        ui_message("IMPORT MIIS", C_RED, msg);
        return;
    }

    tally_t t;
    memset(&t, 0, sizeof(t));
    if (single)
        add_one(&db, single, dest, &t);
    else
        walk(&db, dir, 0, dest, total, &t);

    char msg[VFS_PATH_MAX * 2 + 400];
    int p = 0;
    bool saved = true;
    if (t.added) {
        ui_splash("Saving the Mii database...");
        r = mii_db_save(&db);
        if (r == MII_E_IO || r == MII_E_VERIFY) r = mii_db_save(&db);
#define APPEND_MSG(...)                                                                                                \
    do {                                                                                                               \
        if (p < sizeof(msg)) {                                                                                         \
            int w_ = snprintf(msg + p, sizeof(msg) - p, __VA_ARGS__);                                                  \
            if (w_ > 0) p += (size_t)w_ < sizeof(msg) - p ? (size_t)w_ : sizeof(msg) - p;                              \
        }                                                                                                              \
    } while (0)
        if (r < 0) {
            saved = false;
            APPEND_MSG("The Mii database couldn't be saved: %s. Nothing was added.\n\nThe backup is in %s",
                       mii_strerror(r), where);
        }
    }
    if (saved) {
        APPEND_MSG("Added %d of %d Mii(s) to the %s.", t.added, t.files,
                   dest == DEST_PARADE ? "Mii Parade" : "Mii Channel plaza");
        if (t.duplicate)
            APPEND_MSG(dest == DEST_PARADE
                           ? "\n%d already in the plaza. To move one to the Parade, open the plaza's list, pick it "
                             "and choose Move to the Mii Parade (-)."
                           : "\n%d already in the plaza.",
                       t.duplicate);
        if (t.invalid + t.bad) APPEND_MSG("\n%d the Wii would refuse or couldn't be read.", t.invalid + t.bad);
        if (t.full) APPEND_MSG("\nThe plaza is full (100 Miis).");
        if (t.first_bad[0])
            APPEND_MSG("\n\nFirst problem: %s (%s)", vfs_basename(t.first_bad), t.first_why ? t.first_why : "?");
        APPEND_MSG("\n\nBackup: %s", where);
    }
#undef APPEND_MSG
    mii_db_free(&db);
    ui_message(saved && t.added ? "MIIS IMPORTED" : "IMPORT MIIS", saved && t.added ? C_GREEN : C_YELLOW, msg);
}

/* The database file read into memory and checked (mii_db_attach). 0, or a negative MII_E_*. */
static int read_db_file(const char *path, mii_db *db)
{
    vfs_file f;
    u8 *buf = memalign(32, MII_DB_FILE_SIZE);
    if (!buf) return MII_E_MEM;
    memset(db, 0, sizeof(*db));
    int r = MII_E_IO;
    if (vfs_open_read(&f, path)) {
        /* the size is part of the format: a short or long file is not one the Wii reads */
        r = f.size == MII_DB_FILE_SIZE && vfs_read(&f, buf, MII_DB_FILE_SIZE) == (s32)MII_DB_FILE_SIZE
                ? mii_db_attach(db, buf, MII_DB_FILE_SIZE)
                : MII_E_FORMAT;
        vfs_close(&f);
    }
    if (r < 0) free(buf);
    return r;
}

/* The Wii's database file overwritten in place (so its owner and permissions stay), then read back. */
static bool write_nand_db(const u8 *data)
{
    static char path[] __attribute__((aligned(32))) = "/shared2/menu/FaceLib/RFL_DB.dat";
    u8 *back = memalign(32, MII_DB_FILE_SIZE);
    if (!back) return false;
    bool ok = false;
    s32 fd = ISFS_Open(path, ISFS_OPEN_RW);
    if (fd >= 0) {
        ok = ISFS_Write(fd, data, MII_DB_FILE_SIZE) == (s32)MII_DB_FILE_SIZE && ISFS_Seek(fd, 0, 0) >= 0 &&
             ISFS_Read(fd, back, MII_DB_FILE_SIZE) == (s32)MII_DB_FILE_SIZE && !memcmp(back, data, MII_DB_FILE_SIZE);
        ISFS_Close(fd);
    }
    free(back);
    return ok;
}

bool miiimport_restore(const char *path)
{
    mii_db db;
    int r = read_db_file(path, &db);
    if (r < 0) {
        ui_message("RESTORE MIIS", C_RED,
                   r == MII_E_FORMAT ? "That is not a Mii database the Wii could read (the wrong size, or a damaged "
                                       "file), so nothing was changed."
                                     : "Couldn't read that file, so nothing was changed.");
        return false;
    }
    char q[400];
    snprintf(q, sizeof(q),
             "Replace ALL the Wii's Miis with those in %s?\n\n%d in the Mii Channel plaza and %d in the Mii "
             "Parade. Every Mii now on the Wii is lost, unless it is in that file. The current database is copied "
             "to GodModeWii/mii-backups/ first. Close the Mii Channel and games first: they would write their own "
             "copy over it.",
             vfs_basename(path), mii_db_count(&db), mii_hidden_count(&db));
    bool go = ui_confirm("RESTORE MIIS", C_RED, q) && risk_ensure_unlocked();
    bool done = false;
    if (go) {
        ui_splash("Backing up the Mii database...");
        char where[VFS_PATH_MAX] = "";
        if (backup_db(where, sizeof(where)) < 0) {
            ui_message("RESTORE MIIS", C_RED,
                       "Couldn't back up the Mii database (no writable SD card or USB drive, or the database can't "
                       "be read), so nothing was changed.");
        } else {
            ui_splash("Writing the Mii database...");
            done = write_nand_db(db.file);
            char msg[VFS_PATH_MAX + 200];
            snprintf(msg, sizeof(msg),
                     done ? "The Wii's Miis are restored.\n\nThe database it replaced: %s"
                          : "Writing the database failed. It may be damaged: restore the backup "
                            "in %s.",
                     where);
            ui_message("RESTORE MIIS", done ? C_GREEN : C_RED, msg);
        }
    }
    free(db.file);
    return done;
}

#define MAX_BACKUPS 64

static int rev_cmp(const void *a, const void *b)
{
    return strcmp((const char *)b, (const char *)a);
}

void miiimport_restore_pick(void)
{
    static char paths[MAX_BACKUPS][VFS_PATH_MAX];
    static char names[MAX_BACKUPS][96];
    const char *items[MAX_BACKUPS];
    int n = 0;
    for (int d = 0; d < DEV_COUNT && n < MAX_BACKUPS; d++) {
        if (!g_devs[d].mounted || !g_devs[d].root[0]) continue;
        char dir[VFS_PATH_MAX];
        snprintf(dir, sizeof(dir), "%sGodModeWii/mii-backups", g_devs[d].root);
        vfs_entry *e;
        int cnt;
        if (!vfs_list(dir, &e, &cnt)) continue;
        for (int i = 0; i < cnt && n < MAX_BACKUPS; i++) {
            char p[VFS_PATH_MAX], f[VFS_PATH_MAX];
            if (e[i].is_dir && vfs_join(p, sizeof(p), dir, e[i].name) && vfs_join(f, sizeof(f), p, "RFL_DB.dat") &&
                vfs_exists(f)) {
                snprintf(paths[n], sizeof(paths[n]), "%s", f);
                snprintf(names[n], sizeof(names[n]), "%s  (%s)", e[i].name, g_devs[d].root);
                n++;
            }
        }
        free(e);
    }
    if (!n) {
        ui_message("RESTORE MIIS", C_YELLOW,
                   "No backups found. They are made in GodModeWii/mii-backups/ on the SD card or a USB drive each "
                   "time the Mii database is changed. A copy of RFL_DB.dat from elsewhere can be restored from "
                   "the file browser.");
        return;
    }
    /* newest first: the folder names are date-times */
    int idx[MAX_BACKUPS];
    for (int i = 0; i < n; i++)
        idx[i] = i;
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && rev_cmp(names[idx[j - 1]], names[idx[j]]) > 0; j--) {
            int t = idx[j];
            idx[j] = idx[j - 1];
            idx[j - 1] = t;
        }
    for (int i = 0; i < n; i++)
        items[i] = names[idx[i]];
    int r = ui_menu("RESTORE A MII DATABASE", items, NULL, n, 0);
    if (r >= 0) miiimport_restore(paths[idx[r]]);
}

bool miiimport_gold_pants(const uint8_t id[8])
{
    bool gold = !(mii_id_flags(id) & MII_ID_NORMAL);
    if (!ui_confirm("GOLD PANTS", C_YELLOW,
                    gold ? "Take this Mii's gold pants away?\n\nIts creation ID changes, so games that saved "
                           "this Mii (Wii Sports records, Mario Kart licences) no longer know it. The Mii "
                           "database is copied to GodModeWii/mii-backups/ first."
                         : "Give this Mii gold pants?\n\nIt becomes a \"special\" Mii like the ones Nintendo "
                           "gives out: the Mii Channel won't let you edit it, and it won't mingle. Its creation ID "
                           "changes, so games that saved this Mii no longer know it. The Mii database is copied "
                           "to GodModeWii/mii-backups/ first."))
        return false;
    if (!risk_ensure_unlocked()) return false;
    ui_splash("Backing up the Mii database...");
    char where[VFS_PATH_MAX] = "";
    if (backup_db(where, sizeof(where)) < 0) {
        ui_message("GOLD PANTS", C_RED,
                   "Couldn't back up the Mii database (no writable SD card or USB drive, or the database can't be "
                   "read), so nothing was changed.");
        return false;
    }
    mii_db db = {0};
    mii m;
    const char *why = NULL;
    int slot = -1, r = mii_db_load(&db);
    if (r >= 0) r = slot = mii_db_find(&db, id);
    if (r >= 0) r = mii_db_get(&db, slot, &m);
    if (r >= 0) {
        m.id[0] ^= MII_ID_NORMAL >> 24; /* the ID is big-endian */
        if (!gold) m.local_only = 1;    /* a special Mii must not mingle (mii_check) */
        r = mii_db_find(&db, m.id) >= 0 ? MII_E_EXISTS : mii_check(&m, &why);
    }
    if (r >= 0) r = mii_db_put(&db, slot, &m);
    if (r >= 0) {
        ui_splash("Saving the Mii database...");
        r = mii_db_save(&db);
        if (r == MII_E_IO || r == MII_E_VERIFY) r = mii_db_save(&db);
    }
    mii_db_free(&db);
    char msg[VFS_PATH_MAX + 200];
    if (r < 0)
        snprintf(msg, sizeof(msg), "Nothing was changed: %s.\n\nBackup: %s", why ? why : mii_strerror(r), where);
    else
        snprintf(msg, sizeof(msg), "%s\n\nBackup: %s", gold ? "The gold pants are gone." : "Gold pants on.", where);
    ui_message("GOLD PANTS", r < 0 ? C_RED : C_GREEN, msg);
    return r >= 0;
}

/* #66: plaza Miis moved into the Mii Parade (the plaza blocked it, as they were already there). */
int miiimport_to_parade(const uint8_t (*ids)[8], int n)
{
    const char *T = "MOVE TO THE MII PARADE";
    char q[600];
    snprintf(q, sizeof(q),
             "Move %d Mii%s from the Mii Channel plaza to the Mii Parade?\n\nIn the Parade a Mii can travel to other "
             "Wiis, games no longer offer it, and it loses its birthday, favourite mark and creator's name (the "
             "Parade keeps none). Special Miis (gold pants) can't go to the Parade and are left where they are.\n\n"
             "The Mii database is copied to GodModeWii/mii-backups/ first. Close the Mii Channel and games first.",
             n, n == 1 ? "" : "s");
    if (!ui_confirm(T, C_YELLOW, q) || !risk_ensure_unlocked()) return 0;
    ui_splash("Backing up the Mii database...");
    char where[VFS_PATH_MAX] = "";
    if (backup_db(where, sizeof(where)) < 0) {
        ui_message(T, C_RED,
                   "Couldn't back up the Mii database (no writable SD card or USB drive, or the database "
                   "can't be read), so nothing was changed.");
        return 0;
    }
    mii_db db = {0};
    int r = mii_db_load(&db);
    if (r < 0) {
        char msg[200];
        snprintf(msg, sizeof(msg), "Couldn't read the Mii database: %s.", mii_strerror(r));
        ui_message(T, C_RED, msg);
        return 0;
    }
    int moved = 0, special = 0, failed = 0;
    for (int i = 0; i < n; i++) {
        mii m, keep;
        int slot = mii_db_find(&db, ids[i]);
        if (slot < 0 || mii_db_get(&db, slot, &m) < 0) {
            failed++;
            continue;
        }
        if (!(mii_id_flags(m.id) & MII_ID_NORMAL)) {
            special++;
            continue;
        }
        keep = m;
        m.local_only = 0; /* the Parade holds Miis that can mingle */
        if (mii_db_remove(&db, slot) < 0) {
            failed++;
            continue;
        }
        if (mii_hidden_put(&db, &m) < 0) {
            mii_db_put(&db, slot, &keep); /* back where it was */
            failed++;
            continue;
        }
        moved++;
    }
    char msg[VFS_PATH_MAX + 300];
    if (moved) {
        ui_splash("Saving the Mii database...");
        r = mii_db_save(&db);
        if (r == MII_E_IO || r == MII_E_VERIFY) r = mii_db_save(&db);
        if (r < 0) {
            snprintf(msg, sizeof(msg), "The Mii database couldn't be saved: %s. Nothing was moved.\n\nBackup: %s",
                     mii_strerror(r), where);
            mii_db_free(&db);
            ui_message(T, C_RED, msg);
            return 0;
        }
    }
    mii_db_free(&db);
    int p = snprintf(msg, sizeof(msg), "%d moved to the Mii Parade.", moved);
    if (special) p += snprintf(msg + p, sizeof(msg) - p, "\n%d special (gold pants), left in the plaza.", special);
    if (failed) p += snprintf(msg + p, sizeof(msg) - p, "\n%d couldn't be moved and stayed in the plaza.", failed);
    snprintf(msg + p, sizeof(msg) - p, "\n\nBackup: %s", where);
    ui_message(T, moved ? C_GREEN : C_YELLOW, msg);
    return moved;
}

void miiimport_file(const char *path)
{
    int dest = pick_dest("ADD THIS MII TO", false);
    if (dest < 0) return;
    char what[96];
    snprintf(what, sizeof(what), "\"%s\"", vfs_basename(path));
    run_import(what, 1, dest, path, NULL);
}

void miiimport_folder(const char *dir)
{
    ui_splash("Looking for Mii files...");
    int total = count_files(dir, 0);
    if (!total) {
        ui_message("IMPORT MIIS", C_YELLOW,
                   "There are no Mii files (.miigx, .mii, .rcd, .rsd) in this folder or the ones in it.");
        return;
    }
    int dest = pick_dest("ADD THESE MIIS TO", true);
    if (dest < 0) return;
    char what[64];
    snprintf(what, sizeof(what), "%d Mii file(s) from this folder", total);
    run_import(what, total, dest, NULL, dir);
}
