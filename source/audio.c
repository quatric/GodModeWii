/*
 * Audio player for Nintendo stream / wave formats. See media.h.
 *
 * Formats and layouts match quatric's mobipeg (libavformat brstm.c, rwav.c,
 * bns.c, dsp.c, astdec.c, btsnd.c) and nintoolbox:
 *   BRSTM / BCSTM / BFSTM     block-interleaved DSP-ADPCM, PCM16 or PCM8
 *   BRWAV / BCWAV / BFWAV     one wave per channel (DSP-ADPCM, PCM16, PCM8)
 *   BNS                       Wii banner sound (DSP-ADPCM)
 *   DSP                       standard DSP-ADPCM header(s)
 *   SFX                       Monster Games' DSP-ADPCM (Excite Truck, Excitebots)
 *   AST                       GameCube / Wii AFC ADPCM or PCM16 blocks
 *   BTSND                     Wii U boot sound, 48 kHz stereo PCM16
 *   HPS                       HAL Laboratory streamed music (Melee, Kirby Air Ride), DSP-ADPCM blocks
 * Everything is decoded block by block while playing (libogc's ASND), so
 * long streams never need to fit in memory.
 * WAV / AIFF, MP3, FLAC and Ogg Vorbis come from audio_gen.c and play through
 * the same buffering (play_gen).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <malloc.h>
#include <gccore.h>
#include <asndlib.h>
#include "sfx.h"
#include <ogc/lwp_watchdog.h>
#include <ogc/machine/processor.h>

#include "media.h"
#include "vfs.h"
#include "ui.h"
#include "input.h"
#include <input_wii.h>
#include "archive.h"
#include "arcfs.h"
#include "cdmeta.h"
#include "viz.h"
#include "pointer.h"
#include "audio_gen.h"
#include "seqsynth.h"
#include "midisynth.h"
#include "ftype.h"

#define MAXCH        16
#define OUT_FRAMES   4096 /* frames per ASND buffer */
#define FIFO_FRAMES  (65536 + OUT_FRAMES)
#define MAX_BLOCK    0x20000 /* bytes per channel per block */
#define PLANAR_BYTES 0x2000  /* virtual block for one-wave-per-channel formats */

enum { CO_ADPCM, CO_PCM16, CO_PCM8, CO_AFC, CO_PCM16_IL };
enum { L_INTERLEAVED, L_PLANAR, L_AST };

typedef struct {
    vfs_file f;
    bool le;
    const char *fmt;
    int codec, nch, rate;
    u32 total;
    bool loop;
    u32 loop_start;

    int layout;
    u64 data; /* interleaved: first block; planar: unused */
    u32 bs, nblocks, spb, last_used, last_samples, last_pad;
    u64 choff[MAXCH];          /* planar: each channel's data */
    u64 *ast_off;              /* AST: each block's data (after BLCK header) */
    u32 *ast_size, *ast_first; /* AST: per-channel bytes, first sample */

    s16 coef[MAXCH][16];
    s32 h1[MAXCH], h2[MAXCH];
} snd_t;

/* ---------------------------------------------------------------- reading */

static u16 rd16(const snd_t *s, const u8 *p)
{
    return s->le ? (u16)(p[0] | p[1] << 8) : be16(p);
}
static u32 rd32(const snd_t *s, const u8 *p)
{
    return s->le ? (u32)(p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24) : be32(p);
}

static bool read_at_once(vfs_file *f, u64 off, void *buf, u32 len)
{
    if (!vfs_seek(f, off)) return false;
    u8 *p = buf;
    while (len) {
        s32 r = vfs_read(f, p, len);
        if (r <= 0) return false;
        p += r;
        len -= r;
    }
    return true;
}

/* A drive can fail one read (a USB or disc drive waking up, say): try again before giving up. */
static bool read_at(vfs_file *f, u64 off, void *buf, u32 len)
{
    for (int i = 0; i < 3; i++)
        if (read_at_once(f, off, buf, len)) return true;
    return false;
}

/* Reads [off, off+len) of the file into a fresh aligned buffer. */
static u8 *grab(snd_t *s, u64 off, u32 len)
{
    if (!len || off + len > s->f.size) return NULL;
    u8 *b = memalign(32, (len + 31) & ~31u);
    if (b && !read_at(&s->f, off, b, len)) {
        free(b);
        b = NULL;
    }
    return b;
}

static u32 adpcm_bytes(u32 samples)
{
    return samples / 14 * 8 + (samples % 14 ? (samples % 14 + 1) / 2 + 1 : 0);
}
static u32 nibbles_to_samples(u32 n)
{
    return n / 16 * 14 + (n % 16 > 2 ? n % 16 - 2 : 0);
}

static void load_coefs(snd_t *s, int ch, const u8 *p)
{
    for (int i = 0; i < 16; i++)
        s->coef[ch][i] = (s16)rd16(s, p + i * 2);
}

/* ---------------------------------------------------------------- formats */

/* RSTM / CSTM / FSTM. `pos` is the HEAD / INFO block, `start` the audio data. */
static bool open_stm(snd_t *s, u8 *h, u32 hlen, bool nw4c)
{
    s->le = be16(h + 4) == 0xFFFE;
    u64 pos, start = 0;
    if (!nw4c) {
        u32 hs = rd16(s, h + 0x0C);
        pos = hs;
        s->fmt = "BRSTM";
    } else {
        u32 hs = rd16(s, h + 6), nsec = rd16(s, h + 0x10);
        pos = 0;
        for (u32 i = 0; i < nsec && 0x14 + i * 12 + 12 <= hs && 0x14 + i * 12 + 12 <= hlen; i++) {
            const u8 *e = h + 0x14 + i * 12;
            u16 id = rd16(s, e);
            if (id == 0x4000)
                pos = rd32(s, e + 4);
            else if (id == 0x4002)
                start = rd32(s, e + 4) + 0x20;
        }
        s->fmt = !memcmp(h, "CSTM", 4) ? "BCSTM" : "BFSTM";
        if (!pos || !start) return false;
    }

    u8 *hd = grab(s, pos, 8);
    if (!hd) return false;
    u32 size = rd32(s, hd + 4);
    bool ok_magic = !memcmp(hd, nw4c ? "INFO" : "HEAD", 4);
    free(hd);
    if (!ok_magic || size < 0x40 || size > 0x100000) return false;

    u8 *b = grab(s, pos, size);
    if (!b) return false;
    bool ok = false;
    u32 h1 = rd32(s, b + 0x0C);
    u64 toff = (u64)rd32(s, b + 0x1C) + 16;
    if ((u64)h1 + 8 + 0x38 > size || toff > size) goto out;

    const u8 *c = b + h1 + 8;
    int codec = c[0];
    s->loop = c[1] != 0;
    s->nch = c[2];
    if (!s->nch || s->nch > MAXCH) goto out;

    const u8 *q;
    if (nw4c) {
        s->rate = rd32(s, c + 4);
        q = c + 8;
    } else {
        s->rate = rd16(s, c + 4);
        q = c + 8;
    }

    s->loop_start = rd32(s, q);
    s->total = rd32(s, q + 4);
    if (!nw4c) {
        start = rd32(s, q + 8);
        q += 12;
    } else
        q += 8;

    s->nblocks = rd32(s, q);
    s->bs = rd32(s, q + 4);
    s->spb = rd32(s, q + 8);
    s->last_used = rd32(s, q + 12);
    s->last_samples = rd32(s, q + 16);
    s->last_pad = rd32(s, q + 20);

    if (!s->nblocks || !s->bs || s->bs > MAX_BLOCK || s->last_pad > MAX_BLOCK || !s->rate) goto out;
    s->codec = codec == 0 ? CO_PCM8 : codec == 1 ? CO_PCM16 : codec == 2 ? CO_ADPCM : -1;
    if (s->codec < 0) goto out;
    s->layout = L_INTERLEAVED;
    s->data = start;

    /* channel table -> channel info -> coefficients */
    if (s->codec == CO_ADPCM) {
        u32 table = toff - 8;
        if (table + 4 + 8 * s->nch > size) goto out;
        const u8 *t = b + table;
        u32 count = nw4c ? rd32(s, t) : t[0];
        if (count != (u32)s->nch) goto out;
        for (int ch = 0; ch < s->nch; ch++) {
            u64 o = (u64)(nw4c ? table : 8) + rd32(s, t + 4 + ch * 8 + 4);
            if (o + 8 > size) goto out;
            u64 o2 = (u64)(nw4c ? o : 8) + rd32(s, b + o + 4);
            if (o2 + 32 > size) goto out;
            load_coefs(s, ch, b + o2);
        }
    }
    ok = true;
out:
    free(b);
    return ok;
}

static bool open_wav(snd_t *s, u8 *h, u32 hlen)
{
    s->le = be16(h + 4) == 0xFFFE;
    bool rw = !memcmp(h, "RWAV", 4);
    s->fmt = rw ? "BRWAV" : !memcmp(h, "CWAV", 4) ? "BCWAV" : "BFWAV";

    u32 info = 0, data = 0;
    if (rw) {
        info = rd32(s, h + 0x10);
        data = rd32(s, h + 0x18);
    } else {
        u32 n = rd16(s, h + 0x10);
        for (u32 i = 0; i < n && 0x14 + i * 12 + 12 <= hlen; i++) {
            const u8 *e = h + 0x14 + i * 12;
            if (rd16(s, e) == 0x7000)
                info = rd32(s, e + 4);
            else if (rd16(s, e) == 0x7001)
                data = rd32(s, e + 4);
        }
    }
    if (!info || !data) return false;

    u8 *hd = grab(s, info, 8);
    if (!hd) return false;
    u32 size = rd32(s, hd + 4);
    bool okm = !memcmp(hd, "INFO", 4);
    free(hd);
    if (!okm || size < 0x20 || size > 0x100000) return false;

    u8 *b = grab(s, info, size);
    if (!b) return false;
    const u8 *w = b + 8;
    bool ok = false;
    int enc = w[0];
    s->loop = w[1] != 0;

    if (rw) {
        s->nch = w[2];
        s->rate = rd16(s, w + 4);
        u32 ls = rd32(s, w + 8), end = rd32(s, w + 12), tab = rd32(s, w + 16);
        s->total = enc == 2 ? nibbles_to_samples(end) : end;
        s->loop_start = enc == 2 ? nibbles_to_samples(ls) : ls;
        if (!s->nch || s->nch > MAXCH) goto out;
        for (int ch = 0; ch < s->nch; ch++) {
            if (8 + (u64)tab + (u64)ch * 4 + 4 > size) goto out;
            u32 ci = rd32(s, w + tab + 4 * ch);
            if (8 + (u64)ci + 8 > size) goto out;
            s->choff[ch] = data + 8 + rd32(s, w + ci);
            if (enc == 2) {
                u32 ai = rd32(s, w + ci + 4);
                if (8 + (u64)ai + 32 > size) goto out;
                load_coefs(s, ch, w + ai);
            }
        }
    } else {
        s->rate = rd32(s, w + 4);
        s->loop_start = rd32(s, w + 8);
        s->total = rd32(s, w + 12);
        s->nch = rd32(s, w + 0x14);
        if (!s->nch || s->nch > MAXCH) goto out;
        u32 anchor = 0x14; /* relative to w */
        for (int ch = 0; ch < s->nch; ch++) {
            if (8 + anchor + 4 + 8 * ch + 8 > size) goto out;
            u64 ci = (u64)anchor + rd32(s, w + anchor + 4 + 8 * ch + 4);
            if (8 + ci + 16 > size) goto out;
            s->choff[ch] = data + 8 + rd32(s, w + ci + 4);
            u64 ai = rd32(s, w + ci + 12);
            if (enc == 2 && ai != 0xFFFFFFFF) {
                if (8 + ci + ai + 32 > size) goto out;
                load_coefs(s, ch, w + ci + ai);
            }
        }
    }

    s->codec = enc == 0 ? CO_PCM8 : enc == 1 ? CO_PCM16 : enc == 2 ? CO_ADPCM : -1;
    ok = s->codec >= 0 && s->rate > 0;
out:
    free(b);
    return ok;
}

static bool open_bns(snd_t *s, u64 base)
{
    s->fmt = "BNS";
    u8 *h = grab(s, base, 0x20);
    if (!h) return false;
    u32 hs = be16(h + 0x0C), n = be16(h + 0x0E);
    free(h);
    if (hs < 0x10 || hs > 0x100 || n > 8) return false;
    h = grab(s, base, hs);
    if (!h) return false;

    u64 info = 0;
    u64 data = 0;
    for (u32 i = 0; i < n && 0x10 + i * 8 + 8 <= hs; i++) {
        u32 off = be32(h + 0x10 + i * 8);
        u8 *m = grab(s, base + off, 4);
        if (m && !memcmp(m, "INFO", 4)) info = base + off + 8;
        if (m && !memcmp(m, "DATA", 4)) data = base + off + 8;
        free(m);
    }
    free(h);
    if (!info || !data) return false;

    u32 blen = 0x200 > s->f.size - info ? (u32)(s->f.size - info) : 0x200;
    u8 *b = grab(s, info, blen);
    if (!b || blen < 0x14 || b[0] != 0) {
        free(b);
        return false;
    }

    bool ok = false;
    s->loop = b[1] != 0;
    s->nch = b[2];
    s->rate = be16(b + 4);
    s->loop_start = be32(b + 8);
    s->total = be32(b + 0x0C);
    u32 list = be32(b + 0x10);
    if (!s->nch || s->nch > 2 || (u64)list + 4 * (u64)s->nch > blen) goto out;

    for (int ch = 0; ch < s->nch; ch++) {
        u32 ci = be32(b + list + 4 * ch);
        if ((u64)ci + 8 > blen) goto out;
        s->choff[ch] = data + be32(b + ci);
        u32 co = be32(b + ci + 4);
        if ((u64)co + 32 > blen) goto out;
        load_coefs(s, ch, b + co);
    }

    s->codec = CO_ADPCM;
    ok = s->rate > 0;
out:
    free(b);
    return ok;
}

static bool open_dsp(snd_t *s)
{
    s->fmt = "DSP";
    u8 *h = grab(s, 0, 0x60);
    if (!h) return false;
    u32 samples = be32(h), rate = be32(h + 8);
    if (!samples || !rate || rate > 96000 || be16(h + 0x0E) != 0) {
        free(h);
        return false;
    }

    int declared = be16(h + 0x4A);
    u32 fpb = be16(h + 0x4C);
    s->nch = 1;
    s->rate = rate;
    s->total = samples;
    s->loop = be16(h + 0x0C) != 0;
    s->loop_start = nibbles_to_samples(be32(h + 0x10));
    s->codec = CO_ADPCM;
    load_coefs(s, 0, h + 0x1C);
    free(h);

    if (declared > 1 && declared <= MAXCH && fpb) { /* interleaved multi-channel DSP */
        for (int ch = 1; ch < declared; ch++) {
            u8 *x = grab(s, ch * 0x60, 0x60);
            if (!x || be32(x) != samples || be32(x + 8) != rate) {
                free(x);
                return false;
            }
            load_coefs(s, ch, x + 0x1C);
            free(x);
        }
        s->nch = declared;
        s->layout = L_INTERLEAVED;
        s->data = 0x60 * declared;
        s->bs = fpb * 8;
        s->spb = fpb * 14;
        s->nblocks = (samples + s->spb - 1) / s->spb;
        s->last_samples = samples - (s->nblocks - 1) * s->spb;
        s->last_used = adpcm_bytes(s->last_samples);
        s->last_pad = s->bs;
        return s->bs <= MAX_BLOCK;
    }

    s->choff[0] = 0x60;
    return true;
}

/* Monster Games .sfx (Excite Truck / Excitebots), after nintoolbox's lib-sfx.c: no magic; a 0x80 header
 * of mixed byte order (little endian payload size, header size 0x80, rate at 0x10, byte rate rate * 2
 * at 0x14; big endian nibble count at 0x34 and DSP coefficients at 0x3C) over one mono DSP-ADPCM stream. */
bool audio_sfx_header(const u8 *h, u32 n, u64 size)
{
    if (n < 0x5C || size <= 0x80) return false;
    u32 ds = h[0] | h[1] << 8 | h[2] << 16 | (u32)h[3] << 24, hs = h[4] | h[5] << 8 | h[6] << 16 | (u32)h[7] << 24;
    u32 rate = h[0x10] | h[0x11] << 8 | h[0x12] << 16 | (u32)h[0x13] << 24;
    u32 br = h[0x14] | h[0x15] << 8 | h[0x16] << 16 | (u32)h[0x17] << 24, nib = be32(h + 0x34);
    return hs == 0x80 && (u64)ds + 0x80 == size && rate && rate <= 48000 && br == rate * 2 && nib >= ds &&
           nib <= (u64)ds * 2 + 16;
}

static bool open_sfx(snd_t *s, const u8 *h, u32 hlen)
{
    s->fmt = "Monster Games SFX";
    if (!audio_sfx_header(h, hlen, s->f.size)) return false;
    s->nch = 1;
    s->rate = h[0x10] | h[0x11] << 8 | h[0x12] << 16 | (u32)h[0x13] << 24;
    s->total = nibbles_to_samples(be32(h + 0x34));
    u32 max = (u32)((s->f.size - 0x80) / 8 * 14);
    if (s->total > max) s->total = max;
    s->codec = CO_ADPCM;
    load_coefs(s, 0, h + 0x3C);
    s->choff[0] = 0x80;
    return s->total > 0;
}

static bool open_ast(snd_t *s, const u8 *h)
{
    s->fmt = "AST";
    int fmt = be16(h + 8);
    if (be16(h + 0x0A) != 16 || (fmt != 0 && fmt != 1)) return false;
    s->codec = fmt == 0 ? CO_AFC : CO_PCM16;
    s->nch = be16(h + 0x0C);
    s->rate = be32(h + 0x10);
    s->total = be32(h + 0x14);
    s->loop_start = be32(h + 0x18);
    s->loop = be16(h + 0x0E) == 0xFFFF;
    if (!s->nch || s->nch > MAXCH || !s->rate) return false;

    s->layout = L_AST;
    u32 cap = 64, n = 0, first = 0;
    s->ast_off = malloc(cap * sizeof(u64));
    s->ast_size = malloc(cap * sizeof(u32));
    s->ast_first = malloc(cap * sizeof(u32));

    u64 pos = 0x40;
    u8 *bh = memalign(32, 32);
    while (bh && s->ast_off && s->ast_size && s->ast_first && pos + 0x20 <= s->f.size && first < s->total) {
        if (!read_at(&s->f, pos, bh, 8) || memcmp(bh, "BLCK", 4)) break;
        u32 sz = be32(bh + 4);
        if (!sz || sz > MAX_BLOCK) break;
        if (n == cap) {
            cap *= 2;
            void *a = realloc(s->ast_off, cap * sizeof(u64)), *b = realloc(s->ast_size, cap * sizeof(u32)),
                 *c = realloc(s->ast_first, cap * sizeof(u32));
            if (a) s->ast_off = a;
            if (b) s->ast_size = b;
            if (c) s->ast_first = c;
            if (!a || !b || !c) break;
        }
        s->ast_off[n] = pos + 0x20;
        s->ast_size[n] = sz;
        s->ast_first[n] = first;
        first += s->codec == CO_AFC ? sz / 9 * 16 : sz / 2;
        n++;
        pos += 0x20 + (u64)sz * s->nch;
    }

    free(bh);
    s->nblocks = n;
    return n > 0;
}

/* HAL Laboratory .hps (Super Smash Bros. Melee, Kirby Air Ride), after nintoolbox's hps.inc: " HALPST\0",
 * rate at 8 and channel count at 0xC, then 0x38 bytes of DSP channel info per channel at 0x10 (a DSP header
 * from its 0x0C: loop / format, start / end / current nibble address, coefficients, gain, ps, history).
 * Blocks start at 0x80: {u32 size, u32 last nibble, u32 next block, per-channel state} padded to 0x20, then
 * the payload split evenly between the channels. The last block's "next" pointing back is the loop. */
static bool open_hps(snd_t *s, const u8 *h, u32 hlen)
{
    s->fmt = "HPS";
    if (hlen < 0x80) return false;
    s->rate = be32(h + 8);
    s->nch = be32(h + 12);
    if (!s->nch || s->nch > 2 || s->rate < 4000 || s->rate > 96000) return false;
    for (int ch = 0; ch < s->nch; ch++) {
        const u8 *ci = h + 0x10 + 0x38 * ch;
        load_coefs(s, ch, ci + 0x10);
        s->h1[ch] = (s16)be16(ci + 0x34);
        s->h2[ch] = (s16)be16(ci + 0x36);
    }
    u32 sa = be32(h + 0x14), ea = be32(h + 0x18);
    if (ea < sa) return false;
    s->total = nibbles_to_samples(ea - sa + 1);
    s->codec = CO_ADPCM;
    s->layout = L_AST;

    u32 cap = 64, n = 0, first = 0;
    s->ast_off = malloc(cap * sizeof(u64));
    s->ast_size = malloc(cap * sizeof(u32));
    s->ast_first = malloc(cap * sizeof(u32));
    u8 *bh = memalign(32, 32);
    u64 pos = 0x80;
    s64 loop_at = -1;
    while (bh && s->ast_off && s->ast_size && s->ast_first && pos + 0x20 <= s->f.size && first < s->total) {
        if (!read_at(&s->f, pos, bh, 12)) break;
        u32 bs = be32(bh), next = be32(bh + 8), per = bs / s->nch;
        if (!bs || per * s->nch != bs || per > MAX_BLOCK || pos + 0x20 + bs > s->f.size) break;
        if (n == cap) {
            cap *= 2;
            void *a = realloc(s->ast_off, cap * sizeof(u64)), *b = realloc(s->ast_size, cap * sizeof(u32)),
                 *c = realloc(s->ast_first, cap * sizeof(u32));
            if (a) s->ast_off = a;
            if (b) s->ast_size = b;
            if (c) s->ast_first = c;
            if (!a || !b || !c) break;
        }
        s->ast_off[n] = pos + 0x20;
        s->ast_size[n] = per;
        s->ast_first[n] = first;
        first += nibbles_to_samples(per * 2);
        n++;
        if (next <= pos) {
            if (next >= 0x80) loop_at = next;
            break;
        }
        if (next + 0x20 > s->f.size) break;
        pos = next;
    }
    free(bh);
    s->nblocks = n;
    if (first < s->total) s->total = first;
    if (loop_at >= 0)
        for (u32 i = 0; i < n; i++)
            if (s->ast_off[i] == (u64)loop_at + 0x20) {
                s->loop = true;
                s->loop_start = s->ast_first[i];
                break;
            }
    return n > 0;
}

static bool open_btsnd(snd_t *s)
{
    s->fmt = "BTSND";
    if (s->f.size <= 8) return false;
    u8 *h = grab(s, 0, 8);
    if (!h) return false;
    s->loop_start = be32(h + 4);
    free(h);
    s->codec = CO_PCM16_IL;
    s->nch = 2;
    s->rate = 48000;
    s->total = (u32)((s->f.size - 8) / 4);
    s->loop = s->loop_start > 0 && s->loop_start < s->total;
    s->choff[0] = 8;
    return true;
}

static void snd_close(snd_t *s)
{
    vfs_close(&s->f);
    free(s->ast_off);
    free(s->ast_size);
    free(s->ast_first);
    memset(s, 0, sizeof(*s));
}

/* Detects the format from the first bytes (and the name for DSP / BTSND). */
static bool snd_open(snd_t *s, const char *path)
{
    memset(s, 0, sizeof(*s));
    if (!vfs_open_read(&s->f, path)) return false;
    if (s->f.size < 0x20) {
        vfs_close(&s->f);
        return false;
    }

    u32 hlen = s->f.size < 0x100 ? (u32)s->f.size : 0x100;
    u8 *h = grab(s, 0, hlen);
    bool ok = false;
    if (!h) goto done;
    if (!memcmp(h, "RSTM", 4))
        ok = open_stm(s, h, hlen, false);
    else if (!memcmp(h, "CSTM", 4) || !memcmp(h, "FSTM", 4))
        ok = open_stm(s, h, hlen, true);
    else if (!memcmp(h, "RWAV", 4) || !memcmp(h, "CWAV", 4) || !memcmp(h, "FWAV", 4)) {
        s->layout = L_PLANAR;
        ok = open_wav(s, h, hlen);
    } else if (!memcmp(h, "STRM", 4))
        ok = open_ast(s, h);
    else if (!memcmp(h, " HALPST\0", 8))
        ok = open_hps(s, h, hlen);
    else if (!memcmp(h, "BNS ", 4)) {
        s->layout = L_PLANAR;
        ok = open_bns(s, 0);
    } else if (!memcmp(h, "IMD5", 4) && hlen >= 0x24 && !memcmp(h + 0x20, "BNS ", 4)) {
        s->layout = L_PLANAR;
        ok = open_bns(s, 0x20);
    } else if (arc_name_has_ext(path, ".dsp")) {
        s->layout = L_PLANAR;
        ok = open_dsp(s);
    } else if (arc_name_has_ext(path, ".sfx") && audio_sfx_header(h, hlen, s->f.size)) {
        s->layout = L_PLANAR;
        ok = open_sfx(s, h, hlen);
    } else if (arc_name_has_ext(path, ".btsnd")) {
        s->layout = L_PLANAR;
        ok = open_btsnd(s);
    }
done:
    free(h);

    if (ok && s->layout == L_PLANAR) {
        u32 per = s->codec == CO_ADPCM      ? PLANAR_BYTES / 8 * 14
                  : s->codec == CO_PCM8     ? PLANAR_BYTES
                  : s->codec == CO_PCM16_IL ? PLANAR_BYTES / 4
                                            : PLANAR_BYTES / 2;
        s->spb = per;
        s->nblocks = (s->total + per - 1) / per;
    }

    if (ok && (!s->total || !s->nblocks || s->rate <= 0 || s->rate > 96000)) ok = false;
    if (ok && s->loop_start >= s->total) s->loop = false;
    if (!ok) snd_close(s);
    return ok;
}

/* ---------------------------------------------------------------- decoding */

static u32 block_first(const snd_t *s, u32 b)
{
    return s->layout == L_AST ? s->ast_first[b] : b * s->spb;
}

static u32 block_samples(const snd_t *s, u32 b)
{
    u32 n;
    if (s->layout == L_INTERLEAVED)
        n = b + 1 == s->nblocks ? s->last_samples : s->spb;
    else if (s->layout == L_AST)
        n = s->codec == CO_AFC     ? s->ast_size[b] / 9 * 16
            : s->codec == CO_ADPCM ? nibbles_to_samples(s->ast_size[b] * 2)
                                   : s->ast_size[b] / 2;
    else
        n = s->spb;
    u32 first = block_first(s, b);
    if (first >= s->total) return 0;
    return n > s->total - first ? s->total - first : n;
}

static void block_chan(const snd_t *s, u32 b, int ch, u64 *off, u32 *len)
{
    u32 n = block_samples(s, b);
    switch (s->layout) {
    case L_INTERLEAVED: {
        bool last = b + 1 == s->nblocks;
        *off = s->data + (u64)b * s->bs * s->nch + (u64)ch * (last ? s->last_pad : s->bs);
        *len = last ? s->last_used : s->bs;
        break;
    }
    case L_AST:
        *off = s->ast_off[b] + (u64)ch * s->ast_size[b];
        *len = s->ast_size[b];
        break;
    default:
        if (s->codec == CO_PCM16_IL) {
            *off = s->choff[0] + (u64)b * PLANAR_BYTES;
            *len = n * 4;
            break;
        }
        *off = s->choff[ch] + (u64)b * PLANAR_BYTES;
        *len = s->codec == CO_ADPCM ? adpcm_bytes(n) : s->codec == CO_PCM8 ? n : n * 2;
        break;
    }
    if (*off + *len > s->f.size) *len = *off < s->f.size ? (u32)(s->f.size - *off) : 0;
}

static inline s16 clamp16(s32 v)
{
    return v > 32767 ? 32767 : v < -32768 ? -32768 : (s16)v;
}

static void dec_adpcm(snd_t *s, int ch, const u8 *in, u32 len, s16 *out, u32 n)
{
    s32 h1 = s->h1[ch], h2 = s->h2[ch];
    u32 k = 0;
    for (u32 fo = 0; fo + 1 < len && k < n; fo += 8) {
        u8 ps = in[fo];
        s32 scale = 1 << (ps & 15);
        s32 c1 = s->coef[ch][(ps >> 4) * 2 & 15], c2 = s->coef[ch][((ps >> 4) * 2 + 1) & 15];
        for (int i = 0; i < 14 && k < n; i++) {
            u32 bi = fo + 1 + i / 2;
            if (bi >= len) break;
            s32 nib = i & 1 ? in[bi] & 15 : in[bi] >> 4;
            if (nib >= 8) nib -= 16;
            /* rounding as the DSP hardware does it */
            s32 v = nib * scale * 2048 + 1024 + c1 * h1 + c2 * h2;
            s16 smp = clamp16(v >> 11);
            h2 = h1;
            h1 = smp;
            out[k++] = smp;
        }
    }
    while (k < n)
        out[k++] = 0;
    s->h1[ch] = h1;
    s->h2[ch] = h2;
}

static const s16 AFC_COEF[2][16] = {
    {0, 2048, 0, 1024, 4096, 3584, 3072, 4608, 4200, 4800, 5120, 2048, 1024, -1024, -1024, -2048},
    {0, 0, 2048, 1024, -2048, -1536, -1024, -2560, -2248, -2300, -3072, -2048, -1024, 1024, 0, 0},
};

static void dec_afc(snd_t *s, int ch, const u8 *in, u32 len, s16 *out, u32 n)
{
    s32 h1 = s->h1[ch], h2 = s->h2[ch];
    u32 k = 0;
    for (u32 fo = 0; fo + 9 <= len && k < n; fo += 9) {
        s32 scale = 1 << (in[fo] >> 4);
        int idx = in[fo] & 15;
        for (int i = 0; i < 16 && k < n; i++) {
            s32 nib = i & 1 ? in[fo + 1 + i / 2] & 15 : in[fo + 1 + i / 2] >> 4;
            if (nib >= 8) nib -= 16;
            s32 v = ((h1 * AFC_COEF[0][idx] + h2 * AFC_COEF[1][idx]) >> 11) + nib * scale;
            s16 smp = clamp16(v);
            h2 = h1;
            h1 = smp;
            out[k++] = smp;
        }
    }
    while (k < n)
        out[k++] = 0;
    s->h1[ch] = h1;
    s->h2[ch] = h2;
}

/* Decodes block `b` into planar[ch][0..n). Returns n. */
static u32 decode_block(snd_t *s, u32 b, u8 *raw, s16 *planar[3], int chans[2])
{
    u32 n = block_samples(s, b);
    if (!n) return 0;

    if (s->codec == CO_PCM16_IL) {
        u64 off;
        u32 len;
        block_chan(s, b, 0, &off, &len);
        if (!len || !read_at(&s->f, off, raw, len)) return 0;
        u32 avail = len / 4;
        if (avail > n) avail = n;
        for (u32 i = 0; i < avail; i++) {
            planar[0][i] = (s16)be16(raw + i * 4);
            planar[1][i] = (s16)be16(raw + i * 4 + 2);
        }
        return avail;
    }

    /* ADPCM history runs through every channel, even ones not heard. */
    for (int ch = 0; ch < s->nch; ch++) {
        bool heard = ch == chans[0] || ch == chans[1];
        if (!heard && s->codec != CO_ADPCM && s->codec != CO_AFC) continue;
        u64 off;
        u32 len;
        block_chan(s, b, ch, &off, &len);
        s16 *dst = heard ? planar[ch == chans[0] ? 0 : 1] : planar[2];
        if (!len || len > MAX_BLOCK || !read_at(&s->f, off, raw, len)) {
            memset(dst, 0, n * 2);
            continue;
        }
        switch (s->codec) {
        case CO_ADPCM:
            dec_adpcm(s, ch, raw, len, dst, n);
            break;
        case CO_AFC:
            dec_afc(s, ch, raw, len, dst, n);
            break;
        case CO_PCM8:
            for (u32 i = 0; i < n; i++)
                dst[i] = i < len ? (s16)((s8)raw[i] << 8) : 0;
            break;
        default:
            for (u32 i = 0; i < n; i++)
                dst[i] = i * 2 + 1 < len ? (s16)rd16(s, raw + i * 2) : 0;
            break;
        }
        if (ch == chans[0] && chans[1] == chans[0]) memcpy(planar[1], dst, n * 2);
    }

    return n;
}

/* ---------------------------------------------------------------- player */

static void fmt_time(char *o, size_t n, u32 samples, int rate)
{
    u32 t = rate ? samples / (u32)rate : 0;
    snprintf(o, n, "%u:%02u", (unsigned)(t / 60), (unsigned)(t % 60));
}

static void draw(const snd_t *s, const char *name, u32 played, bool paused, bool loop, int pair, bool full)
{
    int cols = ui_cols(), rows = ui_rows();

    /* later redraws overwrite in place: clearing makes the screen flicker */
    if (full) ui_clear();
    ui_bg(C_BLUE);
    ui_color(C_WHITE, true);
    ui_field(0, 0, cols - 1, " AUDIO  %s", name);
    ui_reset();
    ui_color(C_WHITE, false);
    ui_fill(1, 0, cols - 1, '-');
    ui_color(C_WHITE, true);

    const char *codec = s->codec == CO_ADPCM  ? "DSP-ADPCM"
                        : s->codec == CO_AFC  ? "AFC ADPCM"
                        : s->codec == CO_PCM8 ? "PCM8"
                                              : "PCM16";
    ui_field(3, 2, cols - 4, "Format:    %s (%s)", s->fmt, codec);
    ui_field(4, 2, cols - 4, "Channels:  %d   Sample rate: %d Hz", s->nch, s->rate);
    if (s->nch > 2)
        ui_field(5, 2, cols - 4, "Playing:   channels %d + %d", pair * 2 + 1,
                 pair * 2 + 2 <= s->nch ? pair * 2 + 2 : pair * 2 + 1);

    char t1[16], t2[16], t3[16];
    fmt_time(t1, sizeof(t1), played, s->rate);
    fmt_time(t2, sizeof(t2), s->total, s->rate);
    fmt_time(t3, sizeof(t3), s->loop_start, s->rate);
    ui_field(7, 2, cols - 4, "%s  %s / %s   %s", paused ? "PAUSED " : "PLAYING", t1, t2,
             s->loop ? (loop ? "" : "(loop off)")
             : loop  ? "(looping)"
                     : "");
    if (s->loop) ui_field(8, 2, cols - 4, "Loops back to %s", t3);

    int pct = s->total ? (int)((u64)(played % (s->total + 1)) * 100 / s->total) : 0;
    ui_bar(10, 2, cols - 6, pct, C_GREEN);

    ui_color(C_CYAN, true);
    ui_field(rows - 2, 1, cols - 2, "A Pause  B Stop  1 Loop%s", s->nch > 2 ? "  +/- Channels" : "");
    ui_reset();
}

/* ---------------------------------------------------------------- output to ASND
 *
 * The Wii mixes at 48 kHz, and ASND's own rate conversion is crude enough to be heard (a 44.1 kHz
 * PCM tone came out about 20 - 35 dB above its noise). So everything is converted to 48 kHz here,
 * with a 32-tap Kaiser-windowed sinc filter (256 phases, interpolated), and the voice plays at
 * exactly 48 kHz, which ASND copies through untouched.
 *
 * OQ_BUFS buffers of OUT_FRAMES stereo frames in a ring. The first starts the voice; after that
 * ASND calls oq_cb from its interrupt whenever the voice has no second buffer queued, and oq_cb
 * hands it the next filled one. With a callback set the voice never stops on its own, so running
 * dry for a moment only leaves a gap. The voice plays buffer queued - 1 or queued - 2, so a
 * buffer is written only once ASND is at least two past it. */
#define OQ_BUFS   8
#define OUT_RATE  48000
#define RS_TAPS   32
#define RS_HALF   (RS_TAPS / 2)
#define RS_PHASES 256
#define RS_INCAP  (OUT_FRAMES + RS_TAPS * 2)

static struct {
    s16 *buf[OQ_BUFS];
    s32 voice;
    volatile u32 filled, queued; /* buffers filled by the player / handed to ASND */
    /* callbacks since the last hand-off that had nothing to hand over */
    volatile u32 idle;
    bool started;
    int drain;      /* 0 playing, 1 tail flushed, 2 silence queued behind it */
    u32 rate, part; /* source rate; frames already in the buffer being filled */
    /* resampler */
    float *coef;          /* (RS_PHASES + 1) x RS_TAPS */
    s16 *in;              /* source frames, stereo */
    u32 in_n, ipos, fpos; /* frames in `in`; read position, 32.32 fixed point */
    u32 step_i, step_f;
} oq;

static void oq_cb(s32 voice)
{
    if (oq.queued < oq.filled && ASND_AddVoice(voice, oq.buf[oq.queued % OQ_BUFS], OUT_FRAMES * 4) == SND_OK) {
        oq.queued++;
        oq.idle = 0;
    } else
        oq.idle++;
}

static double bessel_i0(double x)
{
    double sum = 1, term = 1;
    for (int k = 1; k < 40; k++) {
        term *= (x / (2 * k)) * (x / (2 * k));
        sum += term;
        if (term < 1e-12 * sum) break;
    }
    return sum;
}

static bool rs_init(u32 rate)
{
    oq.in = malloc(RS_INCAP * 4);
    if (!oq.in) return false;
    memset(oq.in, 0, (RS_HALF - 1) * 4); /* silence before the first sample */
    oq.in_n = oq.ipos = RS_HALF - 1;
    u64 step = ((u64)rate << 32) / OUT_RATE;
    oq.step_i = (u32)(step >> 32);
    oq.step_f = (u32)step;
    if (rate == OUT_RATE) return true; /* copied straight through */

    oq.coef = malloc((RS_PHASES + 1) * RS_TAPS * sizeof(float));
    if (!oq.coef) return false;
    /* cut-off as a fraction of the source's Nyquist frequency: below the lower of the two rates */
    double fc = 0.91 * (rate > OUT_RATE ? (double)OUT_RATE / rate : 1.0), beta = 8.0, ib = bessel_i0(beta);
    for (int p = 0; p <= RS_PHASES; p++) {
        float *c = oq.coef + p * RS_TAPS;
        double sum = 0, frac = (double)p / RS_PHASES;
        for (int k = 0; k < RS_TAPS; k++) {
            double x = (k - (RS_HALF - 1)) - frac, r = x / RS_HALF;
            double w = r * r < 1 ? bessel_i0(beta * sqrt(1 - r * r)) / ib : 0;
            double y = M_PI * fc * x, h = x == 0 ? fc : fc * sin(y) / y;
            c[k] = (float)(h * w);
            sum += c[k];
        }
        for (int k = 0; k < RS_TAPS; k++)
            c[k] = (float)(c[k] / sum);
    }
    return true;
}

static bool oq_open(u32 rate)
{
    memset(&oq, 0, sizeof(oq));
    oq.rate = rate ? rate : OUT_RATE;
    for (int i = 0; i < OQ_BUFS; i++)
        if (!(oq.buf[i] = memalign(32, OUT_FRAMES * 4))) return false;
    if (!rs_init(oq.rate)) return false;
    sfx_asnd_acquire(); /* shared with the interface sounds */
    oq.voice = ASND_GetFirstUnusedVoice();
    return true;
}

static void oq_close(void)
{
    if (oq.started) ASND_StopVoice(oq.voice);
    for (int i = 0; i < OQ_BUFS; i++)
        free(oq.buf[i]);
    free(oq.coef);
    free(oq.in);
    memset(&oq, 0, sizeof(oq));
}

/* Room for one more output buffer. */
static bool oq_space(void)
{
    return oq.filled + 3 < oq.queued + OQ_BUFS;
}

/* Most source frames one oq_write may take: they never make more than one buffer's worth. */
static u32 oq_chunk(void)
{
    u64 n = (u64)(OUT_FRAMES - 2) * oq.rate / OUT_RATE;
    return n > OUT_FRAMES ? OUT_FRAMES : n ? (u32)n : 1;
}

/* The player's volume, kept from one file to the next: 0 to VOL_STEPS. */
#define VOL_STEPS 16
static int oq_vol = VOL_STEPS;
#define OQ_LEVEL (oq_vol * 255 / VOL_STEPS)

static void oq_volume(int step)
{
    oq_vol += step;
    oq_vol = oq_vol < 0 ? 0 : oq_vol > VOL_STEPS ? VOL_STEPS : oq_vol;
    if (oq.started) ASND_ChangeVolumeVoice(oq.voice, OQ_LEVEL, OQ_LEVEL);
}

static void oq_flush_buffer(void)
{
    s16 *b = oq.buf[oq.filled % OQ_BUFS];
    if (oq.part < OUT_FRAMES) memset((u8 *)b + oq.part * 4, 0, (OUT_FRAMES - oq.part) * 4);
    DCFlushRange(b, OUT_FRAMES * 4);
    u32 level;
    _CPU_ISR_Disable(level);
    oq.filled++;
    if (!oq.started) {
        ASND_SetVoice(oq.voice, VOICE_STEREO_16BIT, OUT_RATE, 0, b, OUT_FRAMES * 4, OQ_LEVEL, OQ_LEVEL, oq_cb);
        oq.queued = oq.filled;
        oq.started = true;
    }
    _CPU_ISR_Restore(level);
    oq.part = 0;
}

static inline s16 clip16(float v)
{
    v += v < 0 ? -0.5f : 0.5f;
    return v > 32767.f ? 32767 : v < -32768.f ? -32768 : (s16)v;
}

static void oq_out(s16 l, s16 r)
{
    s16 *d = oq.buf[oq.filled % OQ_BUFS] + oq.part * 2;
    d[0] = l;
    d[1] = r;
    if (++oq.part == OUT_FRAMES) oq_flush_buffer();
}

/* Queues n (at most oq_chunk()) stereo frames at the source rate; src NULL means silence.
 * Check oq_space() first. */
static void oq_write(const s16 *src, u32 n)
{
    if (src)
        memcpy(oq.in + oq.in_n * 2, src, n * 4);
    else
        memset(oq.in + oq.in_n * 2, 0, n * 4);
    oq.in_n += n;

    if (!oq.coef) { /* 48 kHz already */
        for (; oq.ipos < oq.in_n; oq.ipos++)
            oq_out(oq.in[oq.ipos * 2], oq.in[oq.ipos * 2 + 1]);
    } else {
        float c[RS_TAPS];
        while (oq.ipos + RS_HALF < oq.in_n) {
            u32 ph = oq.fpos >> 24; /* 256 phases */
            float f = (float)(oq.fpos & 0xFFFFFF) * (1.0f / 16777216.0f);
            const float *c0 = oq.coef + ph * RS_TAPS, *c1 = c0 + RS_TAPS;
            for (int k = 0; k < RS_TAPS; k++)
                c[k] = c0[k] + f * (c1[k] - c0[k]);
            const s16 *x = oq.in + (oq.ipos - (RS_HALF - 1)) * 2;
            float l = 0, r = 0;
            for (int k = 0; k < RS_TAPS; k++) {
                l += c[k] * x[k * 2];
                r += c[k] * x[k * 2 + 1];
            }
            oq_out(clip16(l), clip16(r));
            u32 nf = oq.fpos + oq.step_f;
            oq.ipos += oq.step_i + (nf < oq.fpos);
            oq.fpos = nf;
        }
    }

    /* keep the frames the filter still needs */
    u32 keep_from = oq.ipos >= RS_HALF - 1 ? oq.ipos - (RS_HALF - 1) : 0;
    if (keep_from > oq.in_n) keep_from = oq.in_n;
    memmove(oq.in, oq.in + keep_from * 2, (oq.in_n - keep_from) * 4);
    oq.in_n -= keep_from;
    oq.ipos -= keep_from;
}

/* After the last frames: true once they have played. Flushes the filter and the last partial
 * buffer, then queues a buffer of silence: when ASND moves on to it, the real sound is done. */
static bool oq_drained(void)
{
    if (!oq.started && !oq.part && oq.in_n <= RS_HALF - 1) return true;
    if (oq.drain < 2 && !oq_space()) return false;
    if (oq.drain == 0) {
        oq_write(NULL, RS_HALF + 1);
        if (oq.part) oq_flush_buffer();
        oq.drain = 1;
        return false;
    }
    if (oq.drain == 1) {
        oq_flush_buffer(); /* part is 0: all silence */
        oq.drain = 2;
        return false;
    }
    return oq.queued == oq.filled && oq.idle > 0;
}

/* Throws away what is queued and starts the output over (after a seek). */
static void oq_reset(void)
{
    if (oq.started) ASND_StopVoice(oq.voice);
    u32 level;
    _CPU_ISR_Disable(level);
    oq.filled = oq.queued = oq.idle = 0;
    oq.started = false;
    oq.drain = 0;
    oq.part = 0;
    oq.in_n = oq.ipos = RS_HALF - 1;
    memset(oq.in, 0, (RS_HALF - 1) * 4);
    oq.fpos = 0;
    _CPU_ISR_Restore(level);
}

static void oq_pause(bool on)
{
    if (oq.started) ASND_PauseVoice(oq.voice, on);
}

/* Source frames already heard, roughly: everything before the buffer now playing. */
static u64 oq_played(u64 submitted)
{
    u64 q = oq.queued > 1 ? (u64)(oq.queued - 1) * OUT_FRAMES * oq.rate / OUT_RATE : 0;
    return q < submitted ? q : submitted;
}

static bool play(const char *path)
{
    snd_t s;
    if (!snd_open(&s, path)) return false;

    u8 *raw = memalign(32, MAX_BLOCK + 32);
    u32 maxn = 0;
    for (u32 b = 0; b < s.nblocks; b++) {
        u32 n = block_samples(&s, b);
        if (n > maxn) maxn = n;
        if (s.layout != L_AST) break; /* fixed size: the first block is the largest */
    }
    if (s.layout == L_INTERLEAVED && s.last_samples > maxn) maxn = s.last_samples;
    s16 *pl[3] = {malloc(maxn * 2 + 64), malloc(maxn * 2 + 64), malloc(maxn * 2 + 64)};
    s16 *fifo = malloc(FIFO_FRAMES * 4);
    if (!raw || !pl[0] || !pl[1] || !pl[2] || !fifo || maxn > FIFO_FRAMES - OUT_FRAMES || !oq_open(s.rate)) {
        oq_close();
        free(raw);
        free(pl[0]);
        free(pl[1]);
        free(pl[2]);
        free(fifo);
        snd_close(&s);
        ui_message("AUDIO", C_RED, "Not enough memory to play this file.");
        return true;
    }

    u32 block = 0, fifo_n = 0, skip = 0, decoded_to = 0, submitted = 0;
    bool loop = s.loop, paused = false, ended = false;
    int pair = 0, chans[2] = {0, s.nch > 1 ? 1 : 0};
    u32 loop_block = 0;
    s32 loop_h1[MAXCH], loop_h2[MAXCH], start_h1[MAXCH], start_h2[MAXCH];
    memcpy(start_h1, s.h1, sizeof(start_h1));
    memcpy(start_h2, s.h2, sizeof(start_h2));
    bool have_loop_state = false;
    if (s.loop)
        for (loop_block = 0; loop_block + 1 < s.nblocks && block_first(&s, loop_block + 1) <= s.loop_start;
             loop_block++)
            ;
    int frame = 0;
    bool drawn = false;
    const char *name = vfs_basename(path);

    for (;;) {
        /* keep the FIFO topped up */
        while (!ended && fifo_n < OUT_FRAMES * 2) {
            if (block >= s.nblocks || decoded_to >= s.total) {
                if (loop && have_loop_state) {
                    block = loop_block;
                    memcpy(s.h1, loop_h1, sizeof(loop_h1));
                    memcpy(s.h2, loop_h2, sizeof(loop_h2));
                    skip = s.loop_start - block_first(&s, block);
                    decoded_to = block_first(&s, block);
                    continue;
                }
                if (loop && !s.loop) { /* no loop point: repeat starts it over */
                    block = 0;
                    memcpy(s.h1, start_h1, sizeof(start_h1));
                    memcpy(s.h2, start_h2, sizeof(start_h2));
                    skip = 0;
                    decoded_to = 0;
                    continue;
                }
                ended = true;
                break;
            }

            if (s.loop && block == loop_block && !have_loop_state) {
                memcpy(loop_h1, s.h1, sizeof(loop_h1));
                memcpy(loop_h2, s.h2, sizeof(loop_h2));
                have_loop_state = true;
            }

            u32 n = decode_block(&s, block, raw, pl, chans);
            block++;
            decoded_to += n;
            for (u32 i = skip; i < n && fifo_n < FIFO_FRAMES; i++) {
                fifo[fifo_n * 2] = pl[0][i];
                fifo[fifo_n * 2 + 1] = pl[1][i];
                fifo_n++;
            }
            skip = skip > n ? skip - n : 0;
            if (!n) {
                ended = true;
                break;
            }
        }

        /* hand full buffers to ASND */
        u32 chunk = oq_chunk();
        if (!paused && (fifo_n >= chunk || (ended && fifo_n)) && oq_space()) {
            u32 take = fifo_n < chunk ? fifo_n : chunk;
            oq_write(fifo, take);
            memmove(fifo, fifo + take * 2, (fifo_n - take) * 4);
            fifo_n -= take;
            submitted += take;
            continue; /* fill the next buffer straight away */
        }
        if (ended && !fifo_n && oq_drained()) break;

        u32 p = DetectInput(IN_DOWN);
        if (p & (WPAD_BUTTON_B | WPAD_BUTTON_HOME)) break;
        if (p & WPAD_BUTTON_A) {
            paused = !paused;
            oq_pause(paused);
        }
        if (p & WPAD_BUTTON_1) /* the loop on / off, or repeat for streams without one */
            loop = !loop;
        if ((p & (WPAD_BUTTON_PLUS | WPAD_BUTTON_MINUS)) && s.nch > 2) {
            int pairs = (s.nch + 1) / 2;
            pair = (pair + (p & WPAD_BUTTON_PLUS ? 1 : pairs - 1)) % pairs;
            chans[0] = pair * 2;
            chans[1] = pair * 2 + 1 < s.nch ? pair * 2 + 1 : pair * 2;
        }
        if (p || ++frame % 15 == 0) {
            u32 played = (u32)oq_played(submitted);
            if (s.loop && loop && played > s.total)
                played = s.loop_start + (played - s.total) % (s.total - s.loop_start ? s.total - s.loop_start : 1);
            else if (!s.loop && loop && s.total)
                played %= s.total;
            draw(&s, name, played > s.total ? s.total : played, paused, loop, pair, !drawn);
            drawn = true;
        }
#ifdef GMW_AUTOTEST
        /* test builds: a picture of the player after 5 s (a looping stream never ends by itself) */
        if (frame == 300) {
            FILE *lf = fopen("sd:/gmwtest.log", "a");
            if (lf) {
                fprintf(lf, "stream %s: %s ch %d rate %d total %u loop %d at %u blocks %u decoded %u\n", name, s.fmt,
                        s.nch, s.rate, (unsigned)s.total, (int)s.loop, (unsigned)s.loop_start, (unsigned)s.nblocks,
                        (unsigned)decoded_to);
                fclose(lf);
            }
            if (ui_test_dump()) break;
        }
#endif
    }

    oq_close();
    free(raw);
    free(pl[0]);
    free(pl[1]);
    free(pl[2]);
    free(fifo);
    snd_close(&s);
    return true;
}

/* ---------------------------------------------------------------- common formats */

/* An audio CD played as a CD player: its tracks in order, with the names from MusicBrainz / CD-TEXT. */
enum { CD_OFF, CD_ALL, CD_ONE };
typedef struct {
    int n, cur; /* tracks; the one playing (an index into file / number) */
    char root[16];
    const char *file[CDM_TRACKS];
    int number[CDM_TRACKS];
    const cdm_names *names;
    const char *label;
    int repeat; /* CD_OFF, CD_ALL, CD_ONE */
    bool shuffle;
    int order[CDM_TRACKS], pos; /* the play order, and where cur is in it */
} cdplay_t;

static int viz_mode; /* the visualizer (Up / Down), kept from file to file */

/* what playing one file ended with */
enum { PG_NONE = -1, PG_STOP, PG_END, PG_NEXT, PG_PREV };

static void draw_cd(const cdplay_t *cd, int top, int cols, int rows)
{
    const cdm_names *nm = cd->names;
    int num = cd->number[cd->cur];
    const char *title = num >= 1 && num <= CDM_TRACKS ? nm->title[num - 1] : "";
    const char *perf = num >= 1 && num <= CDM_TRACKS ? nm->performer[num - 1] : "";
    ui_field(top + 1, 2, cols - 4, "Track:     %d of %d%s%s", cd->cur + 1, cd->n, title[0] ? "  " : "", title);
    ui_field(top + 2, 2, cols - 4, "%s%s", perf[0] ? "Artist:    " : "", perf);
    ui_field(top + 3, 2, cols - 4, "Repeat:    %-3s   Shuffle: %-3s   Names: %s",
             cd->repeat == CD_ONE   ? "one"
             : cd->repeat == CD_ALL ? "all"
                                    : "off",
             cd->shuffle ? "on" : "off", nm->source[0] ? nm->source : "none");
    /* the track list, the playing one in the middle when it can be (unless a visualizer is there) */
    int first = top + 8, last = rows - 4, shown = last - first + 1;
    if (shown < 1 || viz_mode) return;
    int from = cd->cur - shown / 2;
    if (from > cd->n - shown) from = cd->n - shown;
    if (from < 0) from = 0;
    for (int r = 0; r < shown; r++) {
        int i = from + r;
        if (i >= cd->n) {
            ui_field(first + r, 2, cols - 4, "%s", "");
            continue;
        }
        int k = cd->number[i];
        const char *t = k >= 1 && k <= CDM_TRACKS && nm->title[k - 1][0] ? nm->title[k - 1] : cd->file[i];
        ui_color(i == cd->cur ? C_YELLOW : C_WHITE, true);
        ui_field(first + r, 2, cols - 4, "%s %2d  %s", i == cd->cur ? ">" : " ", k, t);
    }
    ui_color(C_WHITE, true);
}

static void draw_gen(const gen_info *in, const char *name, u64 played, bool paused, bool repeat, int pair, bool full,
                     const cdplay_t *cd)
{
    int cols = ui_cols(), rows = ui_rows();
    /* later redraws overwrite in place: clearing makes the screen flicker */
    if (full) ui_clear();
    ui_bg(C_BLUE);
    ui_color(C_WHITE, true);
    if (cd)
        ui_field(0, 0, cols - 1, " CD  %s", cd->label[0] ? cd->label : "Audio CD");
    else
        ui_field(0, 0, cols - 1, " AUDIO  %s", name);
    ui_reset();
    ui_color(C_WHITE, false);
    ui_fill(1, 0, cols - 1, '-');
    ui_color(C_WHITE, true);

    if (cd) {
        draw_cd(cd, 2, cols, rows);
    } else {
        ui_field(3, 2, cols - 4, "Format:    %s (%s%s%s)", in->format, in->codec, in->detail[0] ? ", " : "",
                 in->detail);
        ui_field(4, 2, cols - 4, "Channels:  %d   Sample rate: %d Hz", in->channels, in->rate);
    }
    if (in->channels > 2 && !cd)
        ui_field(5, 2, cols - 4, "Playing:   channels %d + %d", pair * 2 + 1,
                 pair * 2 + 2 <= in->channels ? pair * 2 + 2 : pair * 2 + 1);

    char t1[16], t2[16];
    fmt_time(t1, sizeof(t1), (u32)played, in->rate);
    if (in->total)
        fmt_time(t2, sizeof(t2), (u32)in->total, in->rate);
    else
        snprintf(t2, sizeof(t2), "--:--");
    ui_field(7, 2, cols - 4, "%s  %s / %s   Volume: %d%%   %s", paused ? "PAUSED " : "PLAYING", t1, t2,
             oq_vol * 100 / VOL_STEPS, repeat && !cd ? "(looping)" : "");

    if (in->total) {
        int pct = (int)(played * 100 / in->total);
        ui_bar(cd ? 8 : 10, 2, cols - 6, pct > 100 ? 100 : pct, C_GREEN);
    }

    ui_color(C_CYAN, true);
    ui_field(rows - 3, 1, cols - 2, "A Pause  B Stop  Left/Right Rewind/Forward  Up/Down Visualizer");
    if (cd) {
        ui_field(rows - 2, 1, cols - 2, "%s/%s Track  %s Repeat  %s Shuffle  %s+Up/Down Volume",
                 input_btn_name(WPAD_BUTTON_MINUS), input_btn_name(WPAD_BUTTON_PLUS), input_btn_name(WPAD_BUTTON_1),
                 input_btn_name(WPAD_BUTTON_2), input_btn_name(WPAD_BUTTON_1));
    } else {
        char keys[96];
        int k = snprintf(keys, sizeof(keys), "%s Loop  %s+Up/Down Volume", input_btn_name(WPAD_BUTTON_1),
                         input_btn_name(WPAD_BUTTON_1));
        if (k < 0) k = 0;
        if ((size_t)k >= sizeof(keys)) k = (int)sizeof(keys) - 1;
        if (in->channels > 2 && (size_t)k < sizeof(keys) - 1) {
            int n = snprintf(keys + k, sizeof(keys) - k, "  %s Channels", input_btn_name(WPAD_BUTTON_MINUS));
            if (n > 0) k = (size_t)n < sizeof(keys) - k ? k + n : (int)sizeof(keys) - 1;
        }
        if (viz_mode && (size_t)k < sizeof(keys) - 1) {
            int n = snprintf(keys + k, sizeof(keys) - k, "  %s Full screen", input_btn_name(WPAD_BUTTON_PLUS));
            if (n > 0) k = (size_t)n < sizeof(keys) - k ? k + n : (int)sizeof(keys) - 1;
        }
        if (viz_mode == VIZ_MILKDROP && (size_t)k < sizeof(keys) - 1)
            snprintf(keys + k, sizeof(keys) - k, "  %s Next preset", input_btn_name(WPAD_BUTTON_2));
        ui_field(rows - 2, 1, cols - 2, "%s", keys);
    }
    ui_reset();
    /* on its own line, so a MilkDrop preset's long name isn't cut off */
    ui_color(C_WHITE, false);
    ui_field(rows - 1, 1, cols - 2, "Visualizer: %s", viz_name(viz_mode));
    ui_reset();
}

static void cd_order(cdplay_t *cd);

static int play_gen_ex(const char *path, cdplay_t *cd)
{
    gen_t *g = gen_open(path);
    if (!g) return PG_NONE;
    int result = PG_STOP;
    const gen_info *in = gen_get_info(g);
    int nch = in->channels;
    s16 *dec = malloc(OUT_FRAMES * nch * 2);
    s16 *fifo = malloc(FIFO_FRAMES * 4);
    if (!dec || !fifo || !oq_open(in->rate)) {
        oq_close();
        free(dec);
        free(fifo);
        gen_close(g);
        ui_message("AUDIO", C_RED, "Not enough memory to play this file.");
        return PG_STOP;
    }
    u32 fifo_n = 0;
    u64 submitted = 0, decoded = 0, since_rewind = 0, pos_base = 0, last_seek = 0;
    int hold_steps = 0;
    bool can_seek = true;
    bool repeat = cd && cd->repeat == CD_ONE, paused = false, ended = false;
    int pair = 0, chans[2] = {0, nch > 1 ? 1 : 0}, frame = 0, vframe = 0;
    bool full = false; /* the visualizer on the whole screen, with no text */
    bool one = false;  /* 1 is down and hasn't changed the volume: releasing it toggles repeat */
    const char *name = vfs_basename(path);
    draw_gen(in, name, 0, false, repeat, pair, true, cd);
#ifdef GMW_AUTOTEST
    u64 t_start = gettime();
#endif

    for (;;) {
        while (!ended && fifo_n < OUT_FRAMES * 2) {
            u32 n = gen_read(g, dec, OUT_FRAMES);
            if (!n) {
                /* the end: start over when repeating (and the file played something at all) */
                if (repeat && since_rewind && gen_rewind(g)) {
                    since_rewind = 0;
                    continue;
                }
                ended = true;
                break;
            }

            for (u32 i = 0; i < n; i++) {
                fifo[fifo_n * 2] = dec[i * nch + chans[0]];
                fifo[fifo_n * 2 + 1] = dec[i * nch + chans[1]];
                fifo_n++;
            }
            decoded += n;
            since_rewind += n;
        }

        /* hand full buffers to ASND */
        u32 chunk = oq_chunk();
        if (!paused && (fifo_n >= chunk || (ended && fifo_n)) && oq_space()) {
            u32 take = fifo_n < chunk ? fifo_n : chunk;
            oq_write(fifo, take);
            viz_feed(fifo, take, submitted);
            memmove(fifo, fifo + take * 2, (fifo_n - take) * 4);
            fifo_n -= take;
            submitted += take;
            continue; /* fill the next buffer straight away */
        }
        if (ended && !fifo_n && oq_drained()) {
            result = PG_END;
            break;
        }

        u32 p = DetectInput(IN_DOWN);
        bool leave_full = full && (p & (WPAD_BUTTON_B | WPAD_BUTTON_PLUS)); /* B goes back, it doesn't stop */
        if (leave_full) p &= ~(WPAD_BUTTON_B | WPAD_BUTTON_PLUS);
        if (p & (WPAD_BUTTON_B | WPAD_BUTTON_HOME)) break;
        u32 held = INPUT_ButtonsHeld();
        if (p & WPAD_BUTTON_1) one = true;
        if ((held & WPAD_BUTTON_1) && (p & (WPAD_BUTTON_UP | WPAD_BUTTON_DOWN))) { /* 1 + Up / Down: volume */
            oq_volume(p & WPAD_BUTTON_UP ? 1 : -1);
            one = false;
            p = (p & ~(WPAD_BUTTON_UP | WPAD_BUTTON_DOWN | WPAD_BUTTON_1)) | 1; /* redraw */
        }
        bool tapped_one = one && !(held & WPAD_BUTTON_1);
        if (tapped_one) {
            one = false;
            p |= 1; /* redraw */
        }
        if (p & (WPAD_BUTTON_UP | WPAD_BUTTON_DOWN)) {
            viz_mode = (viz_mode + (p & WPAD_BUTTON_DOWN ? 1 : VIZ_MODES - 1)) % VIZ_MODES;
            if (full && !viz_mode)
                leave_full = true;
            else if (full)
                ui_wipe();
            else {
                u64 played = pos_base + oq_played(submitted);
                if (in->total) played %= in->total + 1;
                draw_gen(in, name, played, paused, repeat, pair, true, cd);
            }
        }
        if (leave_full) {
            full = false;
            ui_wipe(); /* the picture filled the margins the text screen never redraws */
            ptr_overlay(true);
            p |= 1; /* redraw */
            draw_gen(in, name, 0, paused, repeat, pair, true, cd);
        } else if (!full && !cd && viz_mode && (p & WPAD_BUTTON_PLUS)) {
            full = true;
            ptr_hide();
            ptr_overlay(false);
            ui_wipe();
        }
        if (cd && (p & WPAD_BUTTON_PLUS)) {
            result = PG_NEXT;
            break;
        }
        if (cd && (p & WPAD_BUTTON_MINUS)) {
            /* back to the start of this track, or (in its first 3 seconds) to the one before */
            u64 at = pos_base + oq_played(submitted);
            if (at < 3ull * in->rate || !gen_seek(g, 0)) {
                result = PG_PREV;
                break;
            }
            oq_reset();
            fifo_n = 0;
            submitted = 0;
            pos_base = 0;
            ended = false;
            since_rewind = 1;
            p |= 1; /* redraw */
        }

        if (p & WPAD_BUTTON_A) {
            paused = !paused;
            oq_pause(paused);
        }

        /* Fast-forward / rewind: LEFT and RIGHT jump 5 s, and held they keep scrubbing (3 s, then 10 s
         * a step), playing a short bit at each stop like a tape. */
        int dir = (held & WPAD_BUTTON_RIGHT) ? 1 : (held & WPAD_BUTTON_LEFT) ? -1 : 0;
        if (!dir) {
            if (hold_steps > 1) sfx_play(SFX_SLOWDOWN); /* TiVo mode: back to play after a scrub */
            hold_steps = 0;
        } else if (can_seek) {
            u64 now = ticks_to_millisecs(gettime());
            bool first = (p & (WPAD_BUTTON_LEFT | WPAD_BUTTON_RIGHT)) != 0;
            if (first || (hold_steps > 0 && now - last_seek >= 140) || (hold_steps == 0 && now - last_seek >= 400)) {
                last_seek = now;
                int secs = first ? 5 : hold_steps < 8 ? 3 : 10;
                hold_steps = first ? 1 : hold_steps + 1;
                /* TiVo mode: its fast-forward clicks, one higher each time the scrub picks up speed */
                if (hold_steps == 1)
                    sfx_play(SFX_SPEED1);
                else if (hold_steps == 2)
                    sfx_play(SFX_SPEED2);
                else if (hold_steps == 8)
                    sfx_play(SFX_SPEED3);
                else if (hold_steps == 20)
                    sfx_play(SFX_SPEED4);
                u64 cur = pos_base + oq_played(submitted);
                if (in->total) cur %= in->total + 1;
                s64 target = (s64)cur + (s64)dir * secs * in->rate;
                if (target < 0) target = 0;
                if (in->total && target >= (s64)in->total) target = in->total ? in->total - 1 : 0;
                if (gen_seek(g, (u64)target)) {
                    oq_reset();
                    fifo_n = 0;
                    submitted = 0;
                    pos_base = (u64)target;
                    ended = false;
                    since_rewind = 1;
                    p |= 1; /* redraw */
                } else if (!in->total && dir > 0) {
                    /* a seek past the end of an MP3 (its length isn't known) just fails: leave it */
                } else {
                    can_seek = false; /* this file can't seek (a module) */
                }
            }
        }
        if (tapped_one && cd) {
            cd->repeat = (cd->repeat + 1) % 3; /* off -> all -> one */
            repeat = cd->repeat == CD_ONE;
        } else if (tapped_one)
            repeat = !repeat;
        if ((p & WPAD_BUTTON_2) && cd) {
            cd->shuffle = !cd->shuffle;
            cd_order(cd);
        }
        if ((p & WPAD_BUTTON_2) && !cd && viz_mode == VIZ_MILKDROP) viz_next_preset();
        if ((p & WPAD_BUTTON_MINUS) && nch > 2 && !cd) {
            int pairs = (nch + 1) / 2;
            pair = (pair + 1) % pairs;
            chans[0] = pair * 2;
            chans[1] = pair * 2 + 1 < nch ? pair * 2 + 1 : pair * 2;
        }
        if (!full && (p || ++frame % 15 == 0)) {
            u64 played = pos_base + oq_played(submitted);
            if (in->total) played %= in->total + 1;
            draw_gen(in, name, played, paused, repeat, pair, false, cd);
        }
        if (viz_mode && (++vframe & 1)) { /* about 30 times a second */
            if (full)
                viz_draw_full(viz_mode, oq_played(submitted), in->rate);
            else
                viz_draw(viz_mode, cd ? 10 : 12, ui_rows() - 3, 2, ui_cols() - 2, oq_played(submitted), in->rate);
        }
    }
    if (full) ptr_overlay(true);
    (void)decoded;
#ifdef GMW_AUTOTEST
    {
        FILE *lf = fopen("sd:/gmwtest.log", "a");
        if (lf) {
            fprintf(lf, "audio %s: decoded %llu submitted %llu rate %u ms %llu\n", name, (unsigned long long)decoded,
                    (unsigned long long)submitted, (unsigned)in->rate,
                    (unsigned long long)diff_msec(t_start, gettime()));
            fclose(lf);
        }
    }
#endif

    oq_close();
    free(dec);
    free(fifo);
    gen_close(g);
    return result;
}

static bool play_gen(const char *path)
{
    bool ok = play_gen_ex(path, NULL) != PG_NONE;
    viz_free();
    return ok;
}

/* The play order: the disc's, or shuffled with the playing track first. */
static void cd_order(cdplay_t *cd)
{
    for (int i = 0; i < cd->n; i++)
        cd->order[i] = i;
    if (cd->shuffle) {
        u32 seed = (u32)gettime();
        for (int i = cd->n - 1; i > 0; i--) {
            seed = seed * 1103515245u + 12345u;
            int j = (int)((seed >> 8) % (u32)(i + 1)), t = cd->order[i];
            cd->order[i] = cd->order[j];
            cd->order[j] = t;
        }
        for (int i = 0; i < cd->n; i++)
            if (cd->order[i] == cd->cur) {
                cd->order[i] = cd->order[0];
                cd->order[0] = cd->cur;
                break;
            }
    }
    for (cd->pos = 0; cd->pos < cd->n && cd->order[cd->pos] != cd->cur; cd->pos++) {
    }
}

/* A track of an audio CD in a USB drive plays the disc from there on, as a CD player does. False if the file
 * isn't on an audio CD. */
static bool play_cd(const char *path)
{
    int dev = vfs_dev_of(path);
    archive_t *a = dev >= 0 ? arcfs_pin_archive(dev) : NULL;
    const cdm_names *names;
    const char *label;
    if (!a || !cdda_disc(a, &names, &label)) return false;
    const char *root = g_devs[dev].root, *base = vfs_basename(path);
    size_t rl = strlen(root);
    if (strncmp(path, root, rl) || strchr(path + rl, '/')) return false; /* only the disc's own tracks */
    cdplay_t *cd = calloc(1, sizeof(*cd));
    if (!cd) return false;
    snprintf(cd->root, sizeof(cd->root), "%s", root);
    cd->names = names;
    cd->label = label;
    cd->cur = -1;
    for (int i = 1; i < a->tree.count && cd->n < CDM_TRACKS; i++) {
        const tnode *t = &a->tree.n[i];
        if (t->parent != 0 || t->is_dir) continue;
        if (!strcmp(t->name, base)) cd->cur = cd->n;
        cd->file[cd->n] = t->name;
        cd->number[cd->n++] = (int)t->c;
    }
    if (cd->cur < 0) {
        free(cd);
        return false;
    }
    cd->repeat = CD_OFF;
    cd_order(cd);
    char full[VFS_PATH_MAX];
    for (;;) {
        snprintf(full, sizeof(full), "%s%s", cd->root, cd->file[cd->cur]);
        int r = play_gen_ex(full, cd);
        if (r == PG_NONE || r == PG_STOP) break;
        if (r == PG_PREV) {
            cd->pos = (cd->pos + cd->n - 1) % cd->n;
        } else if (++cd->pos >= cd->n) {
            cd->pos = 0;
            if (r == PG_END && cd->repeat == CD_OFF) break; /* the end of the disc */
            if (cd->shuffle) {                              /* round again, in a new order */
                cd_order(cd);                               /* (the one just played first: skip it) */
                cd->pos = cd->n > 1 ? 1 : 0;
            }
        }
        cd->cur = cd->order[cd->pos];
    }
    viz_free();
    free(cd);
    return true;
}


/* ---------------------------------------------------------------- BRSAR sequences */

typedef struct {
    vfs_file f;
    u8 *bounce;
} seq_src;

static bool seq_rd(void *ctx, uint64_t off, void *buf, uint32_t len)
{
    seq_src *q = ctx;
    if (!vfs_seek(&q->f, off)) return false;
    u8 *d = buf;
    while (len) {
        u32 n = len > 0x10000 ? 0x10000 : len;
        s32 r = vfs_read(&q->f, q->bounce, n); /* vfs_read wants an aligned buffer */
        if (r <= 0) return false;
        memcpy(d, q->bounce, r);
        d += r;
        len -= r;
    }
    return true;
}

enum { SEQ_LOOP, SEQ_REPEAT, SEQ_ONCE };
static const char *const SEQ_MODE[] = {"(loop)", "(looping)", "(once, then fade)"};

static void draw_seq(seq_t *sq, const char *name, bool paused, int mode, bool full, int sel, u32 muted)
{
    int cols = ui_cols(), rows = ui_rows();
    if (full) ui_clear();
    ui_bg(C_BLUE);
    ui_color(C_WHITE, true);
    ui_field(0, 0, cols - 1, " AUDIO  %s", name);
    ui_reset();
    ui_color(C_WHITE, false);
    ui_fill(1, 0, cols - 1, '-');
    ui_color(C_WHITE, true);

    ui_field(3, 2, cols - 4, "Format:    RSEQ sequence (synthesized at 48 kHz)");
    ui_field(4, 2, cols - 4, "Bank:      %s", seq_bank_name(sq));
    ui_field(5, 2, cols - 4, "Tempo:     %d BPM   Tracks: %d   Notes: %2d", seq_tempo(sq), seq_tracks(sq),
             seq_voices(sq));

    char t1[16];
    fmt_time(t1, sizeof(t1), (u32)(seq_frames(sq) / SEQ_RATE), 1);
    ui_field(6, 2, cols - 4, "%s  %s   %s", paused ? "PAUSED " : "PLAYING", t1, SEQ_MODE[mode]);

    /* the tracks (the sequence's channels): one line each, turned on / off with A */
    int top = 8, n = SEQ_MAX_TRACKS;
    if (top + n > rows - 3) n = rows - 3 - top;
    for (int i = 0; i < n; i++) {
        int prg = 0, notes = 0;
        float lv = 0;
        int st = seq_track(sq, i, &prg, &notes, &lv);
        bool off = muted >> i & 1;
        char meter[24];
        int m = st ? (int)(sqrtf(lv * 4) * 16) : 0;
        if (m > 16) m = 16;
        if (off) m = 0;
        for (int k = 0; k < 16; k++)
            meter[k] = k < m ? '#' : '.';
        meter[16] = 0;
        if (i == sel) ui_bg(C_CYAN);
        if (i == sel)
            ui_color(C_BLACK, false); /* the selection's own text colour, in every theme */
        else
            ui_color(off ? C_RED : !st ? C_BLUE : C_WHITE, off || st == 1);
        if (st)
            ui_field(top + i, 2, cols - 4, "%c Track %2d  [%s]  program %3d  %-8s  %2d notes  %s", i == sel ? '>' : ' ',
                     i, off ? "off" : " on", prg, st == 1 ? "playing" : "done", notes, meter);
        else
            ui_field(top + i, 2, cols - 4, "%c Track %2d  [%s]  not started", i == sel ? '>' : ' ', i,
                     off ? "off" : " on");
        ui_reset();
    }

    ui_color(C_CYAN, true);
    ui_field(rows - 2, 1, cols - 2, "Up/Down Track  A On/Off  2 Solo  - All on  + Pause  1 Loop mode  B Stop");
    ui_reset();
}

/* "x.brsar|/Sequences/NAME.seq": sequence NAME of x.brsar, with its bank. */
static bool play_seq(const char *path)
{
    if (!arc_name_has_ext(path, ".seq")) return false;
    const char *bar = NULL;
    for (const char *q = path; (q = strstr(q, "|/")); q += 2)
        bar = q;
    if (!bar) return false;
    char outer[VFS_PATH_MAX], name[256];
    snprintf(outer, sizeof(outer), "%.*s", (int)(bar - path), path);
    snprintf(name, sizeof(name), "%s", vfs_basename(path));
    name[strlen(name) - 4] = 0;

    ui_splash("Loading sequence and its bank...");
    seq_src q = {.bounce = memalign(32, 0x10000)};
    if (!q.bounce || !vfs_open_read(&q.f, outer)) {
        free(q.bounce);
        return false;
    }

    const char *err = NULL;
    ui_busy_begin(name);
    seq_t *sq = seq_open(seq_rd, &q, q.f.size, name, &err);
    ui_busy_end();
    vfs_close(&q.f);
    free(q.bounce);

    if (!sq) {
        ui_message("AUDIO", C_YELLOW, err ? err : "This sequence couldn't be played.");
        return true;
    }

    s16 *buf = malloc(OUT_FRAMES * 4);
    if (!buf || !oq_open(SEQ_RATE)) {
        oq_close();
        free(buf);
        seq_close(sq);
        ui_message("AUDIO", C_RED, "Not enough memory to play this sequence.");
        return true;
    }

    bool paused = false, ended = false;
    int mode = SEQ_LOOP; /* loops for ever, as in the game */
    int frame = 0, sel = 0;
    u32 muted = 0;
    const char *shown = vfs_basename(path);
    draw_seq(sq, shown, paused, mode, true, sel, muted);

    for (;;) {
        if (!paused && !ended && oq_space()) {
            u32 n = seq_render(sq, buf, oq_chunk());
            if (n) {
                oq_write(buf, n);
                continue;
            }
            ended = true;
        }
        if (ended && oq_drained()) break;

        u32 p = input_pressed();
        if (p & (WPAD_BUTTON_B | WPAD_BUTTON_HOME)) break;
        if (p & WPAD_BUTTON_PLUS) {
            paused = !paused;
            oq_pause(paused);
        }
        if (p & WPAD_BUTTON_1) { /* loop -> repeat -> once -> loop */
            mode = (mode + 1) % 3;
            seq_set_once(sq, mode == SEQ_ONCE);
            seq_set_repeat(sq, mode == SEQ_REPEAT);
            if (mode == SEQ_REPEAT) ended = false; /* one that had finished starts again */
        }
        if (p & WPAD_BUTTON_UP) sel = (sel + SEQ_MAX_TRACKS - 1) % SEQ_MAX_TRACKS;
        if (p & WPAD_BUTTON_DOWN) sel = (sel + 1) % SEQ_MAX_TRACKS;
        if (p & WPAD_BUTTON_A) muted ^= 1u << sel;
        if (p & WPAD_BUTTON_2) /* solo the track; again: everything back on */
            muted = muted == (0xFFFFu & ~(1u << sel)) ? 0 : 0xFFFFu & ~(1u << sel);
        if (p & WPAD_BUTTON_MINUS) muted = 0;
        if (p & (WPAD_BUTTON_A | WPAD_BUTTON_2 | WPAD_BUTTON_MINUS)) seq_set_muted(sq, muted);
        if (p || ++frame % 6 == 0) draw_seq(sq, shown, paused, mode, false, sel, muted);
#ifdef GMW_AUTOTEST
        /* test builds: a picture of the player after 5 s */
        if (frame == 300) {
            muted = 2; /* with track 1 turned off and track 2 picked */
            sel = 2;
            seq_set_muted(sq, muted);
            draw_seq(sq, shown, paused, mode, false, sel, muted);
            if (ui_test_dump()) break;
        }
#endif
    }

    oq_close();
    free(buf);
    seq_close(sq);
    return true;
}

/* ---------------------------------------------------------------- MIDI */

/* Standard MIDI files (and RIFF RMID), played by TinySoundFont with the soundfont of the same name
 * next to the file (x.mid + x.sf2) or else the built-in General MIDI one. */
#define MIDI_RATE 32000 /* the synth's rate; the output resamples to 48 kHz */
#define MIDI_MAX  (8u << 20)

static u8 *slurp(const char *path, u32 max, u32 *len)
{
    vfs_file f;
    if (!vfs_open_read(&f, path)) return NULL;
    if (f.size > max || !f.size) {
        vfs_close(&f);
        return NULL;
    }
    u32 n = (u32)f.size, got = 0;
    u8 *b = memalign(32, (n + 31) & ~31u);
    while (b && got < n) {
        s32 r = vfs_read(&f, b + got, n - got > 0x40000 ? 0x40000 : n - got);
        if (r <= 0) break;
        got += r;
    }
    vfs_close(&f);
    if (b && got != n) {
        free(b);
        b = NULL;
    }
    *len = n;
    return b;
}

typedef struct {
    tsf *f;
    tml_message *song, *at;
    u32 len_ms;
    u64 frames; /* rendered */
    int tempo;  /* BPM */
    int notes[16];
    float level[16];
    u8 cc7[16], cc39[16];
    u16 used; /* channels that have played a note */
    u32 muted;
    char font[64];
} midi_t;

static void midi_mute_apply(midi_t *m, int ch)
{
    if (m->muted >> ch & 1)
        tsf_channel_set_volume(m->f, ch, 0);
    else {
        /* back to what the song set (its expression is kept by the synth) */
        tsf_channel_midi_control(m->f, ch, 7, m->cc7[ch]);
        tsf_channel_midi_control(m->f, ch, 39, m->cc39[ch]);
    }
}

static void midi_start(midi_t *m)
{
    tsf_reset(m->f);
    for (int ch = 0; ch < 16; ch++) {
        tsf_channel_set_presetnumber(m->f, ch, 0, ch == 9); /* channel 10: drums */
        m->cc7[ch] = 127;
        m->cc39[ch] = 127;
        m->notes[ch] = 0;
        midi_mute_apply(m, ch);
    }
    m->at = m->song;
    m->frames = 0;
    m->tempo = 120;
}

#ifdef GMW_AUTOTEST
#define MLOG(...)                                                                                                      \
    do {                                                                                                               \
        FILE *lf_ = fopen("sd:/gmwtest.log", "a");                                                                     \
        if (lf_) {                                                                                                     \
            fprintf(lf_, __VA_ARGS__);                                                                                 \
            fclose(lf_);                                                                                               \
        }                                                                                                              \
    } while (0)
#else
#define MLOG(...)                                                                                                      \
    do {                                                                                                               \
    } while (0)
#endif

/* Everything due by `ms`. */
static void midi_events(midi_t *m, u32 ms)
{
    for (; m->at && m->at->time <= ms; m->at = m->at->next) {
        tml_message *e = m->at;
        int ch = e->channel & 15;
        switch (e->type) {
        case TML_PROGRAM_CHANGE:
            tsf_channel_set_presetnumber(m->f, ch, (u8)e->program, ch == 9);
            break;
        case TML_NOTE_ON:
            if ((u8)e->velocity) {
                tsf_channel_note_on(m->f, ch, (u8)e->key, (u8)e->velocity / 127.0f);
                m->notes[ch]++;
                m->used |= 1u << ch;
                float lv = (u8)e->velocity / 127.0f;
                if (lv > m->level[ch]) m->level[ch] = lv;
                break;
            }
            /* fall through: velocity 0 is a note off */
        case TML_NOTE_OFF:
            tsf_channel_note_off(m->f, ch, (u8)e->key);
            if (m->notes[ch] > 0) m->notes[ch]--;
            break;
        case TML_PITCH_BEND:
            tsf_channel_set_pitchwheel(m->f, ch, e->pitch_bend);
            break;
        case TML_CONTROL_CHANGE: {
            int c = (u8)e->control, v = (u8)e->control_value;
            if (c == 7) m->cc7[ch] = v;
            if (c == 39) m->cc39[ch] = v;
            /* reset all controllers */
            if (c == 121) {
                m->cc7[ch] = 100;
                m->cc39[ch] = 0;
            }
            if (c == 120 || c == 123) m->notes[ch] = 0; /* all sound / notes off */
            tsf_channel_midi_control(m->f, ch, c, v);
            if ((m->muted >> ch & 1) && (c == 7 || c == 39 || c == 11 || c == 43 || c == 121))
                tsf_channel_set_volume(m->f, ch, 0);
            break;
        }
        case TML_SET_TEMPO: {
            int us = tml_get_tempo_value(e);
            if (us > 0) m->tempo = (60000000 + us / 2) / us;
            break;
        }
        }
    }
}

/* Renders n frames, in steps of 64 so notes start close to their time. */
static void midi_render(midi_t *m, s16 *out, u32 n)
{
    for (u32 done = 0; done < n;) {
        u32 k = n - done > 64 ? 64 : n - done;
        midi_events(m, (u32)(m->frames * 1000 / MIDI_RATE));
        tsf_render_short(m->f, out + done * 2, k, 0);
        m->frames += k;
        done += k;
    }
}

static void draw_midi(midi_t *m, const char *name, bool paused, bool repeat, bool full, int sel)
{
    int cols = ui_cols(), rows = ui_rows();
    if (full) ui_clear();
    ui_bg(C_BLUE);
    ui_color(C_WHITE, true);
    ui_field(0, 0, cols - 1, " AUDIO  %s", name);
    ui_reset();
    ui_color(C_WHITE, false);
    ui_fill(1, 0, cols - 1, '-');
    ui_color(C_WHITE, true);

    ui_field(3, 2, cols - 4, "Format:    MIDI (TinySoundFont, %d kHz)", MIDI_RATE / 1000);
    ui_field(4, 2, cols - 4, "Soundfont: %s", m->font);
    ui_field(5, 2, cols - 4, "Tempo:     %d BPM   Notes: %2d", m->tempo, tsf_active_voice_count(m->f));

    char t1[16], t2[16];
    fmt_time(t1, sizeof(t1), (u32)(m->frames / MIDI_RATE), 1);
    fmt_time(t2, sizeof(t2), m->len_ms / 1000, 1);
    ui_field(6, 2, cols - 4, "%s  %s / %s   %s", paused ? "PAUSED " : "PLAYING", t1, t2, repeat ? "(looping)" : "");

    int top = 8, n = 16;
    if (top + n > rows - 3) n = rows - 3 - top;
    for (int ch = 0; ch < n; ch++) {
        bool off = m->muted >> ch & 1, used = m->used >> ch & 1;
        int pi = tsf_channel_get_preset_index(m->f, ch);
        const char *pn = pi >= 0 ? tsf_get_presetname(m->f, pi) : NULL;
        char meter[20], pname[24];
        int mt = off || !used ? 0 : (int)(m->level[ch] * 16);
        if (mt > 16) mt = 16;
        for (int k = 0; k < 16; k++)
            meter[k] = k < mt ? '#' : '.';
        meter[16] = 0;
        m->level[ch] *= 0.7f;
        ui_ascii(pname, sizeof(pname), pn ? pn : "");
        if (ch == sel) ui_bg(C_CYAN);
        if (ch == sel)
            ui_color(C_BLACK, false);
        else
            ui_color(off ? C_RED : !used ? C_BLUE : C_WHITE, off || used);
        ui_field(top + ch, 2, cols - 4, "%c Ch %2d  [%s]  %3d %-20.20s %2d notes  %s", ch == sel ? '>' : ' ', ch + 1,
                 off ? "off" : " on", tsf_channel_get_preset_number(m->f, ch), ch == 9 ? "(drums)" : pname,
                 m->notes[ch], used ? meter : "");
        ui_reset();
    }

    ui_color(C_CYAN, true);
    ui_field(rows - 2, 1, cols - 2, "Up/Down Ch  A On/Off  2 Solo  - All on  + Pause  1 Loop  B Stop");
    ui_reset();
}

static bool play_midi(const char *path)
{
    if (ftype_detect(path) != FT_MIDI) return false;
    ui_splash("Loading MIDI and its soundfont...");
    u32 n;
    u8 *b = slurp(path, MIDI_MAX, &n);
    MLOG("midi: open %s -> %p\n", path, (void *)b);
    if (!b) return false;
    u32 o = 0;
    while (o + 4 <= n && o < 64 && memcmp(b + o, "MThd", 4))
        o++; /* RIFF RMID: the SMF inside */
    if (o + 4 > n || o >= 64) o = 0;
    midi_t m = {0};
    m.song = tml_load_memory(b + o, (int)(n - o));
    free(b);
    MLOG("midi: %u bytes, song %p\n", (unsigned)n, (void *)m.song);
    if (!m.song) {
        ui_message("AUDIO", C_YELLOW, "This isn't a MIDI file that can be played.");
        return true;
    }
    tml_get_info(m.song, NULL, NULL, NULL, NULL, &m.len_ms);

    /* x.mid's own x.sf2 if there's one, else the built-in General MIDI set */

    char sfp[VFS_PATH_MAX];
    snprintf(sfp, sizeof(sfp), "%s", path);
    char *dot = strrchr(sfp, '.');
    u32 sn = 0;
    u8 *sf = NULL;

    if (dot && (size_t)(dot - sfp) + 5 < sizeof(sfp)) {
        strcpy(dot, ".sf2");
        ui_busy_begin(vfs_basename(sfp));
        sf = slurp(sfp, 64u << 20, &sn);
        ui_busy_end();
        if (sf) ui_ascii(m.font, sizeof(m.font), vfs_basename(sfp));
    }

    if (!sf) {
        sf = midi_default_soundfont(&sn);
        snprintf(m.font, sizeof(m.font), "built-in General MIDI (Gervill)");
    }

    if (sf) {
        ui_busy_begin(m.font);
        ui_busy_tick();
        m.f = tsf_load_memory(sf, (int)sn);
        ui_busy_end();
        free(sf);
    }

    if (!m.f) {
        tml_free(m.song);
        ui_message("AUDIO", C_RED, "The soundfont couldn't be loaded (out of memory?).");
        return true;
    }

    MLOG("midi: soundfont %s %u bytes -> %p\n", m.font, (unsigned)sn, (void *)m.f);
    tsf_set_output(m.f, TSF_STEREO_INTERLEAVED, MIDI_RATE, -6.0f);
    tsf_set_max_voices(m.f, 64);
    midi_start(&m);

    s16 *buf = malloc(OUT_FRAMES * 4);
    if (!buf || !oq_open(MIDI_RATE)) {
        oq_close();
        free(buf);
        tsf_close(m.f);
        tml_free(m.song);
        ui_message("AUDIO", C_RED, "Not enough memory to play this MIDI file.");
        return true;
    }

    bool paused = false, repeat = false, ended = false;
    int frame = 0, sel = 0;
    u64 tail = 0; /* frames rendered after the last event */
    const char *shown = vfs_basename(path);
    draw_midi(&m, shown, paused, repeat, true, sel);

    for (;;) {
        if (!paused && !ended && oq_space()) {
            u32 k = oq_chunk();
            midi_render(&m, buf, k);
            oq_write(buf, k);
            /* past the last event: let the notes ring out (up to 5 s) */
            if (!m.at) {
                tail += k;
                if (!tsf_active_voice_count(m.f) || tail > 5u * MIDI_RATE) {
                    if (repeat) {
                        midi_start(&m);
                        tail = 0;
                    } else
                        ended = true;
                }
            }
            continue;
        }
        if (ended && oq_drained()) break;

        u32 p = input_pressed();
        if (p & (WPAD_BUTTON_B | WPAD_BUTTON_HOME)) break;
        if (p & WPAD_BUTTON_PLUS) {
            paused = !paused;
            oq_pause(paused);
        }
        if (p & WPAD_BUTTON_1) repeat = !repeat;
        if (p & WPAD_BUTTON_UP) sel = (sel + 15) % 16;
        if (p & WPAD_BUTTON_DOWN) sel = (sel + 1) % 16;

        u32 was = m.muted;
        if (p & WPAD_BUTTON_A) m.muted ^= 1u << sel;
        if (p & WPAD_BUTTON_2) m.muted = m.muted == (0xFFFFu & ~(1u << sel)) ? 0 : 0xFFFFu & ~(1u << sel);
        if (p & WPAD_BUTTON_MINUS) m.muted = 0;

        for (int ch = 0; ch < 16; ch++)
            if ((was ^ m.muted) >> ch & 1) midi_mute_apply(&m, ch);
        if (p || ++frame % 6 == 0) draw_midi(&m, shown, paused, repeat, false, sel);
#ifdef GMW_AUTOTEST
        /* test builds: a picture of the player after 5 s */
        if (frame == 300) {
            MLOG("midi: %llu frames rendered after 300 polls\n", (unsigned long long)m.frames);
            sel = 9;
            draw_midi(&m, shown, paused, repeat, false, sel);
            if (ui_test_dump()) break;
        }
#endif
    }

    oq_close();
    free(buf);
    tsf_close(m.f);
    tml_free(m.song);
    return true;
}

bool audio_play(const char *path)
{
    return play_cd(path) || play_seq(path) || play_midi(path) || play(path) || play_gen(path);
}
