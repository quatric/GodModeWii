/*
 * GodModeWii - disc dumper. See discdump.h.
 *
 * Reading a damaged disc follows CleanRip (emu_kidid; GPL-2.0-or-later): a block that fails is tried again
 * after a drive reset, then sector by sector, and a sector only counts once two reads of it agree (the second
 * made after reading elsewhere, so it can't come from the drive's cache). Sectors that still fail are
 * filled with 0x55 (redumper's mark for an unreadable sector) and listed, the way spycrab's CleanRip gets past the
 * unreadable areas of Datel discs; or the dump stops there, as CleanRip itself does. The drive's error codes are
 * YAGCD's. The code is GodModeWii's own.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <malloc.h>
#include <time.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <zlib.h>
#include <math.h>
#include <input_wii.h>
#include <gccore.h>
#include <ogc/lwp_watchdog.h>
#include <di/di.h>
#ifdef HAVE_DVDCSS
#include <dvdcss/dvdcss.h>
#endif

#include "discdump.h"
#include "archive.h"
#include "cdmeta.h"
#include "app.h"
#include "burn.h"
#include "sfx.h"
#include "redump.h"
#include "virt.h"
#include "vfs.h"
#include "ui.h"
#include "input.h"
#include "pointer.h"
#include "md5.h"
#include "sha1.h"
#include "iospatch.h"
#include "risk.h"

#define T               "DUMP A DISC"
#define SEC             2048u
#define GOOD_RUN_RESPIN 4096u         /* 8 MB */
#define CHUNK           16u           /* sectors per read: one DVD ECC block */
#define BATCH           (CHUNK * 16)  /* sectors per write */
#define FAT_PART        0xFFFF8000ull /* biggest part a FAT32 file can hold, in whole ECC blocks */
#define BAD_FILL        0x55          /* what redumper writes for a sector it couldn't read */
#define GC_SECS         712880u
#define WII_SECS        2294912u
#define WII9_SECS       4155840u

typedef struct {
    int usb;  /* USB slot, or -1 for the Wii's drive */
    bool dvd; /* the drive's DVD read (non-Nintendo discs) */
    bool bd;  /* a Blu-ray in a USB drive: no CSS, no DVD layers */
    u32 sectors;
    u32 lb;          /* DVD: sectors in layer 0 (the layerbreak), 0 when single layer or unknown */
    bool dl_unknown; /* a dual-layer DVD whose layerbreak the drive wouldn't tell */
    u8 pfi[16];      /* DVD physical format information from the drive, when it gave it */
    char kind[48];
    char name[80];  /* file name, without .iso */
    char id[8];     /* GameCube / Wii game ID, empty for other discs */
    char label[72]; /* game title / volume label, for the .txt */
} source_t;

typedef struct {
    u32 lba, n, err;
} bad_t;

static source_t S;
static u8 *bb, *bb2;    /* 32-byte aligned, CHUNK sectors each */
static u8 disc_bca[64]; /* a Wii or GameCube disc's burst cutting area, saved as <name>.bca beside the ISO */
static bool have_bca;   /* disc_bca was read and is not all zeros */
static bad_t *bads;
static u32 bad_n, bad_cap, bad_secs, unconfirmed;
/* extra tries before a sector is given up on; + and - while dumping. 0, like CleanRip: a failed read is filled with
 * 0x55 at once (ARccOS sectors hang the drive when they are retried) */
static int retries = 0;
static u32 good_run; /* sectors read well since the last unreadable one */
static bool slowed;  /* an unreadable sector was hit: the drive may have dropped its speed */
static u32 consec;   /* unreadable sectors in a row: fewer retries on a dead stretch */
static bool quiet;   /* reads made to find DVD keys, not part of the image */
static bool stop_on_bad, hit_bad;
#ifdef GMW_AUTOTEST
static u32 fail_lo, fail_hi; /* test builds: these sectors never read */
#endif

/* ---------------------------------------------------------------- reading */

static int quick_target(int which);

static bool rd(u32 lba, u32 n, u8 *buf)
{
#ifdef GMW_AUTOTEST
    if (lba < fail_hi && lba + n > fail_lo) return false;
#endif
    if (S.usb >= 0) return vfs_usb_raw_read(S.usb, (u64)lba * SEC, buf, n * SEC);
    return virt_disc_raw_read(lba, n, buf, S.dvd);
}

static void reset(void)
{
    if (S.usb < 0) virt_disc_raw_reset();
}

static u32 drive_error(void)
{
    return S.usb < 0 ? virt_disc_raw_error() : 0;
}

static void bad_add(u32 lba, u32 err)
{
    bad_secs++;
    if (bad_n && bads[bad_n - 1].lba + bads[bad_n - 1].n == lba && bads[bad_n - 1].err == err) {
        bads[bad_n - 1].n++;
        return;
    }
    if (bad_n == bad_cap) {
        u32 nc = bad_cap ? bad_cap * 2 : 64;
        bad_t *nb = realloc(bads, nc * sizeof(*nb));
        /* out of memory: counted in the last range */
        if (!nb) {
            if (bad_n) bads[bad_n - 1].n++;
            return;
        }
        bads = nb;
        bad_cap = nc;
    }
    bads[bad_n++] = (bad_t){lba, 1, err};
}

/* Read again after reading elsewhere, so the drive's cache can't answer; true when it matches buf. */
static bool confirmed(u32 lba, u32 n, const u8 *buf)
{
    u32 away = lba >= 0x1000 ? lba - 0x800 : lba + 0x800;
    if (away < S.sectors) rd(away, 1, bb2);
    return rd(lba, n, bb2) && !memcmp(buf, bb2, n * SEC);
}

/* n <= CHUNK sectors into out. Every sector ends up read, or filled with BAD_FILL and listed. */
static void read_sectors(u32 lba, u32 n, u8 *out)
{
    if (rd(lba, n, bb)) {
        memcpy(out, bb, n * SEC);
        consec = 0;
        return;
    }

    /* no retries: the block is 0x55 and listed, nothing more is asked of the drive */
    if (retries <= 0) {
        memset(out, BAD_FILL, n * SEC);
        consec += n;
        if (!quiet) {
            for (u32 i = 0; i < n; i++)
                bad_add(lba + i, drive_error());
            hit_bad = true;
        }
        return;
    }

    for (int t = 0; t < 2 && consec < 8; t++) { /* the whole block again, after a reset */
        reset();
        if (rd(lba, n, bb) && confirmed(lba, n, bb)) {
            memcpy(out, bb, n * SEC);
            consec = 0;
            return;
        }
    }

    for (u32 i = 0; i < n; i++) { /* then sector by sector, until two reads agree */
        u8 *o = out + i * SEC;
        bool have = false, ok = false, failed = false;
        int tries = consec > 8 ? 1 : retries;
        for (int t = 0; t < tries && !ok; t++) {
            if (failed && (consec < 8 || (consec & 15) == 0)) reset();
            failed = !rd(lba + i, 1, bb);
            if (failed) continue;
            if (have && !memcmp(o, bb, SEC))
                ok = true;
            else {
                memcpy(o, bb, SEC);
                have = true;
            }
        }
        if (have) { /* one good read with its EDC is still the best there is */
            if (!ok && !quiet) unconfirmed++;
            consec = 0;
            continue;
        }
        memset(o, BAD_FILL, SEC);
        consec++;
        if (!quiet) {
            bad_add(lba + i, drive_error());
            hit_bad = true;
        }
    }
}

/* YAGCD's drive status (top byte) and error codes. */
static void error_text(u32 e, char *out, size_t n)
{
    static const struct {
        u32 code;
        const char *text;
    } errs[] = {
        {0x020400, "motor stopped"},
        {0x020401, "disc ID not read"},
        {0x023A00, "no disc / cover open"},
        {0x030200, "no seek complete"},
        {0x031100, "unrecovered read error"},
        {0x040800, "transfer protocol error"},
        {0x052000, "invalid command"},
        {0x052100, "block address out of range"},
        {0x052400, "invalid field in command"},
        {0x056300, "end of user area"},
        {0x062800, "disc may have changed"},
    };
    if (S.usb >= 0) {
        snprintf(out, n, "read failed");
        return;
    }
    for (size_t i = 0; i < sizeof(errs) / sizeof(errs[0]); i++)
        if ((e & 0xFFFFFF) == errs[i].code) {
            snprintf(out, n, "%s (%08X)", errs[i].text, (unsigned)e);
            return;
        }
    snprintf(out, n, "drive error %08X", (unsigned)e);
}

/* ---------------------------------------------------------------- what's in the drive */

/* A name that is safe on FAT: letters, digits, " -_.()" */
static void safe_name(char *out, size_t n, const char *in, size_t len)
{
    size_t o = 0;
    for (size_t i = 0; i < len && in[i] && o + 1 < n; i++) {
        char c = in[i];
        out[o++] = isalnum((unsigned char)c) || strchr(" -_.()", c) ? c : '_';
    }
    while (o && (out[o - 1] == ' ' || out[o - 1] == '_' || out[o - 1] == '.'))
        o--;
    out[o] = 0;
}

/* An ISO 9660 primary volume descriptor at sector 16: its size and label. */
static bool read_pvd(u8 *b)
{
    if (!rd(16, 1, b) || memcmp(b, "\1CD001", 6)) return false;
    S.sectors = le32(b + 80);
    safe_name(S.label, sizeof(S.label), (const char *)b + 40, 32);
    return S.sectors > 16;
}

/* A DVD's layerbreak, the way DVD Decrypter and ImgBurn take it: the end sector of layer 0 in the drive's physical
 * format information (READ DVD STRUCTURE), minus the 0x30000 the data area starts at, plus one. The Wii's own drive and
 * a USB drive can be asked; a single-layer disc needs no answer (more than 2295104 sectors is dual layer). */
#define DVD5_SECS 2295104u
static void dvd_layers(void)
{
    u8 *p = memalign(32, 2048);
    S.lb = 0;
    S.dl_unknown = S.sectors > DVD5_SECS;
    if (p && (S.usb >= 0 ? vfs_usb_dvd_pfi(S.usb, 0, p) : virt_disc_pfi(p)) && p[5] == 0x03 && !p[6] && !p[7]) {
        u32 end0 = p[13] << 16 | p[14] << 8 | p[15];
        memcpy(S.pfi, p, sizeof(S.pfi));
        if ((p[2] & 0x60) == 0x20 && end0 >= 0x30000 && end0 - 0x30000 + 1 < S.sectors) {
            S.lb = end0 - 0x30000 + 1;
            S.dl_unknown = false;
        }
    }
    free(p);
}

static bool identify(char *err, size_t en)
{
    u8 *b = bb;

    /* A GameCube or Wii disc answers the unencrypted read at sector 0 */
    /* (a USB drive with OmniDrive firmware hands them out as plain 2048-byte sectors too) */
    if (rd(0, 1, b) && (be32(b + 0x18) == 0x5D1C9EA3 || be32(b + 0x1C) == 0xC2339F3D)) {
        bool gc = be32(b + 0x1C) == 0xC2339F3D;
        char id[8];
        safe_name(id, sizeof(id), (const char *)b, 6);
        snprintf(S.id, sizeof(S.id), "%s", id);
        if (b[6])
            snprintf(S.name, sizeof(S.name), "%s_disc%d", id, b[6] + 1);
        else
            snprintf(S.name, sizeof(S.name), "%s", id);
        safe_name(S.label, sizeof(S.label), (const char *)b + 0x20, 64);
        if (gc) {
            S.sectors = GC_SECS;
            snprintf(S.kind, sizeof(S.kind), "GameCube");
        } else {
            /* dual-layer when the first sector past a single layer reads (CleanRip asks the same way) */
            bool dl = rd(WII_SECS, 1, b) || (reset(), rd(WII_SECS, 1, b));
            S.sectors = dl ? WII9_SECS : WII_SECS;
            snprintf(S.kind, sizeof(S.kind), dl ? "Wii (dual layer)" : "Wii");
        }
        return true;
    }

    /* Anything else: a DVD (the drive's DVD read) or CD with an ISO 9660 / UDF bridge file system */
    S.dvd = S.usb < 0;
    if (!read_pvd(b) && S.usb < 0) {
        S.dvd = false; /* a homebrew disc the unencrypted read handles */
        if (!read_pvd(b)) S.sectors = 0;
    }
    if (S.usb >= 0) {
        u64 cap = vfs_usb_raw_size(S.usb) / SEC;
        if (!S.sectors || S.sectors > cap) S.sectors = (u32)cap; /* no PVD: what the drive reports */
    }

    if (!S.sectors) {
        snprintf(
            err, en,
            S.usb < 0
                ? "The drive can't read this disc, or can't tell its size.\n\nThe Wii's drive reads GameCube and Wii "
                  "discs. Some late drives (the D3-2, from around mid-2009) refuse any disc that isn't Nintendo's: a USB DVD drive may read it."
                : "The drive doesn't report a disc, or can't read it. Audio CDs are not supported.");
        return false;
    }

    snprintf(S.name, sizeof(S.name), "%s", S.label[0] ? S.label : "disc");
    u64 bytes = (u64)S.sectors * SEC;
    u16 profile = S.usb >= 0 ? vfs_usb_profile(S.usb) : 0;
    S.bd = profile >= 0x40 && profile <= 0x43; /* M-DISC Blu-rays report as BD-R, M-DISC DVDs as DVD+R */
    snprintf(S.kind, sizeof(S.kind), "%s", S.bd ? "Blu-ray" : bytes > 900ull << 20 ? "DVD" : "CD (data)");
    if (!S.bd && bytes > 900ull << 20) dvd_layers();
    return true;
}

/* ---------------------------------------------------------------- DVD-Video: CSS */

typedef struct {
    u32 start, end;
    bool key;
} vob_t;
static vob_t vobs[64];
static int vob_n;

#ifdef HAVE_DVDCSS
/* The VOB files in VIDEO_TS, from the ISO 9660 directory. key: a title key starts here (VIDEO_TS.VOB,
 * VTS_nn_0.VOB and VTS_nn_1.VOB); VTS_nn_2.VOB and on carry on with the key of _1. */
static void find_vobs(void)
{
    vob_n = 0;
    u8 *b = memalign(32, SEC);
    if (!b) return;

    quiet = true;
    read_sectors(16, 1, b);
    if (b[0] != 1 || memcmp(b + 1, "CD001", 5)) {
        quiet = false;
        free(b);
        return;
    }
    u32 dir = le32(b + 156 + 2), dsize = le32(b + 156 + 10), vts = 0, vsize = 0;
    for (u32 s = 0; s * SEC < dsize && s < 16 && !vts; s++) {
        read_sectors(dir + s, 1, b);
        for (u32 o = 0; o < SEC && b[o];) {
            const u8 *r = b + o;
            if (r[0] < 34 || o + r[0] > SEC) break;
            if ((r[25] & 2) && r[32] == 8 && o + 33 + 8 <= SEC && !memcmp(r + 33, "VIDEO_TS", 8)) {
                vts = le32(r + 2);
                vsize = le32(r + 10);
            }
            o += r[0];
        }
    }

    for (u32 s = 0; vts && s * SEC < vsize && s < 16; s++) {
        read_sectors(vts + s, 1, b);
        for (u32 o = 0; o < SEC && b[o] && vob_n < 64;) {
            const u8 *r = b + o;
            if (r[0] < 34 || o + r[0] > SEC) break;
            const char *nm = (const char *)r + 33;
            int nl = r[32];
            if (nl >= 12 && o + 33 + (u32)nl <= SEC && !strncasecmp(nm + 8, ".VOB", 4) && le32(r + 10)) {
                u32 st = le32(r + 2);
                vobs[vob_n++] = (vob_t){st, st + (le32(r + 10) + SEC - 1) / SEC,
                                        !strncasecmp(nm, "VIDEO_TS", 8) || nm[7] == '0' || nm[7] == '1'};
            }
            o += r[0];
        }
    }

    quiet = false;
    free(b);

    for (int i = 1; i < vob_n; i++) /* by position on the disc */
        for (int j = i; j > 0 && vobs[j].start < vobs[j - 1].start; j--) {
            vob_t t = vobs[j];
            vobs[j] = vobs[j - 1];
            vobs[j - 1] = t;
        }
}

static u32 css_pos;
static int css_seek(void *p, uint64_t pos)
{
    (void)p;
    css_pos = (u32)(pos / SEC);
    return 0;
}
static int css_read(void *p, void *buf, int n)
{
    (void)p;
    for (int done = 0; done < n;) {
        u32 k = n - done > (int)CHUNK ? CHUNK : (u32)(n - done);
        read_sectors(css_pos, k, (u8 *)buf + done * SEC);
        css_pos += k;
        done += k;
    }
    return n;
}
static int css_readv(void *p, const void *iov, int n)
{
    const struct {
        void *base;
        size_t len;
    } *v = iov;
    int total = 0;
    for (int i = 0; i < n; i++)
        total += css_read(p, v[i].base, (int)(v[i].len / SEC));
    return total;
}
static dvdcss_stream_cb css_cb = {css_seek, css_read, css_readv};
#endif

/* ---------------------------------------------------------------- writing */

typedef struct {
    FILE *f;
    int part;
    u64 in_part, part_size; /* part_size 0: one file */
    char base[VFS_PATH_MAX + 96];
    char path[VFS_PATH_MAX + 112];
    burn_stream_t *burn; /* set: the sectors go to the burner, not to a file */
} out_t;

static bool out_open(out_t *o)
{
    if (o->part_size)
        snprintf(o->path, sizeof(o->path), "%s.part%d.iso", o->base, o->part);
    else
        snprintf(o->path, sizeof(o->path), "%s.iso", o->base);
    o->f = fopen(o->path, "wb");
    o->in_part = 0;
    return o->f != NULL;
}

static bool out_write(out_t *o, const u8 *p, u64 n)
{
    if (o->burn) return burn_stream_write(o->burn, p, (u32)n);
    while (n) {
        u64 room = o->part_size ? o->part_size - o->in_part : n;
        if (!room) {
            if (fclose(o->f) != 0) {
                o->f = NULL;
                return false;
            }
            o->part++;
            if (!out_open(o)) return false;
            continue;
        }
        u64 k = n < room ? n : room;
        if (fwrite(p, 1, k, o->f) != k) return false;
        o->in_part += k;
        p += k;
        n -= k;
    }
    return true;
}

static bool mkdir_p(const char *path)
{
    char p[VFS_PATH_MAX];
    snprintf(p, sizeof(p), "%s", path);
    for (char *s = strchr(p, '/'); s; s = strchr(s + 1, '/')) {
        if (s > p && s[-1] == ':') continue;
        *s = 0;
        if (mkdir(p, 0777) < 0 && errno != EEXIST) return false;
        *s = '/';
    }
    return mkdir(p, 0777) == 0 || errno == EEXIST;
}

static void hex(char *out, const u8 *h, int n)
{
    for (int i = 0; i < n; i++)
        sprintf(out + i * 2, "%02x", h[i]);
}

/* ---------------------------------------------------------------- the dump */

typedef struct {
    u32 crc;
    char md5[33], sha1[41];
    u32 secs_done;
    u64 ms;
    bool stopped, cancelled, wfail, unreadable, hung;
    int keys_missing; /* DVD-Video title keys not found: those VOBs stay scrambled */
    bool decrypted;
} result_t;

/* ---------------------------------------------------------------- the spiral
 * The disc drawn as a spiral, inside out as it is read, the way dvdisaster shows it: one dot per stretch of
 * sectors, grey until read, then green (read), yellow (read once, never confirmed) or red (unreadable).
 * 1 hides it (and shows it again). */
#define SPIRAL_N 1800
static u8 seg[SPIRAL_N]; /* 0 unread, 1 good, 2 unconfirmed, 3 bad */
static short seg_x[SPIRAL_N], seg_y[SPIRAL_N];
static bool spiral_on = true, spiral_ready;
static bool dump_over;           /* the dump has ended and the screen is only being looked at */
static u64 last_began, last_now; /* when the dump began and when it was last drawn, for the rate line */

static void spiral_layout(int cx, int cy, int r0, int r1)
{
    /* an Archimedean spiral r = a + b*t, dots evenly spaced along it */
    const float spacing = 6.0f, a = r0, b = spacing / (2 * 3.14159265f);
    float tmax = (r1 - r0) / b, len = b / 2 * tmax * tmax + a * tmax;
    for (int i = 0; i < SPIRAL_N; i++) {
        float s = len * i / (SPIRAL_N - 1);
        float t = (-a + sqrtf(a * a + 2 * b * s)) / b, r = a + b * t;
        seg_x[i] = (short)(cx + r * cosf(t - 1.5708f) * ui_x_stretch());
        seg_y[i] = (short)(cy + r * sinf(t - 1.5708f));
    }
    spiral_ready = true;
}

static void spiral_mark(u32 lba, u32 n, int state)
{
    if (!S.sectors) return;
    u32 a = (u32)((u64)lba * SPIRAL_N / S.sectors), z = (u32)((u64)(lba + n) * SPIRAL_N / S.sectors);
    if (z <= a) z = a + 1;
    for (u32 i = a; i < z && i < SPIRAL_N; i++)
        if (seg[i] < state) seg[i] = (u8)state;
}

static u32 yuy2(u8 r, u8 g, u8 b)
{
    int y = (299 * r + 587 * g + 114 * b) / 1000, u = (-169 * r - 331 * g + 500 * b) / 1000 + 128,
        v = (500 * r - 419 * g - 81 * b) / 1000 + 128;
    y = y * 219 / 255 + 16;
    return (u32)y << 24 | (u32)u << 16 | (u32)y << 8 | (u32)v;
}

static void spiral_draw(void)
{
    int fw, fh;
    u8 *fb = ui_framebuffer(&fw, &fh);
    if (!fb || !spiral_ready) return;
    static const u8 rgb[4][3] = {{70, 70, 70}, {40, 200, 60}, {230, 200, 40}, {230, 40, 40}};
    u32 c[4];
    for (int k = 0; k < 4; k++)
        c[k] = yuy2(rgb[k][0], rgb[k][1], rgb[k][2]);
    for (int i = 0; i < SPIRAL_N; i++) {
        int x = seg_x[i] & ~1, y = seg_y[i];
        for (int dy = -1; dy <= 1; dy++) {
            if (y + dy < 0 || y + dy >= fh || x < 0 || x + 3 >= fw) continue;
            u32 *row = (u32 *)(fb + (y + dy) * fw * 2) + x / 2;
            row[0] = row[1] = c[seg[i]]; /* whole words: the framebuffer is uncached */
        }
    }
}

static void progress(u32 done, u64 began)
{
    last_began = began;
    if (!dump_over) last_now = ticks_to_millisecs(gettime()); /* the rate stops with the dump */
    u64 ms = last_now - began;
    u64 rate = ms ? (u64)done * SEC * 1000 / ms : 0;
    u32 eta = rate ? (u32)((u64)(S.sectors - done) * SEC / rate) : 0;
    char l1[96], l2[96];
    u32 pm = S.sectors ? (u32)((u64)done * 1000 / S.sectors) : 0; /* per mille: 42.5% */
    snprintf(l1, sizeof(l1), "%u.%u%%   %u / %u MB   %u.%u MB/s   %u:%02u left   (%s)", (unsigned)(pm / 10),
             (unsigned)(pm % 10), (unsigned)((u64)done * SEC >> 20), (unsigned)((u64)S.sectors * SEC >> 20),
             (unsigned)(rate >> 20), (unsigned)((rate % (1 << 20)) * 10 >> 20), eta / 60, eta % 60,
             dump_over ? "A: back to the menu" : "hold B to stop");
    if (dump_over)
        snprintf(l2, sizeof(l2), "unreadable sectors: %u   (1: %s the spiral)", (unsigned)bad_secs,
                 spiral_on ? "hide" : "show");
    else
        snprintf(l2, sizeof(l2), "unreadable sectors: %u   retries: %d (+/-)   (1: %s the spiral)", (unsigned)bad_secs,
                 retries, spiral_on ? "hide" : "show");

    int r = ui_rows() / 2 + 1, cols = ui_cols();
    if (spiral_on) {
        ui_clear();
        ui_color(C_CYAN, true);
        ui_field(1, 0, cols - 1, "%*s%s", (cols - (int)strlen(T)) / 2, "", T);
        ui_reset();
        r = 2;
        if (!spiral_ready) {
            int fw, fh;
            ui_framebuffer(&fw, &fh);
            int top = ui_cell_y(r + 4), bottom = fh - 24, rad = (bottom - top) / 2;
            spiral_layout(fw / 2, top + rad, 12, rad);
        }
    } else {
        ui_splash_gap(T, 4); /* the tip sits below the four progress lines, not under them */
    }

    ui_field(r, 0, cols - 1, "%*s%s", (cols - (int)strlen(l1)) / 2, "", l1);
    ui_field(r + 1, 0, cols - 1, "%*s%s", (cols - (int)strlen(l2)) / 2, "", l2);
    ui_bar(r + 2, (cols - 50) / 2, 50, S.sectors ? (int)((u64)done * 100 / S.sectors) : 0,
           bad_secs ? C_YELLOW : C_GREEN);
    {
        char l3[160];
        const char *nm = S.label[0] ? S.label : S.name; /* the game title / volume label, else the file name */
        if (S.id[0])
            snprintf(l3, sizeof(l3), "Game ID: %s   %.60s", S.id, nm);
        else
            snprintf(l3, sizeof(l3), "Disc: %.80s", nm);
        ui_field(r + 3, 0, cols - 1, "%*s%s", (cols - (int)strlen(l3)) / 2 < 0 ? 0 : (cols - (int)strlen(l3)) / 2, "",
                 l3);
    }
    if (spiral_on) spiral_draw();
}

/* After a dump the result box is answered with A and the spiral as it ended is left on the screen to look at (1 hides
 * it); a second A goes back to the menu. */
static void spiral_hold(u32 done)
{
    if (!spiral_ready || !S.sectors) return;
    dump_over = true;
    ui_clear();
    progress(done, last_began);
    for (;;) {
        u32 p = DetectInput(IN_DOWN) | ptr_ui_buttons();
        if (p & (WPAD_BUTTON_A | WPAD_BUTTON_B | WPAD_BUTTON_HOME)) break;
        if (p & WPAD_BUTTON_1) {
            spiral_on = !spiral_on;
            ui_clear();
            progress(done, last_began);
        }
    }
    dump_over = false;
}

/* off: a DVD-Video is dumped raw, scrambled, like CleanRip (ARccOS discs can stall libdvdcss) */
static bool use_css = true;

static void dump_inner(out_t *o, result_t *res, bool ask_cancel)
{
    u8 *buf = memalign(32, BATCH * SEC);
    if (!buf) {
        res->wfail = true;
        return;
    }
    md5_t m;
    sha1_t sh;
    md5_init(&m);
    sha1_init(&sh);
    uLong crc = crc32(0, NULL, 0);
    u64 began = ticks_to_millisecs(gettime()), last = 0;

#ifdef HAVE_DVDCSS
    dvdcss_t css = NULL;
    if (use_css && !S.bd && (S.dvd || S.usb >= 0)) {
        find_vobs();
        if (vob_n) {
            setenv("DVDCSS_CACHE", "off", 1);
            setenv("DVDCSS_VERBOSE", "0", 1);
            css = dvdcss_open_stream(NULL, &css_cb);
            res->decrypted = css != NULL;
        }
    }
    bool have_key = false;
#endif

    u32 lba = 0;
    int vi = 0;
    while (lba < S.sectors && !res->stopped && !res->wfail) {
        u32 n = S.sectors - lba < BATCH ? S.sectors - lba : BATCH;
        bool in_vob = false;
        while (vi < vob_n && vobs[vi].end <= lba)
            vi++;
        if (vi < vob_n) {
            if (lba < vobs[vi].start) {
                if (vobs[vi].start - lba < n) n = vobs[vi].start - lba;
            } else {
                in_vob = true;
                if (vobs[vi].end - lba < n) n = vobs[vi].end - lba;
            }
        }

#ifdef HAVE_DVDCSS
        if (in_vob && css) {
            if (lba == vobs[vi].start && vobs[vi].key) {
                quiet = true;
                have_key = dvdcss_seek(css, (int)lba, DVDCSS_SEEK_KEY) >= 0;
                quiet = false;
                if (!have_key) res->keys_missing++;
            }
            if (have_key) {
                dvdcss_seek(css, (int)lba, DVDCSS_NOFLAGS);
                if (dvdcss_read(css, buf, (int)n, DVDCSS_READ_DECRYPT) != (int)n) {
                    bad_secs += n;
                    hit_bad = true;
                    memset(buf, BAD_FILL, n * SEC);
                    for (u32 i = 0; i < n; i++)
                        bad_add(lba + i, drive_error());
                }
            } else {
                in_vob = false;
            }
        }
        if (!(in_vob && css && have_key))
#endif
        {
            u32 b0 = bad_secs, u0 = unconfirmed;
            for (u32 k = 0; k < n; k += CHUNK)
                read_sectors(lba + k, n - k < CHUNK ? n - k : CHUNK, buf + k * SEC);
            spiral_mark(lba, n, bad_secs > b0 ? 3 : unconfirmed > u0 ? 2 : 1);
            if (bad_secs > b0) {
                slowed = true;
                good_run = 0;
            } else if (slowed && (good_run += n) >= GOOD_RUN_RESPIN) {
                reset(); /* many sectors read well after a bad one: spin the drive up to full speed again */
                slowed = false;
                good_run = 0;
            }
        }
        (void)in_vob;
        if (hit_bad && stop_on_bad) res->stopped = true;
        if (S.usb < 0 && virt_disc_raw_dead()) res->stopped = res->hung = true; /* the drive stopped answering */

        md5_update(&m, buf, n * SEC);
        sha1_update(&sh, buf, n * SEC);
        crc = crc32(crc, buf, n * SEC);
        if (!out_write(o, buf, (u64)n * SEC)) res->wfail = true;
        lba += n;

        /* nothing at all read from the first 8 MB: this drive can't read this disc. Don't write gigabytes of 0x55. */
        if (lba >= 4096 && lba - n < 4096 && bad_secs >= lba && !stop_on_bad) {
            res->stopped = res->unreadable = true;
        }

        u64 t = ticks_to_millisecs(gettime());
        if (t - last >= 500 || lba == S.sectors) {
            last = t;
            progress(lba, began);
        }
#ifdef GMW_AUTOTEST
        if (!(lba & 0x7FFF) || lba == S.sectors) { /* where a stuck test run got to */
            FILE *pf = fopen("sd:/gmwprog.txt", "w");
            if (pf) {
                fprintf(pf, "lba %u of %u bad %u t %u\n", (unsigned)lba, (unsigned)S.sectors, (unsigned)bad_secs,
                        (unsigned)(t - began));
                fclose(pf);
            }
        }
#endif

        if (ask_cancel && (INPUT_ButtonsDown() & WPAD_BUTTON_1)) {
            spiral_on = !spiral_on;
            last = 0;
        }
        if (ask_cancel && (INPUT_ButtonsDown() & (WPAD_BUTTON_PLUS | WPAD_BUTTON_MINUS))) {
            retries += (INPUT_ButtonsDown() & WPAD_BUTTON_PLUS) ? 1 : -1;
            retries = retries < 0 ? 0 : retries > 20 ? 20 : retries;
            last = 0;
        }
        if (ask_cancel && input_cancel_held()) {
            if (ui_confirm(T, C_YELLOW,
                           o->burn
                               ? "Stop copying? The disc being written is left unfinished and is ruined."
                               : "Stop the dump? What was read so far is kept, with a .txt saying it is incomplete.")) {
                res->stopped = res->cancelled = true;
            } else {
                input_wait_cancel_release(); /* the B that said No must not count as holding B */
                last = 0;
            }
        }
    }

#ifdef HAVE_DVDCSS
    if (css) dvdcss_close(css);
#endif
    free(buf);

    u8 h[20];
    md5_final(&m, h);
    hex(res->md5, h, 16);
    sha1_final(&sh, h);
    hex(res->sha1, h, 20);
    res->crc = (u32)crc;
    res->secs_done = lba;
    res->ms = ticks_to_millisecs(gettime()) - began;
}

/* <name>.mds: an Alcohol 120% / MDS v1.3 descriptor beside the ISO, laid out byte for byte like DVD Decrypter's,
 * with the physical format information of each layer (where ImgBurn and Alcohol read the layerbreak from). */
static void put32(u8 *p, u32 v)
{
    p[0] = v;
    p[1] = v >> 8;
    p[2] = v >> 16;
    p[3] = v >> 24;
}

static void write_mds(const out_t *o)
{
    if (S.dl_unknown) return; /* a guessed layerbreak is worse than none */
    int layers = S.lb ? 2 : 1;
    const char *slash = strrchr(o->base, '/');
    const char *iso = slash ? slash + 1 : o->base;
    char fn[VFS_PATH_MAX + 112];
    snprintf(fn, sizeof(fn), "%s.iso", iso);
    u32 ds = 0xC0, foot = ds + layers * 0x1004u, name = foot + 16;
    size_t size = name + strlen(fn) + 1;
    u8 *m = calloc(1, size);
    if (!m) return;

    memcpy(m, "MEDIA DESCRIPTOR", 16);
    /* version 1.3 */
    m[16] = 1;
    m[17] = 3;
    m[0x12] = 0x10; /* DVD-ROM */
    /* sessions; what DVD Decrypter puts after them */
    m[0x14] = 1;
    m[0x16] = 2;
    put32(m + 0x40, ds);
    put32(m + 0x50, 0x58);

    u8 *se = m + 0x58; /* the session */
    put32(se + 4, S.sectors);
    /* session 1; 1 block, 3 that aren't tracks */
    se[8] = 1;
    se[10] = 1;
    se[11] = 3;
    /* track 1 to 1 */
    se[12] = 1;
    se[14] = 1;
    put32(se + 20, 0x70);

    u8 *t = m + 0x70; /* the track */
    t[0] = 0x02;
    t[2] = 0x14;
    t[4] = 1;
    put32(t + 12, S.sectors);
    t[17] = 0x08;     /* 2048 bytes a sector */
    put32(t + 48, 1); /* one file */
    put32(t + 52, foot);

    /* the physical format information: layer 0, then layer 1, each after 4 + 0x800 bytes */
    u32 e0 = 0x30000 + (S.lb ? S.lb : S.sectors) - 1;
    u32 e1 = S.lb ? 0x30000 + (S.sectors - S.lb) - 1 : 0;
    for (int l = 0; l < layers; l++) {
        u8 *p = m + ds + l * 0x1004u + 0x804;
        if (S.pfi[5] == 0x03)
            memcpy(p, S.pfi, 4);
        else {
            p[0] = 0x01;
            p[1] = 0x02;
            p[2] = 0x01;
            p[3] = 0x10;
        }
        p[5] = 0x03;
        p[8] = 0;
        p[9] = (l ? e1 : e0) >> 16;
        p[10] = (l ? e1 : e0) >> 8;
        p[11] = l ? e1 : e0;
        p[12] = 0;
        if (S.lb) {
            p[13] = e0 >> 16;
            p[14] = e0 >> 8;
            p[15] = e0;
        }
    }

    put32(m + foot, name); /* the footer: where the file name is */
    memcpy(m + name, fn, strlen(fn));

    char path[VFS_PATH_MAX + 112];
    snprintf(path, sizeof(path), "%s.mds", o->base);
    FILE *f = fopen(path, "wb");
    if (f) {
        fwrite(m, 1, size, f);
        fclose(f);
    }
    free(m);
}

static void write_info(const out_t *o, const result_t *r, const char *src_name)
{
    char path[VFS_PATH_MAX + 112];
    snprintf(path, sizeof(path), "%s.txt", o->base);
    FILE *f = fopen(path, "w");
    if (!f) return;

    time_t now = time(NULL);
    struct tm *tm = localtime(&now);
    char date[32];
    if (tm)
        strftime(date, sizeof(date), "%Y-%m-%d %H:%M", tm);
    else
        snprintf(date, sizeof(date), "unknown");
    fprintf(f, "Dumped with GodModeWii on %s\n\n", date);
    fprintf(f, "Disc:      %s%s\n", S.kind, r->decrypted ? " (DVD-Video, CSS decrypted with libdvdcss)" : "");
    if (S.label[0]) fprintf(f, "Title:     %s\n", S.label);
    if (S.id[0]) fprintf(f, "Game ID:   %s\n", S.id);
    fprintf(f, "Drive:     %s\n", src_name);
    const char *slash = strrchr(o->base, '/');
    const char *base = slash ? slash + 1 : o->base;
    if (o->part_size)
        fprintf(f, "Files:     %s.part0.iso to .part%d.iso (join them in order)\n", base, o->part);
    else
        fprintf(f, "File:      %s.iso\n", base);
    if (have_bca) fprintf(f, "BCA:       %s.bca (64 bytes, read from the disc by the drive)\n", base);
    fprintf(f, "Size:      %llu bytes (%u sectors)\n", (unsigned long long)S.sectors * SEC, (unsigned)S.sectors);
    if (r->secs_done < S.sectors)
        fprintf(f, "INCOMPLETE: stopped after %u of %u sectors%s\n", (unsigned)r->secs_done, (unsigned)S.sectors,
                r->cancelled ? " (stopped by hand)"
                : r->wfail   ? " (write error)"
                             : " (unreadable sector)");
    fprintf(f, "Time:      %u:%02u\n\n", (unsigned)(r->ms / 60000), (unsigned)(r->ms / 1000 % 60));
    fprintf(f, "CRC32:     %08x\nMD5:       %s\nSHA-1:     %s\n\n", (unsigned)r->crc, r->md5, r->sha1);
    if (r->keys_missing)
        fprintf(f, "%d DVD title key(s) weren't found: those VOB files are left scrambled.\n\n", r->keys_missing);
    fprintf(f, "Unreadable sectors: %u (filled with 0x55, listed in %s.log)\n", (unsigned)bad_secs, base);
    if (unconfirmed) fprintf(f, "Sectors read once only, after errors: %u\n", (unsigned)unconfirmed);

    for (u32 i = 0; i < bad_n; i++) {
        char e[64];
        error_text(bads[i].err, e, sizeof(e));
        if (bads[i].n == 1)
            fprintf(f, "  sector %u: %s\n", (unsigned)bads[i].lba, e);
        else
            fprintf(f, "  sectors %u-%u: %s\n", (unsigned)bads[i].lba, (unsigned)(bads[i].lba + bads[i].n - 1), e);
    }

    if (S.lb)
        fprintf(f, "\nLayerbreak: %u (layer 0 holds sectors 0-%u)\n", (unsigned)S.lb, (unsigned)(S.lb - 1));
    else if (S.dl_unknown)
        fprintf(f, "\nDual layer: the drive wouldn't give the layerbreak, so no .mds was written.\n");
    fclose(f);
    if (r->secs_done == S.sectors && !strcmp(S.kind, "DVD")) write_mds(o);

    /* <name>.log: one line per unreadable sector, its byte offset and the drive's error */
    snprintf(path, sizeof(path), "%s.log", o->base);
    if (bad_secs && (f = fopen(path, "w"))) {
        fprintf(f, "# sector  offset  error   (each filled with 0x55 in the ISO)\n");
        for (u32 i = 0; i < bad_n; i++) {
            char e[64];
            error_text(bads[i].err, e, sizeof(e));
            for (u32 k = 0; k < bads[i].n; k++)
                fprintf(f, "%u  0x%llx  %s\n", (unsigned)(bads[i].lba + k), (unsigned long long)(bads[i].lba + k) * SEC,
                        e);
        }
        fclose(f);
    }

    snprintf(path, sizeof(path), "%s.txt", o->base);
    if (!(f = fopen(path, "a"))) return;
    fprintf(f, "\nA good dump has no unreadable sectors: compare its hashes with the redump.info database\n"
               "(https://redump.info/).\n");
    fclose(f);
}

/* ---------------------------------------------------------------- choosing */

static int pick_source(char *name, size_t n)
{
    const char *items[1 + USB_SLOTS];
    int code[1 + USB_SLOTS], k = 0;
    static char labels[USB_SLOTS][40];
    if (!g_is_vwii && AHBPROT_DISABLED) {
        items[k] = "The Wii's disc drive";
        code[k++] = -1;
    }
    for (int s = 0; s < USB_SLOTS; s++)
        if (vfs_usb_sector_size(s) == SEC) {
            snprintf(labels[s], sizeof(labels[s]), "USB CD / DVD drive %d", s + 1);
            items[k] = labels[s];
            code[k++] = s;
        }
    if (!k) {
        ui_message(T, C_RED,
                   g_is_vwii ? "The disc drive can't be read in vWii, and there is no USB CD / DVD drive with a disc "
                               "in it (put one in, then Remount drives)."
                             : "There is no drive to dump from. A USB CD / DVD drive shows up once it has a disc "
                               "in it and the drives are remounted.");
        return -2;
    }
    int r = k == 1 ? 0 : ui_menu("DUMP FROM", items, NULL, k, 0);
    if (r < 0) return -2;
    snprintf(name, n, "%s", items[r]);
    return code[r];
}

static int pick_target(void)
{
    const char *items[1 + USB_SLOTS];
    int devs[1 + USB_SLOTS], n = 0;
    for (int d = DEV_SD; d <= DEV_USB7; d++) {
        if (!g_devs[d].mounted || vfs_is_readonly(g_devs[d].root)) continue;
        items[n] = g_devs[d].name;
        devs[n++] = d;
    }
    if (!n) {
        ui_message(T, C_RED, "There is no writable SD card or USB drive to save the dump to.");
        return -1;
    }
    if (n == 1) return devs[0];
    int r = ui_menu("SAVE THE DUMP ON", items, NULL, n, 0);
    return r < 0 ? -1 : devs[r];
}

static void reset_state(void)
{
    free(bads);
    bads = NULL;
    bad_n = bad_cap = bad_secs = unconfirmed = consec = good_run = 0;
    slowed = false;
    quiet = hit_bad = false;
    vob_n = 0;
    memset(&S, 0, sizeof(S));
    memset(seg, 0, sizeof(seg));
    spiral_ready = false;
    have_bca = false;
}

/* a dump can run for an hour with no button pressed: the screensaver would take over the screen the dump draws on */
static void dump(out_t *o, result_t *res, bool ask_cancel)
{
    ui_saver_inhibit(true);
    dump_inner(o, res, ask_cancel);
    ui_saver_inhibit(false);
}

/* Everything after the choices: the output files, the dump, the .txt. msg gets the summary. */
static bool run_dump(int dev, out_t *o, result_t *r, const char *src_name, bool ask_cancel, char *msg, size_t mn)
{
    char dir[VFS_PATH_MAX];
    snprintf(dir, sizeof(dir), "%sGodModeWii/dumps", g_devs[dev].root);
    if (!mkdir_p(dir)) {
        snprintf(msg, mn, "Couldn't create %s", dir);
        return false;
    }

    struct stat st;
    snprintf(o->base, sizeof(o->base), "%s/%s", dir, S.name);
    for (int i = 2; i < 100; i++) { /* never over an earlier dump */
        char t[VFS_PATH_MAX + 112];
        snprintf(t, sizeof(t), "%s.txt", o->base);
        if (stat(t, &st) < 0) break;
        snprintf(o->base, sizeof(o->base), "%s/%s (%d)", dir, S.name, i);
    }

    u64 bytes = (u64)S.sectors * SEC;
    bool fat = !g_devs[dev].exfat && !g_devs[dev].ntfs && !g_devs[dev].ext;
    if (!o->part_size && fat && bytes > FAT_PART) o->part_size = FAT_PART;
    struct statvfs fs;
    if (statvfs(g_devs[dev].root, &fs) == 0 && (u64)fs.f_bsize * fs.f_bfree < bytes + (1 << 20)) {
        snprintf(msg, mn, "%s needs %u MB free for this disc.", g_devs[dev].name, (unsigned)(bytes >> 20) + 1);
        return false;
    }

    if (!out_open(o)) {
        snprintf(msg, mn, "Couldn't create %s", o->path);
        return false;
    }

    if (have_bca) {
        char t[VFS_PATH_MAX + 112];
        snprintf(t, sizeof(t), "%s.bca", o->base);
        FILE *bf = fopen(t, "wb");
        if (bf) {
            fwrite(disc_bca, 1, sizeof(disc_bca), bf);
            fclose(bf);
        }
    }

    dump(o, r, ask_cancel);
    bool closed = o->f && fclose(o->f) == 0;
    o->f = NULL;
    if (!closed) r->wfail = true;
    if (r->unreadable) { /* nothing worth keeping: the part files go */
        for (int i = 0; i <= o->part; i++) {
            char t[VFS_PATH_MAX + 112];
            int tn = o->part_size ? snprintf(t, sizeof(t), "%s.part%d.iso", o->base, i)
                                  : snprintf(t, sizeof(t), "%s", o->path);
            if (tn > 0 && (size_t)tn < sizeof(t)) remove(t);
        }
        if (have_bca) {
            char t[VFS_PATH_MAX + 112];
            int tn = snprintf(t, sizeof(t), "%s.bca", o->base);
            if (tn > 0 && (size_t)tn < sizeof(t)) remove(t);
        }
        snprintf(
            msg, mn, "%s",
            ui_spell(
                "Nothing could be read from the first 8 MB of this disc, so the dump stopped there and "
                "nothing was saved.\n\nThis drive can't read it: some late Wii drives (the D3-2, from around mid-2009) refuse "
                "any disc that isn't Nintendo's, and a disc that is badly scratched near the center fails the same way. A USB DVD "
                "drive may read it."));
        return false;
    }

    write_info(o, r, src_name);
    snprintf(msg, mn, "%s%s%s\n\n%s\n\nCRC32 %08x\nMD5   %s\nSHA-1 %s\n\nUnreadable sectors: %u%s\n%s",
             r->wfail                   ? "WRITE ERROR (is the drive full?)\n\n"
             : r->secs_done < S.sectors ? "STOPPED: the ISO is incomplete.\n\n"
                                        : "",
             r->hung
                 ? "The drive hung and did not come back after a reset (copy protection such as ARccOS can do this). "
                   "Power the Wii off and on before dumping again.\n\n"
                 : "",
             o->part_size ? "Saved in 4 GB parts (FAT32):" : "Saved:", o->path, (unsigned)r->crc, r->md5, r->sha1,
             (unsigned)bad_secs, bad_secs ? " (filled with 0x55, listed in the .log)" : "",
             bad_secs || r->secs_done < S.sectors ? "" : "Compare the hashes with redump.info.");
    return !r->wfail && r->secs_done == S.sectors && !bad_secs;
}

/* A disc identify() can't make sense of: offer to dump it sector by sector anyway, like CleanRip would (the size is
 * the user's guess; shortcut: a smaller disc ends in unreadable sectors, use "stop the dump there"). */
static bool raw_fallback(const char *err)
{
    char q[600];
    snprintf(q, sizeof(q), "%s\n\nDump it raw anyway, whatever is on it?", err);
    app_redraw();
    if (S.usb >= 0 || !ui_confirm(T, C_YELLOW, q)) return false;
    const char *sz[] = {"DVD, one layer (4.7 GB)", "DVD, two layers (8.5 GB)", "CD (700 MB)"};
    static const u32 secs[] = {2295104, 4173824, 358400};
    int c = ui_menu("DISC SIZE", sz, NULL, 3, 0);
    if (c < 0) return false;
    S.dvd = true;
    if (!rd(0, 1, bb) && (S.dvd = false, reset(), !rd(0, 1, bb))) {
        ui_message(T, C_RED,
                   "The drive refuses to read any sector of this disc, so there is nothing to dump. A drive "
                   "that won't read DVDs does it in its firmware: use a USB DVD drive.");
        return false;
    }
    S.sectors = secs[c];
    snprintf(S.kind, sizeof(S.kind), "Raw disc");
    snprintf(S.name, sizeof(S.name), "disc_raw");
    S.label[0] = 0;
    return true;
}

/* ---------------------------------------------------------------- CDs: BIN/CUE */

#define RAW         2352u
#define CD_CHUNK    16u    /* frames per READ CD */
#define CD_GIVE_UP  1000u  /* unreadable frames in a row (13 s of disc) */
#define CD_NOTHING  150u   /* unreadable frames with none read at all: the drive can't read this disc */
#define SESSION_GAP 11400u /* lead-out, lead-in and pregap before a second session */

static bool cd_in_usb(void)
{
    if (S.usb < 0) return false;
    u16 p = vfs_usb_profile(S.usb);
    return (p >= 0x08 && p <= 0x0A) || vfs_usb_disc_kind(S.usb) == VFS_DISC_AUDIO;
}

/* READ CD: the whole 2352-byte frame. A data frame needs sync, headers, user data and EDC asked for. */
static bool cd_frames(u32 lba, u32 n, bool audio, u8 *out)
{
    u8 cdb[12] = {0xBE, 0, lba >> 24, lba >> 16, lba >> 8, lba, 0, 0, (u8)n, audio ? 0x10 : 0xF8, 0, 0};
    return vfs_usb_slot_scsi(S.usb, cdb, 12, out, n * RAW, true) && vfs_scsi_got == n * RAW;
}

/* One frame, asked twice, as its track says and then the other way (a pregap belongs to the next track). It is read
 * into its own buffer: `out` is mid-chunk, and USB transfers need 32-byte alignment, which 2352 doesn't keep. */
static bool cd_frame(u32 lba, bool audio, u8 *out)
{
    static u8 one[RAW] __attribute__((aligned(32)));
    for (int t = 0; t < 4; t++)
        if (cd_frames(lba, 1, t < 2 ? audio : !audio, one)) {
            memcpy(out, one, RAW);
            return true;
        }
    return false;
}

static void msf(char *out, size_t n, u32 lba)
{
    snprintf(out, n, "%02u:%02u:%02u", (unsigned)(lba / 4500), (unsigned)(lba / 75 % 60), (unsigned)(lba % 75));
}

static void cd_progress(u32 done, u32 total, u32 bad, u64 began)
{
    int r = ui_rows() / 2 + 1, cols = ui_cols();
    u64 ms = ticks_to_millisecs(gettime()) - began;
    u32 eta = done ? (u32)((u64)(total - done) * ms / done / 1000) : 0;
    char l[96];
    snprintf(l, sizeof(l), "%u / %u MB   %u:%02u left   unreadable: %u   (hold B to stop)",
             (unsigned)((u64)done * RAW >> 20), (unsigned)((u64)total * RAW >> 20), (unsigned)(eta / 60),
             (unsigned)(eta % 60), (unsigned)bad);
    ui_splash_gap(T, 3);
    ui_field(r, 0, cols - 1, "%*s%s", (cols - (int)strlen(l)) / 2 < 0 ? 0 : (cols - (int)strlen(l)) / 2, "", l);
    ui_bar(r + 1, (cols - 50) / 2, 50, total ? (int)((u64)done * 100 / total) : 0, bad ? C_YELLOW : C_GREEN);
}

/* "Artist - Album" for a CD with audio tracks, or "" */
static void album_name(char *out, size_t n)
{
    archive_t *a = arc_cdda_open_slot(S.usb);
    const cdm_names *names;
    const char *label;
    out[0] = 0;
    if (!a) return;
    if (cdda_disc(a, &names, &label)) snprintf(out, n, "%s", label);
    archive_close(a);
}

/* The whole disc into one .bin with a .cue and a .txt: every track from sector 0 to the lead-out, 2352 bytes a
 * sector, no subchannel and no drive offset correction. */
static void cd_dump(const dump_preset_t *p, const char *src_name)
{
    u8 *toc = memalign(32, 804 + 32);
    u8 *buf = memalign(32, CD_CHUNK * RAW);
    u8 lba_of[804];
    FILE *f = NULL;
    if (!toc || !buf) {
        app_redraw();
        ui_message(T, C_RED, "Out of memory.");
        goto out;
    }
    memset(toc, 0, 804);
    u8 rt[10] = {0x43, 0, 0, 0, 0, 0, 0, 804 >> 8, 804 & 0xFF, 0}; /* READ TOC, addresses as sector numbers */
    bool ok = vfs_usb_slot_scsi(S.usb, rt, 10, toc, 804, true);
    int first = toc[2], last = toc[3], count = last - first + 1;
    if (!ok || first < 1 || last > 99 || count < 1 || (u32)(4 + (count + 1) * 8) > vfs_scsi_got) {
        app_redraw();
        ui_message(T, C_RED, "The drive wouldn't give this CD's table of contents.");
        goto out;
    }
    memcpy(lba_of, toc, 804);
    u32 start[100];
    bool data[99];
    for (int i = 0; i <= count; i++)
        start[i] = be32(lba_of + 4 + i * 8 + 4); /* [count] is the lead-out */
    for (int i = 0; i < count; i++)
        data[i] = lba_of[4 + i * 8 + 1] & 0x04;
    u32 total = start[count];
    for (int i = 0; i < count; i++)
        if (start[i] >= start[i + 1] || total > 450000u) {
            app_redraw();
            ui_message(T, C_RED, "This CD's table of contents makes no sense.");
            goto out;
        }

    /* a second session (an enhanced CD): the gap before it can't be read */
    u32 gap_lo = 0, gap_hi = 0;
    u8 si[10] = {0x43, 0, 1, 0, 0, 0, 0, 0, 12, 0};
    memset(toc, 0, 16);
    if (vfs_usb_slot_scsi(S.usb, si, 10, toc, 12, true) && vfs_scsi_got >= 12 && toc[3] > toc[2]) {
        u32 s2 = be32(toc + 8);
        if (s2 > SESSION_GAP && s2 < total) {
            gap_lo = s2 - SESSION_GAP;
            gap_hi = s2;
        }
    }

    snprintf(S.kind, sizeof(S.kind), "CD");
    /* the file name: an audio CD's album (cache, MusicBrainz if wanted, CD-TEXT), else the data track's label */
    album_name(S.label, sizeof(S.label));
    if (!S.label[0] && data[0]) read_pvd(buf);
    safe_name(S.name, sizeof(S.name), S.label, sizeof(S.label));
    if (!S.name[0]) snprintf(S.name, sizeof(S.name), "%s", data[0] ? "cd" : "audio_cd");

    app_redraw();
    int dev = p && p->target ? quick_target(p->target) : pick_target();
    if (dev < 0) goto out;
    u64 bytes = (u64)total * RAW;
    if (!p) {
        char q[300];
        snprintf(q, sizeof(q), "CD, %d track%s, %u MB\n\nSave it as GodModeWii/dumps/%s.bin and .cue on %s?", count,
                 count == 1 ? "" : "s", (unsigned)(bytes >> 20), S.name, g_devs[dev].name);
        if (!ui_confirm(T, C_CYAN, q)) goto out;
    }

    char dir[VFS_PATH_MAX], base[VFS_PATH_MAX + 96], path[VFS_PATH_MAX + 112];
    snprintf(dir, sizeof(dir), "%sGodModeWii/dumps", g_devs[dev].root);
    struct statvfs fs;
    struct stat st;
    if (!mkdir_p(dir)) {
        ui_message(T, C_RED, "Couldn't create the dumps folder.");
        goto out;
    }
    if (statvfs(g_devs[dev].root, &fs) == 0 && (u64)fs.f_bsize * fs.f_bfree < bytes + (1 << 20)) {
        ui_message(T, C_RED, "There isn't enough free space for this CD.");
        goto out;
    }
    snprintf(base, sizeof(base), "%s/%s", dir, S.name);
    for (int i = 2; i < 100; i++) { /* never over an earlier dump */
        snprintf(path, sizeof(path), "%s.bin", base);
        if (stat(path, &st) < 0) break;
        snprintf(base, sizeof(base), "%s/%s (%d)", dir, S.name, i);
    }
    snprintf(path, sizeof(path), "%s.bin", base);
    if (!(f = fopen(path, "wb"))) {
        ui_message(T, C_RED, "Couldn't create the .bin file.");
        goto out;
    }

    md5_t m;
    sha1_t sh;
    md5_init(&m);
    sha1_init(&sh);
    uLong crc = crc32(0, NULL, 0);
    u32 lba = 0, bad = 0, run = 0;
    int t = 0;
    u8 mode[99] = {0};
    bool wfail = false, stopped = false, gave_up = false;
    u64 began = ticks_to_millisecs(gettime()), shown = 0;
    ui_saver_inhibit(true);
    cd_progress(0, total, 0, began);
    while (lba < total && !wfail && !stopped && !gave_up) {
        while (t + 1 < count && lba >= start[t + 1])
            t++;
        bool audio = !data[t];
        u32 end = start[t + 1];
        if (lba < start[0]) end = start[0]; /* audio hidden before track 1 */
        if (lba < gap_lo && end > gap_lo) end = gap_lo;
        u32 n = end - lba < CD_CHUNK ? end - lba : CD_CHUNK;
        u32 bad0 = bad, run0 = run;
        if (lba >= gap_lo && lba < gap_hi) {
            n = gap_hi - lba < CD_CHUNK ? gap_hi - lba : CD_CHUNK;
            memset(buf, 0, n * RAW);
        } else if (!cd_frames(lba, n, audio, buf)) {
            u32 done = 0;
            for (u32 i = 0; i < n; i++) {
                done = i + 1;
                bool gone = vfs_scsi_sense[0] == 2 && vfs_scsi_sense[1] == 0x3A; /* no disc */
                if (!gone && !gave_up && cd_frame(lba + i, audio, buf + i * RAW)) {
                    run = 0;
                    continue;
                }
                memset(buf + i * RAW, BAD_FILL, RAW);
                bad++;
                if (++run >= CD_GIVE_UP || gone || (bad >= CD_NOTHING && bad == lba + i + 1)) {
                    gave_up = true;
                    break;
                }
                if (!(bad % 8)) cd_progress(lba + i, total, bad, began); /* slow going: show it is alive */
                if (input_cancel_held()) {
                    n = done;
                    break;
                }
            }
            if (gave_up) n = done;
        } else
            run = 0;
        if (data[t] && !mode[t] && lba >= start[t] && buf[15] >= 1 && buf[15] <= 2) mode[t] = buf[15];
        if (input_cancel_held()) {
            if (ui_confirm(T, C_YELLOW, "Stop the dump? What was read so far is kept, marked incomplete."))
                stopped = true;
            else {
                input_wait_cancel_release();
                bad = bad0;
                run = run0;
                gave_up = false;
                shown = 0;
                continue; /* read this chunk again */
            }
            break;
        }
        md5_update(&m, buf, n * RAW);
        sha1_update(&sh, buf, n * RAW);
        crc = crc32(crc, buf, n * RAW);
        if (fwrite(buf, 1, n * RAW, f) != n * RAW) wfail = true;
        lba += n;
        u64 now = ticks_to_millisecs(gettime());
        if (now - shown >= 500 || lba == total) {
            shown = now;
            cd_progress(lba, total, bad, began);
        }
    }
    ui_saver_inhibit(false);
    if (fclose(f) != 0) wfail = true;
    f = NULL;
    bool complete = !wfail && !stopped && !gave_up && lba == total;

    char name[96];
    const char *bslash = strrchr(base, '/');
    snprintf(name, sizeof(name), "%s", bslash ? bslash + 1 : base);
    snprintf(path, sizeof(path), "%s.cue", base);
    FILE *c = fopen(path, "w");
    if (c) {
        fprintf(c, "FILE \"%s.bin\" BINARY\r\n", name);
        for (int i = 0; i < count; i++) {
            char at[16];
            fprintf(c, "  TRACK %02d %s\r\n", first + i,
                    !data[i]       ? "AUDIO"
                    : mode[i] == 2 ? "MODE2/2352"
                                   : "MODE1/2352");
            if (i == 0 && start[0]) fprintf(c, "    INDEX 00 00:00:00\r\n");
            msf(at, sizeof(at), start[i]);
            fprintf(c, "    INDEX 01 %s\r\n", at);
        }
        if (fclose(c) != 0) wfail = true;
    } else
        wfail = true;

    u8 h[20];
    char md5s[33], sha1s[41];
    md5_final(&m, h);
    hex(md5s, h, 16);
    sha1_final(&sh, h);
    hex(sha1s, h, 20);
    snprintf(path, sizeof(path), "%s.txt", base);
    FILE *txt = fopen(path, "w");
    if (txt) {
        fprintf(txt, "Dumped with GodModeWii\n\nDisc:      CD, %d tracks\nDrive:     %s\nFiles:     %s.bin, %s.cue\n",
                count, src_name, name, name);
        fprintf(txt, "Size:      %llu bytes (%u sectors of 2352)\nCRC32:     %08x\nMD5:       %s\nSHA-1:     %s\n",
                (unsigned long long)lba * RAW, (unsigned)lba, (unsigned)crc, md5s, sha1s);
        fprintf(txt, "Unreadable sectors: %u%s\n", (unsigned)bad, bad ? " (filled with 0x55)" : "");
        fprintf(txt, "%s\nNo subchannel and no drive offset correction, so the hashes need not match redump.org.\n",
                complete ? "" : "INCOMPLETE DUMP.");
        fclose(txt);
    }

    char msg[VFS_PATH_MAX + 400], why[48] = "";
    if (bad)
        snprintf(why, sizeof(why), " (last sense %X/%02X/%02X)", vfs_scsi_sense[0], vfs_scsi_sense[1],
                 vfs_scsi_sense[2]);
    snprintf(msg, sizeof(msg), "%s\n\n%s.bin / .cue\n\nCRC32 %08x\nSHA-1 %s\n\nUnreadable sectors: %u%s",
             wfail     ? "WRITE ERROR (is the drive full?)"
             : stopped ? "STOPPED: the dump is incomplete."
             : gave_up ? "The drive stopped reading this disc: the dump is incomplete."
                       : "Saved:",
             base, (unsigned)crc, sha1s, (unsigned)bad, why);
    app_redraw();
    ui_message_sfx(complete && !bad ? "DISC DUMPED" : T,
                   wfail              ? C_RED
                   : complete && !bad ? C_GREEN
                                      : C_YELLOW,
                   msg,
                   wfail      ? SFX_ERROR
                   : complete ? SFX_DONE
                              : SFX_BONK);
out:
    if (f) fclose(f);
    free(buf);
    free(toc);
}

/* A quick action's source / target (quickact.c): the drive it names, or a message and -2 / -1 when it isn't there. */
static int quick_source(int which, char *name, size_t n)
{
    if (which == 1) {
        if (g_is_vwii || !AHBPROT_DISABLED) {
            ui_message(T, C_RED, "The Wii's disc drive can't be used here.");
            return -2;
        }
        snprintf(name, n, "The Wii's disc drive");
        return -1;
    }
    for (int s = 0; s < USB_SLOTS; s++)
        if (vfs_usb_sector_size(s) == SEC) {
            snprintf(name, n, "USB CD / DVD drive %d", s + 1);
            return s;
        }
    ui_message(T, C_RED, "No USB CD / DVD drive with a disc in it was found (put one in, then Remount drives).");
    return -2;
}

static int quick_target(int which)
{
    for (int d = which == 1 ? DEV_SD : DEV_USB0; d <= (which == 1 ? DEV_SD : DEV_USB7); d++)
        if (g_devs[d].mounted && !vfs_is_readonly(g_devs[d].root)) return d;
    ui_message(T, C_RED,
               which == 1 ? "There is no writable SD card to save the dump to."
                          : "There is no writable USB drive to save the dump to.");
    return -1;
}

void discdump_run(void)
{
    discdump_run_preset(NULL);
}

/* p: a quick action's settings (no questions, except for a disc it can't identify); NULL asks everything. */
void discdump_run_preset(const dump_preset_t *p)
{
    reset_state();
    char src_name[48], err[400] = "";
    S.usb = p && p->src ? quick_source(p->src, src_name, sizeof(src_name)) : pick_source(src_name, sizeof(src_name));
    if (S.usb == -2) return;
    ui_splash("Reading the disc...");
    if (S.usb < 0 && !virt_disc_raw_begin()) {
        app_redraw(); /* the boxes and menus sit over the drive list, not the splash */
        ui_message(T, C_RED, "There is no disc in the drive, or the drive can't be used.");
        return;
    }
    if (!bb) bb = memalign(32, CHUNK * SEC);
    if (!bb2) bb2 = memalign(32, CHUNK * SEC);
    if (!bb || !bb2) {
        app_redraw();
        ui_message(T, C_RED, "Out of memory.");
        return;
    }
    if (cd_in_usb()) {
        cd_dump(p, src_name);
        return;
    }
    if (!identify(err, sizeof(err)) && !raw_fallback(err)) return;
    app_redraw();

    /* a Wii or GameCube disc's BCA is read now, while the drive still has the disc, and saved beside the ISO */
    have_bca = false;
    if (S.usb < 0 && S.id[0] && virt_disc_read_bca(disc_bca))
        for (int i = 0; i < 64 && !have_bca; i++)
            have_bca = disc_bca[i] != 0;

    int dev = p && p->target ? quick_target(p->target) : pick_target();
    if (dev < 0) return;
    u64 bytes = (u64)S.sectors * SEC;
    bool fat = !g_devs[dev].exfat && !g_devs[dev].ntfs && !g_devs[dev].ext;
    if (p) {
        stop_on_bad = p->stop_on_bad;
        use_css = false;
#ifdef HAVE_DVDCSS
        use_css = p->css && (S.dvd || S.usb >= 0);
#endif
    } else {
        char q[600];
        snprintf(
            q, sizeof(q),
            "%s%s%s\n%u MB, %u sectors\n\nSave it as GodModeWii/dumps/%s.iso on %s?%s%s\n\nWhat to do with a sector that "
            "can't be read even after retries:",
            S.kind, S.label[0] ? ": " : "", S.label, (unsigned)(bytes >> 20), (unsigned)S.sectors, S.name,
            g_devs[dev].name,
            fat && bytes > FAT_PART ? "\n(FAT32: split into 4 GB parts, .part0.iso, .part1.iso...)" : "",
#ifdef HAVE_DVDCSS
            S.bd                  ? "\nA Blu-ray is copied as it is: an AACS-encrypted film stays encrypted."
            : S.dvd || S.usb >= 0 ? "\nA DVD-Video is decrypted (CSS) with libdvdcss."
                                  : ""
#else
            S.bd                  ? "\nA Blu-ray is copied as it is: an AACS-encrypted film stays encrypted."
            : S.dvd || S.usb >= 0 ? "\nA DVD-Video stays CSS-scrambled (built without libdvdcss)."
                                  : ""
#endif
        );
        ui_message(T, C_CYAN, q);
        const char *modes[] = {"Fill it with 0x55, log it and go on", "Stop the dump there (CleanRip's way)"};
        int m = ui_menu("UNREADABLE SECTORS", modes, NULL, 2, 0);
        if (m < 0) return;
        stop_on_bad = m == 1;

        use_css = false;
#ifdef HAVE_DVDCSS
        use_css = false; /* raw unless chosen: ARccOS discs can't be told apart and hang libdvdcss */
        if (!S.bd && (S.dvd || S.usb >= 0)) {
            const char *cm[] = {"Raw, still scrambled (safe with ARccOS discs)", "Decrypt the CSS with libdvdcss"};
            int c = ui_menu("DVD-VIDEO", cm, NULL, 2, 0);
            if (c < 0) return;
            use_css = c == 1;
        }
#endif
    }

    out_t o = {0};
    result_t r = {0};
    char msg[VFS_PATH_MAX + 600];
    bool good = run_dump(dev, &o, &r, src_name, true, msg, sizeof(msg));
    /* a dump that ran to the end with unreadable sectors is yellow but done: no failure sound */
    bool finished = !r.wfail && !r.cancelled && !r.stopped && r.secs_done == S.sectors;
    ui_message_sfx(good ? "DISC DUMPED" : T,
                   good      ? C_GREEN
                   : r.wfail ? C_RED
                             : C_YELLOW,
                   msg,
                   good || finished ? SFX_DONE
                   : r.wfail        ? SFX_ERROR
                                    : SFX_BONK);
    spiral_hold(r.secs_done);
    if (good) {
        redump_verify_offer(S.kind, bytes, r.sha1, g_devs[dev].root);
        burn_offer(o.part_size ? (snprintf(msg, sizeof(msg), "%s.part0.iso", o.base), msg) : o.path);
    }
}

/* Reads the disc in a drive and writes it to the blank DVD-R in a USB burner as it goes: no ISO in between. The
 * burner can't be paused, so the disc is written at 1x (the drive may raise that to its slowest) and the drive's own
 * buffer carries a short stall of the reader; a long one (a scratched disc being retried) ruins the disc. */
void discdump_copy_run(void)
{
    const char *C = "COPY A DISC";
    if (vfs_usb_blank_count() < 1) {
        ui_message(
            C, C_RED,
            "No USB DVD burner with a blank DVD-R / DVD+R was found. Put a blank disc in it, then Remount drives.");
        return;
    }

    reset_state();
    char src_name[48], err[400] = "";
    S.usb = pick_source(src_name, sizeof(src_name));
    if (S.usb == -2) return;
    ui_splash("Reading the disc...");
    if (S.usb < 0 && !virt_disc_raw_begin()) {
        app_redraw();
        ui_message(C, C_RED, "There is no disc in the drive, or the drive can't be used.");
        return;
    }

    if (!bb) bb = memalign(32, CHUNK * SEC);
    if (!bb2) bb2 = memalign(32, CHUNK * SEC);
    if (!bb || !bb2) {
        app_redraw();
        ui_message(C, C_RED, "Out of memory.");
        return;
    }
    if (cd_in_usb()) {
        app_redraw();
        ui_message(C, C_RED, "A CD can't be copied to a DVD or Blu-ray blank. Dump it to BIN/CUE instead.");
        return;
    }
    if (!identify(err, sizeof(err)) && !raw_fallback(err)) return;
    app_redraw();
    if (S.sectors > 2295104u) {
        ui_message(
            C, C_RED,
            "This disc is bigger than a single-layer DVD-R holds (a two-layer disc), so it can't be copied to one.");
        return;
    }

    char q[700];
    snprintf(
        q, sizeof(q),
        "%s%s%s\n%u MB\n\nCopy it straight to the blank disc in the USB burner?\n\nThe copy is sector for sector "
        "(a DVD-Video stays scrambled, as on the original). It runs at the burner's slowest speed, an hour or more, and "
        "can't be paused: a scratched or dirty source disc, or anything that makes the drive stall for seconds, ruins "
        "the blank. Dump a doubtful disc to an ISO first.",
        S.kind, S.label[0] ? ": " : "", S.label, (unsigned)((u64)S.sectors * SEC >> 20));
    if (!ui_confirm(C, C_YELLOW, q)) return;

    const char *modes[] = {"Stop the copy there (the blank is ruined, but nothing wrong is written)",
                           "Fill it with 0x55 and go on (data recovery: a copy with holes)"};
    int m = ui_menu("IF A SECTOR CAN'T BE READ", modes, NULL, 2, 0);
    if (m < 0) return;
    stop_on_bad = m == 0;
    use_css = false;

    char msg[600];
    burn_stream_t *bs = burn_stream_open(S.sectors, 1385, msg, sizeof(msg));
    if (!bs) {
        ui_message(C, C_RED, msg);
        return;
    }

    out_t o = {0};
    o.burn = bs;
    result_t r = {0};
    dump(&o, &r, true);
    bool whole = !r.wfail && !r.stopped && r.secs_done == S.sectors && (!bad_secs || !stop_on_bad);
    char bm[400] = "";
    bool burned = burn_stream_close(bs, whole, bm, sizeof(bm));
    if (whole && burned) {
        snprintf(msg, sizeof(msg), "Copied %u MB.%s\n\n%s\n\nCRC32 %08x\nMD5   %s\nSHA-1 %s",
                 (unsigned)((u64)S.sectors * SEC >> 20),
                 bad_secs ? " Unreadable sectors were filled with 0x55 (see below)." : "", bm, (unsigned)r.crc, r.md5,
                 r.sha1);
        if (bad_secs) {
            char t[80];
            snprintf(t, sizeof(t), "\n\n%u sectors couldn't be read.", (unsigned)bad_secs);
            strncat(msg, t, sizeof(msg) - strlen(msg) - 1);
        }
    } else
        snprintf(msg, sizeof(msg), "The copy did not finish%s: the blank disc is unfinished and can't be used.\n\n%s%s",
                 r.hung     ? " (the drive hung: power the Wii off and on)"
                 : r.wfail  ? " (the burner stopped taking data)"
                 : bad_secs ? " (a sector couldn't be read)"
                            : "",
                 whole ? bm : "", whole ? "" : "Read as far as sector ");
    if (!whole) {
        char t[40];
        snprintf(t, sizeof(t), "%u of %u.", (unsigned)r.secs_done, (unsigned)S.sectors);
        strncat(msg, t, sizeof(msg) - strlen(msg) - 1);
    }

    ui_message(whole && burned ? "DISC COPIED" : C, whole && burned ? C_GREEN : C_RED, msg);
    if (whole && burned && !bad_secs) { /* the database is kept on the first writable drive */
        for (int dv = DEV_SD; dv <= DEV_USB7; dv++)
            if (g_devs[dv].mounted && !vfs_is_readonly(g_devs[dv].root)) {
                redump_verify_offer(S.kind, (u64)S.sectors * SEC, r.sha1, g_devs[dv].root);
                break;
            }
    }
}

/* ---------------------------------------------------------------- drive stress test */

static u32 rng = 0x12345678;
static u32 rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

/* Reads all over the disc for a while: random seeks, full-stroke seeks and the odd stop / spin-up, timing each
 * read and counting the drive's errors. secs 0: until B. */
static void stress(u32 secs, bool spin, FILE *lg)
{
    if (S.sectors <= CHUNK) {
        if (lg) fprintf(lg, "stress: disc too small (%u sectors)\n", (unsigned)S.sectors);
        return;
    }
    u64 began = ticks_to_millisecs(gettime()), last = 0, sum = 0;
    u32 reads = 0, errs = 0, spins = 0, worst = 0, last_err = 0;
    bool dead = false;
    rng ^= (u32)began;

    for (u32 i = 0;; i++) {
        u64 now = ticks_to_millisecs(gettime());
        if (secs ? now - began >= (u64)secs * 1000 : input_cancel_held()) break;
        if (spin && i % 200 == 199) {
            virt_disc_raw_stop();
            virt_disc_raw_reset();
            spins++;
        }
        u32 lba = (i & 7) == 0 ? ((i & 8) ? S.sectors - CHUNK : 0) : rnd() % (S.sectors - CHUNK);

        u64 t0 = ticks_to_microsecs(gettime());
        bool ok = rd(lba & ~(CHUNK - 1), CHUNK, bb);
        u32 us = (u32)(ticks_to_microsecs(gettime()) - t0);
        reads++;
        sum += us;
        if (us > worst) worst = us;

        if (!ok) {
            errs++;
            last_err = drive_error();
            reset();
            /* it won't answer: nothing more is sent */
            if (S.usb < 0 && virt_disc_raw_dead()) {
                dead = true;
                break;
            }
        }

        if (!lg && now - last >= 500) {
            last = now;
            char l1[96], l2[96], e[64] = "none";
            if (errs) error_text(last_err, e, sizeof(e));
            snprintf(l1, sizeof(l1), "%u reads, %u errors, %u spin-ups   %u:%02u   (hold B to stop)", (unsigned)reads,
                     (unsigned)errs, (unsigned)spins, (unsigned)((now - began) / 60000),
                     (unsigned)((now - began) / 1000 % 60));
            snprintf(l2, sizeof(l2), "average %u ms, slowest %u ms; last error: %s", (unsigned)(sum / reads / 1000),
                     (unsigned)(worst / 1000), e);
            ui_splash("DISC DRIVE STRESS TEST");
            int r = ui_rows() / 2 + 1, cols = ui_cols();
            ui_field(r, 0, cols - 1, "%*s%s", (cols - (int)strlen(l1)) / 2, "", l1);
            ui_field(r + 1, 0, cols - 1, "%*s%s", (cols - (int)strlen(l2)) / 2, "", l2);
        }
    }

    virt_disc_raw_stop();
    char msg[300], e[64] = "none";
    if (errs) error_text(last_err, e, sizeof(e));
    snprintf(
        msg, sizeof(msg),
        "%u reads of 32 KB over %u MB, %u spin-ups.\n\nErrors: %u (last: %s)\nAverage read: %u ms, "
        "slowest: %u ms\n\n%s",
        (unsigned)reads, (unsigned)((u64)S.sectors * SEC >> 20), (unsigned)spins, (unsigned)errs, e,
        reads ? (unsigned)(sum / reads / 1000) : 0, (unsigned)(worst / 1000),
        dead ? "The drive stopped answering and did not come back after a reset (a bad scratch can do this). Power the "
               "Wii off and on before using the drive again."
        : errs ? "Errors on a clean disc point at a worn laser or a dirty lens."
               : "The drive read everything it was asked.");

    if (lg)
        fprintf(lg, "stress: reads %u errors %u spins %u\n", (unsigned)reads, (unsigned)errs, (unsigned)spins);
    else
        ui_message("DISC DRIVE STRESS TEST", errs || dead ? C_YELLOW : C_GREEN, msg);
}

void discdump_stress_test(void)
{
    const char *T2 = "DISC DRIVE STRESS TEST";
    if (g_is_vwii || !AHBPROT_DISABLED) {
        ui_message(T2, C_RED, "The disc drive can't be used here.");
        return;
    }
    if (!risk_ensure_unlocked()) return;
    if (!ui_confirm(
            T2, C_YELLOW,
            "Read all over the disc in the drive for a while: random and full-stroke seeks, and a "
            "stop and spin-up every 200 reads. It works the laser sled and the motor hard, which is the point: "
            "use it to find a failing drive, not every day. The disc is only read.\n\nPut in a disc you don't mind "
            "spinning, then go on."))
        return;
    const char *lens[] = {"1 minute", "5 minutes", "15 minutes", "Until I hold B"};
    int l = ui_menu("HOW LONG", lens, NULL, 4, 0);
    if (l < 0) return;
    const char *spins_o[] = {"Stop and spin up every 200 reads", "No spin-ups (keep spinning)"};
    int sp = ui_menu("SPIN-UPS", spins_o, NULL, 2, 0);
    if (sp < 0) return;
    bool spin = sp == 0;
    reset_state();
    S.usb = -1;
    if (!bb) bb = memalign(32, CHUNK * SEC);
    if (!bb2) bb2 = memalign(32, CHUNK * SEC);
    char err[400] = "";
    ui_splash("Reading the disc...");
    if (!bb || !bb2 || !virt_disc_raw_begin() || !identify(err, sizeof(err))) {
        app_redraw();
        ui_message(T2, C_RED, err[0] ? err : "There is no disc in the drive.");
        return;
    }
    static const u32 len_s[] = {60, 300, 900, 0};
    stress(len_s[l], spin, NULL);
}

#ifdef GMW_AUTOTEST
/* "@discdump [part MB] [bad lba] [bad count] [stop]": the disc in the drive dumped to the SD card answering every
 * question; part MB splits like FAT32 does at a smaller size, bad sectors are made to fail. */
void discdump_autotest(const char *args)
{
    FILE *lg = fopen("sd:/gmwtest.log", "a");
    if (!lg) return;
    unsigned part = 0, lo = 0, cnt = 0, stop = 0;
    sscanf(args, "%u %u %u %u", &part, &lo, &cnt, &stop);
    reset_state();
    S.usb = -1;
    fail_lo = lo;
    fail_hi = lo + cnt;
    char err[400] = "", msg[VFS_PATH_MAX + 600];
    if (!bb) bb = memalign(32, CHUNK * SEC);
    if (!bb2) bb2 = memalign(32, CHUNK * SEC);
    if (!virt_disc_raw_begin() || !identify(err, sizeof(err))) {
        fprintf(lg, "discdump: no disc (%s)\n", err);
        fclose(lg);
        return;
    }
    stop_on_bad = stop;
    out_t o = {0};
    o.part_size = (u64)part << 20;
    result_t r = {0};
    bool good = run_dump(DEV_SD, &o, &r, "The Wii's disc drive", false, msg, sizeof(msg));
    fprintf(lg,
            "discdump: kind %s name %s sectors %u good %d parts %d done %u bad %u ranges %u crc %08x md5 %s sha1 %s\n",
            S.kind, S.name, (unsigned)S.sectors, good, o.part + 1, (unsigned)r.secs_done, (unsigned)bad_secs,
            (unsigned)bad_n, (unsigned)r.crc, r.md5, r.sha1);
    fprintf(lg, "discdump: unreadable %d msg %.80s\n", r.unreadable, msg);
    progress(r.secs_done, 0); /* the spiral as it ended, saved like a viewer's screen */
    extern bool ui_test_dump(void);
    ui_test_dump();
    fail_lo = fail_hi = 0;
    fclose(lg);
}

/* "@discstress <seconds>": the stress test, logged */
void discdump_stress_autotest(const char *args)
{
    FILE *lg = fopen("sd:/gmwtest.log", "a");
    if (!lg) return;
    reset_state();
    S.usb = -1;
    char err[400] = "";
    if (!bb) bb = memalign(32, CHUNK * SEC);
    if (!bb2) bb2 = memalign(32, CHUNK * SEC);
    if (!virt_disc_raw_begin() || !identify(err, sizeof(err)))
        fprintf(lg, "stress: no disc\n");
    else
        stress((u32)atoi(args), true, lg);
    fclose(lg);
}
#endif
