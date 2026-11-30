/*
 * GodModeWii - burn an ISO to a blank single-layer DVD-R (disc-at-once) or DVD+R in a USB burner, by plain MMC
 * commands over the drive's bulk-only transport. Only a drive with a blank disc is used (see vfs_usb_scsi). The
 * counterpart of discdump.c: dump from the Wii's drive, then burn here. Untested on real burners: a failed burn
 * can waste the disc.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <dirent.h>
#include <sys/stat.h>
#include <gccore.h>
#include <ogc/lwp_watchdog.h>

#include "burn.h"
#include "vfs.h"
#include "ui.h"

#define T        "BURN A DISC"
#define SEC      2048u
#define ECC      16u                    /* sectors in a DVD ECC block: the write unit */
#define WCHUNK   32u                    /* sectors per WRITE(10) */
#define DVD5     2295104u               /* sectors a single-layer DVD-R holds */
#define MAXISO   16

static char isos[MAXISO][VFS_PATH_MAX];

static bool scsi(int b, u8 op, const u8 *rest, u8 cl, void *d, u32 len, bool in)
{
    u8 cdb[12] = { op };
    if (rest) memcpy(cdb + 1, rest, cl - 1);
    return vfs_usb_scsi(b, cdb, cl, d, len, in);
}

static void sense_text(char *out, size_t n)
{
    snprintf(out, n, "sense %X/%02X/%02X", vfs_scsi_sense[0], vfs_scsi_sense[1], vfs_scsi_sense[2]);
}

/* The ISO as one stream: an .iso, or .part0.iso, .part1.iso... in order. */
typedef struct { char base[VFS_PATH_MAX]; bool parts; int idx; FILE *f; } iso_t;

static bool iso_open_part(iso_t *s)
{
    char p[VFS_PATH_MAX + 16];
    if (s->parts) snprintf(p, sizeof(p), "%s.part%d.iso", s->base, s->idx);
    else snprintf(p, sizeof(p), "%s.iso", s->base);
    if (s->f) fclose(s->f);
    s->f = fopen(p, "rb");
    return s->f != NULL;
}

static bool iso_init(iso_t *s, const char *path, u64 *bytes)
{
    memset(s, 0, sizeof(*s));
    snprintf(s->base, sizeof(s->base), "%s", path);
    size_t l = strlen(s->base);
    if (l > 10 && !strcmp(s->base + l - 10, ".part0.iso")) {
        s->parts = true;
        s->base[l - 10] = 0;
    } else if (l > 4 && !strcmp(s->base + l - 4, ".iso")) s->base[l - 4] = 0;
    else return false;
    *bytes = 0;
    for (int i = 0;; i++) {
        char p[VFS_PATH_MAX + 16];
        struct stat st;
        if (s->parts) snprintf(p, sizeof(p), "%s.part%d.iso", s->base, i);
        else snprintf(p, sizeof(p), "%s.iso", s->base);
        if (stat(p, &st) < 0) break;
        *bytes += (u64)st.st_size;
        if (!s->parts) break;
    }
    return iso_open_part(s) && *bytes > 0;
}

/* n bytes into buf, zero-padded after the end; false on a read error. */
static bool iso_read(iso_t *s, u8 *buf, u32 n)
{
    u32 got = 0;
    while (got < n) {
        size_t r = fread(buf + got, 1, n - got, s->f);
        got += (u32)r;
        if (got == n) break;
        if (ferror(s->f)) return false;
        if (!s->parts) break;
        s->idx++;
        if (!iso_open_part(s)) {
            s->idx--;
            break;
        }
    }
    if (got < n) memset(buf + got, 0, n - got);
    return true;
}

static void show(u32 done, u32 total, const char *what)
{
    char l1[96];
    snprintf(l1, sizeof(l1), "%s  %u / %u MB", what,
             (unsigned)((u64)done * SEC >> 20), (unsigned)((u64)total * SEC >> 20));
    int r = ui_rows() / 2 + 1, cols = ui_cols();
    ui_splash(T);
    ui_field(r, 0, cols - 1, "%*s%s", (cols - (int)strlen(l1)) / 2, "", l1);
    ui_bar(r + 1, (cols - 50) / 2, 50, total ? (int)((u64)done * 100 / total) : 0, C_GREEN);
}

/* A burn in progress, the disc written in order as the data arrives: from an ISO (burn below) or straight from a disc
 * being read (discdump.c's copy). Disc-at-once for a DVD-R (the whole size reserved first), a +R track otherwise. */
struct burn_stream {
    int b;                  /* the blank drive */
    u32 lba, total;         /* written, and in all (a multiple of the ECC block) */
    u32 profile;
    u64 began;
    u8 *d;                  /* a zeroed 32-sector buffer: the padding */
};

burn_stream_t *burn_stream_open(u32 secs, u32 kbps, char *msg, size_t mn)
{
    int b = 0;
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
    memset(d, 0, 64);
    u8 cap[9] = { 0, 0, 0, 0, 0, 0, 8, 0, 0 };            /* GET CONFIGURATION: the current profile */
    if (!scsi(b, 0x46, cap, 10, d, 8, true)) {
        snprintf(msg, mn, "The drive didn't answer.");
        goto bad;
    }
    u32 profile = d[6] << 8 | d[7];
    if (profile != 0x11 && profile != 0x1B) {
        snprintf(msg, mn, "Only a blank DVD-R or DVD+R can be written (the drive reports media type %04X).", profile);
        goto bad;
    }
    u8 di[9] = { 0, 0, 0, 0, 0, 0, 0, 34, 0 };            /* READ DISC INFORMATION: must be empty */
    if (!scsi(b, 0x51, di, 10, d, 34, true) || (d[2] & 3) != 0) {
        snprintf(msg, mn, "The disc isn't blank.");
        goto bad;
    }
    if (total > DVD5) {
        snprintf(msg, mn, "This is too big for a single-layer DVD.");
        goto bad;
    }

    /* SET CD SPEED: read max, write at kbps (DVD 1x is 1385); optional */
    u8 spd[11] = { 0, 0xFF, 0xFF, kbps >> 8, kbps };
    scsi(b, 0xBB, spd, 12, NULL, 0, false);

    if (profile == 0x11) {                              /* DVD-R: disc-at-once, with the size reserved up front */
        memset(d, 0, 64);
        d[8] = 0x05;
        d[9] = 0x32;
        d[10] = 0x42;                                    /* BUFE (buffer underrun protection) | write type 2: DAO */
        d[12] = 8;                                       /* data block type: mode 1, 2048 bytes */
        u8 ms[9] = { 0x10, 0, 0, 0, 0, 0, 0, 60, 0 };
        if (!scsi(b, 0x55, ms, 10, d, 60, false)) {
            sense_text(se, sizeof(se));
            snprintf(msg, mn, "The drive refused the write settings (%s).", se);
            goto bad;
        }
        u8 rt[11] = { 0, 0, 0, 0, total >> 24, total >> 16, total >> 8, total };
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
        u8 w[9] = { 0, lba >> 24, lba >> 16, lba >> 8, lba, 0, 0, n, 0 };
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
        while (s->lba < s->total) {                    /* the padding: zeros up to the ECC block */
            u32 n = s->total - s->lba < WCHUNK ? s->total - s->lba : WCHUNK;
            if (!burn_stream_write(s, s->d, n * SEC)) {
                snprintf(msg, mn, "The drive stopped writing the padding.");
                goto out;
            }
        }
    }

    scsi(s->b, 0x35, NULL, 10, NULL, 0, false);         /* SYNCHRONIZE CACHE */
    if (complete) {
        if (s->profile == 0x1B) {
            u8 ct[9] = { 0, 0x01, 0, 0, 0, 0, 0, 0, 0 };    /* +R: close the track first */
            scsi(s->b, 0x5B, ct, 10, NULL, 0, false);
        }
        u8 cs[9] = { 0, 0x02 };                         /* CLOSE TRACK / SESSION: close the session (finalize) */
        if (!scsi(s->b, 0x5B, cs, 10, NULL, 0, false)) {
            sense_text(se, sizeof(se));
            snprintf(msg, mn, "Written, but the drive didn't finalize the disc (%s).", se);
            goto out;
        }
    }

    u8 ej[5] = { 0, 0, 0, 2, 0 };                       /* START STOP UNIT: eject */
    scsi(s->b, 0x1B, ej, 6, NULL, 0, false);
    u64 ms = ticks_to_millisecs(gettime()) - s->began;
    if (complete)
        snprintf(msg, mn,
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
    burn_stream_t *s = burn_stream_open(secs, 5524, msg, mn);   /* 4x DVD */
    if (!s) return false;

    u8 *d = memalign(32, WCHUNK * SEC + 64);
    if (!d) {
        burn_stream_close(s, false, msg, mn);
        snprintf(msg, mn, "Out of memory.");
        return false;
    }

    u32 total = s->total;
    u64 last = 0;
    for (u32 lba = 0; lba < total; ) {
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

static bool start(const char *path)
{
    if (vfs_usb_blank_count() < 1) {
        ui_message(T, C_RED,
                   "No USB DVD burner with a blank disc was found. Put a blank DVD-R in it, then Remount drives.");
        return false;
    }
    iso_t iso;
    u64 bytes;
    if (!iso_init(&iso, path, &bytes)) {
        ui_message(T, C_RED, "Couldn't open that ISO.");
        return false;
    }
    char q[300], msg[400];
    snprintf(q, sizeof(q),
             "Write %u MB to the blank disc in the USB burner?\n\nThis can't be stopped once it starts, and a "
             "failed burn ruins the disc.",
             (unsigned)(bytes >> 20));
    bool go = ui_confirm(T, C_YELLOW, q);
    bool ok = go && burn(&iso, bytes, msg, sizeof(msg));
    if (iso.f) fclose(iso.f);
    if (go) ui_message(ok ? "DISC BURNED" : T, ok ? C_GREEN : C_RED, msg);
    return ok;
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
            if (strstr(e->d_name, ".part") && !strstr(e->d_name, ".part0.iso")) continue;
            snprintf(isos[n], sizeof(isos[n]), "%s/%s", dir, e->d_name);
            items[n] = strrchr(isos[n], '/') + 1;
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
