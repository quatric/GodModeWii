/*
 * Image viewer. See media.h.
 *
 * GX texture formats (I4, I8, IA4, IA8, RGB565, RGB5A3, RGBA8, C4, C8, C14X2,
 * CMPR) in the first-party GameCube / Wii containers nintoolbox reads:
 *   TPL, BTI, TEX0 (.tex0 / .brtex, with its PLT0 when inside a BRRES),
 *   BRFNT font sheets, BREFT effect textures, J3D BMD / BDL (TEX1), a PLT0 on its own (as swatches),
 *   Camelot texture banks (as the TPL archive.c turns them into), Monster Games .tex / .art / .img /
 *   .tm0 (excite.c), and ActImagine AJPG (the Wii Message Board's photos; ajpg/odh_core.c)
 * Paon .d4, TGA (tga.c), BMP (bmp.c), GIF (first frame; gif.c), plus PNG, JPEG and WebP through devkitPro's portlibs
 * (libpng, libjpeg, libwebp). View only: nothing is converted or written.
 *
 * Everything is read with explicit big-endian accessors and pixels stay byte
 * arrays (R, G, B, A), so nothing depends on the host's byte order.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <zlib.h>
#include <setjmp.h>
#include <gccore.h>
#include <png.h>
#include <jpeglib.h>
#include <webp/decode.h>

#include "media.h"
#include "vfs.h"
#include "ui.h"
#include "pointer.h"
#include "input.h"
#include <input_wii.h>
#include "archive.h"
#include "arcfs.h"
#include "ftype.h"
#include "excite.h"
#include "ajpg.h"
#include "gif.h"
#include "tga.h"
#include "psd.h"
#include "bmp.h"
#include "aes.h"

#define FILE_MAX   (32u * 1024 * 1024)
#define MAX_IMAGES 512

enum {
    TF_I4 = 0,
    TF_I8 = 1,
    TF_IA4 = 2,
    TF_IA8 = 3,
    TF_RGB565 = 4,
    TF_RGB5A3 = 5,
    TF_RGBA8 = 6,
    TF_C4 = 8,
    TF_C8 = 9,
    TF_C14X2 = 10,
    TF_CMPR = 14,
    IMG_RGBA = 0x100
};

typedef struct {
    int fmt, w, h;
    const u8 *data;
    u32 avail; /* bytes from data to the end of the buffer */
    const u8 *pal;
    int palfmt, palcount;
    char label[64];
    u8 *rgba; /* IMG_RGBA: already decoded, owned */
} img_t;

typedef struct {
    u8 *buf;
    u32 len;
    u8 *pal_buf; /* PLT0 loaded from a sibling file */
    u32 pal_len;
    u8 *extra; /* decompressed BRFNA sheets */
    img_t img[MAX_IMAGES];
    int n;
    const char *kind;
} set_t;

/* ---------------------------------------------------------------- GX decoding */

static const char *fmt_name(int f)
{
    switch (f) {
    case TF_I4:
        return "I4";
    case TF_I8:
        return "I8";
    case TF_IA4:
        return "IA4";
    case TF_IA8:
        return "IA8";
    case TF_RGB565:
        return "RGB565";
    case TF_RGB5A3:
        return "RGB5A3";
    case TF_RGBA8:
        return "RGBA8";
    case TF_C4:
        return "C4";
    case TF_C8:
        return "C8";
    case TF_C14X2:
        return "C14X2";
    case TF_CMPR:
        return "CMPR";
    case IMG_RGBA:
        return "RGBA";
    default:
        return "?";
    }
}

static int bpp(int f)
{
    switch (f) {
    case TF_I4:
    case TF_C4:
    case TF_CMPR:
        return 4;
    case TF_I8:
    case TF_IA4:
    case TF_C8:
        return 8;
    case TF_RGBA8:
        return 32;
    default:
        return 16;
    }
}

static void blk(int f, int *bw, int *bh)
{
    switch (f) {
    case TF_I4:
    case TF_C4:
    case TF_CMPR:
        *bw = 8;
        *bh = 8;
        break;
    case TF_I8:
    case TF_IA4:
    case TF_C8:
        *bw = 8;
        *bh = 4;
        break;
    default:
        *bw = 4;
        *bh = 4;
        break;
    }
}

static u32 tex_size(int f, int w, int h)
{
    int bw, bh;
    blk(f, &bw, &bh);
    u32 W = (w + bw - 1) / bw * bw, H = (h + bh - 1) / bh * bh;
    return W * H * bpp(f) / 8;
}

static void c565(u16 v, u8 *o)
{
    o[0] = ((v >> 11) & 31) * 255 / 31;
    o[1] = ((v >> 5) & 63) * 255 / 63;
    o[2] = (v & 31) * 255 / 31;
    o[3] = 255;
}

static void c5a3(u16 v, u8 *o)
{
    if (v & 0x8000) {
        o[0] = ((v >> 10) & 31) * 255 / 31;
        o[1] = ((v >> 5) & 31) * 255 / 31;
        o[2] = (v & 31) * 255 / 31;
        o[3] = 255;
    } else {
        o[0] = ((v >> 8) & 15) * 17;
        o[1] = ((v >> 4) & 15) * 17;
        o[2] = (v & 15) * 17;
        o[3] = ((v >> 12) & 7) * 255 / 7;
    }
}

static void pal_color(const img_t *im, u32 idx, u8 *o)
{
    if (!im->pal || idx >= (u32)im->palcount) {
        o[0] = o[1] = o[2] = (u8)idx;
        o[3] = 255;
        return;
    }
    u16 v = be16(im->pal + idx * 2);
    if (im->palfmt == 0) {
        o[0] = o[1] = o[2] = v & 0xFF;
        o[3] = v >> 8;
    } else if (im->palfmt == 1)
        c565(v, o);
    else
        c5a3(v, o);
}

/* Fills out (w*h*4, RGBA bytes). False if the data is too short. */
static bool gx_decode(const img_t *im, u8 *out)
{
    int f = im->fmt, w = im->w, h = im->h, bw, bh;
    if (tex_size(f, w, h) > im->avail) return false;
    blk(f, &bw, &bh);
    const u8 *s = im->data;

    for (int by = 0; by < h; by += bh)
        for (int bx = 0; bx < w; bx += bw) {
            if (f == TF_CMPR) {
                for (int sub = 0; sub < 4; sub++, s += 8) {
                    u16 c0 = be16(s), c1 = be16(s + 2);
                    u8 pal[4][4];
                    c565(c0, pal[0]);
                    c565(c1, pal[1]);
                    for (int k = 0; k < 3; k++) {
                        if (c0 > c1) {
                            pal[2][k] = (2 * pal[0][k] + pal[1][k]) / 3;
                            pal[3][k] = (pal[0][k] + 2 * pal[1][k]) / 3;
                        } else {
                            pal[2][k] = (pal[0][k] + pal[1][k]) / 2;
                            pal[3][k] = pal[2][k];
                        }
                    }
                    pal[2][3] = 255;
                    pal[3][3] = c0 > c1 ? 255 : 0;
                    int ox = bx + (sub & 1) * 4, oy = by + (sub >> 1) * 4;
                    for (int y = 0; y < 4; y++)
                        for (int x = 0; x < 4; x++) {
                            int px = ox + x, py = oy + y;
                            if (px >= w || py >= h) continue;
                            int idx = (s[4 + y] >> (6 - x * 2)) & 3;
                            memcpy(out + (py * w + px) * 4, pal[idx], 4);
                        }
                }
                continue;
            }

            if (f == TF_RGBA8) {
                for (int i = 0; i < 16; i++) {
                    int px = bx + (i & 3), py = by + (i >> 2);
                    if (px >= w || py >= h) continue;
                    u8 *o = out + (py * w + px) * 4;
                    o[3] = s[i * 2];
                    o[0] = s[i * 2 + 1];
                    o[1] = s[32 + i * 2];
                    o[2] = s[32 + i * 2 + 1];
                }
                s += 64;
                continue;
            }

            for (int y = 0; y < bh; y++)
                for (int x = 0; x < bw; x++) {
                    int px = bx + x, py = by + y, i = y * bw + x;
                    u8 c[4];
                    switch (f) {
                    case TF_I4: {
                        u8 v = (s[i / 2] >> (i & 1 ? 0 : 4)) & 15;
                        c[0] = c[1] = c[2] = v * 17;
                        c[3] = 255;
                        break;
                    }
                    case TF_I8:
                        c[0] = c[1] = c[2] = s[i];
                        c[3] = 255;
                        break;
                    case TF_IA4:
                        c[0] = c[1] = c[2] = (s[i] & 15) * 17;
                        c[3] = (s[i] >> 4) * 17;
                        break;
                    case TF_IA8:
                        c[0] = c[1] = c[2] = s[i * 2 + 1];
                        c[3] = s[i * 2];
                        break;
                    case TF_RGB565:
                        c565(be16(s + i * 2), c);
                        break;
                    case TF_RGB5A3:
                        c5a3(be16(s + i * 2), c);
                        break;
                    case TF_C4:
                        pal_color(im, (s[i / 2] >> (i & 1 ? 0 : 4)) & 15, c);
                        break;
                    case TF_C8:
                        pal_color(im, s[i], c);
                        break;
                    case TF_C14X2:
                        pal_color(im, be16(s + i * 2) & 0x3FFF, c);
                        break;
                    default:
                        c[0] = c[1] = c[2] = 0;
                        c[3] = 255;
                        break;
                    }
                    if (px < w && py < h) memcpy(out + (py * w + px) * 4, c, 4);
                }
            s += bw * bh * bpp(f) / 8;
        }
    return true;
}

u32 image_gx_size(int fmt, int w, int h)
{
    return tex_size(fmt, w, h);
}

u8 *image_decode_gx(const u8 *data, u32 avail, int fmt, int w, int h, const u8 *pal, int palfmt, int palcount)
{
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) return NULL;
    img_t im = {
        .fmt = fmt, .w = w, .h = h, .data = data, .avail = avail, .pal = pal, .palfmt = palfmt, .palcount = palcount};
    u8 *out = malloc(w * h * 4);
    if (out && !gx_decode(&im, out)) {
        free(out);
        out = NULL;
    }
    return out;
}

/* ---------------------------------------------------------------- containers */

static bool valid_fmt(int f)
{
    return (f >= 0 && f <= 6) || (f >= 8 && f <= 10) || f == 14;
}

static img_t *add(set_t *s, int fmt, int w, int h, u32 off, const char *label)
{
    if (s->n >= MAX_IMAGES || !valid_fmt(fmt) || w <= 0 || h <= 0 || w > 4096 || h > 4096 || off >= s->len) return NULL;
    img_t *im = &s->img[s->n];
    memset(im, 0, sizeof(*im));
    im->fmt = fmt;
    im->w = w;
    im->h = h;
    im->data = s->buf + off;
    im->avail = s->len - off;
    snprintf(im->label, sizeof(im->label), "%s", label);
    if (tex_size(fmt, w, h) > im->avail) return NULL;
    s->n++;
    return im;
}

static void set_pal(set_t *s, img_t *im, int fmt, int count, u32 off)
{
    if (!im || off >= s->len || (u64)off + count * 2ull > s->len) return;
    im->pal = s->buf + off;
    im->palfmt = fmt;
    im->palcount = count;
}

static void parse_tpl(set_t *s)
{
    s->kind = "TPL";
    u32 n = be32(s->buf + 4), tab = be32(s->buf + 8);
    for (u32 i = 0; i < n && (u64)tab + (u64)i * 8 + 8 <= s->len; i++) {
        u32 ih = be32(s->buf + tab + i * 8), ph = be32(s->buf + tab + i * 8 + 4);
        if ((u64)ih + 0x24 > s->len) continue;
        const u8 *h = s->buf + ih;
        char lab[32];
        snprintf(lab, sizeof(lab), "image %u", (unsigned)i + 1);
        img_t *im = add(s, be32(h + 4), be16(h + 2), be16(h), be32(h + 8), lab);
        if (im && ph && ph + 12 <= s->len)
            set_pal(s, im, be32(s->buf + ph + 4), be16(s->buf + ph), be32(s->buf + ph + 8));
    }
}

/* A BTI header at `at` (0x20 bytes); offsets are relative to it. */
static void parse_bti_at(set_t *s, u32 at, const char *label)
{
    if (at + 0x20 > s->len) return;
    const u8 *h = s->buf + at;
    img_t *im = add(s, h[0], be16(h + 2), be16(h + 4), at + be32(h + 0x1C), label);
    if (im && be16(h + 0x0A)) set_pal(s, im, h[9], be16(h + 0x0A), at + be32(h + 0x0C));
}

static void parse_j3d(set_t *s)
{
    s->kind = "J3D model";
    u32 nsec = be32(s->buf + 0x0C), pos = 0x20;
    for (u32 i = 0; i < nsec && pos + 8 <= s->len; i++) {
        u32 sz = be32(s->buf + pos + 4);
        if (!memcmp(s->buf + pos, "TEX1", 4) && (u64)pos + 0x14 <= s->len) {
            u32 cnt = be16(s->buf + pos + 8), hdr_off = be32(s->buf + pos + 0x0C);
            for (u32 k = 0; k < cnt && (u64)pos + hdr_off + (u64)k * 0x20 + 0x20 <= s->len; k++) {
                char lab[32];
                snprintf(lab, sizeof(lab), "texture %u", (unsigned)k + 1);
                parse_bti_at(s, pos + hdr_off + k * 0x20, lab);
            }
        }
        if (sz < 8) break;
        pos += sz;
    }
}

static void parse_tex0(set_t *s, u32 at, const char *label)
{
    if (at + 0x40 > s->len) return;
    const u8 *t = s->buf + at;
    img_t *im = add(s, be32(t + 0x20), be16(t + 0x1C), be16(t + 0x1E), at + be32(t + 0x10), label);
    if (im && (im->fmt == TF_C4 || im->fmt == TF_C8 || im->fmt == TF_C14X2) && s->pal_buf && s->pal_len >= 0x20) {
        /* a PLT0: data offset at +0x10, format +0x18, count +0x1C */
        const u8 *p = s->pal_buf;
        u32 plen = be32(p + 4);
        if (plen > s->pal_len) plen = s->pal_len;
        u32 doff = be32(p + 0x10);
        int cnt = be16(p + 0x1C);
        if ((u64)doff + (u64)cnt * 2u <= plen) {
            im->pal = p + doff;
            im->palfmt = be32(p + 0x18);
            im->palcount = cnt;
        }
    }
}

/* ---- BRFNA: font sheets stored compressed, each as a u32 size and a chunk whose first (little
 * endian) word is the output size << 8 | codec (0x10 LZSS, 0x20 Huffman, 0x30 RLE). The decoders
 * match nintoolbox's lib-brfna.c. */

static u32 fna_lzss(const u8 *src, u32 n, u32 target, u8 *dst)
{
    u32 out = 0, in = 0;
    while (out < target && in < n) {
        u8 ctrl = src[in++];
        for (int bit = 0; bit < 8 && out < target; bit++, ctrl <<= 1) {
            if (ctrl & 0x80) {
                if (in + 1 >= n) return out;
                u8 b0 = src[in], b1 = src[in + 1];
                in += 2;
                u32 len = (b0 >> 4) + 3, dist = (b1 | (b0 & 15) << 8) + 1;
                if (dist > out) return out;
                for (u32 k = 0; k < len && out < target; k++, out++)
                    dst[out] = dst[out - dist];
            } else {
                if (in >= n) return out;
                dst[out++] = src[in++];
            }
        }
    }
    return out;
}

static u32 fna_rle(const u8 *src, u32 n, u32 target, u8 *dst)
{
    u32 out = 0, in = 0;
    while (out < target && in < n) {
        u8 b = src[in];
        if (b & 0x80) {
            if (in + 1 >= n) return out;
            u8 v = src[in + 1];
            u32 c = (b & 0x7F) + 3;
            in += 2;
            for (u32 k = 0; k < c && out < target; k++)
                dst[out++] = v;
        } else {
            u32 c = b + 1;
            in++;
            for (u32 k = 0; k < c && out < target; k++) {
                if (in >= n) return out;
                dst[out++] = src[in++];
            }
        }
    }
    return out;
}

/* The code tree sits in the chunk itself: each entry a 6-bit skip and two "leaf" flags. */
static u32 fna_huff(const u8 *t, u32 n, u32 target, u8 *dst, int low)
{
    if (n < 2) return 0;

    u8 bl = t[1], half = 0;
    bool pending = false;
    u32 out = 0, cx = 1, bp = ((u32)t[0] + 1) * 2 & 0xFFFF;

    while (out < target) {
        if (bp + 4 > n) return out;
        u32 w = t[bp] | t[bp + 1] << 8 | t[bp + 2] << 16 | (u32)t[bp + 3] << 24;
        bp += 4;
        for (int b = 0; b < 32 && out < target; b++) {
            u32 bit = w >> 31 & 1;
            w <<= 1;
            bool leaf = bit ? (bl & 0x40) != 0 : (bl & 0x80) != 0;
            u32 idx = cx * 2 + bit;
            if (idx >= n) return out;
            if (!leaf) {
                bl = t[idx];
                cx += (bl & 0x3F) + 1;
                continue;
            }

            u8 v = t[idx];
            if (low == 8)
                dst[out++] = v;
            else if (pending) {
                dst[out++] = half | v << 4;
                pending = false;
            } else {
                half = v;
                pending = true;
            }

            bl = t[1];
            cx = 1;
        }
    }
    return out;
}

static bool fna_sheet(const u8 *c, u32 n, u8 *dst, u32 size)
{
    if (n < 4) return false;
    u32 w = c[0] | c[1] << 8 | c[2] << 16 | (u32)c[3] << 24, target = w >> 8;
    if (!target || target > size) return false;
    u32 got = (w & 0xF0) == 0x10   ? fna_lzss(c + 4, n - 4, target, dst)
              : (w & 0xF0) == 0x20 ? fna_huff(c + 4, n - 4, target, dst, w & 15)
              : (w & 0xF0) == 0x30 ? fna_rle(c + 4, n - 4, target, dst)
                                   : 0;
    return got >= target;
}

static void parse_brfnt(set_t *s)
{
    s->kind = "BRFNT font";
    u32 nsec = be16(s->buf + 0x0E), pos = be16(s->buf + 0x0C);
    for (u32 i = 0; i < nsec && pos + 0x20 <= s->len; i++) {
        u32 sz = be32(s->buf + pos + 4);
        if (!memcmp(s->buf + pos, "TGLP", 4)) {
            const u8 *g = s->buf + pos;
            u32 sheet = be32(g + 0x0C), cnt = be16(g + 0x10), fmt = be16(g + 0x12);
            u32 data = be32(g + 0x1C);
            if (fmt & 0x8000) { /* BRFNA: each sheet compressed on its own */
                s->kind = "BRFNA font";
                int w = be16(g + 0x18), h = be16(g + 0x1A);
                fmt &= 0xFF;
                if (!sheet || sheet > (4u << 20) || cnt > 256 || !valid_fmt(fmt) || tex_size(fmt, w, h) > sheet) break;

                s->extra = memalign(32, sheet * cnt);
                if (!s->extra) break;

                u32 at = data, end = pos + sz <= s->len ? pos + sz : s->len;
                for (u32 k = 0; k < cnt && at + 4 <= end; k++) {
                    u32 cs = be32(s->buf + at);
                    if (!cs || at + 4 + (u64)cs > end) break;
                    u8 *d = s->extra + sheet * k;
                    if (fna_sheet(s->buf + at + 4, cs, d, sheet) && s->n < MAX_IMAGES) {
                        DCFlushRange(d, sheet);
                        img_t *im = &s->img[s->n++];
                        memset(im, 0, sizeof(*im));
                        im->fmt = fmt;
                        im->w = w;
                        im->h = h;
                        im->data = d;
                        im->avail = sheet;
                        snprintf(im->label, sizeof(im->label), "sheet %u", (unsigned)k + 1);
                    }
                    at += 4 + cs;
                }
                break;
            }

            for (u32 k = 0; k < cnt && data + (u64)sheet * (k + 1) <= s->len; k++) {
                char lab[32];
                snprintf(lab, sizeof(lab), "sheet %u", (unsigned)k + 1);
                add(s, fmt & 0xFF, be16(g + 0x18), be16(g + 0x1A), data + sheet * k, lab);
            }
            break;
        }

        if (sz < 8) break;
        pos += sz;
    }
}

static void parse_breft(set_t *s)
{
    s->kind = "BREFT";
    /* file header 0x10, then the REFT block's 8-byte header */
    u32 root = 0x18;
    if (root + 0x10 > s->len) return;
    u32 list_off = be32(s->buf + root);
    if ((u64)root + list_off + 8 > s->len) return;
    u32 list = root + list_off;
    u32 n = be16(s->buf + list + 4), pos = list + 8;
    for (u32 i = 0; i < n && (u64)pos + 2 <= s->len; i++) {
        u32 nl = be16(s->buf + pos);
        if ((u64)pos + 2 + nl + 8 > s->len) break;
        char lab[64];
        snprintf(lab, sizeof(lab), "%.*s", (int)(nl ? nl - 1 : 0), (const char *)s->buf + pos + 2);
        u32 off_rel = be32(s->buf + pos + 2 + nl);
        pos += 2 + nl + 8;
        if ((u64)list + off_rel + 0x20 > s->len) continue;
        u32 off = list + off_rel;
        const u8 *h = s->buf + off;
        img_t *im = add(s, h[0x0C], be16(h + 4), be16(h + 6), off + 0x20, lab);
        if (im && be16(h + 0x0E)) set_pal(s, im, h[0x0D], be16(h + 0x0E), off + 0x20 + be32(h + 8));
    }
}

/* ---------------------------------------------------------------- PNG / JPEG / WebP */

static img_t *add_rgba(set_t *s, int w, int h, u8 *rgba, const char *kind)
{
    if (!rgba) return NULL;
    if (s->n >= MAX_IMAGES) {
        free(rgba);
        return NULL;
    }
    img_t *im = &s->img[s->n];
    memset(im, 0, sizeof(*im));
    im->fmt = IMG_RGBA;
    im->w = w;
    im->h = h;
    im->rgba = rgba;
    snprintf(im->label, sizeof(im->label), "%s", kind);
    s->kind = kind;
    s->n++;
    return im;
}

typedef struct {
    const u8 *p;
    u32 left;
} pngsrc;
static void png_read_mem(png_structp png, png_bytep out, png_size_t n)
{
    pngsrc *r = png_get_io_ptr(png);
    if (n > r->left) png_error(png, "short");
    memcpy(out, r->p, n);
    r->p += n;
    r->left -= n;
}

static void load_png(set_t *s)
{
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    png_infop info = png ? png_create_info_struct(png) : NULL;
    u8 *rgba = NULL;
    png_bytep *rows = NULL;
    if (!info) goto out;
    if (setjmp(png_jmpbuf(png))) {
        free(rgba);
        rgba = NULL;
        goto out;
    }

    pngsrc r = {s->buf, s->len};
    png_set_read_fn(png, &r, png_read_mem);
    png_read_info(png, info);
    u32 w = png_get_image_width(png, info), h = png_get_image_height(png, info);
    if (!w || !h || w > 4096 || h > 4096) goto out;
    png_set_expand(png);
    png_set_strip_16(png);
    png_set_gray_to_rgb(png);
    png_set_add_alpha(png, 0xFF, PNG_FILLER_AFTER);
    png_set_interlace_handling(png);
    png_read_update_info(png, info);

    rgba = malloc(w * h * 4);
    rows = malloc(h * sizeof(png_bytep));
    if (!rgba || !rows) {
        free(rgba);
        rgba = NULL;
        goto out;
    }

    for (u32 y = 0; y < h; y++)
        rows[y] = rgba + y * w * 4;
    png_read_image(png, rows);
    add_rgba(s, w, h, rgba, "PNG");
out:
    free(rows);
    png_destroy_read_struct(&png, info ? &info : NULL, NULL);
}

struct jerr {
    struct jpeg_error_mgr mgr;
    jmp_buf jb;
};
static void jpeg_fail(j_common_ptr c)
{
    longjmp(((struct jerr *)c->err)->jb, 1);
}

static void load_gif(set_t *s)
{
    int w = 0, h = 0;
    u8 *rgba = gif_decode(s->buf, s->len, &w, &h);
    if (rgba) add_rgba(s, w, h, rgba, "GIF");
}

static void load_jpeg1(set_t *s, const char *kind)
{
    struct jpeg_decompress_struct cinfo;
    struct jerr err;
    u8 *rgba = NULL, *row = NULL;
    cinfo.err = jpeg_std_error(&err.mgr);
    err.mgr.error_exit = jpeg_fail;
    if (setjmp(err.jb)) {
        jpeg_destroy_decompress(&cinfo);
        free(rgba);
        free(row);
        return;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, s->buf, s->len);
    jpeg_read_header(&cinfo, TRUE);
    cinfo.out_color_space = JCS_RGB;
    while (cinfo.image_width / cinfo.scale_denom > 4096 || cinfo.image_height / cinfo.scale_denom > 4096) {
        if (cinfo.scale_denom >= 8) {
            jpeg_destroy_decompress(&cinfo);
            return;
        }
        cinfo.scale_denom *= 2;
    }

    jpeg_start_decompress(&cinfo);
    u32 w = cinfo.output_width, h = cinfo.output_height;
    rgba = malloc(w * h * 4);
    row = malloc(w * 3);
    if (!rgba || !row) longjmp(err.jb, 1);

    while (cinfo.output_scanline < h) {
        u32 y = cinfo.output_scanline;
        JSAMPROW rp = row;
        jpeg_read_scanlines(&cinfo, &rp, 1);
        for (u32 x = 0; x < w; x++) {
            u8 *o = rgba + (y * w + x) * 4;
            o[0] = row[x * 3];
            o[1] = row[x * 3 + 1];
            o[2] = row[x * 3 + 2];
            o[3] = 255;
        }
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    free(row);
    add_rgba(s, w, h, rgba, kind);
}

/* A 3DS / Multi-Picture Format photo: the second JPEG's offset from the MPF index (APP2) in the first
 * one's header, 0 if there is none. */
static u32 mpo_second(const u8 *b, u32 len)
{
    for (u32 p = 2; p + 4 <= len && b[p] == 0xFF && b[p + 1] != 0xDA;) {
        u32 n = (b[p + 2] << 8) | b[p + 3];
        if (b[p + 1] == 0xE2 && n >= 8 + 8 + 16 && p + 2 + n <= len && !memcmp(b + p + 4, "MPF\0", 4)) {
            const u8 *t = b + p + 8, *e = b + p + 2 + n; /* the TIFF header every offset counts from */
            bool le = t[0] == 'I';
#define R16(q) (le ? t[q] | t[(q) + 1] << 8 : t[q] << 8 | t[(q) + 1])
#define R32(q) (le ? R16(q) | R16((q) + 2) << 16 : R16(q) << 16 | R16((q) + 2))
            u32 ifd = R32(4), cnt;
            u32 rem = (u32)(e - t);
            if (ifd > rem || rem - ifd < 2) return 0;
            cnt = R16(ifd);
            for (u32 i = 0; i < cnt && (u64)ifd + 2 + (u64)(i + 1) * 12 <= rem; i++) {
                u32 en = ifd + 2 + i * 12, ent;
                if (R16(en) != 0xB002) continue; /* MP Entry: 16 bytes per image */
                ent = R32(en + 8);
                if (R32(en + 4) < 32 || ent > rem || rem - ent < 32) return 0;
                u64 o = (u64)(t - b) + R32(ent + 16 + 8);
                return o + 4 < len && b[o] == 0xFF && b[o + 1] == 0xD8 ? (u32)o : 0;
            }
            return 0;
        }
        p += 2 + n;
    }
    return 0;
}

static void load_jpeg(set_t *s)
{
    u32 o = mpo_second(s->buf, s->len);
    load_jpeg1(s, o ? "MPO (left)" : "JPEG");
    if (!o) return;
    u8 *sb = s->buf;
    u32 sl = s->len;
    s->buf += o;
    s->len -= o;
    load_jpeg1(s, "MPO (right)");
    s->buf = sb;
    s->len = sl;
    s->kind = "MPO";
}

static void load_webp(set_t *s)
{
    int w, h;
    if (!WebPGetInfo(s->buf, s->len, &w, &h) || w <= 0 || h <= 0 || w > 4096 || h > 4096) return;
    u8 *px = WebPDecodeRGBA(s->buf, s->len, &w, &h);
    if (!px) return;
    u8 *copy = malloc((size_t)w * (size_t)h * 4);
    if (copy) memcpy(copy, px, (size_t)w * (size_t)h * 4);
    WebPFree(px);
    if (copy) add_rgba(s, w, h, copy, "WebP");
}

static void load_tga(set_t *s)
{
    int w, h;
    u8 *px = tga_decode(s->buf, s->len, &w, &h);
    add_rgba(s, w, h, px, "TGA");
}

static void load_bmp(set_t *s)
{
    int w, h;
    u8 *px = bmp_decode(s->buf, s->len, &w, &h);
    add_rgba(s, w, h, px, "BMP");
}

bool image_d4_ok(const u8 *h, u32 n, u64 size)
{
    if (n < 0x20) return false;
    int fmt = be16(h), w = be16(h + 2), ht = be16(h + 4);
    u32 at = be32(h + 8);
    if (!((fmt >= 0 && fmt <= 6) || fmt == 14) || !w || !ht || w > 2048 || ht > 2048 || be16(h + 6)) return false;
    if (at < 0x0C || at > 0x100 || (at & 3)) return false;
    for (u32 i = 0x0C; i < at && i < n; i++)
        if (h[i]) return false;
    return (u64)at + image_gx_size(fmt, w, ht) <= size;
}

/* ---------------------------------------------------------------- loading */

static void load_psd(set_t *s)
{
    int w, h;
    u8 *px = psd_decode(s->buf, s->len, 4096, &w, &h);
    add_rgba(s, w, h, px, "PSD");
}

/* Adobe Illustrator .ai: the file is a PDF (or old PostScript) whose pages can't be drawn here, but
 * Illustrator stores a JPEG preview of the artwork in its XMP metadata, base64 in <xmpGImg:image>
 * (with &#xA; line breaks). The largest one is shown. */
static int b64_val(int c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    return c == '+' ? 62 : c == '/' ? 63 : -1;
}

static u8 *ai_preview(const u8 *d, u32 n, u32 *out_len)
{
    static const char open_tag[] = "<xmpGImg:image>", close_tag[] = "</xmpGImg:image>";
    u8 *best = NULL;
    u32 best_len = 0;
    for (u32 i = 0; i + sizeof(open_tag) < n; i++) {
        if (d[i] != '<' || memcmp(d + i, open_tag, sizeof(open_tag) - 1)) continue;
        u32 from = i + sizeof(open_tag) - 1, to = from;
        while (to + sizeof(close_tag) <= n && memcmp(d + to, close_tag, sizeof(close_tag) - 1))
            to++;
        if (to + sizeof(close_tag) > n) break;
        u8 *jpg = malloc((to - from) / 4 * 3 + 4);
        if (!jpg) break;
        u32 o = 0, acc = 0;
        int bits = 0;
        for (u32 k = from; k < to; k++) {
            if (d[k] == '&') { /* &#xA; and friends */
                while (k < to && d[k] != ';')
                    k++;
                continue;
            }
            int v = b64_val(d[k]);
            if (v < 0) continue;
            acc = acc << 6 | (u32)v;
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                jpg[o++] = (u8)(acc >> bits);
            }
        }
        if (o > best_len && o > 4 && jpg[0] == 0xFF && jpg[1] == 0xD8) {
            free(best);
            best = jpg;
            best_len = o;
        } else
            free(jpg);
        i = to;
    }
    *out_len = best_len;
    return best;
}

static void load_ai(set_t *s)
{
    u32 jl;
    u8 *jpg = ai_preview(s->buf, s->len, &jl);
    if (!jpg) return;
    u8 *sb = s->buf;
    u32 sl = s->len;
    s->buf = jpg;
    s->len = jl;
    load_jpeg(s);
    s->buf = sb;
    s->len = sl;
    free(jpg);
    if (s->n) {
        s->kind = "Illustrator preview";
        snprintf(s->img[0].label, sizeof(s->img[0].label), "preview");
    }
}

/* Super Smash Bros. Brawl screenshot (al_*.bin): AES-128-CBC (the SD key, IV = first block) over a
 * 16 byte header and either a raw JPEG (flag byte 0 at 0x10, JPEG at 76) or LZSS (data at 20, JPEG at 60 of
 * the output). The byte 8 before the JPEG is non-zero for a 16:9 shot (640x480, stretched to 854x480).
 * Format: github.com/WiiDatabase/brawl-screenshot-converter. Returns the JPEG, or NULL. */
static bool ssbb_wide, ssbb_shot;

static u8 *ssbb_decode(const u8 *in, u32 n, u32 *len)
{
    static const u8 key[16] = {0xAB, 0x01, 0xB9, 0xD8, 0xE1, 0x62, 0x2B, 0x08,
                               0xAF, 0xBA, 0xD8, 0x4D, 0xBF, 0xC2, 0xA5, 0x5D};
    if (n < 64 || (n & 15)) return NULL;
    u32 dn = n - 16;
    u8 *d = memalign(32, dn);
    if (!d) return NULL;
    aes128_t ctx;
    aes128_init_dec(&ctx, key);
    aes128_cbc_decrypt(&ctx, in, in + 16, d, dn);

    const u8 *jp = NULL;
    u32 jn = 0;
    u8 *out = NULL;
    if (d[16] == 0) {
        if (dn > 76) jp = d + 76, jn = dn - 76;
    } else {
        u32 cap = dn * 3, on = 0, p = 20;
        out = malloc(cap);
        while (out && p < dn) {
            u8 ctl = d[p++];
            for (int bit = 7; bit >= 0 && p < dn; bit--) {
                if (!(ctl & (1 << bit))) {
                    if (on >= cap) {
                        if (cap >= FILE_MAX) goto lz_done;
                        u32 ncap = cap * 2;
                        u8 *nb = realloc(out, ncap);
                        if (!nb) goto lz_done;
                        out = nb;
                        cap = ncap;
                    }
                    out[on++] = d[p++];
                    continue;
                }
                if (p + 1 >= dn) goto lz_done;
                u32 b1 = d[p++], b2 = d[p++], l, dist;
                if (b1 & 0xF0) {
                    l = (b1 >> 4) + 1;
                    dist = (((b1 & 15) << 8) | b2) + 1;
                } else {
                    if (p >= dn) goto lz_done;
                    l = 0x11 + ((b1 & 15) << 4) + (b2 >> 4);
                    dist = (((b2 & 15) << 8) | d[p++]) + 1;
                }
                if (dist > on) goto lz_done;
                while (on + l > cap) {
                    if (cap >= FILE_MAX) goto lz_done;
                    u32 ncap = cap * 2;
                    u8 *nb = realloc(out, ncap);
                    if (!nb) goto lz_done;
                    out = nb;
                    cap = ncap;
                }
                for (u32 i = 0; i < l; i++, on++)
                    out[on] = out[on - dist];
            }
        }
    lz_done:
        if (out && on > 60) jp = out + 60, jn = on - 60;
    }

    u8 *r = NULL;
    if (jp && jn > 2 && jp[0] == 0xFF && jp[1] == 0xD8 && (r = memalign(32, (jn + 31) & ~31u))) {
        ssbb_shot = true;
        ssbb_wide = (out ? out + 52 : d + 68)[0] != 0;
        memcpy(r, jp, jn);
        *len = jn;
    }
    free(out);
    free(d);
    return r;
}

/* 640x480 shot taken in 16:9 mode -> 854x480 (nearest neighbour). */
static void ssbb_stretch(set_t *s)
{
    img_t *im = &s->img[0];
    if (s->n != 1 || im->w != 640 || im->h != 480 || !im->rgba) return;
    u8 *n = malloc(854 * 480 * 4);
    if (!n) return;
    for (int y = 0; y < 480; y++)
        for (int x = 0; x < 854; x++)
            memcpy(n + (y * 854 + x) * 4, im->rgba + (y * 640 + x * 640 / 854) * 4, 4);
    free(im->rgba);
    im->rgba = n;
    im->w = 854;
}

static u8 *load_file(const char *path, u32 *len)
{
    vfs_file f;
    if (!vfs_open_read(&f, path)) return NULL;
    if (f.size > FILE_MAX || f.size < 8) {
        vfs_close(&f);
        return NULL;
    }

    u32 n = (u32)f.size, got = 0;
    u8 *b = memalign(32, (n + 31) & ~31u);

    ui_busy_begin(vfs_basename(path));
    while (b && got < n) {
        ui_busy_progress(got, n);
        s32 r = vfs_read(&f, b + got, n - got > 0x40000 ? 0x40000 : n - got);
        if (r <= 0) break;
        got += r;
    }
    ui_busy_end();
    vfs_close(&f);
    if (b && got != n) {
        free(b);
        return NULL;
    }

    if (b && n > 10 && !memcmp(b, "DKZF", 4)) { /* Donkey Konga .tpl.dkz: zlib inside */
        uLongf dn = be32(b + 4);
        u8 *u = dn && dn <= FILE_MAX ? memalign(32, (dn + 31) & ~31u) : NULL;
        if (u && uncompress(u, &dn, b + 8, n - 8) == Z_OK) {
            free(b);
            b = u;
            n = (u32)dn;
        } else {
            free(u);
            free(b);
            return NULL;
        }
    }

    if (b && arc_lz_name(vfs_basename(path), NULL, 0)) { /* "x.brres.lz": the file inside */
        u32 un;
        u8 *u = arc_lz_unwrap(vfs_basename(path), b, n, &un);
        free(b);
        if (!u) return NULL;
        b = u;
        n = un;
    }

    ssbb_wide = ssbb_shot = false;
    if (b && ftype_is_ssbb_shot(vfs_basename(path), n)) {
        u8 *j = ssbb_decode(b, n, &n);
        free(b);
        if (!j) return NULL;
        b = j;
    }

    *len = n;
    return b;
}

/* For "x.brres|/Textures(NW4R)/name.tex0": the matching "Palettes(NW4R)/name.plt0". */
static u8 *sibling_palette(const char *path, u32 *out_len)
{
    const char *tex = strstr(path, "/Textures(NW4R)/");
    char p[VFS_PATH_MAX];
    if (tex)
        snprintf(p, sizeof(p), "%.*s/Palettes(NW4R)/%s", (int)(tex - path), path, tex + 16);
    else
        snprintf(p, sizeof(p), "%s", path); /* a bare name.tex0: name.plt0 beside it */
    size_t l = strlen(p);
    if (l > 5 && !strcasecmp(p + l - 5, ".tex0"))
        memcpy(p + l - 5, ".plt0", 5);
    else if (!tex)
        return NULL;
    u32 len;
    u8 *b = load_file(p, &len);
    if (b && (len < 0x20 || memcmp(b, "PLT0", 4))) {
        free(b);
        b = NULL;
    }
    if (b) {
        *out_len = len;
        return b;
    }
    if (!tex) return NULL;
    /* none called like the texture (Animal Crossing's share palettes such as "skin"): the one the
     * BRRES's materials use it with */
    char tn[256];
    snprintf(tn, sizeof(tn), "%s", tex + 16);
    l = strlen(tn);
    if (l > 5 && !strcasecmp(tn + l - 5, ".tex0")) tn[l - 5] = 0;
    snprintf(p, sizeof(p), "%.*s", (int)(tex - path), path);
    l = strlen(p);
    while (l && p[l - 1] == '|')
        p[--l] = 0;
    u8 *r = load_file(p, &len);
    u32 at = r ? model_brres_texture_palette(r, len, tn) : 0;
    if (at) {
        u32 n = be32(r + at + 4);
        if (n < 0x20 || n > len - at) n = len - at;
        b = malloc(n);
        if (b) {
            memcpy(b, r + at, n);
            *out_len = n;
        }
    }
    free(r);
    return b;
}

/* Retro Studios TXTR (Metroid Prime 1-3, Donkey Kong Country Returns): no
 * magic, big endian format / width / height / mip count, then for C4 / C8 a
 * palette (format, width x height entries), then GX tiled mips. */
static void parse_txtr(set_t *s)
{
    static const int gx[] = {TF_I4,    TF_I8,     TF_IA4,    TF_IA8,   TF_C4,  TF_C8,
                             TF_C14X2, TF_RGB565, TF_RGB5A3, TF_RGBA8, TF_CMPR};
    if (s->len < 12) return;
    u32 f = be32(s->buf), mips = be32(s->buf + 8);
    u32 w = be16(s->buf + 4), h = be16(s->buf + 6), off = 12;
    if (f > 10 || f == 6 || !w || !h || w > 4096 || h > 4096 || !mips || mips > 11) return;
    s->kind = "Retro TXTR";
    u32 pf = 0, pc = 0, po = 0;
    if (f == 4 || f == 5) {
        if (off + 8 > s->len) return;
        pf = be32(s->buf + off);
        pc = (u32)be16(s->buf + off + 4) * be16(s->buf + off + 6);
        po = off + 8;
        if (pf > 2 || !pc || pc > (f == 4 ? 16u : 256u)) return;
        off = po + pc * 2;
    }
    img_t *im = add(s, gx[f], w, h, off, "texture");
    if (im && pc) set_pal(s, im, pf, pc, po);
}

/* A PLT0 on its own: its colors as 16 x 16 swatches, 16 to a row. */
static void parse_plt0(set_t *s)
{
    if (s->len < 0x20) return;
    u32 doff = be32(s->buf + 0x10), fmt = be32(s->buf + 0x18), cnt = be16(s->buf + 0x1C);
    if (!cnt || fmt > 2 || doff >= s->len || (u64)doff + cnt * 2ull > s->len) return;
    img_t pal = {.pal = s->buf + doff, .palfmt = (int)fmt, .palcount = (int)cnt};
    int cols = cnt < 16 ? (int)cnt : 16, rows = (int)(cnt + 15) / 16, w = cols * 16, h = rows * 16;
    u8 *px = calloc(1, (size_t)w * h * 4);
    if (!px) return;
    for (u32 i = 0; i < cnt; i++) {
        u8 c[4];
        pal_color(&pal, i, c);
        int x0 = (int)(i % 16) * 16, y0 = (int)(i / 16) * 16;
        for (int y = 1; y < 15; y++)
            for (int x = 1; x < 15; x++)
                memcpy(px + ((size_t)(y0 + y) * w + x0 + x) * 4, c, 4);
    }
    static const char *const names[] = {"PLT0 (IA8)", "PLT0 (RGB565)", "PLT0 (RGB5A3)"};
    add_rgba(s, w, h, px, names[fmt]);
}

static void load_ajpg(set_t *s)
{
    u8 *px = NULL;
    int w = 0, h = 0;
    if (AjpgDecodeRGBA(s->buf, s->len, &px, &w, &h)) add_rgba(s, w, h, px, "AJPG");
}

/* Monster Games textures, by extension (they have no magic). */
static void load_excite(set_t *s, const char *path)
{
    int w = 0, h = 0;
    u8 *px = NULL;
    const char *kind = "Monster Games texture";
    if (arc_name_has_ext(path, ".tm0"))
        px = excite_tm0(s->buf, s->len, &w, &h), kind = "Monster Games TM0";
    else if (arc_name_has_ext(path, ".tex"))
        px = excite_tex(s->buf, s->len, &w, &h), kind = "Monster Games TEX";
    else if (arc_name_has_ext(path, ".art") || arc_name_has_ext(path, ".img"))
        px = excite_art(s->buf, s->len, &w, &h), kind = "Monster Games ART";
    if (px) add_rgba(s, w, h, px, kind);
}

static bool load_set(set_t *s, const char *path)
{
    memset(s, 0, sizeof(*s));
    s->buf = load_file(path, &s->len);
    if (!s->buf || s->len < 8) return false;

    const u8 *b = s->buf;
    if (be32(b) == 0x0020AF30)
        parse_tpl(s);
    else if (!memcmp(b, "TEX0", 4)) {
        s->kind = "TEX0";
        s->pal_buf = sibling_palette(path, &s->pal_len);
        parse_tex0(s, 0, vfs_basename(path));
    } else if (!memcmp(b, "RFNT", 4) || !memcmp(b, "RFNU", 4) || !memcmp(b, "RFNA", 4))
        parse_brfnt(s);
    else if (!memcmp(b, "REFT", 4))
        parse_breft(s);
    else if (!memcmp(b, "J3D2", 4) || !memcmp(b, "J3D1", 4))
        parse_j3d(s);
    else if (!memcmp(b, "\x89PNG", 4))
        load_png(s);
    else if (!memcmp(b, "GIF87a", 6) || !memcmp(b, "GIF89a", 6))
        load_gif(s);
    else if (b[0] == 0xFF && b[1] == 0xD8) {
        load_jpeg(s);
        if (ssbb_wide) ssbb_stretch(s);
    } else if (!memcmp(b, "RIFF", 4) && s->len > 12 && !memcmp(b + 8, "WEBP", 4))
        load_webp(s);
    else if ((!memcmp(b, "BNR1", 4) || !memcmp(b, "BNR2", 4)) && s->len >= 0x20 + 96 * 32 * 2) {
        s->kind = "GameCube banner"; /* 96x32 RGB5A3 after a 0x20 byte header */
        add(s, TF_RGB5A3, 96, 32, 0x20, "banner");
    } else if (!memcmp(b, "WIBN", 4) && s->len >= 0xA0 + 192 * 64 * 2) {
        /* banner.bin: 192x64 banner, then 48x48 icon frames */
        s->kind = "Wii save banner";
        add(s, TF_RGB5A3, 192, 64, 0xA0, "banner");
        for (u32 off = 0xA0 + 192 * 64 * 2, k = 1; off + 48 * 48 * 2 <= s->len && k <= 8; off += 48 * 48 * 2, k++) {
            char lab[16];
            snprintf(lab, sizeof(lab), "icon %u", (unsigned)k);
            add(s, TF_RGB5A3, 48, 48, off, lab);
        }
    } else if (!memcmp(b, "PLT0", 4))
        parse_plt0(s);
    else if (!memcmp(b, "AJPG", 4))
        load_ajpg(s);
    else if (bmp_header_ok(b, s->len, s->len))
        load_bmp(s);
    else if (psd_header_ok(b, s->len))
        load_psd(s);
    else if (arc_name_has_ext(path, ".ai") && s->len > 8 && (!memcmp(b, "%PDF", 4) || !memcmp(b, "%!PS", 4)))
        load_ai(s);
    else if (arc_name_has_ext(path, ".d4") && image_d4_ok(b, s->len, s->len)) {
        s->kind = "D4"; /* Paon: GX texture behind a 0x20 byte header */
        add(s, be16(b), be16(b + 2), be16(b + 4), be32(b + 8), vfs_basename(path));
    } else if ((arc_name_has_ext(path, ".tga") || tga_has_footer(b, s->len)) && tga_header_ok(b, s->len, s->len))
        load_tga(s);
    else if (arc_name_has_ext(path, ".tm0") || arc_name_has_ext(path, ".tex") || arc_name_has_ext(path, ".art") ||
             arc_name_has_ext(path, ".img"))
        load_excite(s, path);
    else if (arc_name_has_ext(path, ".txtr"))
        parse_txtr(s);
    else if (arc_name_has_ext(path, ".bti")) {
        s->kind = "BTI";
        parse_bti_at(s, 0, vfs_basename(path));
    }

    return s->n > 0;
}

static void free_set(set_t *s)
{
    for (int i = 0; i < s->n; i++)
        if (s->img[i].fmt == IMG_RGBA) free(s->img[i].rgba);
    free(s->buf);
    free(s->pal_buf);
    free(s->extra);
}

/* ---------------------------------------------------------------- drawing */

/* ITU-R BT.601 with the TV ranges the video interface expects (Y 16-235, U / V 16-240). */
static void rgb_to_yuv(int r, int g, int b, int *y, int *u, int *v)
{
    *y = 16 + ((66 * r + 129 * g + 25 * b + 128) >> 8);
    *u = 128 + ((-38 * r - 74 * g + 112 * b + 128) >> 8);
    *v = 128 + ((112 * r - 94 * g - 18 * b + 128) >> 8);
}

enum { BG_CHECK, BG_BLACK, BG_WHITE, BG_COUNT };

/* scale is in 1/256ths of a screen pixel per image pixel (256 = native size). */
static void blit(const u8 *rgba, int w, int h, int scale, int panx, int pany, int bg)
{
    int fw, fh;
    u8 *fb = ui_framebuffer(&fw, &fh);
    if (!fb) return;
    /* between the two top text lines and the bottom one */
    int top = ui_cell_y(2), bottom = ui_cell_y(ui_rows() - 1);
    int vw = fw, vh = bottom - top;
    int cx = w / 2 + panx, cy = h / 2 + pany;
    for (int y = top; y < bottom; y++) { /* the text lines above and below are left alone */
        /* The framebuffer is uncached: a byte store there writes the whole 32-bit word (the other
         * three bytes become zero, which shows as green), so each pair of pixels goes out as one
         * word. */
        u32 *row = (u32 *)(fb + y * fw * 2);
        int sy = y - top - vh / 2;
        sy = sy >= 0 ? cy + (sy * 256) / scale : cy - ((-sy * 256) + scale - 1) / scale;
        for (int x = 0; x < fw; x += 2) {
            int yy[2], uu = 0, vv = 0;
            for (int k = 0; k < 2; k++) {
                int r = 0, g = 0, b = 0;
                if (y >= top && y < bottom) {
                    int sx = x + k - vw / 2;
                    sx = sx >= 0 ? cx + (sx * 256) / scale : cx - ((-sx * 256) + scale - 1) / scale;
                    int br, bgc, bb;
                    if (bg == BG_CHECK) {
                        int c = (((x + k) >> 4) ^ (y >> 4)) & 1 ? 0x99 : 0x66;
                        br = bgc = bb = c;
                    } else if (bg == BG_WHITE)
                        br = bgc = bb = 255;
                    else
                        br = bgc = bb = 0;
                    if (sx >= 0 && sy >= 0 && sx < w && sy < h) {
                        const u8 *p = rgba + (sy * w + sx) * 4;
                        int a = p[3];
                        r = (p[0] * a + br * (255 - a)) / 255;
                        g = (p[1] * a + bgc * (255 - a)) / 255;
                        b = (p[2] * a + bb * (255 - a)) / 255;
                    } else {
                        r = br / 3;
                        g = bgc / 3;
                        b = bb / 3;
                    }
                }

                int u, v;
                rgb_to_yuv(r, g, b, &yy[k], &u, &v);
                uu += u;
                vv += v;
            }
            /* Y0 U Y1 V */
            row[x / 2] = (u32)yy[0] << 24 | (u32)(uu / 2) << 16 | (u32)yy[1] << 8 | (u32)(vv / 2);
        }
    }
}

/* The picture area, empty. */
static void blit_clear(void)
{
    int fw, fh;
    u8 *fb = ui_framebuffer(&fw, &fh);
    if (!fb) return;
    for (int y = 48; y < fh - 32; y++) {
        u32 *row = (u32 *)(fb + y * fw * 2);
        for (int x = 0; x < fw / 2; x++)
            row[x] = 0x10801080u; /* black: Y 16, U / V 128 */
    }
}

/* Zoom steps in 1/256ths; index ZOOM_NATIVE is 1:1. */
static const int ZOOMS[] = {32, 64, 128, 256, 512, 1024, 2048};
#define ZOOM_COUNT  ((int)(sizeof(ZOOMS) / sizeof(ZOOMS[0])))
#define ZOOM_NATIVE 3

/* The next (dir 1) or previous (-1) image file in the folder that holds `path`, in the browser's
 * order, wrapping around. False when there's no other one. */
static bool neighbour(const char *path, int dir, char *out, size_t outsz)
{
    char parent[VFS_PATH_MAX];
    if (!vfs_parent(path, parent, sizeof(parent))) return false;
    vfs_entry *e = NULL;
    int n = 0;
    if (!vfs_list_visible(parent, &e, &n)) return false;
    const char *me = vfs_basename(path);
    int at = -1;
    for (int i = 0; i < n; i++)
        if (!strcmp(e[i].name, me)) {
            at = i;
            break;
        }
    bool ok = false;
    for (int k = 1; at >= 0 && k < n && !ok; k++) {
        int i = ((at + dir * k) % n + n) % n;
        if (!e[i].is_dir && vfs_join(out, outsz, parent, e[i].name) && ftype_detect(out) == FT_IMAGE) ok = true;
    }
    free(e);
    return ok;
}

/* Save the shown picture (the stretched one for a 16:9 shot) as NAME<suffix>.jpg beside the source: a baseline
 * (not progressive) JPEG no bigger than 8192x8192, which the Photo Channel opens. */
#define PHOTO_MAX 8192
static const char *jpg_export(const char *path, const img_t *im, const char *suffix, const char *dir)
{
    char out[VFS_PATH_MAX];
    if (dir) { /* into dir, as NAME.jpg, or NAME_2.jpg and so on when that name is taken */
        char base[VFS_NAME_MAX];
        snprintf(base, sizeof(base), "%s", vfs_basename(path));
        char *d = strrchr(base, '.');
        if (d) *d = 0;
        for (int i = 1; i < 1000; i++) {
            char nm[VFS_NAME_MAX + 16];
            if (i == 1)
                snprintf(nm, sizeof(nm), "%s.jpg", base);
            else
                snprintf(nm, sizeof(nm), "%s_%d.jpg", base, i);
            if (!vfs_join(out, sizeof(out), dir, nm)) return "Path too long";
            if (!vfs_exists(out)) break;
        }
    } else {
        snprintf(out, sizeof(out), "%s", path);
        char *dot = strrchr(out, '.');
        if (!dot || dot < strrchr(out, '/') || dot - out + strlen(suffix) + 5 > sizeof(out)) return "Path too long";
        strcpy(dot, suffix);
        strcat(dot, ".jpg");
    }

    int ow = im->w, oh = im->h; /* shortcut: nearest-neighbour shrink, fine for the rare >8192 image */
    if (ow > PHOTO_MAX || oh > PHOTO_MAX) {
        if (ow >= oh) {
            oh = (int)((u64)oh * PHOTO_MAX / ow);
            ow = PHOTO_MAX;
        } else {
            ow = (int)((u64)ow * PHOTO_MAX / oh);
            oh = PHOTO_MAX;
        }
        if (oh < 1) oh = 1;
        if (ow < 1) ow = 1;
    }

    struct jpeg_compress_struct c;
    struct jerr err;
    u8 *buf = NULL, *row = NULL;
    unsigned long bn = 0;
    const char *res = "Could not write the JPG";
    c.err = jpeg_std_error(&err.mgr);
    err.mgr.error_exit = jpeg_fail;
    if (setjmp(err.jb)) {
        jpeg_destroy_compress(&c);
        free(row);
        free(buf);
        return res;
    }
    jpeg_create_compress(&c);
    jpeg_mem_dest(&c, &buf, &bn);
    c.image_width = ow;
    c.image_height = oh;
    c.input_components = 3;
    c.in_color_space = JCS_RGB;
    jpeg_set_defaults(&c);
    jpeg_set_quality(&c, 95, TRUE);
    jpeg_start_compress(&c, TRUE); /* jpeg_set_defaults leaves progressive off: baseline */
    row = malloc(ow * 3);
    if (!row) longjmp(err.jb, 1);
    while (c.next_scanline < c.image_height) {
        const u8 *px = im->rgba + (u64)((u64)c.next_scanline * im->h / oh) * im->w * 4;
        for (int x = 0; x < ow; x++)
            memcpy(row + x * 3, px + (u64)((u64)x * im->w / ow) * 4, 3);
        JSAMPROW rp = row;
        jpeg_write_scanlines(&c, &rp, 1);
    }
    jpeg_finish_compress(&c);
    jpeg_destroy_compress(&c);
    free(row);

    vfs_file f;
    bool ok = vfs_open_write(&f, out);
    if (ok) {
        ok = vfs_write(&f, buf, bn) == (s32)bn;
        ok = vfs_close_checked(&f) && ok;
    }
    free(buf);
    return ok ? NULL : res;
}

/* Batch convert: the first picture in `path` as a Photo Channel JPG beside it (or in dir, if not NULL). 0 done, 1 not
 * an image, 2 failed
 * (*err says why). */
int image_photo_jpg(const char *path, const char *dir, const char **err)
{
    int rc = 1;
    set_t *s = calloc(1, sizeof(set_t));
    *err = NULL;
    if (!s) {
        *err = "Out of memory";
        return 2;
    }
    if (load_set(s, path) && s->n > 0) {
        img_t *im = &s->img[0];
        u8 *px = im->rgba;
        if (im->fmt != IMG_RGBA) {
            px = malloc((size_t)im->w * im->h * 4);
            if (px && !gx_decode(im, px)) {
                free(px);
                px = NULL;
            }
            if (px) {
                im->fmt = IMG_RGBA;
                im->rgba = px;
            } /* free_set frees it */
        }
        *err = px ? jpg_export(path, im, ssbb_shot ? "" : "_photo", dir) : "Could not decode it";
        rc = *err ? 2 : 0;
    }
    free_set(s);
    free(s);
    return rc;
}

#define TAP_FRAMES 12 /* Left / Right held longer than this pans a big image instead of flipping */

u8 *image_load_rgba(const char *path, int *w, int *h)
{
    set_t *s = calloc(1, sizeof(set_t));
    u8 *out = NULL;
    if (s && load_set(s, path) && s->n > 0) {
        img_t *im = &s->img[0];
        out = im->w > 0 && im->h > 0 ? malloc((size_t)im->w * im->h * 4) : NULL;
        if (out) {
            if (im->fmt == IMG_RGBA && im->rgba)
                memcpy(out, im->rgba, (size_t)im->w * im->h * 4);
            else if (im->fmt == IMG_RGBA || !gx_decode(im, out)) {
                free(out);
                out = NULL;
            }
        }
        if (out) {
            *w = im->w;
            *h = im->h;
        }
    }
    if (s) free_set(s);
    free(s);
    return out;
}

static bool view(const char *start_path)
{
    char path[VFS_PATH_MAX];
    snprintf(path, sizeof(path), "%s", start_path);
    set_t *s = calloc(1, sizeof(set_t));
    if (!s) return false;
    ui_splash("Loading image...");
    if (!load_set(s, path)) {
        free_set(s);
        free(s);
        return false;
    }

    int cur = 0, zoom = ZOOM_NATIVE, panx = 0, pany = 0, bg = BG_CHECK;
    /* opens at 1:1 (native size); 1: scale to fit */
    bool info = true, redraw = true, fit = false, full = true;
    u8 *rgba = NULL;
    /* rgba was decoded here (PNG / JPEG / WebP pixels belong to the set) */
    bool owned = false;
    int shown = -1;
    const char *err = NULL;

    int fw_all, fh_all;
    ui_framebuffer(&fw_all, &fh_all);
    int lr_held = 0, lr_dir = 0; /* Left / Right: frames held, which one */
    bool lr_panned = false;
    ptr_drag drag = {0};
    /* sideways drag on a whole picture; current scale */
    int swipe = 0, scale_now = 256;
    ptr_begin();

    for (;;) {
        img_t *im = &s->img[cur];
        if (shown != cur) {
            if (owned) free(rgba);
            rgba = NULL;
            owned = false;
            err = NULL;

            if (im->fmt == IMG_RGBA) {
                rgba = im->rgba;
            } else {
                rgba = malloc(im->w * im->h * 4);
                owned = rgba != NULL;
                if (!rgba)
                    err = "Out of memory";
                else if (!gx_decode(im, rgba)) {
                    free(rgba);
                    rgba = NULL;
                    owned = false;
                    err = "Truncated texture data";
                }
            }
            shown = cur;
            zoom = ZOOM_NATIVE;
            panx = pany = 0;
            redraw = true;
        }

        if (redraw) {
            int fw, fh;
            ui_framebuffer(&fw, &fh);

            int scale = ZOOMS[zoom];
            if (fit && rgba) { /* the largest size that shows all of it */
                int fx = (fw * 256) / im->w, fy = ((fh - 80) * 256) / im->h;
                scale = fx < fy ? fx : fy;
                if (scale < 1) scale = 1;
            }
            int pct = (scale * 100 + 128) / 256;
            /* Only the first time: clearing the screen before every redraw made it flash. The
             * picture area is redrawn whole and the text lines are overwritten in place. */

            ptr_hide();
            if (full) ui_clear();
            full = false;
            scale_now = scale;
            if (rgba)
                blit(rgba, im->w, im->h, scale, panx, pany, bg);
            else
                blit_clear();

            ui_color(C_WHITE, true);
            ui_field(0, 0, ui_cols() - 1, " %s  %s  [%d/%d] %s", s->kind ? s->kind : "IMAGE", vfs_basename(path),
                     cur + 1, s->n, im->label);
            if (info)
                ui_field(1, 0, ui_cols() - 1, " %dx%d %s%s  %s %d%%", im->w, im->h, fmt_name(im->fmt),
                         im->pal ? " +palette" : "", fit ? "fit" : "zoom", pct);
            else
                ui_field(1, 0, ui_cols() - 1, "%s", "");
            if (err) {
                ui_color(C_RED, true);
                ui_field(3, 2, ui_cols() - 4, "%s", err);
            }

            ui_color(C_CYAN, true);
            ui_field(ui_rows() - 1, 0, ui_cols() - 1,
                     ssbb_shot ? " <> Prev/Next  +/- Zoom  1 Fit/1:1  A Bg  2 Info  1+2 Save JPG  B Close"
                               : " <> Prev/Next  +/- Zoom  1 Fit/1:1  A Bg  2 Info  1+2 Photo JPG  B Close");
            ui_reset();
            redraw = false;
            UI_TEST_SHOT();
        }

        ptr_show();
        u32 p = input_pressed();
        u32 held = INPUT_ButtonsHeld();
        if (p & (WPAD_BUTTON_B | WPAD_BUTTON_HOME)) break;
        if (rgba && (p & (WPAD_BUTTON_1 | WPAD_BUTTON_2)) &&
            (held & (WPAD_BUTTON_1 | WPAD_BUTTON_2)) == (WPAD_BUTTON_1 | WPAD_BUTTON_2)) {
            const char *e = jpg_export(path, im, ssbb_shot ? "" : "_photo", NULL);
            ui_message(ssbb_shot ? "Save JPG" : "Photo Channel JPG", e ? C_RED : C_GREEN,
                       e           ? e
                       : ssbb_shot ? "Saved next to the screenshot as .jpg"
                                   : "Saved next to the image as _photo.jpg (baseline, max 8192x8192)");
            full = redraw = true;
            continue;
        }

        int step = im->w / 8 > 8 ? im->w / 8 : 8;
        bool whole =
            fit || !rgba || ((im->w * ZOOMS[zoom]) / 256 <= fw_all && (im->h * ZOOMS[zoom]) / 256 <= fh_all - 80);

        /* The pointer: drag with A held to move a big picture; on one that fits, a sideways swipe
         * flips like Left / Right. A without dragging changes the background, as the button
         * does. */
        int pdx, pdy, pev = ptr_drag_update(&drag, held, &pdx, &pdy);
        int pflip = 0;
        if (pev == PD_MOVE && !whole) {
            panx -= pdx * 256 / scale_now;
            pany -= pdy * 256 / scale_now;
            redraw = true;
        } else if (pev == PD_MOVE) {
            swipe += pdx;
        }

        if (!drag.down) {
            if (swipe <= -80)
                pflip = 1; /* dragged the picture left: the next one */
            else if (swipe >= 80)
                pflip = -1;
            swipe = 0;
        }
        if (pev == PD_TAP) {
            bg = (bg + 1) % BG_COUNT;
            redraw = true;
        }

        int wheel = ptr_wheel();
        if (wheel < 0) p |= WPAD_BUTTON_PLUS; /* mouse wheel: zoom */
        if (wheel > 0) p |= WPAD_BUTTON_MINUS;

        if (!whole && (p & WPAD_BUTTON_UP)) {
            pany -= step;
            redraw = true;
        }
        if (!whole && (p & WPAD_BUTTON_DOWN)) {
            pany += step;
            redraw = true;
        }

        /* Left / Right: a press flips to the previous / next image (in the file, then the folder's
         * next image file). On a picture bigger than the screen, holding the button pans
         * instead. */
        int flip = 0;
        if (whole) {
            /* All of it is on screen: every press flips at once (holding repeats, as in the
             * menus). */
            lr_held = 0;
            if (p & WPAD_BUTTON_LEFT)
                flip = -1;
            else if (p & WPAD_BUTTON_RIGHT)
                flip = 1;
        } else if (!lr_held) {
            if (p & (WPAD_BUTTON_LEFT | WPAD_BUTTON_RIGHT)) {
                lr_dir = p & WPAD_BUTTON_LEFT ? -1 : 1;
                lr_held = 1;
                lr_panned = false;
            }
        } else if (held & (lr_dir < 0 ? WPAD_BUTTON_LEFT : WPAD_BUTTON_RIGHT)) {
            if (++lr_held > TAP_FRAMES) { /* held: pan the big picture */
                panx += lr_dir * (step / 4 > 2 ? step / 4 : 2);
                lr_panned = true;
                redraw = true;
            }
        } else { /* let go: a tap flips */
            if (!lr_panned) flip = lr_dir;
            lr_held = 0;
        }
        if (pflip) flip = pflip;
        if (flip) ptr_hide(); /* the loading box may draw where it is */

        if (flip) {
            int next = cur + flip;
            if (next >= 0 && next < s->n) {
                cur = next;
            } else {
                char np[VFS_PATH_MAX], cand[VFS_PATH_MAX];
                snprintf(cand, sizeof(cand), "%s", path);
                set_t *ns = calloc(1, sizeof(set_t));
                bool moved = false;
                /* the next image file that loads, skipping ones that don't */
                for (int tries = 0; ns && tries < 64 && neighbour(cand, flip, np, sizeof(np)); tries++) {
                    if (!strcmp(np, path)) break;
                    snprintf(cand, sizeof(cand), "%s", np);
                    if (load_set(ns, cand)) {
                        moved = true;
                        snprintf(path, sizeof(path), "%s", cand);
                        break;
                    }
                    free_set(ns);
                }

                if (moved) {
                    if (owned) free(rgba);
                    rgba = NULL;
                    owned = false;
                    free_set(s);
                    free(s);
                    s = ns;
                    cur = flip > 0 ? 0 : s->n - 1;
                    shown = -1;
                } else {
                    free(ns);
                    if (s->n > 1) cur = (cur + s->n + flip) % s->n;
                }
            }
        }

        if ((p & WPAD_BUTTON_PLUS) && (fit || zoom < ZOOM_COUNT - 1)) {
            if (!fit) zoom++;
            fit = false;
            redraw = true;
        }
        if ((p & WPAD_BUTTON_MINUS) && (fit || zoom > 0)) {
            if (!fit) zoom--;
            fit = false;
            redraw = true;
        }

        if ((p & (WPAD_BUTTON_PLUS | WPAD_BUTTON_MINUS)) && rgba && (im->w * ZOOMS[zoom]) / 256 <= fw_all &&
            (im->h * ZOOMS[zoom]) / 256 <= fh_all - 80)
            /* back to all of it on screen: center it again */
            panx = pany = 0;

        if ((p & WPAD_BUTTON_A) && !ptr_drag_owns_a(&drag)) {
            bg = (bg + 1) % BG_COUNT;
            redraw = true;
        }
        if (p & WPAD_BUTTON_2) {
            info = !info;
            redraw = true;
        }
        if (p & WPAD_BUTTON_1) {
            fit = !fit;
            if (!fit) {
                zoom = ZOOM_NATIVE;
                panx = pany = 0;
            }
            redraw = true;
        }
    }

    ptr_hide();
    if (owned) free(rgba);
    free_set(s);
    free(s);
    ui_wipe();
    return true;
}

bool image_view(const char *path)
{
    return view(path);
}
