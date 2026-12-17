/* Titles on the Wii (#69, #70).
 *
 * Delete: the title is first saved as a WAD (waddump, as YABDM makes them) and its save folder copied, both to
 * <SD or USB>:/GodModeWii/title-backups/ and save-backups/. Nothing is deleted unless both backups were made, and
 * there has to be room for both first. IOS, the Wii Menu, system channels, hidden titles and the Homebrew Channel
 * aren't listed or are refused. Then ES deletes the title and its tickets.
 *
 * Move to the SD card: the channel is made into the Wii Menu's own SD card package (content.bin, with this
 * console's keys, as wad2bin does) through a WAD on the SD card that is removed once the package is checked. Only
 * then are its contents deleted from the NAND (ES_DeleteTitleContent: the ticket and the save stay), and its TMD put
 * back with no contents. It then runs from the SD Card Menu. Moving back makes a WAD from content.bin, installs it,
 * and removes content.bin, so the channel is in one place at a time. */
#include <gccore.h>
#include <ogc/es.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "titlemgr.h"
#include "app.h"
#include "vfs.h"
#include "ui.h"
#include "ops.h"
#include "risk.h"
#include "input.h"
#include "iospatch.h"
#include "waddump.h"
#include "wadinstall.h"
#include "wad2bin.h"

#define T           "TITLES ON THE WII"
#define TID(hi, lo) (((u64)(hi) << 32) | (u32)(lo))
#define TID_HI(t)   ((u32)((t) >> 32))
#define TID_LO(t)   ((u32)(t))
#define MB(x)       ((unsigned)(((x) + 1048575) / 1048576))
#define MARGIN      (1024 * 1024)
#define MAXT        400

typedef struct {
    u64 tid;
    u16 ver;
    bool tmd;      /* title.tmd on the NAND */
    bool contents; /* every content of its own is on the NAND */
    bool on_sd;    /* sd:/private/wii/title/<ID>/content.bin is there */
    bool leftover; /* only its TMD and ticket: what the Wii Menu's own channel delete leaves */
    u64 csize;     /* its own contents, as the TMD lists them */
    u64 ssize;     /* its save folder */
    char name[44];
} title_t;

static title_t *g_t;
static int g_n;

static const u32 HBC_IDS[5] = {0x48415858, 0x4A4F4449, 0xAF1BF516, 0x4C554C5A, 0x4F484243};

static bool is_hbc(u64 tid)
{
    if (TID_HI(tid) != 0x00010001) return false;
    for (int i = 0; i < 5; i++)
        if (TID_LO(tid) == HBC_IDS[i]) return true;
    return false;
}

static u32 be32p(const u8 *p)
{
    return (u32)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}
static u16 be16p(const u8 *p)
{
    return (u16)(p[0] << 8 | p[1]);
}

/* the whole of a small NAND file, or NULL */
static u8 *slurp(const char *path, u32 max, u32 *len)
{
    vfs_file f;
    if (!vfs_open_read(&f, path)) return NULL;
    u8 *b = NULL;
    if (f.size && f.size <= max && (b = memalign(32, (f.size + 31) & ~31u))) {
        if (vfs_read(&f, b, (u32)f.size) != (s32)f.size) {
            free(b);
            b = NULL;
        } else
            *len = (u32)f.size;
    }
    vfs_close(&f);
    return b;
}

/* One UTF-16 unit as UTF-8 (3 bytes at most); returns the length. */
static int utf8_of(u16 c, char *out)
{
    if (c < 0x80) {
        out[0] = (char)c;
        return 1;
    }
    if (c < 0x800) {
        out[0] = (char)(0xC0 | c >> 6);
        out[1] = (char)(0x80 | (c & 0x3F));
        return 2;
    }
    out[0] = (char)(0xE0 | c >> 12);
    out[1] = (char)(0x80 | (c >> 6 & 0x3F));
    out[2] = (char)(0x80 | (c & 0x3F));
    return 3;
}

/* UTF-16BE to plain text through ui_ascii, so accents drop as they do on every other screen; other scripts become '?'
 */
static void u16_text(char *out, size_t n, const u8 *p, int chars)
{
    char utf8[3 * 42 + 1];
    size_t o = 0;
    for (int i = 0; i < chars && o + 3 < sizeof(utf8); i++) {
        u16 c = be16p(p + i * 2);
        if (!c) break;
        o += utf8_of(c < 0x20 || c == 0x7F ? ' ' : c, utf8 + o);
    }
    utf8[o] = 0;
    ui_ascii(out, n, utf8);
    o = strlen(out);
    while (o && out[o - 1] == ' ')
        o--;
    out[o] = 0;
}

static void id_text(char *out, size_t n, u64 tid)
{
    char a[5];
    w2b_tid_ascii(tid, a);
    snprintf(out, n, "%s", a);
}

static void read_title(title_t *t, const char *dir)
{
    char p[96];
    u32 len = 0;
    snprintf(p, sizeof(p), "%s/content/title.tmd", dir);
    u8 *tmd = slurp(p, 0x1E4 + 0x24 * 512, &len);
    if (tmd && len >= 0x1E4) {
        t->tmd = true;
        t->ver = be16p(tmd + 0x1DC);
        u16 n = be16p(tmd + 0x1DE);
        t->contents = n > 0;
        u32 c0 = 0, own = 0, here = 0;
        bool have_c0 = false;
        for (u16 i = 0; i < n && 0x1E4 + (u32)(i + 1) * 0x24 <= len; i++) {
            const u8 *r = tmd + 0x1E4 + i * 0x24;
            u16 type = be16p(r + 6);
            if (type & 0x8000) continue; /* shared: in /shared1 */
            u32 cid = be32p(r);
            u64 sz = (u64)be32p(r + 8) << 32 | be32p(r + 12);
            snprintf(p, sizeof(p), "%s/content/%08x.app", dir, (unsigned)cid);
            own++;
            if (vfs_exists(p)) {
                t->csize += sz;
                here++;
            } else if (!(type & 0x4000))
                t->contents = false; /* a DLC piece may be absent */
            if (be16p(r + 4) == 0) {
                c0 = cid;
                have_c0 = true;
            }
        }
        t->leftover = own && !here;
        /* the English name in content 0's IMET header: at 0x40, or at 0x80 when a build tag comes first (most channels)
         */
        if (have_c0 && TID_HI(t->tid) != 0x00010005) {
            snprintf(p, sizeof(p), "%s/content/%08x.app", dir, (unsigned)c0);
            vfs_file f;
            if (vfs_open_read(&f, p)) {
                u8 *h = memalign(32, 0x200);
                if (h && vfs_read(&f, h, 0x200) == 0x200) {
                    int at = !memcmp(h + 0x40, "IMET", 4) ? 0x40 : !memcmp(h + 0x80, "IMET", 4) ? 0x80 : 0;
                    if (at) u16_text(t->name, sizeof(t->name), h + at + 0x70, 42);
                }
                free(h);
                vfs_close(&f);
            }
        }
    }
    free(tmd);
    /* a save's name: banner.bin in its data folder */
    if (!t->name[0]) {
        snprintf(p, sizeof(p), "%s/data/banner.bin", dir);
        vfs_file f;
        if (vfs_open_read(&f, p)) {
            u8 *h = memalign(32, 0x60);
            if (h && vfs_read(&f, h, 0x60) == 0x60 && !memcmp(h, "WIBN", 4))
                u16_text(t->name, sizeof(t->name), h + 0x20, 32);
            free(h);
            vfs_close(&f);
        }
    }
    snprintf(p, sizeof(p), "%s/data", dir);
    u32 files = 0, dirs = 0;
    if (vfs_exists(p)) ops_tree_info(p, &t->ssize, &files, &dirs);
    if (TID_HI(t->tid) == 0x00010001 && g_devs[DEV_SD].mounted) {
        char a[5];
        w2b_tid_ascii(t->tid, a);
        snprintf(p, sizeof(p), "sd:/private/wii/title/%s/content.bin", a);
        t->on_sd = vfs_exists(p);
    }
    t->leftover = t->leftover && !t->ssize && !t->on_sd && TID_HI(t->tid) == 0x00010001;
}

static int scan(void)
{
    static const u32 kinds[4] = {0x00010001, 0x00010004, 0x00010005, 0x00010000};
    if (!g_t) g_t = calloc(MAXT, sizeof(title_t));
    if (!g_t) return 0;
    g_n = 0;
    ui_splash("Reading the titles on the NAND...");
    for (int k = 0; k < 4; k++) {
        char dir[48];
        snprintf(dir, sizeof(dir), "nand:/title/%08x", (unsigned)kinds[k]);
        vfs_entry *e = NULL;
        int cnt = 0;
        if (!vfs_list(dir, &e, &cnt)) continue;
        for (int i = 0; i < cnt && g_n < MAXT; i++) {
            if (!e[i].is_dir || strlen(e[i].name) != 8) continue;
            char *end;
            u32 lo = (u32)strtoul(e[i].name, &end, 16);
            if (*end) continue;
            title_t *t = &g_t[g_n];
            memset(t, 0, sizeof(*t));
            t->tid = TID(kinds[k], lo);
            char td[VFS_PATH_MAX];
            snprintf(td, sizeof(td), "%s/%s", dir, e[i].name);
            read_title(t, td);
            if (!t->tmd && !t->ssize && !t->on_sd) continue; /* an empty folder */
            if (!t->name[0]) id_text(t->name, sizeof(t->name), t->tid);
            g_n++;
        }
        free(e);
    }
    /* the leftover records go to the bottom, each part in the order it was found */
    static title_t sorted[MAXT];
    int k = 0;
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < g_n; i++)
            if (g_t[i].leftover == (pass == 1)) sorted[k++] = g_t[i];
    memcpy(g_t, sorted, (size_t)g_n * sizeof(title_t));
    return g_n;
}

static const char *kind_of(u64 tid)
{
    switch (TID_HI(tid)) {
    case 0x00010001:
        return "channel";
    case 0x00010004:
        return "game channel";
    case 0x00010005:
        return "DLC";
    default:
        return "game save";
    }
}

/* SD card first, then a USB drive, as the installer's save backups do */
static int backup_dev(void)
{
    if (g_devs[DEV_SD].mounted && !vfs_is_readonly("sd:/")) return DEV_SD;
    for (int d = DEV_USB0; d <= DEV_USB7; d++)
        if (g_devs[d].mounted && !vfs_is_readonly(g_devs[d].root)) return d;
    return -1;
}

static bool mkdirs(const char *dir)
{
    bool d;
    if (vfs_stat(dir, &d, NULL)) return d;
    char parent[VFS_PATH_MAX];
    if (!vfs_parent(dir, parent, sizeof(parent))) return false;
    if (!vfs_is_root(parent) && !mkdirs(parent)) return false;
    return vfs_mkdir(dir) || (vfs_stat(dir, &d, NULL) && d);
}

static bool dump_progress(void *ctx, const char *what, u64 done, u64 total)
{
    if (input_cancel_held()) return false;
    ui_splash((const char *)ctx);
    int r = ui_rows() / 2 + 2, cols = ui_cols();
    char w[80];
    snprintf(w, sizeof(w), "%s  (hold B to cancel)", what);
    ui_field(r, 0, cols - 1, "%*s%s", (cols - (int)strlen(w)) / 2 > 0 ? (cols - (int)strlen(w)) / 2 : 0, "", w);
    ui_bar(r + 1, (cols - 50) / 2, 50, total ? (int)(done * 100 / total) : 0, C_GREEN);
    return true;
}

static void es_ready(void)
{
    static bool patched;
    if (!patched && AHBPROT_DISABLED && !g_is_dolphin) {
        ui_splash("Patching IOS...");
        iospatch_wad_install(g_is_vwii);
        app_redraw(); /* what comes next sits over the drive list, not this splash */
        patched = true;
    }
}

static void delete_tickets(u64 tid)
{
    u32 n = 0;
    if (ES_GetNumTicketViews(tid, &n) < 0 || !n || n > 16) return;
    tikview *v = memalign(32, sizeof(tikview) * n);
    if (!v) return;
    if (ES_GetTicketViews(tid, v, n) >= 0)
        for (u32 i = 0; i < n; i++)
            ES_DeleteTicket(&v[i]);
    free(v);
}

/* ---------------------------------------------------------------- #70 delete */

static void do_delete(title_t *t)
{
    char m[1200], nd[48], id[48];
    snprintf(nd, sizeof(nd), "nand:/title/%08x/%08x", (unsigned)TID_HI(t->tid), (unsigned)TID_LO(t->tid));
    snprintf(id, sizeof(id), "%08X-%08X", (unsigned)TID_HI(t->tid), (unsigned)TID_LO(t->tid));
    if (is_hbc(t->tid)) {
        ui_message(
            T, C_RED,
            "This is the Homebrew Channel. GodModeWii won't delete it: without it, homebrew can't be "
            "started. To change it, use Install / update HBC Reborn or the original Homebrew Channel installer.");
        return;
    }
    if (!risk_authorize_brick_only(nd, "delete")) return;
    int dev = backup_dev();
    if (dev < 0) {
        ui_message(T, C_RED,
                   "Nothing was deleted: the title and its save are backed up first, and there is no "
                   "writable SD card or USB drive to put them on.");
        return;
    }
    vfs_update_space(dev);
    u64 need = (t->tmd && t->contents ? t->csize + MARGIN : 0) + t->ssize + MARGIN;
    if (g_devs[dev].space_known && g_devs[dev].free < need) {
        snprintf(m, sizeof(m),
                 "Nothing was deleted: the backups of %s need about %u MB, and the %s has %u MB "
                 "free.\n\nFree some space there, or plug in a USB drive, and try again.",
                 t->name, MB(need), g_devs[dev].name, MB(g_devs[dev].free));
        ui_message(T, C_RED, m);
        return;
    }
    snprintf(m, sizeof(m),
             "Delete %s (%s, %s) from the Wii?\n\nFirst it is backed up to the %s:\n%s%s\n\n"
             "Nothing is deleted unless both backups are made. Then the title, its save and its ticket are "
             "deleted. The WAD can be installed again later, and the save copied back.",
             t->name, kind_of(t->tid), id, g_devs[dev].name,
             t->tmd && t->contents ? "- the title, as a WAD in GodModeWii/title-backups/\n"
             : t->tmd              ? "- (its contents aren't all on the NAND, so no WAD can be made)\n"
                                   : "",
             t->ssize ? "- its save, in GodModeWii/save-backups/" : "- (it has no save)");
    if (!ui_confirm(T, C_YELLOW, m) || !risk_ensure_unlocked()) return;
    if (t->tmd && !t->contents &&
        !ui_confirm(T, C_RED,
                    "Its contents aren't all on the NAND, so only the save can be backed up. "
                    "Delete it anyway?"))
        return;

    char wad[VFS_PATH_MAX] = "", save[VFS_PATH_MAX] = "", err[200] = "";
    if (t->tmd && t->contents) {
        char dir[VFS_PATH_MAX], fn[96];
        snprintf(dir, sizeof(dir), "%sGodModeWii/title-backups", g_devs[dev].root);
        waddump_name(t->tid, t->ver, fn, sizeof(fn));
        if (!mkdirs(dir) || !vfs_join(wad, sizeof(wad), dir, fn)) {
            ui_message(T, C_RED, "Nothing was deleted: the backup folder couldn't be made.");
            return;
        }
        if (waddump_build(nd, wad, err, sizeof(err), dump_progress, (void *)"Backing up the title...") != 0) {
            snprintf(m, sizeof(m), "Nothing was deleted: the title couldn't be backed up.\n\n%s", err);
            app_redraw();
            ui_message(T, C_RED, m);
            return;
        }
        u64 sz = 0;
        bool d;
        if (!vfs_stat(wad, &d, &sz) || sz < t->csize) {
            app_redraw();
            ui_message(T, C_RED, "Nothing was deleted: the WAD backup came out smaller than the title.");
            return;
        }
    }
    u32 files = 0;
    int b = wad_backup_save(t->tid, save, sizeof(save), &files);
    if (b < 0) {
        snprintf(m, sizeof(m), "Nothing was deleted: the save couldn't be backed up.%s%s",
                 wad[0] ? "\n\nThe title's WAD backup was made: " : "", wad);
        app_redraw();
        ui_message(T, C_RED, m);
        return;
    }
    if (b == 0) save[0] = '\0';

    es_ready();
    ui_splash("Deleting the title...");
    s32 r = ES_DeleteTitle(t->tid);
    if (r >= 0) delete_tickets(t->tid);
    bool gone = !vfs_exists(nd);
    vfs_update_space(DEV_NAND);
    vfs_update_space(dev);
    if (r < 0 || !gone) {
        snprintf(m, sizeof(m), "%s couldn't be deleted (ES %d)%s.\n\nThe backups are kept:\n%s%s%s", t->name, (int)r,
                 r >= 0 ? ": its folder is still on the NAND" : "", wad[0] ? wad : "", wad[0] && save[0] ? "\n" : "",
                 save[0] ? save : "");
        app_redraw();
        ui_message(T, C_RED, m);
        return;
    }
    snprintf(m, sizeof(m), "%s was deleted from the Wii.\n\nThe backups:\n%s%s%s", t->name, wad[0] ? wad : "(no WAD)",
             "\n", save[0] ? save : "(it had no save)");
    app_redraw();
    ui_message(T, C_GREEN, m);
}

/* Nothing to back up: no contents, no save. */
static void do_remove_record(title_t *t)
{
    char m[400], nd[48];
    snprintf(nd, sizeof(nd), "nand:/title/%08x/%08x", (unsigned)TID_HI(t->tid), (unsigned)TID_LO(t->tid));
    if (!risk_authorize_brick_only(nd, "delete")) return;
    snprintf(m, sizeof(m),
             "Remove the leftover record of %s?\n\nIts channel isn't on the Wii or the SD card, and it "
             "has no save. Only its title record and ticket are removed.",
             t->name);
    if (!ui_confirm(T, C_YELLOW, m) || !risk_ensure_unlocked()) return;
    es_ready();
    s32 r = ES_DeleteTitle(t->tid);
    if (r >= 0) delete_tickets(t->tid);
    vfs_update_space(DEV_NAND);
    if (r < 0 || vfs_exists(nd)) {
        snprintf(m, sizeof(m), "The record of %s couldn't be removed (ES %d).", t->name, (int)r);
        ui_message(T, C_RED, m);
        return;
    }
    snprintf(m, sizeof(m), "The leftover record of %s was removed.", t->name);
    ui_message(T, C_GREEN, m);
}

/* ---------------------------------------------------------------- #69 move to the SD card and back */

static void do_to_sd(title_t *t)
{
    char m[1200], nd[48], tmp[VFS_PATH_MAX], err[200] = "";
    snprintf(nd, sizeof(nd), "nand:/title/%08x/%08x", (unsigned)TID_HI(t->tid), (unsigned)TID_LO(t->tid));
    if (is_hbc(t->tid)) {
        ui_message(T, C_RED,
                   "The Homebrew Channel has to stay on the Wii: from the SD Card Menu it would have to be "
                   "copied back every time it starts.");
        return;
    }
    if (!g_devs[DEV_SD].mounted || vfs_is_readonly("sd:/")) {
        ui_message(T, C_RED, "Insert a writable SD card: a channel moved there runs from the Wii Menu's SD Card Menu.");
        return;
    }
    vfs_update_space(DEV_SD);
    u64 need = 2 * (t->csize + MARGIN); /* the WAD it is made from, then content.bin; the WAD is removed */
    if (g_devs[DEV_SD].space_known && g_devs[DEV_SD].free < need) {
        snprintf(m, sizeof(m),
                 "%s is %u MB. Moving it needs about %u MB free on the SD card for a moment (a WAD is "
                 "made first, turned into the SD card package and then removed), and the SD card has %u MB free.\n\n"
                 "Nothing was changed.",
                 t->name, MB(t->csize), MB(need), MB(g_devs[DEV_SD].free));
        ui_message(T, C_RED, m);
        return;
    }
    snprintf(
        m, sizeof(m),
        "Move %s to the SD card?\n\nIt becomes private/wii/title/<ID>/content.bin, which runs from "
        "the SD Card Menu in the Wii Menu (4.0 or later) and only on this Wii. Its save and its ticket stay on the "
        "Wii, and %u MB of the NAND is freed. The NAND copy is removed only after the SD card copy is made and "
        "checked.",
        t->name, MB(t->csize));
    if (!ui_confirm(T, C_YELLOW, m) || !risk_authorize(nd, "move")) return;

    snprintf(tmp, sizeof(tmp), "sd:/GodModeWii/move-%08x-%08x.wad", (unsigned)TID_HI(t->tid), (unsigned)TID_LO(t->tid));
    mkdirs("sd:/GodModeWii");
    if (waddump_build(nd, tmp, err, sizeof(err), dump_progress, (void *)"Copying the channel...") != 0) {
        snprintf(m, sizeof(m), "Nothing was changed: the channel couldn't be read.\n\n%s", err);
        app_redraw();
        ui_message(T, C_RED, m);
        return;
    }
    char cbin[VFS_PATH_MAX], bogus[VFS_PATH_MAX];
    int rc = wad_sd_convert(tmp, cbin, sizeof(cbin), bogus, sizeof(bogus), err, sizeof(err));
    vfs_remove(tmp, false);
    u64 csz = 0;
    bool d;
    if (rc || !vfs_stat(cbin, &d, &csz) || csz < t->csize) {
        snprintf(m, sizeof(m), "Nothing was changed on the Wii: the SD card package couldn't be made%s%s.",
                 err[0] ? ".\n\n" : "", err);
        app_redraw();
        ui_message(T, C_RED, m);
        return;
    }
    es_ready();
    ui_splash("Removing the channel's contents from the NAND...");
    s32 r = ES_DeleteTitleContent(t->tid);
    if (r < 0) {
        snprintf(m, sizeof(m),
                 "The SD card copy is at %s, but the NAND copy couldn't be removed (ES %d), so the "
                 "channel is still on the Wii as well. Delete content.bin to undo.",
                 cbin, (int)r);
        app_redraw();
        ui_message(T, C_YELLOW, m);
        return;
    }
    /* the ticket stayed; the TMD goes back with no contents, as a channel moved by the Wii Menu has it */
    char msg[200] = "";
    if (bogus[0]) wad_install_ticket_tmd(bogus, msg, sizeof(msg));
    vfs_update_space(DEV_NAND);
    vfs_update_space(DEV_SD);
    snprintf(m, sizeof(m),
             "%s is on the SD card now (%s). Start it from the SD Card Menu in the Wii Menu. Its save "
             "stayed on the Wii.%s%s",
             t->name, cbin, msg[0] ? "\n\n" : "", msg);
    app_redraw();
    ui_message(T, C_GREEN, m);
}

static void do_from_sd(title_t *t)
{
    char m[1200], cbin[96], tmp[VFS_PATH_MAX], err[200] = "", a[5];
    w2b_tid_ascii(t->tid, a);
    snprintf(cbin, sizeof(cbin), "sd:/private/wii/title/%s/content.bin", a);
    u64 csz = 0;
    bool d;
    if (!vfs_stat(cbin, &d, &csz)) return;
    vfs_update_space(DEV_NAND);
    vfs_update_space(DEV_SD);
    if (g_devs[DEV_NAND].space_known && g_devs[DEV_NAND].free < csz + MARGIN) {
        snprintf(m, sizeof(m), "%s needs about %u MB on the NAND, which has %u MB free. Nothing was changed.", t->name,
                 MB(csz + MARGIN), MB(g_devs[DEV_NAND].free));
        ui_message(T, C_RED, m);
        return;
    }
    if (g_devs[DEV_SD].space_known && g_devs[DEV_SD].free < csz + MARGIN) {
        snprintf(m, sizeof(m),
                 "Moving it back makes a WAD on the SD card for a moment: about %u MB, and the SD card "
                 "has %u MB free. Nothing was changed.",
                 MB(csz + MARGIN), MB(g_devs[DEV_SD].free));
        ui_message(T, C_RED, m);
        return;
    }
    snprintf(m, sizeof(m),
             "Move %s back from the SD card to the Wii?\n\nIt is installed to the NAND again, and once "
             "that worked, its content.bin on the SD card is deleted.",
             t->name);
    if (!ui_confirm(T, C_YELLOW, m)) return;
    snprintf(tmp, sizeof(tmp), "sd:/GodModeWii/move-%08x-%08x.wad", (unsigned)TID_HI(t->tid), (unsigned)TID_LO(t->tid));
    mkdirs("sd:/GodModeWii");
    if (waddump_build(cbin, tmp, err, sizeof(err), dump_progress, (void *)"Reading content.bin...") != 0) {
        snprintf(m, sizeof(m), "Nothing was changed: content.bin couldn't be read.\n\n%s", err);
        app_redraw();
        ui_message(T, C_RED, m);
        return;
    }
    char msg[600] = "";
    int r = wad_install_one(tmp, msg, sizeof(msg));
    vfs_remove(tmp, false);
    title_t again;
    memset(&again, 0, sizeof(again));
    again.tid = t->tid;
    char nd[48];
    snprintf(nd, sizeof(nd), "nand:/title/%08x/%08x", (unsigned)TID_HI(t->tid), (unsigned)TID_LO(t->tid));
    read_title(&again, nd);
    if (r != 0 || !again.tmd || !again.contents) {
        snprintf(m, sizeof(m), "%s wasn't installed back, so content.bin stays on the SD card.\n\n%s", t->name, msg);
        app_redraw();
        ui_message(T, C_RED, m);
        return;
    }
    vfs_remove(cbin, false);
    char dir[96];
    snprintf(dir, sizeof(dir), "sd:/private/wii/title/%s", a);
    vfs_remove(dir, true); /* only when empty */
    vfs_update_space(DEV_NAND);
    vfs_update_space(DEV_SD);
    snprintf(m, sizeof(m), "%s is back on the Wii, and its content.bin was removed from the SD card.", t->name);
    app_redraw();
    ui_message(T, C_GREEN, m);
}

/* ---------------------------------------------------------------- the list */

void titlemgr_run(void)
{
    if (g_is_dolphin) {
        ui_message(T, C_YELLOW, "There is no NAND to manage under an emulator.");
        return;
    }
    int sel = 0;
    for (;;) {
        if (!scan()) {
            app_redraw();
            ui_message(T, C_YELLOW, "No channels, DLC or game saves were found on the NAND.");
            return;
        }
        static char rows[MAXT][96];
        bool any_left = false;
        const char *items[MAXT];
        for (int i = 0; i < g_n; i++) {
            title_t *t = &g_t[i];
            char a[5];
            w2b_tid_ascii(t->tid, a);
            char sz[24];
            u64 s = t->csize + t->ssize;
            if (s >= 1048576)
                snprintf(sz, sizeof(sz), "%u MB", MB(s));
            else
                snprintf(sz, sizeof(sz), "%u KB", (unsigned)((s + 1023) / 1024));
            snprintf(rows[i], sizeof(rows[i]), "%-30.30s %s  %-12s %s%s", t->leftover ? "(record only)" : t->name, a,
                     kind_of(t->tid), sz, t->on_sd ? "  (on SD card)" : "");
            any_left |= t->leftover;
            items[i] = rows[i];
        }
        if (sel >= g_n) sel = g_n - 1;
        app_redraw();
        int r =
            ui_menu_ex(T, items, NULL, g_n, sel,
                       any_left ? "A Choose   B Back   (record only): only its record is left" : "A Choose   B Back");
        if (r < 0) return;
        sel = r;
        title_t *t = &g_t[r];
        const char *acts[3];
        int code[3], na = 0;
        if (t->leftover) {
            const char *rm[] = {"Remove the leftover record"};
            if (ui_menu(t->name, rm, NULL, 1, 0) == 0) do_remove_record(t);
            continue;
        }
        bool chan = TID_HI(t->tid) == 0x00010001;
        if (chan && t->on_sd && !t->contents) {
            acts[na] = "Move it back from the SD card";
            code[na++] = 2;
        } else if (chan && t->tmd && t->contents) {
            acts[na] = "Move it to the SD card (save stays on the Wii)";
            code[na++] = 1;
        }
        acts[na] = "Delete it from the Wii (backs up the title and save first)";
        code[na++] = 0;
        int a = ui_menu(t->name, acts, NULL, na, 0);
        if (a < 0) continue;
        if (code[a] == 0)
            do_delete(t);
        else if (code[a] == 1)
            do_to_sd(t);
        else
            do_from_sd(t);
    }
}
