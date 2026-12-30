/*
 * GodModeWii - burn an ISO to a blank single-layer DVD-R (disc-at-once) or DVD+R in a USB burner, by plain MMC
 * commands over the drive's bulk-only transport. Only a drive with a blank disc is used (see vfs_usb_scsi). The
 * counterpart of discdump.c: dump from the Wii's drive, then burn here. A split ISO (.part0.iso, .part1.iso...) is
 * burned one part per disc, in order: after each part the next blank is waited for and burned by itself. Untested on
 * real burners: a failed burn can waste the disc.
 */
#define _GNU_SOURCE /* strcasestr */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/stat.h>
#include <gccore.h>
#include <ogc/lwp_watchdog.h>

#include "burn.h"
#include "vfs.h"
#include "ui.h"
#include "input.h"

#define T      "BURN A DISC"
#define SEC    2048u
#define ECC    16u      /* sectors in a DVD ECC block: the write unit */
#define WCHUNK 32u      /* sectors per WRITE(10) */
#define DVD5   2295104u /* sectors a single-layer DVD-R holds */
#define BD_ECC 32u      /* sectors in a Blu-ray cluster */
#define MAXISO 16

static char isos[MAXISO][VFS_PATH_MAX];

static bool scsi(int b, u8 op, const u8 *rest, u8 cl, void *d, u32 len, bool in)
{
    u8 cdb[12] = {op};
    if (rest) memcpy(cdb + 1, rest, cl - 1);
    return vfs_usb_scsi(b, cdb, cl, d, len, in);
}

static void sense_text(char *out, size_t n)
{
    snprintf(out, n, "sense %X/%02X/%02X", vfs_scsi_sense[0], vfs_scsi_sense[1], vfs_scsi_sense[2]);
}

/* An ISO: an .iso, or a split one's .part0.iso, .part1.iso... Each file is burned on its own disc. */
typedef struct {
    char base[VFS_PATH_MAX];
    bool parts;
    bool join; /* all the parts onto one disc (a Blu-ray holds them) */
    int idx;
    int nfiles;
    FILE *f;
} iso_t;

static bool iso_open_part(iso_t *s)
{
    char p[VFS_PATH_MAX + 16];
    if (s->parts)
        snprintf(p, sizeof(p), "%s.part%d.iso", s->base, s->idx);
    else
        snprintf(p, sizeof(p), "%s.iso", s->base);
    if (s->f) fclose(s->f);
    s->f = fopen(p, "rb");
    return s->f != NULL;
}

/* Finds the ISO set behind `path` and how many files it has (1 for a single .iso). */
static bool iso_init(iso_t *s, const char *path, int *nfiles, u64 *bytes)
{
    memset(s, 0, sizeof(*s));
    snprintf(s->base, sizeof(s->base), "%s", path);
    size_t l = strlen(s->base);
    if (l > 10 && !strcasecmp(s->base + l - 10, ".part0.iso")) {
        s->parts = true;
        s->base[l - 10] = 0;
    } else if (l > 4 && !strcasecmp(s->base + l - 4, ".iso"))
        s->base[l - 4] = 0;
    else
        return false;
    *bytes = 0;
    *nfiles = 0;
    for (int i = 0;; i++) {
        char p[VFS_PATH_MAX + 16];
        struct stat st;
        if (s->parts)
            snprintf(p, sizeof(p), "%s.part%d.iso", s->base, i);
        else
            snprintf(p, sizeof(p), "%s.iso", s->base);
        if (stat(p, &st) < 0) break;
        *bytes += (u64)st.st_size;
        (*nfiles)++;
        if (!s->parts) break;
    }
    s->nfiles = *nfiles;
    return *nfiles > 0 && *bytes > 0;
}

/* Opens file `idx` of the set alone (the one disc's worth); its size in *bytes. */
static bool iso_open_one(iso_t *s, int idx, u64 *bytes)
{
    s->idx = idx;
    if (!iso_open_part(s)) return false;
    struct stat st;
    if (fstat(fileno(s->f), &st) < 0 || st.st_size <= 0) {
        fclose(s->f);
        s->f = NULL;
        return false;
    }
    *bytes = (u64)st.st_size;
    return true;
}

/* n bytes into buf from the open file, zero-padded after its end; false on a read error. */
static bool iso_read(iso_t *s, u8 *buf, u32 n)
{
    if (!s->f) {
        memset(buf, 0, n);
        return true;
    }
    size_t r = fread(buf, 1, n, s->f);
    while (r < n && !ferror(s->f) && s->join) {
        s->idx++;
        if (!iso_open_part(s)) {
            if (s->idx < s->nfiles) return false;
            s->join = false; /* that was the last part */
            memset(buf + r, 0, n - r);
            return true;
        }
        r += fread(buf + r, 1, n - r, s->f);
    }
    if (r < n && ferror(s->f)) return false;
    if (r < n) memset(buf + r, 0, n - r);
    return true;
}

static void show(u32 done, u32 total, const char *what)
{
    char l1[96];
    snprintf(l1, sizeof(l1), "%s  %u / %u MB", what, (unsigned)((u64)done * SEC >> 20),
             (unsigned)((u64)total * SEC >> 20));
    int r = ui_rows() / 2 + 1, cols = ui_cols();
    ui_splash(T);
    ui_field(r, 0, cols - 1, "%*s%s", (cols - (int)strlen(l1)) / 2, "", l1);
    ui_bar(r + 1, (cols - 50) / 2, 50, total ? (int)((u64)done * 100 / total) : 0, C_GREEN);
}

/* A burn in progress, the disc written in order as the data arrives: from an ISO (burn below) or straight from a disc
 * being read (discdump.c's copy). Disc-at-once for a DVD-R (the whole size reserved first), a +R track otherwise. */
struct burn_stream {
    int b;          /* the blank drive */
    u32 lba, total; /* written, and in all (a multiple of the ECC block) */
    u32 profile;
    u64 began;
    u8 *d; /* a zeroed 32-sector buffer: the padding */
};

/* Whether drive b holds a blank DVD-R, DVD+R or BD-R, from GET CONFIGURATION and READ DISC INFORMATION only (nothing is
 * written or reserved). `d` is a 32-byte aligned scratch buffer of at least 64 bytes. */
static bool probe_blank(int b, u8 *d, u32 *profile, char *msg, size_t mn)
{
    memset(d, 0, 64);
    u8 cap[9] = {0, 0, 0, 0, 0, 0, 0, 8, 0}; /* GET CONFIGURATION: the current profile */
    if (!scsi(b, 0x46, cap, 10, d, 8, true) || vfs_scsi_got < 8) {
        snprintf(msg, mn, "The drive didn't answer.");
        return false;
    }
    *profile = d[6] << 8 | d[7];
    if (*profile != 0x11 && *profile != 0x1B && *profile != 0x41) { /* 0x41: BD-R; M-DISC is a DVD+R or a BD-R */
        snprintf(msg, mn, "Only a blank DVD-R, DVD+R or BD-R can be written (the drive reports media type %04X).",
                 *profile);
        return false;
    }
    u8 di[9] = {0, 0, 0, 0, 0, 0, 0, 34, 0}; /* READ DISC INFORMATION: must be empty */
    if (!scsi(b, 0x51, di, 10, d, 34, true) || vfs_scsi_got < 3 || (d[2] & 3) != 0) {
        snprintf(msg, mn, "The disc isn't blank.");
        return false;
    }
    return true;
}

burn_stream_t *burn_stream_open(u32 secs, u32 kbps, char *msg, size_t mn)
{
    int b = 0;
    if (secs > UINT32_MAX - (ECC - 1)) {
        snprintf(msg, mn, "This is too big for the blank disc.");
        return NULL;
    }
    u32 total = (secs + ECC - 1) / ECC * ECC;
    char se[40];
    burn_stream_t *s = calloc(1, sizeof(*s));
    u8 *d = memalign(32, WCHUNK * SEC + 64);
    if (!s || !d) {
        snprintf(msg, mn, "Out of memory.");
        free(s);
        free(d);
        return NULL;
    }
    u32 profile = 0;
    int nb = vfs_usb_blank_count();
    bool probed = false;
    for (int i = 0; i < nb; i++) {
        if (probe_blank(i, d, &profile, msg, mn)) {
            b = i;
            probed = true;
            break;
        }
    }
    if (!probed) {
        if (nb <= 0) snprintf(msg, mn, "No blank drive found.");
        goto bad;
    }
    u32 room = DVD5;
    if (profile == 0x41) { /* READ TRACK INFORMATION: the blank's free blocks */
        memset(d, 0, 64);
        u8 ti[9] = {0x01, 0, 0, 0, 1, 0, 0, 32, 0};
        room = scsi(b, 0x52, ti, 10, d, 32, true) ? (u32)d[16] << 24 | d[17] << 16 | d[18] << 8 | d[19] : 0;
        if (secs > UINT32_MAX - (BD_ECC - 1)) {
            snprintf(msg, mn, "This is too big for the blank disc.");
            goto bad;
        }
        total = (secs + BD_ECC - 1) / BD_ECC * BD_ECC;
        kbps = 0xFFFF; /* the drive's own pick: DVD speeds mean nothing here */
    }
    if (total > room) {
        snprintf(msg, mn, "This is too big for the blank disc.");
        goto bad;
    }

    /* SET CD SPEED: read max, write at kbps (DVD 1x is 1385); optional */
    u8 spd[11] = {0, 0xFF, 0xFF, kbps >> 8, kbps};
    scsi(b, 0xBB, spd, 12, NULL, 0, false);

    if (profile == 0x11) { /* DVD-R: disc-at-once, with the size reserved up front */
        memset(d, 0, 64);
        d[8] = 0x05;
        d[9] = 0x32;
        d[10] = 0x42; /* BUFE (buffer underrun protection) | write type 2: DAO */
        d[12] = 8;    /* data block type: mode 1, 2048 bytes */
        u8 ms[9] = {0x10, 0, 0, 0, 0, 0, 0, 60, 0};
        if (!scsi(b, 0x55, ms, 10, d, 60, false)) {
            sense_text(se, sizeof(se));
            snprintf(msg, mn, "The drive refused the write settings (%s).", se);
            goto bad;
        }
        u8 rt[11] = {0, 0, 0, 0, total >> 24, total >> 16, total >> 8, total};
        if (!scsi(b, 0x53, rt, 10, NULL, 0, false)) {
            sense_text(se, sizeof(se));
            snprintf(msg, mn, "The drive refused to reserve the disc (%s).", se);
            goto bad;
        }
    }
    memset(d, 0, WCHUNK * SEC);
    s->b = b;
    s->total = total;
    s->profile = profile;
    s->d = d;
    s->began = ticks_to_millisecs(gettime());
    return s;
bad:
    free(s);
    free(d);
    return NULL;
}

/* `bytes` (whole sectors) at the next sector, from a 32-byte aligned buffer. */
bool burn_stream_write(burn_stream_t *s, const u8 *buf, u32 bytes)
{
    u32 left = bytes / SEC;
    while (left) {
        u32 n = left < WCHUNK ? left : WCHUNK;
        if (s->lba + n > s->total) return false;
        u32 lba = s->lba;
        if (!lba) ui_splash("Writing the lead-in...   the drive is preparing the disc, this takes a minute");
        u8 w[9] = {0, lba >> 24, lba >> 16, lba >> 8, lba, 0, 0, n, 0};
        if (!scsi(s->b, 0x2A, w, 10, (void *)buf, n * SEC, false)) return false;
        s->lba += n;
        buf += n * SEC;
        left -= n;
    }
    return true;
}

/* complete: pad to the ECC block, finalize and eject. Otherwise the disc is left unfinished (it is ruined) and
 * ejected. Always frees the stream. */
bool burn_stream_close(burn_stream_t *s, bool complete, char *msg, size_t mn)
{
    bool ok = false;
    char se[40];
    if (complete) {
        while (s->lba < s->total) { /* the padding: zeros up to the ECC block */
            u32 n = s->total - s->lba < WCHUNK ? s->total - s->lba : WCHUNK;
            if (!burn_stream_write(s, s->d, n * SEC)) {
                snprintf(msg, mn, "The drive stopped writing the padding.");
                goto out;
            }
        }
    }

    scsi(s->b, 0x35, NULL, 10, NULL, 0, false); /* SYNCHRONIZE CACHE */
    if (complete) {
        if (s->profile == 0x1B || s->profile == 0x41) {
            u8 ct[9] = {0, 0x01, 0, 0, 1, 0, 0, 0, 0}; /* +R: close the track first */
            scsi(s->b, 0x5B, ct, 10, NULL, 0, false);
        }
        u8 cs[9] = {0, 0x02}; /* CLOSE TRACK / SESSION: close the session (finalize) */
        if (!scsi(s->b, 0x5B, cs, 10, NULL, 0, false)) {
            sense_text(se, sizeof(se));
            snprintf(msg, mn, "Written, but the drive didn't finalize the disc (%s).", se);
            goto out;
        }
    }

    u8 ej[5] = {0, 0, 0, 2, 0}; /* START STOP UNIT: eject */
    scsi(s->b, 0x1B, ej, 6, NULL, 0, false);
    u64 ms = ticks_to_millisecs(gettime()) - s->began;
    if (complete)
        snprintf(
            msg, mn,
            "Burned %u MB in %u:%02u.\n\nThe tray was opened. Try the disc: a burned Wii game only starts on a Wii "
            "that can run backups.",
            (unsigned)((u64)s->total * SEC >> 20), (unsigned)(ms / 60000), (unsigned)(ms / 1000 % 60));
    ok = complete;
out:
    free(s->d);
    free(s);
    return ok;
}

static bool burn(iso_t *iso, u64 bytes, char *msg, size_t mn)
{
    u32 secs = (u32)((bytes + SEC - 1) / SEC);
    burn_stream_t *s = burn_stream_open(secs, 5524, msg, mn); /* 4x DVD */
    if (!s) return false;

    u8 *d = memalign(32, WCHUNK * SEC + 64);
    if (!d) {
        burn_stream_close(s, false, msg, mn);
        snprintf(msg, mn, "Out of memory.");
        return false;
    }

    u32 total = s->total;
    u64 last = 0;
    for (u32 lba = 0; lba < total;) {
        u32 n = total - lba < WCHUNK ? total - lba : WCHUNK;
        if (!iso_read(iso, d, n * SEC)) {
            snprintf(msg, mn, "Couldn't read the ISO at sector %u.", (unsigned)lba);
            free(d);
            burn_stream_close(s, false, msg, mn);
            snprintf(msg, mn, "Couldn't read the ISO at sector %u. The disc is probably ruined.", (unsigned)lba);
            return false;
        }
        if (!burn_stream_write(s, d, n * SEC)) {
            char se[40];
            sense_text(se, sizeof(se));
            free(d);
            burn_stream_close(s, false, msg, mn);
            snprintf(msg, mn, "The drive stopped writing at sector %u (%s). The disc is probably ruined.",
                     (unsigned)lba, se);
            return false;
        }
        lba += n;
        u64 t = ticks_to_millisecs(gettime());
        if (t - last >= 500 || lba == total) {
            last = t;
            show(lba, total, "Writing");
        }
    }

    free(d);
    show(total, total, "Finishing");
    return burn_stream_close(s, true, msg, mn);
}

/* After part `done` (1-based count of the parts burned) of `parts`: waits for a blank in the burner, then returns true
 * so the next part starts by itself. B or HOME cancels: false, with `msg` saying where it stopped. Polls with a
 * remount, since the burner's blank is only seen when the drives are scanned. */
static bool wait_for_blank(int done, int parts, char *msg, size_t mn)
{
    u8 *d = memalign(32, 64);
    if (!d) {
        snprintf(msg, mn, "Out of memory.");
        return false;
    }
    for (;;) {
        vfs_remount();
        u32 profile;
        char why[160];
        why[0] = '\0';
        int nb = vfs_usb_blank_count();
        for (int b = 0; b < nb; b++) {
            if (probe_blank(b, d, &profile, why, sizeof(why))) {
                free(d);
                return true;
            }
        }
        char l[320];
        snprintf(
            l, sizeof(l),
            "Part %d of %d is burned. Put a blank DVD-R, DVD+R or BD-R in the USB burner and close the tray: part %d "
            "starts by itself.\n\n%s\n\nB cancels.",
            done, parts, done + 1, why[0] ? why : "No blank disc yet.");
        ui_splash(l);
        for (int i = 0; i < 30; i++) { /* about 3 seconds, watching for a cancel */
            usleep(100 * 1000);
            u32 p = input_pressed();
            if (p & (WPAD_BUTTON_B | WPAD_BUTTON_HOME)) {
                free(d);
                snprintf(msg, mn, "Stopped. Parts 1 to %d are burned; parts %d to %d weren't.", done, done + 1, parts);
                return false;
            }
        }
    }
}

static bool start(const char *path)
{
    if (vfs_usb_blank_count() < 1) {
        ui_message(T, C_RED,
                   "No USB burner with a blank disc was found. Put a blank DVD-R or BD-R in it, then Remount drives.");
        return false;
    }
    iso_t iso;
    int nfiles;
    u64 total;
    if (!iso_init(&iso, path, &nfiles, &total)) {
        ui_message(T, C_RED, "Couldn't open that ISO.");
        return false;
    }
    char q[400], msg[400];
    if (!iso.parts) {
        u64 bytes;
        if (!iso_open_one(&iso, 0, &bytes)) {
            ui_message(T, C_RED, "Couldn't open that ISO.");
            return false;
        }
        snprintf(q, sizeof(q),
                 "Write %u MB to the blank disc in the USB burner?\n\nThis can't be stopped once it starts, and a "
                 "failed burn ruins the disc.",
                 (unsigned)(bytes >> 20));
        bool go = ui_confirm(T, C_YELLOW, q);
        bool ok = go && burn(&iso, bytes, msg, sizeof(msg));
        fclose(iso.f);
        if (go) ui_message(ok ? "DISC BURNED" : T, ok ? C_GREEN : C_RED, msg);
        return ok;
    }

    /* A split ISO that fits one blank Blu-ray goes on it whole. */
    u8 *d = memalign(32, 64);
    bool bd = false;
    for (int i = 0; d && i < vfs_usb_blank_count(); i++) {
        u32 profile = 0;
        char why[160];
        if (probe_blank(i, d, &profile, why, sizeof(why))) {
            bd = profile == 0x41;
            break;
        }
    }
    free(d);
    if (bd) {
        u64 first = 0;
        snprintf(q, sizeof(q),
                 "Write all %d parts of this ISO (%u MB) to the one blank BD-R?\n\nThis can't be stopped once it "
                 "starts, and a failed burn ruins the disc.",
                 nfiles, (unsigned)(total >> 20));
        if (!ui_confirm(T, C_YELLOW, q)) return false;
        if (!iso_open_one(&iso, 0, &first)) {
            ui_message(T, C_RED, "Couldn't open that ISO.");
            return false;
        }
        iso.join = true;
        bool ok = burn(&iso, total, msg, sizeof(msg));
        if (iso.f) fclose(iso.f);
        ui_message(ok ? "DISC BURNED" : T, ok ? C_GREEN : C_RED, msg);
        return ok;
    }

    /* A split ISO: each part on its own disc, in order. The next part starts once its blank is in. */
    snprintf(q, sizeof(q),
             "Write the %d parts of this ISO (%u MB in all) to blank discs, one part per disc?\n\nPart 1 starts now. "
             "Each later part starts by itself once its blank is in the burner. A part can't be stopped once it "
             "starts, and a failed burn ruins that disc.",
             nfiles, (unsigned)(total >> 20));
    if (!ui_confirm(T, C_YELLOW, q)) return false;

    for (int i = 0; i < nfiles; i++) {
        if (i && !wait_for_blank(i, nfiles, msg, sizeof(msg))) {
            ui_message(T, C_YELLOW, msg);
            return false;
        }
        u64 bytes = 0;
        bool ok;
        if (!iso_open_one(&iso, i, &bytes)) {
            snprintf(msg, sizeof(msg), "Couldn't open part %d of the ISO.", i + 1);
            ok = false;
        } else
            ok = burn(&iso, bytes, msg, sizeof(msg));
        if (iso.f) {
            fclose(iso.f);
            iso.f = NULL;
        }
        if (!ok) {
            char note[600];
            snprintf(note, sizeof(note), "Part %d of %d didn't burn: %s\n\n%s", i + 1, nfiles, msg,
                     i ? "Earlier parts are on finished discs." : "No part finished.");
            ui_message(T, C_RED, note);
            return false;
        }
    }
    snprintf(msg, sizeof(msg),
             "All %d parts burned, one disc each. Label them part 1 to part %d, and keep them in that order.", nfiles,
             nfiles);
    ui_message("DISC BURNED", C_GREEN, msg);
    return true;
}

void burn_offer(const char *iso_path)
{
    if (vfs_usb_blank_count() < 1) return;
    if (ui_confirm(T, C_CYAN, "A USB burner with a blank disc is connected. Burn this dump to it now?"))
        start(iso_path);
}

void burn_run(void)
{
    const char *items[MAXISO];
    int n = 0;
    for (int d = DEV_SD; d <= DEV_USB7 && n < MAXISO; d++) {
        if (!g_devs[d].mounted) continue;
        char dir[VFS_PATH_MAX];
        snprintf(dir, sizeof(dir), "%sGodModeWii/dumps", g_devs[d].root);
        DIR *dp = opendir(dir);
        if (!dp) continue;
        struct dirent *e;
        while ((e = readdir(dp)) && n < MAXISO) {
            size_t l = strlen(e->d_name);
            if (l < 5 || strcasecmp(e->d_name + l - 4, ".iso")) continue;
            if (strcasestr(e->d_name, ".part") && !strcasestr(e->d_name, ".part0.iso")) continue;
            if (snprintf(isos[n], sizeof(isos[n]), "%s/%s", dir, e->d_name) >= (int)sizeof(isos[n])) continue;
            const char *slash = strrchr(isos[n], '/');
            items[n] = slash ? slash + 1 : isos[n];
            n++;
        }
        closedir(dp);
    }
    if (!n) {
        ui_message(T, C_RED, "No ISO in GodModeWii/dumps on any drive. Dump a disc first.");
        return;
    }
    int r = ui_menu("BURN WHICH ISO", items, NULL, n, 0);
    if (r >= 0) start(isos[r]);
}
