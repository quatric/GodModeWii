/*
 * Audio CDs in a USB optical drive, read-only: each audio track is a .wav (a PCM header with the track's names in a
 * LIST INFO chunk, then the track's 2352-byte frames as the drive hands them out with READ CD), so the audio player
 * plays it and a copy to the SD card rips it with its tags. The track list comes from READ TOC; data tracks of a
 * mixed-mode or Enhanced CD are not listed.
 *
 * The names come, in this order, from the cache (GodModeWii/cdnames/<disc ID>.txt on the SD card or a USB drive),
 * MusicBrainz (looked up by the disc ID, or by a fuzzy TOC search, when the disc is first opened and the network is
 * up) and the disc's CD-TEXT, which fills what MusicBrainz leaves empty. Tracks are "NN Title.wav", or "Track NN.wav"
 * when nothing names them.
 *
 * A frame the drive can't read after three tries plays as silence (the rest of its chunk is read frame by frame), as
 * a CD player does; only when nothing at all comes back for a few seconds does the read fail.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <sys/stat.h>
#include <network.h>

#include "archive.h"
#include "vfs.h"
#include "ui.h"
#include "app.h"
#include "ftp.h"
#include "cdmeta.h"
#include "wiiupdate.h"

#define FRAME   2352u
#define CHUNK   16u   /* frames per READ CD */
#define HDR_MAX 1024u /* RIFF, fmt, LIST INFO and data headers */
#define GIVE_UP 25    /* chunks in a row with nothing readable (about 5 s) */

typedef struct {
    int slot;
    cdm_toc toc;
    cdm_names *names;
    char discid[CDM_ID_LEN];
    char label[160];
} cddapriv;

static u8 *cbuf; /* the last chunk read, so small sequential reads share it */
static int cslot = -1;
static uint32_t clba, cn;
static int bad_chunks;
static bool force_lookup;
static char tried[CDM_ID_LEN]; /* the last disc the network didn't name: not asked again */

static bool read_cd(int slot, uint32_t lba, uint32_t n, u8 *dst)
{
    u8 cdb[12] = {0xBE, 0x04, lba >> 24, lba >> 16, lba >> 8, lba, 0, 0, (u8)n, 0x10, 0, 0};
    for (int t = 0; t < 3; t++)
        if (vfs_usb_slot_scsi(slot, cdb, 12, dst, n * FRAME, true) && vfs_scsi_got == n * FRAME) return true;
    return false;
}

static bool read_frames(int slot, uint32_t lba, uint32_t n)
{
    if (!cbuf && !(cbuf = memalign(32, CHUNK * FRAME))) return false;
    if (cslot == slot && lba >= clba && lba + n <= clba + cn) return true;
    cslot = -1;
    if (!read_cd(slot, lba, n, cbuf)) {
        /* a scratch: read what it can frame by frame, and the rest is silence */
        static u8 one[FRAME] __attribute__((aligned(32)));
        uint32_t good = 0;
        for (uint32_t i = 0; i < n; i++) {
            bool ok = false;
            if (!(vfs_scsi_sense[0] == 2 && vfs_scsi_sense[1] == 0x3A)) /* no disc: nothing to retry */
                ok = read_cd(slot, lba + i, 1, one);
            if (ok) {
                memcpy(cbuf + i * FRAME, one, FRAME);
                good++;
            } else
                memset(cbuf + i * FRAME, 0, FRAME);
        }
        if (!good && ++bad_chunks >= GIVE_UP) {
            bad_chunks = 0;
            return false;
        }
        if (good) bad_chunks = 0;
    } else {
        bad_chunks = 0;
    }
    cslot = slot;
    clba = lba;
    cn = n;
    return true;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t info(uint8_t *h, uint32_t o, const char *id, const char *s)
{
    uint32_t l = (uint32_t)strlen(s);
    if (!l) return o;
    if (l > 200) l = 200;
    memcpy(h + o, id, 4);
    put32(h + o + 4, l + 1);
    memcpy(h + o + 8, s, l);
    h[o + 8 + l] = 0;
    o += 8 + l + 1;
    if (o & 1) h[o++] = 0;
    return o;
}

/* The track's WAV header (at most HDR_MAX bytes) into h; its length. */
static uint32_t wav_header(const cddapriv *p, int track, uint32_t data, uint8_t *h)
{
    memset(h, 0, HDR_MAX);
    memcpy(h, "RIFF", 4);
    memcpy(h + 8, "WAVEfmt ", 8);
    put32(h + 16, 16);
    h[20] = 1;
    h[22] = 2; /* PCM, stereo */
    put32(h + 24, 44100);
    put32(h + 28, 44100 * 4);
    h[32] = 4;
    h[34] = 16; /* block align, bits */
    uint32_t o = 36;
    const cdm_names *n = p->names;
    if (n && track >= 1 && track <= CDM_TRACKS && (n->title[track - 1][0] || n->album[0] || n->artist[0])) {
        memcpy(h + o, "LIST", 4);
        memcpy(h + o + 8, "INFO", 4);
        uint32_t s = o + 12;
        char num[8];
        snprintf(num, sizeof(num), "%d", track);
        s = info(h, s, "INAM", n->title[track - 1]);
        s = info(h, s, "IART", n->performer[track - 1][0] ? n->performer[track - 1] : n->artist);
        s = info(h, s, "IPRD", n->album);
        s = info(h, s, "ITRK", num);
        put32(h + o + 4, s - o - 8);
        o = s;
    }
    memcpy(h + o, "data", 4);
    put32(h + o + 4, data);
    put32(h + 4, o + 8 - 8 + data);
    return o + 8;
}

static int32_t cdda_read(archive_t *a, const tnode *n, uint64_t off, void *buf, uint32_t len)
{
    cddapriv *p = a->priv;
    if (off >= n->size) return 0;
    if (len > n->size - off) len = (uint32_t)(n->size - off);
    uint8_t *d = buf;
    uint32_t done = 0, data = (uint32_t)n->b * FRAME;
    uint32_t hl = (uint32_t)(n->size - data);
    if (off < hl) {
        static uint8_t h[HDR_MAX];
        wav_header(p, (int)n->c, data, h);
        uint32_t c = hl - (uint32_t)off < len ? hl - (uint32_t)off : len;
        memcpy(d, h + off, c);
        done = c;
    }
    while (done < len) {
        uint64_t pos = off + done - hl, fr = pos / FRAME;
        uint32_t in = (uint32_t)(pos % FRAME), left = (uint32_t)(n->b - fr);
        uint32_t cnt = left < CHUNK ? left : CHUNK;
        if (!read_frames(p->slot, (uint32_t)n->a + (uint32_t)fr, cnt)) return done ? (int32_t)done : -1;
        uint32_t lo = (uint32_t)(n->a + fr - clba) * FRAME + in, c = cn * FRAME - lo;
        if (c > len - done) c = len - done;
        memcpy(d + done, cbuf + lo, c);
        done += c;
    }
    return (int32_t)done;
}

static void cdda_destroy(archive_t *a)
{
    cddapriv *p = a->priv;
    if (p) free(p->names);
    free(p);
    cslot = -1;
}

/* ---------------------------------------------------------------- names */

static int cache_dir(char *out, size_t cap)
{
    for (int d = DEV_SD; d <= DEV_USB7; d++) {
        if (d == DEV_GCA || d == DEV_GCB || !g_devs[d].mounted || vfs_is_readonly(g_devs[d].root)) continue;
        snprintf(out, cap, "%sGodModeWii", g_devs[d].root);
        mkdir(out, 0777);
        snprintf(out, cap, "%sGodModeWii/cdnames", g_devs[d].root);
        mkdir(out, 0777);
        return d;
    }
    return -1;
}

static bool cache_find(const char *discid, cdm_names *n)
{
    char dir[VFS_PATH_MAX];
    for (int d = DEV_SD; d <= DEV_USB7; d++) {
        if (d == DEV_GCA || d == DEV_GCB || !g_devs[d].mounted) continue;
        snprintf(dir, sizeof(dir), "%sGodModeWii/cdnames", g_devs[d].root);
        if (cdm_cache_load(dir, discid, n)) return true;
    }
    return false;
}

static int http_get(const char *url, char **body)
{
    return WIIUPDATE_Get(url, "application/json", NULL, body, NULL, 2 << 20, NULL, NULL);
}

static void read_cdtext(int slot, cdm_names *n)
{
    u8 *r = memalign(32, 0x4000);
    if (!r) return;
    memset(r, 0, 0x4000);
    u8 cdb[10] = {0x43, 0, 0x05, 0, 0, 0, 0, 0x40, 0x00, 0};
    if (vfs_usb_slot_scsi(slot, cdb, 10, r, 0x4000, true) && vfs_scsi_got >= 4) cdm_cdtext(r, vfs_scsi_got, n);
    free(r);
}

/* Names the tracks: the cache, else MusicBrainz (when the network is up, or the user asked), and CD-TEXT. */
static void name_disc(cddapriv *p)
{
    cdm_names *n = p->names;
    bool force = force_lookup;
    force_lookup = false;
    if (!force && cache_find(p->discid, n)) return;

    cdm_names *ct = calloc(1, sizeof(*ct));
    if (ct) read_cdtext(p->slot, ct);
    bool asked = force || strcmp(tried, p->discid);
    if (asked && !force && net_gethostip() != 0) {
        app_redraw(); /* the box sits over the drive list */
        asked = ui_confirm("AUDIO CD", C_CYAN,
                           "Look this CD up on MusicBrainz for its names?\n\nNo skips it and uses the disc's CD-TEXT, "
                           "if it has any. The menu can still look it up later.");
        if (!asked) snprintf(tried, sizeof(tried), "%s", p->discid); /* not asked again for this disc */
    }
    if (asked && (force ? ftp_net_start() : net_gethostip() != 0)) {
        ui_splash("Looking up the CD on MusicBrainz...");
        memset(n, 0, sizeof(*n));
        int r = cdm_lookup(http_get, &p->toc, n);
        if (r > 0) {
            if (ct) cdm_merge(n, ct);
            char dir[VFS_PATH_MAX];
            if (cache_dir(dir, sizeof(dir)) >= 0) cdm_cache_save(dir, p->discid, n);
            tried[0] = 0;
        } else {
            snprintf(tried, sizeof(tried), "%s", p->discid);
            memset(n, 0, sizeof(*n));
            if (force) {
                app_redraw(); /* the box sits over the drive list, not the splash */
                ui_message("MUSICBRAINZ", r == 0 ? C_YELLOW : C_RED,
                           r == 0 ? "MusicBrainz doesn't know this disc. Its CD-TEXT, if it has any, names the tracks."
                                  : "MusicBrainz didn't answer. Check the network and try again.");
            }
        }
    }
    if (ct && !n->source[0]) cdm_merge(n, ct);
    free(ct);
}

/* The root is listed when the disc is first opened, so the lookup waits until then: by that time the network has
 * normally come up. */
static bool cdda_expand(archive_t *a, int node)
{
    cddapriv *p = a->priv;
    if (node != 0) return true;
    name_disc(p);
    cdm_label(p->label, sizeof(p->label), p->names);
    for (int t = p->toc.first; t <= p->toc.last; t++) {
        uint32_t lba = p->toc.lba[t - p->toc.first];
        uint32_t end = t < p->toc.last ? p->toc.lba[t - p->toc.first + 1] : p->toc.leadout;
        if (end <= lba || p->toc.data[t - p->toc.first]) continue;
        char nm[96];
        cdm_track_file(nm, sizeof(nm), t, p->names->title[t - 1]);
        static uint8_t h[HDR_MAX];
        uint32_t data = (end - lba) * FRAME, hl = wav_header(p, t, data, h);
        if (tree_add(&a->tree, 0, nm, false, hl + (uint64_t)data, lba, end - lba, (uint32_t)t) < 0) break;
    }
    return true;
}

archive_t *arc_cdda_open_slot(int slot)
{
    u8 *r = memalign(32, 804);
    if (!r) return NULL;
    memset(r, 0, 804);
    u8 cdb[10] = {0x43, 0, 0, 0, 0, 0, 0, 804 >> 8, 804 & 0xFF, 0};
    cddapriv *p = calloc(1, sizeof(*p));
    if (!p || !vfs_usb_slot_scsi(slot, cdb, 10, r, 804, true) || vfs_scsi_got < 4 ||
        !cdm_toc_parse(r, vfs_scsi_got, &p->toc) || !(p->names = calloc(1, sizeof(*p->names)))) {
        if (p) free(p->names);
        free(p);
        free(r);
        return NULL;
    }
    free(r);
    archive_t *a = archive_alloc("Audio CD");
    if (!a) {
        free(p->names);
        free(p);
        return NULL;
    }
    p->slot = slot;
    cdm_discid(&p->toc, p->discid);
    a->priv = p;
    a->read = cdda_read;
    a->destroy = cdda_destroy;
    a->expand = cdda_expand;
    a->tree.n[0].loaded = false;
    cslot = -1; /* a new disc: forget the chunk */
    bad_chunks = 0;
    return a;
}

/* ---------------------------------------------------------------- for the player and the menu */

void cdda_force_lookup(bool on)
{
    force_lookup = on;
}

int cdda_disc(archive_t *a, const cdm_names **names, const char **label)
{
    if (!a || a->read != cdda_read) return 0;
    cddapriv *p = a->priv;
    archive_expand(a, 0);
    if (names) *names = p->names;
    if (label) *label = p->label;
    return p->toc.last - p->toc.first + 1;
}
