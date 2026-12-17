/*
 * Visualizers for the audio player, drawn from the samples it hands to the output (so they follow whatever plays:
 * files, streams, CD tracks): spectrum bars, an oscilloscope, a scrolling spectrogram, and a goniometer with level
 * meters. One small picture, blitted under the text, at half resolution. On the Wii there is MilkDrop too: projectM
 * presets drawn with GX by libmilkdrop, at full resolution, straight into that part of the screen.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "viz.h"
#include "ui.h"
#ifndef GMU
#include <milkdrop.h>
#include "media.h" /* model_gx_init: the GX FIFO shared with the viewers */
#include "pda.h"   /* pda_dir: GodModeWii/presets on the SD card or a USB drive */
#endif

#define RING  8192 /* stereo frames kept (a power of two) */
#define FFT   1024
#define BARS  40
#define SCALE 2

static s16 ring[RING * 2];
static u64 ring_end; /* frames written since the last reset */
static float win[FFT], cosv[FFT / 2], sinv[FFT / 2], mag[FFT / 2];
static float bar[BARS], peak[BARS], lvl[2], lvl_peak[2];
static u8 *pix;
static int pw, ph; /* the picture, in its own pixels */
static int last_mode = -1;

#ifdef GMU
static const char *names[VIZ_MODES] = {"off", "spectrum", "scope", "spectrogram", "stereo"};
#else
static const char *names[VIZ_MODES] = {"off", "spectrum", "scope", "spectrogram", "stereo", "MilkDrop"};
#endif
const char *viz_name(int mode)
{
#ifndef GMU
    if (mode == VIZ_MILKDROP) { /* with the preset playing, or why there isn't one */
        static char s[200];
        char st[160];
        milkdrop_status(st, sizeof(st));
        snprintf(s, sizeof(s), st[0] ? "MilkDrop: %s" : "MilkDrop", st);
        return s;
    }
#endif
    return mode >= 0 && mode < VIZ_MODES ? names[mode] : "";
}

#ifdef GMU
static int cell_x(int col)
{
    return 16 + col * 8;
}
static int cell_y(int row)
{
    return 16 + row * 16;
}
#else
static int cell_x(int col)
{
    return ui_cell_x(col);
}
static int cell_y(int row)
{
    return ui_cell_y(row);
}
#endif

void viz_feed(const s16 *st, u32 n, u64 start)
{
    if (start != ring_end) { /* a seek or a new track: what is in the ring is stale */
        memset(ring, 0, sizeof(ring));
        ring_end = start;
    }
    for (u32 i = 0; i < n; i++) {
        u32 k = (u32)((ring_end + i) & (RING - 1));
        ring[k * 2] = st[i * 2];
        ring[k * 2 + 1] = st[i * 2 + 1];
    }
    ring_end += n;
}

/* n frames ending at `at` (what is being heard now) into l / r, -1..1 */
static void window(u64 at, int n, float *l, float *r)
{
    if (at > ring_end) at = ring_end;
    if (ring_end - at > RING - (u64)n) at = ring_end - (RING - n);
    for (int i = 0; i < n; i++) {
        u64 f = at - n + i;
        bool ok = at >= (u64)n - i;
        u32 k = (u32)(f & (RING - 1));
        l[i] = ok ? ring[k * 2] / 32768.f : 0;
        r[i] = ok ? ring[k * 2 + 1] / 32768.f : 0;
    }
}

static void fft_init(void)
{
    if (win[FFT / 2] != 0) return;
    for (int i = 0; i < FFT; i++)
        win[i] = 0.5f - 0.5f * cosf(2 * (float)M_PI * i / (FFT - 1));
    for (int i = 0; i < FFT / 2; i++) {
        cosv[i] = cosf(2 * (float)M_PI * i / FFT);
        sinv[i] = -sinf(2 * (float)M_PI * i / FFT);
    }
}

/* the magnitude spectrum of the mono mix, 0..1-ish */
static void spectrum(u64 at)
{
    static float re[FFT], im[FFT], l[FFT], r[FFT];
    fft_init();
    window(at, FFT, l, r);
    for (int i = 0, j = 0; i < FFT; i++) { /* bit-reversed load */
        re[j] = (l[i] + r[i]) * 0.5f * win[i];
        im[j] = 0;
        int b = FFT >> 1;
        while (j & b) {
            j ^= b;
            b >>= 1;
        }
        j |= b;
    }
    for (int len = 2; len <= FFT; len <<= 1) {
        int half = len >> 1, step = FFT / len;
        for (int i = 0; i < FFT; i += len)
            for (int k = 0; k < half; k++) {
                float wr = cosv[k * step], wi = sinv[k * step];
                float xr = re[i + k + half] * wr - im[i + k + half] * wi;
                float xi = re[i + k + half] * wi + im[i + k + half] * wr;
                re[i + k + half] = re[i + k] - xr;
                im[i + k + half] = im[i + k] - xi;
                re[i + k] += xr;
                im[i + k] += xi;
            }
    }
    for (int i = 0; i < FFT / 2; i++)
        mag[i] = sqrtf(re[i] * re[i] + im[i] * im[i]) / (FFT / 4);
}

/* a magnitude to 0..1 on a 60 dB scale */
static float db(float m)
{
    float d = 20 * log10f(m + 1e-6f);
    d = (d + 60) / 60;
    return d < 0 ? 0 : d > 1 ? 1 : d;
}

/* FFT bin for a fraction 0..1 of the log frequency axis, 30 Hz to 16 kHz (or Nyquist) */
static float bin_at(float t, u32 rate)
{
    float top = rate / 2.f < 16000 ? rate / 2.f : 16000;
    return 30 * powf(top / 30, t) * FFT / rate;
}

static void px(int x, int y, u8 r, u8 g, u8 b)
{
    if (x < 0 || y < 0 || x >= pw || y >= ph) return;
    u8 *p = pix + (y * pw + x) * 4;
    p[0] = r;
    p[1] = g;
    p[2] = b;
    p[3] = 255;
}

static void clear(void)
{
    for (int i = 0; i < pw * ph; i++) {
        u8 *p = pix + i * 4;
        p[0] = 8;
        p[1] = 10;
        p[2] = 22;
        p[3] = 255;
    }
}

static void heat(float v, u8 *r, u8 *g, u8 *b) /* dark blue, purple, orange, yellow, white */
{
    v = v < 0 ? 0 : v > 1 ? 1 : v;
    *r = (u8)(255 * (v < 0.5f ? v * 1.6f : 0.8f + v * 0.2f));
    *g = (u8)(255 * (v < 0.45f ? 0 : (v - 0.45f) / 0.55f));
    *b = (u8)(255 * (v < 0.3f ? 0.15f + v * 2 : v > 0.85f ? (v - 0.85f) * 6 : 0.75f - (v - 0.3f) * 1.3f));
}

static void draw_bars(u64 at, u32 rate)
{
    spectrum(at);
    clear();
    int bw = pw / BARS, left = (pw - bw * BARS) / 2;
    for (int b = 0; b < BARS; b++) {
        float f0 = bin_at((float)b / BARS, rate), f1 = bin_at((float)(b + 1) / BARS, rate), m = 0;
        if (f1 - f0 < 1) { /* narrower than a bin (the bass): between two bins */
            float c = (f0 + f1) / 2;
            int k = (int)c;
            if (k + 1 < FFT / 2) m = mag[k] + (mag[k + 1] - mag[k]) * (c - k);
        } else {
            for (int k = (int)f0; k < (int)f1 && k < FFT / 2; k++)
                if (mag[k] > m) m = mag[k];
        }
        float v = db(m);
        bar[b] = v > bar[b] ? v : bar[b] - 0.035f; /* up at once, down gently */
        if (bar[b] < 0) bar[b] = 0;
        peak[b] = bar[b] > peak[b] ? bar[b] : peak[b] - 0.008f;
        int h = (int)(bar[b] * (ph - 2)), x0 = left + b * bw + 1;
        for (int y = 0; y < h; y++) {
            float t = (float)y / ph; /* green at the bottom, through yellow to red */
            u8 r = (u8)(t < 0.5f ? 510 * t : 255), g = (u8)(t < 0.5f ? 220 : 220 - 400 * (t - 0.5f));
            for (int x = x0; x < x0 + bw - 1; x++)
                px(x, ph - 1 - y, r, g, 40);
        }
        int py = ph - 1 - (int)(peak[b] * (ph - 2));
        for (int x = x0; x < x0 + bw - 1; x++)
            px(x, py, 230, 230, 255);
    }
}

static void line(int x, int y0, int y1, u8 r, u8 g, u8 b)
{
    if (y0 > y1) {
        int t = y0;
        y0 = y1;
        y1 = t;
    }
    for (int y = y0; y <= y1; y++)
        px(x, y, r, g, b);
}

static void draw_scope(u64 at)
{
    static float l[2048], r[2048];
    int n = pw * 2; /* a sample every half pixel: about 12 ms */
    if (n > 1024) n = 1024;
    window(at, n + 1024, l, r);
    int start = 0; /* a rising zero crossing keeps a steady tone still */
    for (int i = 1; i < 1024; i++)
        if (l[i - 1] + r[i - 1] < 0 && l[i] + r[i] >= 0) {
            start = i;
            break;
        }
    clear();
    int mid1 = ph / 4, mid2 = ph * 3 / 4, amp = ph / 4 - 2;
    for (int x = 0; x < pw; x++) {
        px(x, mid1, 30, 40, 70);
        px(x, mid2, 30, 40, 70);
    }
    int pl = mid1, pr = mid2;
    for (int x = 0; x < pw; x++) {
        int i = start + x * n / pw;
        int yl = mid1 - (int)(l[i] * amp), yr = mid2 - (int)(r[i] * amp);
        line(x, pl, yl, 80, 230, 255);
        line(x, pr, yr, 255, 110, 200);
        pl = yl;
        pr = yr;
    }
}

static void draw_spectrogram(u64 at, u32 rate, bool fresh)
{
    spectrum(at);
    if (fresh) clear();
    for (int y = 0; y < ph; y++) /* everything one pixel left */
        memmove(pix + y * pw * 4, pix + (y * pw + 1) * 4, (pw - 1) * 4);
    for (int y = 0; y < ph; y++) {
        float b0 = bin_at(1 - (float)(y + 1) / ph, rate), b1 = bin_at(1 - (float)y / ph, rate), m = 0;
        for (int k = (int)b0; k <= (int)b1 && k < FFT / 2; k++)
            if (mag[k] > m) m = mag[k];
        u8 r, g, b;
        heat(db(m), &r, &g, &b);
        px(pw - 1, y, r, g, b);
    }
}

static void draw_stereo(u64 at)
{
    static float l[1024], r[1024];
    window(at, 1024, l, r);
    for (int i = 0; i < pw * ph; i++) { /* the old trace fades */
        u8 *p = pix + i * 4;
        p[0] = (u8)(8 + (p[0] - 8) * 3 / 4);
        p[1] = (u8)(10 + (p[1] - 10) * 3 / 4);
        p[2] = (u8)(22 + (p[2] - 22) * 3 / 4);
    }
    /* goniometer: mid up, side across, in a square in the middle */
    int s = ph - 4, cx = pw / 2, cy = ph / 2;
    float sum[2] = {0, 0}, pk[2] = {0, 0};
    for (int i = 0; i < 1024; i++) {
        float m = (l[i] + r[i]) * 0.7071f, d = (l[i] - r[i]) * 0.7071f;
        px(cx + (int)(d * s / 2), cy - (int)(m * s / 2), 120, 255, 160);
        sum[0] += l[i] * l[i];
        sum[1] += r[i] * r[i];
        if (fabsf(l[i]) > pk[0]) pk[0] = fabsf(l[i]);
        if (fabsf(r[i]) > pk[1]) pk[1] = fabsf(r[i]);
    }
    /* level meters at the sides: RMS bars, and the peak as a line that falls back slowly */
    for (int c = 0; c < 2; c++) {
        float v = db(sqrtf(sum[c] / 1024) * 1.414f);
        lvl[c] = v > lvl[c] ? v : lvl[c] - 0.03f;
        if (lvl[c] < 0) lvl[c] = 0;
        float p = db(pk[c]);
        lvl_peak[c] = p > lvl_peak[c] ? p : lvl_peak[c] - 0.006f;
        if (lvl_peak[c] < 0) lvl_peak[c] = 0;
        int x0 = c ? pw - 28 : 8, h = (int)(lvl[c] * (ph - 4)), hp = (int)(lvl_peak[c] * (ph - 4));
        for (int y = 0; y < ph - 4; y++)
            for (int x = x0; x < x0 + 20; x++) {
                bool on = y < h;
                float t = (float)y / ph;
                px(x, ph - 3 - y, on ? (u8)(t < 0.6f ? 60 : 255) : 20, on ? (u8)(t < 0.85f ? 220 : 60) : 24,
                   on ? 60 : 40);
            }
        for (int x = x0; x < x0 + 20; x++)
            px(x, ph - 3 - hp, 255, 255, 255);
    }
}

#ifndef GMU
/* MilkDrop: the samples heard since the last picture go to projectM, which draws straight into the framebuffer.
 * False when it couldn't start (the reason is in viz_name). */
static bool draw_milkdrop(int x, int y, int w, int h, u64 at, bool fresh)
{
    static float l[2048], r[2048];
    static s16 st[2048 * 2];
    static u64 last;
    static char dir[512];
    if (fresh || at < last || at - last > 2048) last = at > 2048 ? at - 2048 : 0;
    int n = (int)(at - last);
    last = at;
    if (n > 0) {
        window(at, n, l, r);
        for (int i = 0; i < n; i++) {
            st[i * 2] = (s16)(l[i] * 32767);
            st[i * 2 + 1] = (s16)(r[i] * 32767);
        }
    }
    int fw, fh;
    void *fb = ui_framebuffer(&fw, &fh);
    if (fresh && !pda_dir("presets", dir, sizeof(dir), false)) dir[0] = 0;
    model_gx_init();
    return milkdrop_frame(st, n, fb, fw, x, y, w, h, dir[0] ? dir : NULL);
}

void viz_next_preset(void)
{
    milkdrop_next();
}
#endif

static void draw_rect(int mode, int x, int y, int w, int h, u64 at, u32 rate);

void viz_draw(int mode, int row0, int row1, int col0, int col1, u64 at, u32 rate)
{
    if (mode <= 0 || mode >= VIZ_MODES || row1 <= row0 || col1 <= col0) return;
    int x = cell_x(col0), y = cell_y(row0);
    draw_rect(mode, x, y, (cell_x(col1) - x) / SCALE, (cell_y(row1) - y) / SCALE, at, rate);
}

#ifndef GMU
void viz_draw_full(int mode, u64 at, u32 rate)
{
    int fw, fh;
    ui_framebuffer(&fw, &fh);
    if (mode > 0 && mode < VIZ_MODES) draw_rect(mode, 0, 0, fw / SCALE, fh / SCALE, at, rate);
}
#endif

/* w and h are in SCALE-sized pixels */
static void draw_rect(int mode, int x, int y, int w, int h, u64 at, u32 rate)
{
    if (rate < 60) rate = 44100;
    if (w < 16 || h < 8) return;
    bool fresh = mode != last_mode || w != pw || h != ph;
#ifndef GMU
    if (mode == VIZ_MILKDROP) {
        bool md_fresh = mode != last_mode;
        last_mode = mode;
        if (md_fresh) milkdrop_next(); /* projectM stays loaded: a new song or a switch to it starts afresh */
        if (draw_milkdrop(x, y, w * SCALE, h * SCALE, at, md_fresh) || !md_fresh) return;
        /* it couldn't start: an empty panel under the reason, once */
        if (w != pw || h != ph || !pix) {
            free(pix);
            pix = calloc((size_t)w * h, 4);
            if (!pix) {
                pw = ph = 0;
                return;
            }
            pw = w;
            ph = h;
        }
        clear();
        ui_blit_rgba(x, y, pix, pw, ph, SCALE);
        return;
    }
#endif
    if (w != pw || h != ph || !pix) {
        free(pix);
        pix = calloc((size_t)w * h, 4);
        if (!pix) {
            pw = ph = 0;
            return;
        }
        pw = w;
        ph = h;
    }
    if (fresh) {
        memset(bar, 0, sizeof(bar));
        memset(peak, 0, sizeof(peak));
        clear();
    }
    last_mode = mode;
    if (mode == VIZ_BARS)
        draw_bars(at, rate);
    else if (mode == VIZ_SCOPE)
        draw_scope(at);
    else if (mode == VIZ_SPECTROGRAM)
        draw_spectrogram(at, rate, fresh);
    else
        draw_stereo(at);
    ui_blit_rgba(x, y, pix, pw, ph, SCALE);
}

/* MilkDrop's projectM stays for the next song: its teardown leaks about 100 KB each time (measured in GodModeU). */
void viz_free(void)
{
    free(pix);
    pix = NULL;
    pw = ph = 0;
    last_mode = -1;
}
