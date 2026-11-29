/*
 * Audio CDs in a USB optical drive, read-only: each audio track is a "Track NN.wav" (44-byte PCM header, then the
 * track's 2352-byte frames as the drive hands them out with READ CD), so the audio player plays it and a copy to the
 * SD card rips it. The track list comes from READ TOC. No CD-TEXT, no error concealment: a frame the drive can't
 * read fails the read. Data tracks of a mixed-mode disc are not listed.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>

#include "archive.h"
#include "vfs.h"

#define FRAME 2352u
#define WAVHDR 44u
#define CHUNK 16u                                    /* frames per READ CD */

typedef struct { int slot; } cddapriv;

static u8 *cbuf;                                     /* the last chunk read, so small sequential reads share it */
static int cslot = -1;
static uint32_t clba, cn;

static bool read_frames(int slot, uint32_t lba, uint32_t n)
{
    if (!cbuf && !(cbuf = memalign(32, CHUNK * FRAME))) return false;
    if (cslot == slot && lba >= clba && lba + n <= clba + cn) return true;
    u8 cdb[12] = { 0xBE, 0x04, lba >> 24, lba >> 16, lba >> 8, lba, 0, 0, (u8)n, 0x10, 0, 0 };
    for (int t = 0; t < 3; t++)
        if (vfs_usb_slot_scsi(slot, cdb, 12, cbuf, n * FRAME, true)) { cslot = slot; clba = lba; cn = n; return true; }
    cslot = -1;
    return false;
}

static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

static void wav_header(uint8_t *h, uint32_t data)
{
    memset(h, 0, WAVHDR);
    memcpy(h, "RIFF", 4);
    put32(h + 4, 36 + data);
    memcpy(h + 8, "WAVEfmt ", 8);
    put32(h + 16, 16);
    h[20] = 1; h[22] = 2;                            /* PCM, stereo */
    put32(h + 24, 44100);
    put32(h + 28, 44100 * 4);
    h[32] = 4; h[34] = 16;                           /* block align, bits */
    memcpy(h + 36, "data", 4);
    put32(h + 40, data);
}

static int32_t cdda_read(archive_t *a, const tnode *n, uint64_t off, void *buf, uint32_t len)
{
    cddapriv *p = a->priv;
    if (off >= n->size) return 0;
    if (len > n->size - off) len = (uint32_t)(n->size - off);
    uint8_t *d = buf;
    uint32_t done = 0;
    if (off < WAVHDR) {
        uint8_t h[WAVHDR];
        wav_header(h, (uint32_t)(n->size - WAVHDR));
        uint32_t c = WAVHDR - (uint32_t)off < len ? WAVHDR - (uint32_t)off : len;
        memcpy(d, h + off, c);
        done = c;
    }
    while (done < len) {
        uint64_t pos = off + done - WAVHDR, fr = pos / FRAME;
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

archive_t *arc_cdda_open_slot(int slot)
{
    u8 *r = memalign(32, 804);
    if (!r) return NULL;
    memset(r, 0, 804);
    u8 cdb[10] = { 0x43, 0, 0, 0, 0, 0, 0, 804 >> 8, 804 & 0xFF, 0 };
    archive_t *a = NULL;
    uint32_t len;
    if (!vfs_usb_slot_scsi(slot, cdb, 10, r, 804, true) || (len = (r[0] << 8 | r[1]) + 2u) < 12) { free(r); return NULL; }
    if (len > 804) len = 804;
    cddapriv *p = calloc(1, sizeof(*p));
    a = p ? archive_alloc("Audio CD") : NULL;
    if (!a) { free(p); free(r); return NULL; }
    p->slot = slot;
    a->priv = p;
    a->read = cdda_read;
    int audio = 0;
    for (uint32_t o = 4; o + 16 <= len; o += 8) {
        const uint8_t *t = r + o, *nx = t + 8;
        if (t[2] == 0xAA || (t[1] & 4)) continue;    /* the lead-out, or a data track */
        uint32_t lba = be32(t + 4), end = be32(nx + 4);
        if (end <= lba) continue;
        char nm[24];
        snprintf(nm, sizeof(nm), "Track %02u.wav", (unsigned)t[2]);
        if (tree_add(&a->tree, 0, nm, false, WAVHDR + (uint64_t)(end - lba) * FRAME, lba, end - lba, 0) < 0) break;
        audio++;
    }
    free(r);
    cslot = -1;                                      /* a new disc: forget the chunk */
    if (!audio) { archive_close(a); return NULL; }
    return a;
}
