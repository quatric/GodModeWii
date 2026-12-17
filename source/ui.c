#include <ogc/conf.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdarg.h>
#include <malloc.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>

#include <ogc/lwp_watchdog.h>
#include <math.h>
#include <ogc/libversion.h>
#include <sys/iosupport.h>

#include "ui.h"
#include "colors.h"
#include "input.h"
#include "pointer.h"
#include "sfx.h"
#include "wiilight.h"
#include "media.h" /* model_gx_init: the GX set-up shared with the viewers */
#include <wiiosk.h>

/* Everything draws into xfb, a back buffer; ui_flip copies it into whichever of `fronts` is off
 * screen and switches to it at the next retrace, so the TV never shows a wipe, a half-drawn screen
 * or a copy racing the beam. `front` is the newest whole frame. */
static void *xfb = NULL;
static void *front = NULL;
static void *fronts[2];
static u32 fb_bytes;
static GXRModeObj *rmode = NULL;
static int g_cols = 72, g_rows = 27;
static int g_x0 = 32, g_y0 = 24; /* the console's corner: a TV's overscan crops up to ~5% a side */
static vu32 frames, flipped_at;
static vu8 flipping;

/* How much wider than tall a pixel is on the screen: a 4:3 TV shows the 640-wide picture in 640 of the 720 pixels
 * of the line, so a drawn circle comes out an egg unless it is stretched by 720 / 640. The 16:9 mode is left alone. */
float ui_x_stretch(void)
{
    if (!rmode || rmode->viWidth >= 720 || CONF_GetAspectRatio() != CONF_ASPECT_4_3) return 1.0f;
    return 720.0f / rmode->viWidth;
}

void *ui_framebuffer(int *w, int *h)
{
    if (w) *w = rmode ? rmode->fbWidth : 0;
    if (h) *h = rmode ? rmode->xfbHeight : 0;
    return xfb;
}

void *ui_front(void) { return front; }

/* An RGBA picture at (x, y), each pixel scale x scale, blended over what is there (whole YUY2 words). */
void ui_blit_rgba(int x, int y, const u8 *rgba, int w, int h, int scale)
{
    int fw, fh;
    u8 *fb = ui_framebuffer(&fw, &fh);
    if (!fb || !rgba || scale < 1) return;
    x &= ~1;
    for (int dy = 0; dy < h * scale; dy++) {
        int sy = y + dy;
        if (sy < 0 || sy >= fh) continue;
        u32 *row = (u32 *)(fb + sy * fw * 2);
        const u8 *src = rgba + (dy / scale) * w * 4;
        for (int dx = 0; dx < w * scale; dx += 2) {
            int px = x + dx;
            if (px < 0 || px + 1 >= fw) continue;
            u32 old = row[px / 2];
            int oy[2] = { (int)(old >> 24), (int)(old >> 8 & 255) }, ou = (int)(old >> 16 & 255) - 128,
                ov = (int)(old & 255) - 128, yy[2], uu = 0, vv = 0;
            for (int k = 0; k < 2; k++) {
                const u8 *p = src + ((dx + k) / scale) * 4;
                int a = p[3];
                /* what is under, back to RGB, then blended */
                int c = oy[k] - 16, r0 = (298 * c + 409 * ov + 128) >> 8,
                    g0 = (298 * c - 100 * ou - 208 * ov + 128) >> 8, b0 = (298 * c + 516 * ou + 128) >> 8;
                int r = (p[0] * a + r0 * (255 - a)) / 255, g = (p[1] * a + g0 * (255 - a)) / 255,
                    b = (p[2] * a + b0 * (255 - a)) / 255;
                r = r < 0 ? 0 : r > 255 ? 255 : r, g = g < 0 ? 0 : g > 255 ? 255 : g, b = b < 0 ? 0 : b > 255 ? 255 : b;
                yy[k] = 16 + ((66 * r + 129 * g + 25 * b + 128) >> 8);
                uu += 128 + ((-38 * r - 74 * g + 112 * b + 128) >> 8);
                vv += 128 + ((112 * r - 94 * g - 18 * b + 128) >> 8);
            }
            row[px / 2] = (u32)yy[0] << 24 | (u32)(uu / 2) << 16 | (u32)yy[1] << 8 | (u32)(vv / 2);
        }
    }
}

/* Shows what has been drawn, from the next retrace. At most once per frame. */
void ui_flip(void)
{
    if (!front || flipping || frames == flipped_at) return;
    flipping = 1;
    flipped_at = frames;
    void *next = fronts[front == fronts[0]];
    /* K1 writes and GX copies bypass the cache: drop stale lines before reading */
    DCInvalidateRange(MEM_K1_TO_K0(xfb), fb_bytes);
    memcpy(MEM_K1_TO_K0(next), MEM_K1_TO_K0(xfb), fb_bytes);
    DCFlushRange(MEM_K1_TO_K0(next), fb_bytes);
    VIDEO_SetNextFramebuffer(next);
    VIDEO_Flush();
    front = next;
    flipping = 0;
}

/* Long jobs that draw without polling input never reach ui_flip: show their progress anyway. */
static void retrace_cb(u32 count)
{
    frames++;
    if (frames - flipped_at >= 20) ui_flip();
}

#ifdef GMW_AUTOTEST
bool ui_test_dump(void)
{
    static int n;
    char name[32];
    snprintf(name, sizeof name, "sd:/shot_%d.yuv", n++);
    for (int i = 0; i < 10; i++) VIDEO_WaitVSync();
    ui_flip();
    FILE *f = fopen(name, "wb");
    if (f) {
        fwrite(front, 1, rmode->fbWidth * rmode->xfbHeight * 2, f);
        fclose(f);
    }
    return true;
}
#endif

static ssize_t discard_write(struct _reent *r, void *fd, const char *ptr, size_t len)
{
    return len;
}

static const devoptab_t discard_tab = { .name = "stderr", .write_r = discard_write };

void ui_init(void)
{
    VIDEO_Init();
    rmode = VIDEO_GetPreferredMode(NULL);
    xfb = MEM_K0_TO_K1(SYS_AllocateFramebuffer(rmode));
    fb_bytes = VIDEO_GetFrameBufferSize(rmode);
    VIDEO_ClearFrameBuffer(rmode, xfb, COLOR_BLACK);
    for (int i = 0; i < 2; i++) {
        fronts[i] = MEM_K0_TO_K1(SYS_AllocateFramebuffer(rmode));
        VIDEO_ClearFrameBuffer(rmode, fronts[i], COLOR_BLACK);
    }
    front = fronts[0];
    g_x0 = (rmode->fbWidth * 5 / 100 + 7) & ~7;
    g_y0 = (rmode->xfbHeight * 5 / 100 + 1) & ~1;
#ifdef _LIBOGC2_REVISION_
    /* libogc2 draws from the buffer's corner (its x / y start only place a CON_InitEx copy) and steps
     * its clears by the console's width: a full-width console from the margin's first line, and the
     * left margin added to every column in goto_raw. */
    console_init((u8 *)xfb + g_y0 * rmode->fbWidth * VI_DISPLAY_PIX_SZ, 0, 0, rmode->fbWidth,
                 rmode->xfbHeight - 2 * g_y0, rmode->fbWidth * VI_DISPLAY_PIX_SZ);
#else
    console_init(xfb, g_x0, g_y0, rmode->fbWidth - 2 * g_x0, rmode->xfbHeight - 2 * g_y0,
                 rmode->fbWidth * VI_DISPLAY_PIX_SZ);
#endif
    /* Libraries (unarr, libpng, libjpeg) print warnings to stderr, which the console would draw
     * over the screen. */
    devoptab_list[STD_ERR] = &discard_tab;
    VIDEO_Configure(rmode);
    VIDEO_SetNextFramebuffer(front);
    VIDEO_SetPostRetraceCallback(retrace_cb);
    VIDEO_SetBlack(false);
    VIDEO_Flush();
    VIDEO_WaitVSync();
    if (rmode->viTVMode & VI_NON_INTERLACE)
        VIDEO_WaitVSync();

    int c, r;
    CON_GetMetrics(&c, &r);
    if (c > 0) g_cols = c;
#ifdef _LIBOGC2_REVISION_
    g_cols = (rmode->fbWidth - 2 * g_x0) / 8;
#endif
    if (r > 0) g_rows = r;
}

int ui_cols(void) { return g_cols; }
int ui_rows(void) { return g_rows; }
int ui_cell_x(int col) { return g_x0 + 8 * col; }
int ui_cell_y(int row) { return g_y0 + 16 * row; }

/* ANSI cursor addressing is 1-based (0-based on libogc2); callers use 0-based cells. */
/* Fields already on screen: ui_field skips one that would draw exactly what is there (same text, same
 * colours), which is most of a redraw after the cursor moves. The cache is thrown away whenever anything
 * else draws (ui_goto, ui_clear), since it can't know what that covered. */
#define FCACHE 512
static struct { short row, col, width; u32 hash, gen; } fcache[FCACHE];
static u32 row_gen[64];

static void goto_raw(int row, int col)
{
    ptr_hide_range(ui_cell_y(row), ui_cell_y(row + 1));
#ifdef _LIBOGC2_REVISION_
    printf("\x1b[%d;%dH", row, col + g_x0 / 8);  /* libogc2's console takes them 0-based */
#else
    printf("\x1b[%d;%dH", row + 1, col + 1);
#endif
}

void ui_goto(int row, int col)
{
    if (row >= 0 && row < 64) row_gen[row]++;        /* what follows may draw anything on this line */
    goto_raw(row, col);
}

/* The "0" that starts each colour ("\x1b[0;31m") clears every attribute including the background,
 * so the current background is tracked and re-applied after each color. */
static int cur_bg = -1;
static int cur_fg = C_WHITE;
static bool cur_bold;
static bool tip_up;                                     /* a splash with its tip is on screen (ui_clear ends it) */

/* the footer hint lines ("A Open  B Back ..."), kept so the pointer can click them (see ui_hint_update) */
static struct { bool on; int col; int fg; bool bold; char text[120]; } hint[2];
static void hints_forget(void) { hint[0].on = hint[1].on = false; }

void ui_clear(void)
{
    ptr_hide();
    hints_forget();
    memset(fcache, 0, sizeof(fcache));
    cur_bg = -1;
    tip_up = false;
    printf("\x1b[0m\x1b[2J");
}

/* the theme's background (set by ui_wipe_with), so the border around the console keeps it after a viewer */
static unsigned wipe_color = COLOR_BLACK;

void ui_wipe(void)
{
    ptr_hide();
    VIDEO_ClearFrameBuffer(rmode, xfb, wipe_color);
    ui_clear();
}

void ui_wipe_with(unsigned color)
{
    ptr_hide();
    wipe_color = color;
    VIDEO_ClearFrameBuffer(rmode, xfb, color);
    ui_clear();
}

void ui_bg(int bg)
{
    cur_bg = bg;
    printf("\x1b[%dm", 40 + bg);
}

void ui_color(int fg, bool bold)
{
    cur_fg = fg;
    cur_bold = bold;
    /* reset first: the console's "0" also puts the text colour back to white, so "30;0" drew black
     * as white (and every highlight's text in the plain text colour) */
    if (colors_current() == 0) {                       /* Classic keeps how it always looked, */
        if (fg == C_BLACK) bold = false;                /* but black text on a bar is black, not gray */
        else if (!bold) fg = C_WHITE;
    }
#ifdef _LIBOGC2_REVISION_
    printf("\x1b[%d%sm", 30 + fg, bold ? ";1" : "");   /* libogc2 takes only "3x" or "3x;1" (bright) */
#else
    printf("\x1b[0;%s%dm", bold ? "1;" : "", 30 + fg);
#endif
    if (cur_bg >= 0)
        printf("\x1b[%dm", 40 + cur_bg);
}

void ui_reset(void)
{
    cur_fg = C_WHITE;
    cur_bold = false;
    cur_bg = -1;
    printf("\x1b[0m\x1b[37;0m\x1b[40m");
}

/* The console font is ASCII only: accented Latin letters lose their accents, curly quotes and
 * dashes go plain, and anything else is one '?'. Never longer than src, so dst may be src. */
static const char *fold(u32 cp, char *one)
{
    static const char latin1[] = "AAAAAA?CEEEEIIII"
                                 "DNOOOOOxOUUUUY??"
                                 "aaaaaa?ceeeeiiii"
                                 "dnooooo/ouuuuy?y";
    static const char ext_a[] = "AaAaAaCcCcCcCcDd"
                                "DdEeEeEeEeEeGgGg"
                                "GgGgHhHhIiIiIiIi"
                                "Ii??JjKkkLlLlLlL"
                                "lLlNnNnNnnNnOoOo"
                                "Oo??RrRrRrSsSsSs"
                                "SsTtTtTtUuUuUuUu"
                                "UuUuWwYyYZzZzZzs";

    switch (cp) {
    case 0xA0: return " ";
    case 0xC6: return "AE";
    case 0xDE: return "Th";
    case 0xDF: return "ss";
    case 0xE6: return "ae";
    case 0xFE: return "th";
    case 0x132: return "IJ";
    case 0x133: return "ij";
    case 0x152: return "OE";
    case 0x153: return "oe";
    case 0x2013: case 0x2014: return "-";
    case 0x2018: case 0x2019: return "'";
    case 0x201C: case 0x201D: return "\"";
    case 0x2026: return "...";
    }

    one[0] = cp >= 0xC0 && cp <= 0xFF ? latin1[cp - 0xC0]
             : cp >= 0x100 && cp <= 0x17F ? ext_a[cp - 0x100]
             : '?';
    one[1] = '\0';
    return one;
}

void ui_ascii(char *dst, size_t n, const char *src)
{
    const u8 *s = (const u8 *)src;
    size_t k = 0;
    while (*s && k + 1 < n) {
        char one[2] = { (char)*s, '\0' };
        const char *out = one;
        u32 cp = *s++;
        if (cp >= 0x80) {
            int more = cp >= 0xF0 ? 3 : cp >= 0xE0 ? 2 : cp >= 0xC0 ? 1 : 0;
            bool bad = cp < 0xC0;
            cp &= 0x3F >> more;
            for (; more && (*s & 0xC0) == 0x80; more--)
                cp = cp << 6 | (*s++ & 0x3F);
            out = bad || more ? "?" : fold(cp, one);
        }
        for (; *out && k + 1 < n; out++)
            dst[k++] = *out;
    }
    if (n)
        dst[k] = '\0';
}

void ui_field(int row, int col, int width, const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    ui_ascii(buf, sizeof(buf), buf);

    if (width < 0)
        width = 0;
    if (width >= (int)sizeof(buf))
        width = sizeof(buf) - 1;
    int len = strlen(buf);
    for (; len < width; len++)
        buf[len] = ' ';
    buf[width] = '\0';
    u32 hv = 2166136261u;
    for (const char *q = buf; *q; q++) hv = (hv ^ (u8)*q) * 16777619u;
    hv = (hv ^ (u32)(cur_fg * 16 + (cur_bold ? 8 : 0) + (cur_bg + 1))) * 16777619u;
    int slot = (row * 37 + col) & (FCACHE - 1);
    bool same = row >= 0 && row < 64 && fcache[slot].gen == row_gen[row] && fcache[slot].row == row + 1 &&
                fcache[slot].col == col && fcache[slot].width == width && fcache[slot].hash == hv;
    if (!same) {
        goto_raw(row, col);
        fputs(buf, stdout);
        if (row >= 0 && row < 64) {
            row_gen[row]++;                          /* this may cover another field on the line */
            fcache[slot].row = row + 1;
            fcache[slot].col = col;
            fcache[slot].width = width;
            fcache[slot].hash = hv;
            fcache[slot].gen = row_gen[row];
        }
    }
    if (row >= g_rows - 2 && row < g_rows && col <= 1 && width >= 20) {
        int k = row - (g_rows - 2);
        hint[k].on = true;
        hint[k].col = col;
        hint[k].fg = cur_fg;
        hint[k].bold = cur_bold;
        snprintf(hint[k].text, sizeof(hint[k].text), "%s", buf);
    }
}

void ui_fill(int row, int col, int width, char c)
{
    char buf[128];
    if (width < 0) width = 0;
    if (width > 127) width = 127;
    memset(buf, c, width);
    buf[width] = '\0';
    ui_goto(row, col);
    fputs(buf, stdout);
}

void ui_bar(int row, int col, int width, int pct, int color)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    int inner = width - 2;
    if (inner < 0) inner = 0;
    if (inner > 120) inner = 120;
    int fill = inner * pct / 100;
    char buf[128];
    buf[0] = '[';
    for (int i = 0; i < inner; i++)
        buf[1 + i] = i < fill ? '#' : '-';
    buf[1 + inner] = ']';
    buf[2 + inner] = '\0';
    ui_goto(row, col);
    ui_color(C_WHITE, false);
    putchar('[');
    ui_color(color, true);
    buf[1 + fill] = '\0';
    fputs(buf + 1, stdout);
    ui_color(C_WHITE, false);
    for (int i = fill; i < inner; i++)
        putchar('-');
    ui_color(C_WHITE, false);
    putchar(']');
}

void ui_fmt_size(char *out, size_t n, u64 bytes)
{
    static const char *units[] = { "B", "KiB", "MiB", "GiB", "TiB" };
    double v = (double)bytes;
    int u = 0;
    while (v >= 1024.0 && u < 4) {
        v /= 1024.0;
        u++;
    }
    if (u == 0)
        snprintf(out, n, "%u B", (unsigned)bytes);
    else
        snprintf(out, n, "%.*f %s", v >= 100 ? 0 : (v >= 10 ? 1 : 2), v, units[u]);
}

/* ---------------------------------------------------------------- boxes */

#define BOX_W_MAX 70

static int wrap_lines(const char *text, int width, char lines[][BOX_W_MAX + 2], int max)
{
    int n = 0;
    const char *p = text;
    while (*p && n < max) {
        /* explicit newline ends the line */
        int len = 0, last_space = -1;
        while (p[len] && p[len] != '\n' && len < width) {
            if (p[len] == ' ')
                last_space = len;
            len++;
        }
        int take = len;
        if (p[len] && p[len] != '\n' && last_space > 0)
            take = last_space;
        memcpy(lines[n], p, take);
        lines[n][take] = '\0';
        n++;
        p += take;
        if (*p == '\n' || *p == ' ')
            p++;
    }
    return n;
}

/* Dialogs are drawn as solid color windows (no ASCII frames): a colored
 * title bar, a blue body and a dark button strip at the bottom. */
#define WIN_BG C_BLUE

/* A problem summary turns its whole window red so it can't be missed. */
static int win_body = WIN_BG;

/* The rainbow flag's stripes, as the Pride theme's colours: red, orange (cyan's place), yellow, green, blue,
 * violet. */
static const int PRIDE_BG[6] = { C_RED, C_CYAN, C_YELLOW, C_GREEN, C_BLUE, C_MAGENTA };


void ui_alert_window(bool on)
{
    win_body = on ? C_RED : WIN_BG;
}

/* The dialog body: the Pride theme's dark background, so all six flag stripes show against it */
static int body(void) { return win_body == WIN_BG && colors_is_pride() ? C_BLACK : win_body; }

static int title_fg(int bar)
{
    return (bar == C_RED || bar == C_BLUE || bar == C_MAGENTA) ? C_WHITE : C_BLACK;
}

static void win_blank(int row, int left, int w, int bg)
{
    ui_bg(bg);
    ui_goto(row, left);
    for (int i = 0; i < w; i++)
        putchar(' ');
}

/* Body text inside the window, padded to the window width. */
static void win_text(int row, int left, int w, int fg, bool bold, const char *s)
{
    ui_bg(body());
    ui_color(fg, bold);
    ui_field(row, left + 2, w - 4, "%s", s);
}

static void win_strip(int row, int left, int w, const char *text)
{
    win_blank(row, left, w, C_CYAN);
    ui_color(C_BLACK, false);
    ui_field(row, left + 2, w - 4, "%s", text);
    ui_reset();
}

/* Draws title bar + body + button strip; returns the first content row. */
static int draw_window(const char *title, int color, int content_rows, int w,
                       const char *strip, int *out_left, int *out_strip_row)
{
    hints_forget();                           /* the screen under the window isn't reachable */
    int h = content_rows + 4;                 /* title, pad, content, pad, strip */
    int top = (g_rows - h) / 2;
    int left = (g_cols - w) / 2;
    if (top < 0) top = 0;
    if (left < 0) left = 0;

    win_blank(top, left, w, color);
    ui_color(title_fg(color), title_fg(color) != C_BLACK);   /* bright black is gray in every theme */
    ui_field(top, left + 2, w - 4, "%s", title ? title : "");
    for (int r = 1; r < h - 1; r++)
        win_blank(top + r, left, w, body());
    if (colors_is_pride()) {                  /* the flag under the title bar */
        ui_goto(top + 1, left);
        for (int x = 0; x < w; x++) {
            ui_bg(PRIDE_BG[x * 6 / w]);
            putchar(' ');
        }
    }
    win_strip(top + h - 1, left, w, strip);
    ui_reset();
    *out_left = left;
    if (out_strip_row)
        *out_strip_row = top + h - 1;
    return top + 2;
}

bool ui_pride_stripe(int i, int n)
{
    if (!colors_is_pride()) return false;
    int s = n > 0 ? i * 6 / n : 0;
    if (s < 0) s = 0;
    if (s > 5) s = 5;
    ui_bg(PRIDE_BG[s]);
    if (s >= 1 && s <= 3) ui_color(C_BLACK, false);     /* dark text on orange, yellow and green */
    else ui_color(C_WHITE, true);
    return true;
}

static int box_width(void)
{
    int w = g_cols - 8;
    return w > BOX_W_MAX ? BOX_W_MAX : w;
}

/* `min_lines`: the window is at least that tall (pages of one box all the same size). */
static void draw_text_box_min(const char *title, int color, const char *text, const char *strip, int extra,
                              int min_lines, int *content_row, int *left)
{
    int w = box_width();
    char lines[16][BOX_W_MAX + 2];
    int n = wrap_lines(text, w - 4, lines, 16);
    int row = draw_window(title, color, (n > min_lines ? n : min_lines) + extra, w, strip, left, NULL);
    for (int i = 0; i < n; i++)
        win_text(row + i, *left, w, C_WHITE, true, lines[i]);
    ui_reset();
    if (content_row)
        *content_row = row + n;
}

static void draw_text_box(const char *title, int color, const char *text,
                          const char *strip, int extra, int *content_row, int *left)
{
    draw_text_box_min(title, color, text, strip, extra, 0, content_row, left);
}

void ui_message(const char *title, int color, const char *text)
{
    ui_message_sfx(title, color, text, color == C_RED ? SFX_ERROR : color == C_YELLOW ? SFX_BONK : color == C_GREEN ? SFX_DONE : SFX_DIALOG);
}

/* ui_message with its own sound: a finished-with-warnings result is yellow but still a success */
void ui_message_sfx(const char *title, int color, const char *text, int sfx)
{
    int left;
    draw_text_box(title, color, text, "A  OK", 0, NULL, &left);
    /* an error, a "can't do that here" or a success; TiVo mode tells them apart */
    if (sfx >= 0) sfx_play(sfx);                        /* -1: the caller already played one */
    if (color == C_RED) wiilight_pattern(WL_BLINK3);
    else wiilight_pulse();
    for (;;) {
        u32 p = DetectInput(IN_DOWN) | ptr_ui_buttons();
        if (p & (WPAD_BUTTON_A | WPAD_BUTTON_B | WPAD_BUTTON_HOME))
            return;
    }
}

bool ui_message_pages_code(const char *title, int color, const char *const *pages, int n,
                           const u32 *code, int code_n)
{
    /* The code is also taken with its first + and - the other way round (+ A - 1 2 - or - A + 1 2 -: the
     * last button stays), and the press that turns to the last page counts as its first button (so -
     * from the first page, then A + 1 2 -, works too). */
    u32 alt[16];
    int got[2] = { 0, 0 };
    if (code_n > 16) code_n = 16;
    for (int k = 0; code && k < code_n; k++)
        alt[k] = k == code_n - 1 ? code[k] : code[k] == WPAD_BUTTON_PLUS ? WPAD_BUTTON_MINUS
               : code[k] == WPAD_BUTTON_MINUS ? WPAD_BUTTON_PLUS : code[k];

    const u32 *codes[2] = { code, alt };
    int i = 0, tall = 0;
    for (int k = 0; k < n; k++) {                 /* every page in a window as tall as the longest */
        char l[16][BOX_W_MAX + 2];
        int c = wrap_lines(pages[k], box_width() - 4, l, 16);
        if (c > tall) tall = c;
    }

    for (;;) {
        char strip[64], head[96];
        int left;
        snprintf(head, sizeof(head), "%s  (%d/%d)", title, i + 1, n);
        snprintf(strip, sizeof(strip), "L / R or - / +  Prev / Next    A  OK");
        draw_text_box_min(head, color, pages[i], strip, 0, tall, NULL, &left);
#ifdef GMW_AUTOTEST
        /* the first page, saved like a viewer's screen */
        if (!code) {
            ui_test_dump();
            return false;
        }
#endif
        for (;;) {
            u32 p = DetectInput(IN_DOWN) | ptr_ui_buttons();

            /* On the last page, presses that follow the code are kept for it instead of flipping the
             * page or closing; the first one off the code works as usual (so a second + in a row
             * still turns the page). A slip partway through can start the code over. */
            if (p && code && i == n - 1) {
                bool kept = false;
                for (int c = 0; c < 2; c++) {
                    const u32 *q = codes[c];
                    if (p == q[got[c]] || (got[c] > 1 && p == q[0])) {
                        got[c] = p == q[got[c]] ? got[c] + 1 : 1;
                        if (got[c] == code_n) return true;
                        kept = true;
                    } else {
                        got[c] = 0;
                    }
                }
                if (kept) continue;
            }

            if (p & (WPAD_BUTTON_A | WPAD_BUTTON_B | WPAD_BUTTON_HOME))
                return false;
            int to = -1;
            if (p & (WPAD_BUTTON_RIGHT | WPAD_BUTTON_PLUS | WPAD_BUTTON_DOWN)) to = (i + 1) % n;
            if (p & (WPAD_BUTTON_LEFT | WPAD_BUTTON_MINUS | WPAD_BUTTON_UP)) to = (i + n - 1) % n;
            if (to >= 0) {
                i = to;
                for (int c = 0; c < 2; c++)     /* arriving on the last page with the code's first button */
                    got[c] = code && i == n - 1 && i != 0 && p == codes[c][0] ? 1 : 0;
                break;
            }
        }
    }
}

static const char *const LOGO[5] = {
    "  ____           _ __  __           _      __        ___ _ ",
    " / ___| ___   __| |  \\/  | ___   __| | ___ \\ \\      / (_|_)",
    "| |  _ / _ \\ / _` | |\\/| |/ _ \\ / _` |/ _ \\ \\ \\ /\\ / /| | |",
    "| |_| | (_) | (_| | |  | | (_) | (_| |  __/  \\ V  V / | | |",
    " \\____|\\___/ \\__,_|_|  |_|\\___/ \\__,_|\\___|   \\_/\\_/  |_|_|",
};

enum { CRAWL_ROWS = 16 };

static void crawl_chrome(const char *title, int color, int row, int left, int w, bool paused)
{
    win_blank(row - 2, left, w, color);
    ui_color(title_fg(color), title_fg(color) != C_BLACK);
    ui_field(row - 2, left + 2, w - 4, "%s%s", title, paused ? "  (paused)" : "");
    char strip[64];
    snprintf(strip, sizeof(strip), "A (hold) Faster   %s %s   B Close", input_btn_name(WPAD_BUTTON_2),
             paused ? "Resume" : "Pause");
    win_strip(row + CRAWL_ROWS + 1, left, w, strip);
}

bool ui_crawl_code(const char *title, int color, const char *text, const u32 *code, int code_n)
{
    enum { ROWS = CRAWL_ROWS, MAXL = 640, SPEED = 30, FAST = 150 };    /* pixels a second, as in the approved mockup */
    u32 alt[16];
    int got[2] = { 0, 0 };
    if (code_n > 16) code_n = 16;
    for (int k = 0; code && k < code_n; k++)    /* also with its first + and - swapped, as in the paged box */
        alt[k] = k == code_n - 1 ? code[k] : code[k] == WPAD_BUTTON_PLUS ? WPAD_BUTTON_MINUS
               : code[k] == WPAD_BUTTON_MINUS ? WPAD_BUTTON_PLUS : code[k];
    const u32 *codes[2] = { code, alt };

    int w = box_width(), tw = w - 4;
    char (*lines)[BOX_W_MAX + 2] = malloc(MAXL * sizeof(*lines));
    u8 *fg = malloc(MAXL);
    char *para = malloc(strlen(text) + 1);
    if (!lines || !fg || !para) {
        free(lines);
        free(fg);
        free(para);
        return false;
    }
    int n = 0;
    for (int i = 0; i < 5; i++, n++) {          /* the logo as one block, so its rows stay lined up */
        snprintf(lines[n], sizeof(lines[n]), "%*s%s", (tw - 59) / 2, "", LOGO[i]);
        fg[n] = C_CYAN;
    }
    for (int i = 0; i < 2; i++, n++) {
        lines[n][0] = '\0';
        fg[n] = C_WHITE;
    }
    for (const char *p = text; *p && n < MAXL;) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        int c = *p == CRAWL_CYAN ? C_CYAN : *p == CRAWL_YELLOW ? C_YELLOW : C_WHITE;
        if (c != C_WHITE) p++, len--;
        memcpy(para, p, len);
        para[len] = '\0';
        int got_n = len ? wrap_lines(para, tw, lines + n, MAXL - n) : 1;
        if (!len) lines[n][0] = '\0';
        for (int k = 0; k < got_n; k++) fg[n + k] = c;
        n += got_n;
        p += len + (e != NULL);
    }
    free(para);

    int body_was = win_body;
    win_body = C_BLACK;                         /* the cyan logo can't be seen on the blue body */
    int left, row = draw_window(title, color, ROWS, w, "", &left, NULL);
    crawl_chrome(title, color, row, left, w, false);

    int line_h = ui_cell_y(1) - ui_cell_y(0);
    int fw = rmode->fbWidth, x = g_x0 + left * 8, y0 = ui_cell_y(row), h = ROWS * line_h;
    u8 *fb = MEM_K1_TO_K0(xfb);
    const float start = -h + 4 * line_h;        /* four rows already up when it opens */
    float pos = start;
    u64 last = gettime();
    bool paused = false, found = false;
    ui_saver_inhibit(true);                     /* it moves by itself: watching it isn't idle */
    for (;;) {
        /* Each frame draws the lines on the rows (one more in the padding row under them), then moves the
         * pixels up by the part of a line the text has risen past. */
        int pix = (int)floorf(pos);
        int top = pix >= 0 ? pix / line_h : -((-pix + line_h - 1) / line_h), off = pix - top * line_h;
        for (int r = 0; r <= ROWS; r++) {
            int k = top + r;
            const char *s = k >= 0 && k < n ? lines[k] : "";
            int len = (int)strlen(s), pad = k < 5 ? 0 : (tw - len) / 2;
            char c[BOX_W_MAX + 2];
            snprintf(c, sizeof(c), "%*s%s", pad > 0 ? pad : 0, "", s);
            row_gen[row + r]++;                 /* the shift below leaves the field cache wrong */
            win_text(row + r, left, w, k >= 0 && k < n ? fg[k] : C_WHITE, true, c);
        }
        if (off) {
            DCInvalidateRange(fb + y0 * fw * 2, (h + line_h) * fw * 2);
            for (int y = y0; y < y0 + h; y++)
                memcpy(fb + (y * fw + x) * 2, fb + ((y + off) * fw + x) * 2, w * 8 * 2);
            DCFlushRange(fb + y0 * fw * 2, h * fw * 2);
        }
        win_blank(row + ROWS, left, w, body());
        ui_reset();

        u32 p = DetectInput(IN_DOWN) | ptr_ui_buttons();
        u64 now = gettime();
        float dt = ticks_to_microsecs(diff_ticks(last, now)) / 1e6f;
        last = now;
        if (dt > 0.1f) dt = 0.1f;               /* after a stall, carry on instead of jumping */
        bool kept = false;
        for (int c = 0; p && code && c < 2; c++) {
            const u32 *q = codes[c];
            if (p == q[got[c]] || (got[c] > 1 && p == q[0])) {
                got[c] = p == q[got[c]] ? got[c] + 1 : 1;
                if (got[c] == code_n) found = true;
                kept = true;
            } else {
                got[c] = 0;
            }
        }
        if (found || (p & (WPAD_BUTTON_B | WPAD_BUTTON_HOME))) break;
        if ((p & WPAD_BUTTON_2) && !kept) {
            paused = !paused;
            crawl_chrome(title, color, row, left, w, paused);
        }
        if (!paused) {
            pos += ((input_held() & WPAD_BUTTON_A) ? FAST : SPEED) * dt;
            if (pos >= n * line_h) pos = start;     /* round again from the bottom */
        }
    }
    ui_saver_inhibit(false);
    win_body = body_was;
    free(lines);
    free(fg);
    return found;
}

void ui_message_pages(const char *title, int color, const char *const *pages, int n)
{
    ui_message_pages_code(title, color, pages, n, NULL, 0);
}

/* "TiVo" in big letters, two full blocks a dot so they come out square, one bright colour a letter. */
static const char *const TIVO_ART[5] = {
    "#####.#.#...#.....",
    "..#.....#...#.###.",
    "..#...#.#...#.#.#.",
    "..#...#..#.#..#.#.",
    "..#...#...#...###.",
};
static const int TIVO_LETTER_COLOR[] = { C_RED, C_YELLOW, C_GREEN, C_CYAN };

static int tivo_letter(int x)                   /* which letter column x of TIVO_ART belongs to */
{
    return x < 6 ? 0 : x < 8 ? 1 : x < 14 ? 2 : 3;
}

void ui_tivo_dialog(bool on, bool saved, bool sounds_on)
{
    char text[400];
    snprintf(text, sizeof(text), "%s%s%s",
             on ? "TiVo mode is on: the interface plays TiVo's sounds instead of MoonShell's. "
                  "The same code on the drive list or the last credits page turns it off again."
                : "TiVo mode is off: MoonShell's sounds are back. "
                  "The code on the drive list or the last credits page brings TiVo back.",
             sounds_on ? "" : "\n\nSound effects are off, so nothing plays: turn them on in the HOME menu.",
             saved ? "" : "\n\nThe setting couldn't be saved on the SD card: it lasts until GodModeWii exits.");
    int w = box_width(), left;
    char lines[16][BOX_W_MAX + 2];
    int n = wrap_lines(text, w - 4, lines, 16);
    ui_clear();                                 /* not the taller credits window around it */
    int row = draw_window("", body(), 6 + n, w, "A  OK", &left, NULL);

    /* the title bar: "TiVo" in its colours, then the state */
    static const char word[] = "TiVo";
    ui_goto(row - 2, left + 2);
    ui_bg(body());
    for (int k = 0; k < 4; k++) {
        ui_color(TIVO_LETTER_COLOR[k], true);
        putchar(word[k]);
    }
    ui_color(C_WHITE, true);
    printf(on ? " MODE ON" : " MODE OFF");

    int art_w = (int)strlen(TIVO_ART[0]) * 2, x0 = left + (w - art_w) / 2;
    for (int r = 0; r < 5; r++)
        for (int x = 0; TIVO_ART[r][x]; x++) {
            if (TIVO_ART[r][x] != '#') continue;
            ui_bg(body());
            ui_color(TIVO_LETTER_COLOR[tivo_letter(x)], true);   /* bright: the full block glyph */
            ui_goto(row + r, x0 + x * 2);
            printf("\xdb\xdb");
        }
    for (int i = 0; i < n; i++)
        win_text(row + 6 + i, left, w, C_WHITE, true, lines[i]);
    ui_reset();
#ifdef GMW_AUTOTEST
    ui_test_dump();
    return;
#endif
    for (;;) {
        u32 p = DetectInput(IN_DOWN) | ptr_ui_buttons();
        if (p & (WPAD_BUTTON_A | WPAD_BUTTON_B | WPAD_BUTTON_HOME))
            return;
    }
}

bool ui_confirm(const char *title, int color, const char *text)
{
    int left;
    draw_text_box(title, color, text, "A  Yes        B  No", 0, NULL, &left);
    sfx_play(SFX_ASK);                                  /* TiVo mode: alert */
    for (;;) {
        u32 p = DetectInput(IN_DOWN) | ptr_ui_buttons();
        /* TiVo mode: thumbs up */
        if (p & WPAD_BUTTON_A) {
            sfx_play(SFX_YES);
            return true;
        }
        if (p & (WPAD_BUTTON_B | WPAD_BUTTON_HOME)) {
            sfx_play(SFX_NO);
            return false;
        }
    }
}

int ui_menu(const char *title, const char **items, const bool *enabled, int n, int start)
{
    return ui_menu_ex(title, items, enabled, n, start, "A  Select        B  Back");
}

int ui_menu_ex(const char *title, const char **items, const bool *enabled, int n, int start,
               const char *strip)
{
    int w = 0;
    for (int i = 0; i < n; i++)
        if ((int)strlen(items[i]) > w) w = strlen(items[i]);
    w += 10;
    if (w < 34) w = 34;
    if (w > g_cols - 4) w = g_cols - 4;
    int sel = start;
    if (sel < 0 || sel >= n) sel = 0;
    int max_rows = g_rows - 8;
    int view = n < max_rows ? n : max_rows;
    int scroll = 0;
    int left, row;
    bool first = true;
    int last_hover = -1;

    for (;;) {
        if (sel < scroll) scroll = sel;
        if (sel >= scroll + view) scroll = sel - view + 1;
        if (first) {
            row = draw_window(title, C_CYAN, view, w, strip, &left, NULL);
            first = false;
        }
        for (int i = 0; i < view; i++) {
            int idx = scroll + i;
            bool on = idx == sel;
            ui_bg(on ? C_CYAN : WIN_BG);
            if (on)                          ui_color(C_BLACK, false);
            else if (enabled && !enabled[idx]) ui_color(C_WHITE, false);
            else                             ui_color(C_WHITE, true);
            ui_field(row + i, left + 1, w - 2, "  %s", items[idx]);
        }
        ui_reset();

        u32 p = input_pressed() | ptr_ui_buttons();
        /* a held d-pad button owns the cursor: the pointer drifting over another row must not pull it back */
        int hov = input_dpad_held() ? -1 : ptr_hover_item(row, view, left + 1, left + w - 1, &last_hover);
        int hit = ptr_item_at(row, view, left + 1, left + w - 1);
        if (hov >= 0 && scroll + hov != sel) {
            sel = scroll + hov;
            if (!p) continue;
        }
        if ((p & WPAD_BUTTON_A) && hit >= 0) sel = scroll + hit;
        if (p & WPAD_BUTTON_UP)   sel = (sel + n - 1) % n;
        if (p & WPAD_BUTTON_DOWN) sel = (sel + 1) % n;
        /* page up / down, like the file browser */
        if (p & WPAD_BUTTON_LEFT)  sel = sel - view < 0 ? 0 : sel - view;
        if (p & WPAD_BUTTON_RIGHT) sel = sel + view >= n ? n - 1 : sel + view;
        if (p & WPAD_BUTTON_A)    return sel;
        if (p & WPAD_BUTTON_B)    return -1;
        if (p & WPAD_BUTTON_HOME) return UI_MENU_HOME;
    }
}

/* Character roller: the Wii has no keyboard, so names are spun like a
 * slot machine. Up/Down changes the char, Left/Right moves, 1 deletes. */
static const char CHARSET[] =
    " abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
    ".-_()[]+,!#&'@~";

/* The on-screen keyboard only offers the characters the field's roller has. */
static bool osk_charset_filter(uint32_t cp, void *user)
{
    return cp > 0 && cp < 128 && strchr((const char *)user, (int)cp) != NULL;
}

/* + in a text field: the Wii-style on-screen keyboard (libwiiosk) over the field, pointed at with
 * the Wii Remote. It draws with GX into the back buffer and puts the picture back when it closes;
 * the retrace flips are held off meanwhile so they do not copy its frames to the screen. No sound
 * and no word prediction. Returns true and replaces buf when OK was pressed. */
static bool osk_edit(const char *title, char *buf, int maxlen, const char *charset, bool allow_empty)
{
    char out[256];
    if (maxlen > (int)sizeof out - 1) maxlen = sizeof out - 1;

    osk_config c;
    memset(&c, 0, sizeof c);
    c.title = title;
    c.initial = buf;
    c.max_chars = maxlen;
    c.layout = OSK_SystemLayout();
    c.flags = OSK_FLAG_GX_READY | OSK_FLAG_NO_DICTIONARY | (allow_empty ? 0 : OSK_FLAG_REQUIRE_TEXT);
    c.filter = osk_charset_filter;
    c.user = (void *)charset;

    ptr_hide();
    model_gx_init();
    flipping = 1;
    osk_status st = OSK_Prompt(&c, rmode, xfb, out, sizeof out);
    flipping = 0;
    ptr_begin(); /* the keyboard set the Wii Remote's data format and pointer area for itself */
    input_flush(); /* the A that pressed OK is not also the field's OK */
    if (st != OSK_STATUS_DONE) return false;

    int n = 0;
    for (const char *q = out; *q && n < maxlen; q++)
        if (osk_charset_filter((unsigned char)*q, (void *)charset)) buf[n++] = *q;
    buf[n] = '\0';
    return true;
}

static bool text_input(const char *title, char *buf, int maxlen, const char *charset,
                       bool allow_empty)
{
    int w = box_width();
    int len = strlen(buf);
    int pos = len ? len - 1 : 0;
    int left, strip_row;
    int row = draw_window(title, C_CYAN, 4, w, "A  OK     B  Cancel", &left, &strip_row);
    win_text(row + 2, left, w, C_CYAN, true, "U/D char  L/R move  - jump  1 del  2 space  + keyboard");

    for (;;) {
        int vis = w - 6;
        int off = pos >= vis ? pos - vis + 1 : 0;
        ui_goto(row, left + 2);
        for (int i = 0; i < vis; i++) {
            int idx = off + i;
            char c = idx < len ? buf[idx] : ' ';
            if (idx == pos) {
                ui_bg(C_CYAN);
                ui_color(C_BLACK, false);
            } else {
                ui_bg(C_BLACK);
                ui_color(C_YELLOW, true);
            }
            putchar(c);
        }
        ui_bg(WIN_BG);
        ui_color(C_WHITE, false);
        ui_field(row + 1, left + 2, w - 4, "%d / %d characters", len, maxlen);
        ui_reset();

        u32 p = input_pressed();
        int cs = (int)strlen(charset);
        int step = 0;
        if (p & WPAD_BUTTON_UP) step = 1;
        if (p & WPAD_BUTTON_DOWN) step = -1;
        if (p & WPAD_BUTTON_MINUS) step = 10;
        if (p & WPAD_BUTTON_PLUS) {
            if (osk_edit(title, buf, maxlen, charset, allow_empty)) {
                len = strlen(buf);
                pos = len ? len - 1 : 0;
            }
            continue;
        }

        if (step) {
            if (pos >= len) {
                if (len >= maxlen) continue;
                buf[len++] = 'a';
                buf[len] = '\0';
            }
            const char *f = strchr(charset, buf[pos]);
            int idx = f ? (int)(f - charset) : 0;
            idx = ((idx + step) % cs + cs) % cs;
            buf[pos] = charset[idx];
        }

        if (p & WPAD_BUTTON_RIGHT) {
            if (pos < len - 1) pos++;
            else if (len < maxlen && pos == len - 1) {
                buf[len++] = 'a';
                buf[len] = '\0';
                pos++;
            }
        }
        if (p & WPAD_BUTTON_LEFT) { if (pos > 0) pos--; }

        if (p & WPAD_BUTTON_2) {
            if (len < maxlen) {
                memmove(buf + pos + 1, buf + pos, len - pos + 1);
                buf[pos] = ' ';
                len++;
            }
        }
        if (p & WPAD_BUTTON_1) {
            if (pos < len) {
                memmove(buf + pos, buf + pos + 1, len - pos);
                len--;
                if (pos >= len && pos > 0) pos--;
            }
        }

        if (p & WPAD_BUTTON_A) {
            while (!allow_empty && len > 0 && buf[len - 1] == ' ') buf[--len] = '\0';
            return allow_empty || len > 0;
        }
        if (p & (WPAD_BUTTON_B | WPAD_BUTTON_HOME))
            return false;
    }
}

bool ui_text_input(const char *title, char *buf, int maxlen)
{
    return text_input(title, buf, maxlen, CHARSET, false);
}

/* For file contents: every printable ASCII character, and an empty result is fine. */
static const char EDIT_CHARSET[] =
    " abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
    ".-_()[]+,!#&'@~:/\\;=<>?*\"$%^{}|`";

bool ui_text_edit(const char *title, char *buf, int maxlen)
{
    return text_input(title, buf, maxlen, EDIT_CHARSET, true);
}

/* ---------------------------------------------------------------- splash */

/* One tip under the logo, a different one each time the splash is drawn (start-up, drive scans, disc reads). */
static const char *const TIPS[] = {
    "Press HOME to open the menu for drives, discs, saves, console and settings.",
    "Press 2 on a file or folder to open its Actions menu.",
    "Hold B to cancel a copy; half-written files are cleaned up.",
    "Press 1 and 2 together to save a screenshot as a PNG.",
    "While something loads, 1 and 2 go back and forth through these tips.",
    "Screenshots are saved in GodModeWii/screenshots/ on the card.",
    "Multi-select files, then copy, cut or delete them all at once.",
    "Select all, deselect all and invert selection are in Actions > Select.",
    "Info on a folder shows its total size; disk usage lists what takes the most space.",
    "Disk usage gives each item in a folder a bar and a percentage of the folder's total.",
    "The text editor and hex editor (for raw bytes) only write your edits when you save.",
    "Copy a file, then pick another and use Actions > View / edit > Compare with the copied file (hex).",
    "The hex comparison puts both files side by side and draws the bytes that differ in red.",
    "To zip a file, a folder or your marked items, use Actions > More.",
    "Archives open like folders: zip, 7z, RAR, U8, RARC and more.",
    "The app looks inside a file to pick the right viewer, so a wrong file name does not matter.",
    "Disc images (ISO, GCM, WBFS, CISO, RVZ, WIA) open like folders.",
    "WADs (Wii installer files) open like folders, decrypted, so you can look inside them.",
    "BootMii backups (nand.bin) and content.bin files also open like folders, decrypted.",
    "3D models (BRRES, J3D and more) open in a viewer with lighting and textures.",
    "Images open in every GX (Wii graphics) format, plus PNG, JPEG, WebP, GIF and more.",
    "Wii banners and layouts (BRLYT) play their animations (BRLAN).",
    "The audio player fast-forwards and rewinds.",
    "Tracker music files (.mod, .s3m, .xm, .it) play right in the file browser.",
    "MIDI files play through SoundFonts (banks of instrument sounds).",
    "Mobiclip, THP and Flipnote videos play with sound.",
    "Title info shows the ID, version, IOS (system software) and region of WADs and titles.",
    "Copying from a disc carries on past read errors and lists bad sectors.",
    "Files marked read-only on a card can still be deleted.",
    "Point at the hints along the bottom and press A to use them.",
    "Up to 8 USB drives or partitions work at once, hubs and card readers included.",
    "FAT, FAT32, exFAT and NTFS drives can be read and written.",
    "Linux, Mac and Wii U drives (ext2/3/4, HFS+, APFS, XFS, OpenZFS, WFS) open read-only.",
    "Disk images and drive partitions open like folders.",
    "GameCube memory cards can be copied to and from as .gci files.",
    "Wii U USB drives are read with the keys saved by GodModeU, the Wii U app.",
    "keys:/ is a drive that holds your console's keys.",
    "Install WADs to the NAND (the Wii's internal storage), an emulated NAND or the SD card.",
    "Before a WAD is installed, it is checked for anything that could brick your Wii.",
    "An emulated NAND (Wii storage on a card or drive) can use neek2o, uneek, WiiFlow or Dolphin layouts.",
    "WADs can go to the SD card as content.bin (wad2bin), using none of the Wii's internal storage.",
    "When DLC (downloadable content) goes to the SD card, older games like Rock Band 2 can use a null key.",
    "DLC WADs with missing pieces can still be installed.",
    "A DLC WAD can be split into one small WAD per song.",
    "Install Wii Menu themes (.csm, .mym); backups are made first.",
    "A .mym can be turned into a .csm without touching the NAND.",
    "Launching a .dol or .elf app gives it any arguments listed in its meta.xml.",
    "To add a favorite app to the HOME menu, use Actions > More > Add to HOME menu favorites.",
    "Programs made for Wii development consoles also run on a normal Wii.",
    "Boot a Wii game disc with TinyLoad from the Discs menu.",
    "Dump (copy) a GameCube, Wii, DVD-Video or CD disc to an ISO file.",
    "A dump shows a percentage while it runs.",
    "Dual layer Wii discs can be dumped as well.",
    "Dumps can be split into parts, because FAT32 drives can't hold files over 4 GB.",
    "A clean dump (one with no read errors) can be checked against Redump's database.",
    "Redump's datfile (its list of known-good dumps) is downloaded once and kept on the card.",
    "Copy a disc straight to a blank DVD-R in a USB burner.",
    "Burn a dumped ISO to a DVD-R in a USB burner.",
    "Quick actions are disc dumps with your settings saved, in quick_actions.txt on the card.",
    "Installing a WAD never deletes your saves, and they are backed up first.",
    "Export all saves as folders or data.bin files.",
    "A data.bin save can be imported even for a never-started game.",
    "Back up the whole NAND (the Wii's internal storage) as a BootMii nand.bin, no BootMii needed.",
    "You can also back up only the console keys.",
    "The Console menu shows your Wii's model, region, serial number and boot1/boot2 (startup code) info.",
    "You can edit setting.txt (your Wii's region, model and serial number); it is backed up first.",
    "In the Console menu, you can install or update HBC Reborn (the Homebrew Channel) from GitHub.",
    "In the Console menu, install the GodModeWii channel (a Wii Menu icon) for Wii or vWii.",
    "In the Console menu, install the d2x cIOS (a custom IOS for homebrew) in one go over the network.",
    "In the Console menu, scan which IOS (system software) you have, then install the missing patched ones.",
    "Hold B to stop the disc stress test.",
    "The GPU stress test draws patterns so you can watch the screen for dots, which some old consoles show.",
    "In the GPU test, press 2 for the previous pattern or 1 to stay on this one.",
    "The RAM test writes patterns over free memory and reads them back.",
    "The drive info screen shows your disc drive's firmware ID.",
    "The FTP server lets your computer reach the Wii's files. Pick Read-only to just browse and download.",
    "In FTP Read/write mode, the server can unpack uploaded archives to install apps.",
    "FTP and Wiiload only accept connections from your home network, not the internet.",
    "Wiiload lets you send apps, WADs and files from your computer to the Wii.",
    "In Miis, browse the plaza, the Mii Parade (Miis your Wii has met) and the ten Miis on each Wii Remote.",
    "A Mii can be shown as a QR code for Mii Maker on a 3DS or Wii U.",
    "In Miis, press Minus (-) on a Mii and pick Gold pants on / off to make it special or normal.",
    "A whole folder of Mii files can be imported at once.",
    "Sketchpad works with a pointer, mouse, pen tablet or uDraw tablet.",
    "Voice memos record with a Wii Speak or a USB microphone.",
    "The IR remote tool turns the Wii's sensor bar into a remote for your TV, receiver or set-top box.",
    "Boot BootMii or Priiloader's menu from HOME > Exit / power.",
    "The top bar has a clock, so you can check the time while you browse.",
    "The alarm clock beeps and flashes the disc slot light.",
    "The alarm clock also has a Sleep timer that plays white noise for 15 to 90 minutes.",
    "This app comes bundled with a scientific calculator.",
    "Settings has color themes; pick one that suits your screen.",
    "Sound effects and the disc slot light can each be turned off.",
    "Settings > Screensaver sets when the screen saver starts.",
    "Settings > Check for updates now looks for a new version whenever you ask.",
    "Update checks run in the background, so you can start the app fast.",
    "The NAND (internal storage) stays locked until you enter the Konami code, unless Risky Mode is always on.",
    "The brick guard refuses changes that would certainly brick the Wii.",
    "The colored tag in the top bar (SAFE, UNLOCKED, CONSOLE DATA or FORCED) shows how much the app is allowed to change.",
    "All four Wii Remotes and four GameCube pads can be used at once.",
    "Classic Controller, keyboard, PS3 pad and Wii U GamePad all work.",
    "With no controller connected, you can use the Wii's own Power and Reset buttons in the menus.",
    "GodModeWii works on a Wii U in vWii mode.",
    "If the Homebrew Channel can't read your drive, HOME > Tools can format it as FAT32.",
    "Send an app archive (.zip, .7z or .rar) with Wiiload or FTP and it installs to apps/.",
    "Actions > More > Back up as WAD saves an installed title as a WAD, the way YABDM does.",
    "Press A on a drive to open it; B goes back up.",
    "A hint along the bottom doubles as a button: point and press A.",
    "Back up your NAND (the Wii's internal storage) first, because changing it can brick the console.",
    "In the Console menu, Controller battery levels shows each remote's battery as a percentage.",
    "This tip is a bit of a secret: try the Konami code on the list of drives.",
    "Quick install in the Console menu downloads Priiloader, Homebrew Browser and more for you.",
    "Hold B to stop a download.",
    "Try marking a file named Mark.",
    "If a download drops in Quick install, it is tried up to three times in all.",
    "NAND backups are saved in GodModeWii/nand on your card.",
    "NAND backups are named after your console's serial number, like the keys backup.",
    "Disc dumps and their info files are saved in GodModeWii/dumps.",
    "Try to delete something from a disc, and read what it says.",
    "A dual layer DVD dump gets an .mds file next to the ISO, for burning programs.",
    "The screensaver stays off while a disc dump, a NAND backup or the FTP server is running.",
    "Settings > Show the screensaver now starts it straight away.",
    "Installing WiiLink channels asks you first if you pick a region other than your Wii's.",
    "The patched IOS screen lists each IOS it will install before it starts.",
    "Some screens have a secret. The list of drives has one.",
    "Deleting always asks first, and it cannot be undone.",
    "Try making a folder named pride and see what happens.",
    "The info file beside a dump lists every sector the drive could not read.",
    "Copy, cut and paste work between drives, for example from USB to the SD card.",
    "When you set the clock from the internet (HOME > Tools), you can pick a different time zone first.",
    "Point your Wii Remote at the screen and press A to click an item.",
    "Keep a copy of your NAND backup somewhere other than the Wii's SD card.",
    "Quick install downloads its app list fresh each time, so it is never out of date.",
    "Some tips are hints, not instructions. Try things.",
    "The Homebrew Browser in Quick install lets you download more apps right on the Wii.",
    "You can look inside a zip file without unpacking it: open it like a folder.",
    "Each Wii Remote's battery is shown as a percentage, not just four bars.",
    "The Console menu can also install the Homebrew Channel and the GodModeWii channel.",
    "If something looks wrong on your TV, tell us on GitHub and say what kind of TV it is.",
};

/* British spelling for the areas that use it; the tips are written in American. */
static bool uk_spelling(void)
{
    s32 a = CONF_GetArea();
    return a == CONF_AREA_EUR || a == CONF_AREA_AUS || a == CONF_AREA_SAF || a == CONF_AREA_HKG || a == CONF_AREA_ASI;
}

/* A file name or path stays as it is (#43): a word inside one ("favorites.txt", "GodModeWii/colors", "fav_color")
 * is never respelled. A token is the run of characters between spaces, quotes and brackets. */
static bool in_file_name(const char *start, const char *at)
{
    const char *a = at, *z = at;
    while (a > start && !strchr(" \t\n\"'()[]<>,;", a[-1])) a--;
    while (*z && !strchr(" \t\n\"'()[]<>,;", *z)) z++;
    for (const char *q = a; q < z; q++) {
        if (*q == '/' || *q == '\\' || *q == '_' || *q == ':') return true;
        if (*q == '.' && q + 1 < z && isalnum((unsigned char)q[1])) return true;   /* an extension; not a full stop */
    }
    return false;
}

static void localize(char *out, size_t n, const char *in)
{
    /* longer forms first: "centered" is "centred", not "centreed" */
    static const char *const US[] = { "centered", "Centered", "centering", "Centering", "color", "Color", "favorite",
                                      "Favorite", "gray", "Gray", "center", "Center" };
    static const char *const UK[] = { "centred", "Centred", "centring", "Centring", "colour", "Colour", "favourite",
                                      "Favourite", "grey", "Grey", "centre", "Centre" };
    bool uk = uk_spelling();
    const char *start = in;
    size_t o = 0;
    for (; *in && o + 8 < n;) {
        bool hit = false;
        bool word_start = in == start || !isalnum((unsigned char)in[-1]);
        for (size_t k = 0; uk && word_start && k < sizeof(US) / sizeof(US[0]) && !hit; k++) {
            size_t l = strlen(US[k]);
            if (!strncmp(in, US[k], l) && !in_file_name(start, in)) {
                o += snprintf(out + o, n - o, "%s", UK[k]);
                in += l;
                hit = true;
            }
        }
        if (!hit) out[o++] = *in++;
    }
    out[o] = '\0';
}

/* Text written in American spelling, in British for the areas that use it. Several results can be live at once. */
const char *ui_spell(const char *us)
{
    static char buf[8][1400];
    static int k;
    char *o = buf[k++ & 7];
    localize(o, sizeof buf[0], us);
    return o;
}

/* The tip on the splash. A progress screen redraws often, so the tip holds still for 8 seconds; 1 and 2 page
 * through them by hand (#31) while a load updates the splash. */
#define N_TIPS (sizeof(TIPS) / sizeof(TIPS[0]))
static unsigned tip;                                    /* 1-based, 0 before the first splash */
static u64 tip_at;
static int tip_row;
static bool tip_two;                                    /* the tip on screen takes two rows */
static int busy_depth;                                  /* the loading box (below) covers the tip */
static bool busy_shown;

static void tip_draw(bool advance)
{
    u64 now = ticks_to_millisecs(gettime());
    if (!tip) tip = (unsigned)(now / 7) % N_TIPS + 1;
    else if (advance && now - tip_at >= 8000) tip++;
    if (!tip_at || (advance && now - tip_at >= 8000)) tip_at = now;
    const char *t = TIPS[(tip - 1) % N_TIPS];
    char l1[128], l2[128] = "";
    char tl[128];
    localize(tl, sizeof tl, t);
    snprintf(l1, sizeof l1, "Tip: %s", tl);
    int lim = g_cols - 4;
    if ((int)strlen(l1) > lim) {                        /* too long for one row: break at a space */
        int k = lim;
        while (k > 0 && l1[k] != ' ') k--;
        snprintf(l2, sizeof l2, "%s", l1 + k + 1);
        l1[k] = '\0';
    }
    ui_color(C_MAGENTA, true);
    ui_field(tip_row, 0, g_cols - 1, "%*s%s", (g_cols - (int)strlen(l1)) / 2, "", l1);
    if (l2[0] || tip_two) ui_field(tip_row + 1, 0, g_cols - 1, "%*s%s", l2[0] ? (g_cols - (int)strlen(l2)) / 2 : 0, "", l2);
    tip_two = l2[0] != 0;
    ui_reset();
}

/* 1 and 2 on a splash that a load keeps redrawing: the previous or the next tip, held for another 8 seconds. Only
 * what calls this, ui_busy_tick or ui_splash_status during the load gets here, so a load that doesn't redraw reacts
 * at its next redraw. */
void ui_tip_keys(void)
{
    static u64 last;
    if (!tip_up || !tip || (busy_depth && busy_shown)) return;
    u64 now = ticks_to_millisecs(gettime());
    if (now - last < 30) return;
    last = now;
    u32 k = input_loading_keys();
    if (!k) return;
    unsigned cur = (tip - 1) % N_TIPS;
    cur = (k & WPAD_BUTTON_2) ? (cur + 1) % N_TIPS : (cur + N_TIPS - 1) % N_TIPS;
    tip = cur + 1;
    tip_at = now;
    int sbg = cur_bg, sfg = cur_fg;
    bool sbold = cur_bold;
    tip_draw(false);
    ui_color(sfg, sbold);
    if (sbg >= 0) ui_bg(sbg);
    fflush(stdout);
}

void ui_splash(const char *status) { ui_splash_gap(status, 0); }

/* gap: extra rows between the status line and the tip, for a screen that writes its own lines under the status */
void ui_splash_gap(const char *status, int gap)
{
    ui_clear();
    int r = g_rows / 2 - 6;
    for (int i = 0; i < 5; i++) {
        ui_goto(r + i, (g_cols - 61) / 2);
        ui_color(C_CYAN, true);          /* one solid color for the whole logo */
        fputs(LOGO[i], stdout);
    }
    ui_reset();
    ui_field(r + 7, 0, g_cols - 1, "%*s%s", (g_cols - (int)strlen(status)) / 2, "", status);
    tip_row = r + 10 + gap;
    tip_two = false;
    tip_draw(true);
    tip_up = true;
    ui_reset();
}

/* Only the status line of a splash already on screen, for a progress screen that changes often: the logo and the tip
 * stay as they are (ui_splash clears the whole screen, which shows on a TV as the tip flashing at every step). */
void ui_splash_status(const char *status)
{
    ui_tip_keys();
    ui_reset();
    ui_field(g_rows / 2 + 1, 0, g_cols - 1, "%*s%s", (g_cols - (int)strlen(status)) / 2, "", status);
}

/* ---------------------------------------------------------------- loading box */

static int busy_depth;
static u64 busy_start, busy_last;
static char busy_what[48];
static int busy_pct = -1, busy_frame;
static bool busy_shown;

void ui_busy_begin(const char *what)
{
    if (busy_depth++) return;
    ui_ascii(busy_what, sizeof(busy_what), what ? what : "");
    busy_start = gettime();
    busy_last = 0;
    busy_pct = -1;
    busy_frame = 0;
    busy_shown = false;
}

void ui_busy_end(void)
{
    if (busy_depth > 0 && --busy_depth == 0 && busy_shown) wiilight_off();
}

static void busy_draw(void)
{
    /* under the splash text */
    int w = g_cols - 16 < 50 ? g_cols - 16 : 50, c = (g_cols - w) / 2, r = g_rows / 2 + 3,
        in = w - 4;

    char bar[96], line[128];
    int cells = in - 7;                                  /* "[" cells "] 100%" */
    if (cells > (int)sizeof(bar) - 1) cells = sizeof(bar) - 1;
    if (busy_pct >= 0) {
        int fill = busy_pct * cells / 100;
        for (int i = 0; i < cells; i++) bar[i] = i < fill ? '#' : '.';
    } else {                                             /* a block bouncing back and forth */
        int blk = cells / 5 < 3 ? 3 : cells / 5, span = cells - blk, pos = busy_frame % (2 * span);
        if (pos > span) pos = 2 * span - pos;
        for (int i = 0; i < cells; i++) bar[i] = i >= pos && i < pos + blk ? '#' : '.';
    }

    bar[cells] = 0;
    static const char spin[] = "|/-\\";
    ui_bg(C_BLUE);
    ui_color(C_WHITE, true);
    ui_fill(r, c, w, ' ');
    ui_field(r, c + 1, w - 2, "+%.*s+", w - 4,
             "------------------------------------------------------------------------------");

    snprintf(line, sizeof(line), "Loading %s %c", busy_what, spin[busy_frame & 3]);
    ui_fill(r + 1, c, w, ' ');
    ui_field(r + 1, c + 2, in, "%s", line);

    if (busy_pct >= 0) snprintf(line, sizeof(line), "[%s] %3d%%", bar, busy_pct);
    else
        snprintf(line, sizeof(line), "[%s] %3us", bar,
                 (unsigned)(ticks_to_millisecs(gettime() - busy_start) / 1000));
    ui_fill(r + 2, c, w, ' ');
    ui_color(C_YELLOW, true);
    ui_field(r + 2, c + 2, in, "%s", line);
    ui_color(C_WHITE, true);

    ui_fill(r + 3, c, w, ' ');
    ui_field(r + 3, c + 1, w - 2, "+%.*s+", w - 4,
             "------------------------------------------------------------------------------");
    ui_reset();
    fflush(stdout);
}

void ui_busy_tick(void)
{
    ui_tip_keys();
    if (!busy_depth) return;
    u64 now = gettime();
    if (ticks_to_millisecs(now - busy_start) < 400) return;         /* quick loads show nothing */
    if (busy_shown && ticks_to_millisecs(now - busy_last) < 100) return;
    busy_last = now;
    if (!busy_shown) wiilight_breathe(true);       /* the light breathes with the box, not for quick loads */
    busy_shown = true;
    busy_frame++;
    busy_draw();
}

void ui_busy_progress(u64 done, u64 total)
{
    if (!busy_depth || !total) return;
    busy_pct = done >= total ? 100 : (int)(done * 100 / total);
    ui_busy_tick();
}

/* ---------------------------------------------------------------- clickable footer hints */

typedef struct { int start, end; u32 btn; } hseg;

static u32 key_button(const char *s, int n)
{
    if (n == 1 && s[0] == 'A') return WPAD_BUTTON_A;
    if (n == 1 && s[0] == 'B') return WPAD_BUTTON_B;
    if (n == 1 && s[0] == '1') return WPAD_BUTTON_1;
    if (n == 1 && s[0] == '2') return WPAD_BUTTON_2;
    if (n == 1 && s[0] == '+') return WPAD_BUTTON_PLUS;
    if (n == 1 && s[0] == '-') return WPAD_BUTTON_MINUS;
    if (n == 4 && !strncmp(s, "HOME", 4)) return WPAD_BUTTON_HOME;
    return 0;
}

/* "A Pause  B Stop  1 Repeat": a hint is a key, a space and its meaning; two spaces end it. */
static int hint_segments(int k, hseg *out, int max)
{
    const char *t = hint[k].text;
    int n = 0, i = 0, len = (int)strlen(t);
    while (i < len && n < max) {
        while (i < len && t[i] == ' ') i++;
        if (i >= len) break;
        int st = i;
        while (i < len && !(t[i] == ' ' && i + 1 < len && t[i + 1] == ' ')) i++;
        int en = i;
        while (en > st && t[en - 1] == ' ') en--;
        int ke = st;
        while (ke < en && t[ke] != ' ') ke++;
        u32 b = key_button(t + st, ke - st);
        if (b && ke < en) {
            out[n].start = st;
            out[n].end = en;
            out[n].btn = b;
            n++;
        }
    }
    return n;
}

static int hov_row = -1, hov_start = -1;    /* the highlighted hint */
static u32 hov_btn;

static void hint_paint(int k, int start, int end, bool lit)
{
    int sbg = cur_bg, sfg = cur_fg;
    bool sbold = cur_bold;
    char seg[120];
    snprintf(seg, sizeof(seg), "%.*s", end - start, hint[k].text + start);
    ui_goto(g_rows - 2 + k, hint[k].col + start);
    if (lit) {
        ui_bg(C_CYAN);
        ui_color(C_BLACK, false);
    } else {
        ui_reset();
        ui_color(hint[k].fg, hint[k].bold);
    }
    fputs(seg, stdout);
    ui_reset();
    ui_color(sfg, sbold);
    if (sbg >= 0) ui_bg(sbg);
}

void ui_hint_update(void)
{
    int k = -1, st = -1, en = 0;
    u32 btn = 0;
    int r, c;
    if (ptr_cell(&r, &c) && r >= g_rows - 2 && r < g_rows && hint[r - (g_rows - 2)].on) {
        hseg seg[12];
        int kk = r - (g_rows - 2);
        int n = hint_segments(kk, seg, 12);
        for (int i = 0; i < n; i++)
            if (c >= hint[kk].col + seg[i].start && c < hint[kk].col + seg[i].end) {
                k = kk;
                st = seg[i].start;
                en = seg[i].end;
                btn = seg[i].btn;
            }
    }

    int old_row = hov_row, old_start = hov_start;
    hov_btn = btn;
    if (k == old_row - (g_rows - 2) && st == old_start && old_row >= 0 && k >= 0) return;
    if (old_row >= 0 && hint[old_row - (g_rows - 2)].on) {
        int ok = old_row - (g_rows - 2);
        hseg seg[12];
        int n = hint_segments(ok, seg, 12);
        for (int i = 0; i < n; i++)
            if (seg[i].start == old_start) hint_paint(ok, seg[i].start, seg[i].end, false);
    }
    hov_row = k >= 0 ? g_rows - 2 + k : -1;
    hov_start = st;
    if (k >= 0) hint_paint(k, st, en, true);
}

u32 ui_hint_under(void) { return hov_btn; }

/* ---------------------------------------------------------------- screenshots */
#include <png.h>
#include "pda.h"
#include "vfs.h"

/* What is on the screen, as GodModeWii/screenshots/shot_NNN.png; the path in `out`. */
bool ui_screenshot(char *out, size_t n)
{
    int w = rmode ? rmode->fbWidth : 0, h = rmode ? rmode->xfbHeight : 0;
    const u8 *fb = front ? (const u8 *)front : (const u8 *)xfb;
    char dir[VFS_PATH_MAX];
    if (!w || !h || !pda_dir("screenshots", dir, sizeof(dir), true)) return false;
    for (int i = 1; i < 1000; i++) {
        snprintf(out, n, "%s/shot_%03d.png", dir, i);
        if (access(out, F_OK) != 0) break;
    }

    u8 *rgb = malloc((size_t)w * 3);
    FILE *f = rgb ? fopen(out, "wb") : NULL;
    png_structp png = f ? png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL) : NULL;
    png_infop info = png ? png_create_info_struct(png) : NULL;
    bool ok = false;
    if (info && !setjmp(png_jmpbuf(png))) {
        png_init_io(png, f);
        png_set_IHDR(png, info, w, h, 8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
                     PNG_FILTER_TYPE_DEFAULT);
        png_write_info(png, info);
        for (int y = 0; y < h; y++) {
            const u8 *row = fb + (size_t)y * w * 2;      /* front and xfb are already uncached (K1) pointers */
            for (int x = 0; x < w; x += 2) {                 /* YUY2: Y0 U Y1 V */
                int y0 = row[x * 2] - 16, u = row[x * 2 + 1] - 128, y1 = row[x * 2 + 2] - 16, v = row[x * 2 + 3] - 128;
                for (int k = 0; k < 2; k++) {
                    int yy = (k ? y1 : y0) * 298, r = (yy + 409 * v + 128) >> 8,
                        g = (yy - 100 * u - 208 * v + 128) >> 8, b = (yy + 516 * u + 128) >> 8;
                    u8 *p = rgb + (x + k) * 3;
                    p[0] = r < 0 ? 0 : r > 255 ? 255 : r;
                    p[1] = g < 0 ? 0 : g > 255 ? 255 : g;
                    p[2] = b < 0 ? 0 : b > 255 ? 255 : b;
                }
            }
            png_write_row(png, rgb);
        }
        png_write_end(png, NULL);
        ok = true;
    }

    if (png) png_destroy_write_struct(&png, info ? &info : NULL);
    if (f) fclose(f);
    if (!ok && f) remove(out);
    free(rgb);
    return ok;
}


/* ---------------------------------------------------------------- the screensaver
 * After a few idle minutes (Settings), text rain with the name and the time bouncing over it. Drawn into the back
 * buffer at each input poll, so the screen underneath keeps running (music keeps playing); the first press only
 * wakes it, and the screen comes back exactly as it was (its pixels, the draw cache and the footer hints). */
#define SAVER_SETTING GMW_DIR "/screensaver"
#define SAVER_NAME "GodModeWii"
#define SAVER_DROPS 40
static int saver_min = 5;                     /* 0: never by itself */
static bool saver_on;
static u64 saver_idle_since, saver_frame, saver_last_poll;
static u8 *saver_fb;
static struct { short row, col, width; u32 hash, gen; } saver_fcache[FCACHE];
static u32 saver_row_gen[64];
static struct { bool on; int col; int fg; bool bold; char text[120]; } saver_hint[2];
static struct { int col, y16, speed; char ch[8]; } drop[SAVER_DROPS];
#define BOX_W 144                             /* 18 cells of 8 pixels */
#define BOX_H 64                              /* 4 rows of 16 */
static int box_x, box_y, box_dx = 1, box_dy = 1, box_color = C_CYAN;   /* in pixels: it moves every frame */
static u32 box_px[BOX_H][BOX_W / 2];
static u32 saver_seed = 0x1234567;

static u32 saver_rand(void)
{
    saver_seed = saver_seed * 1103515245u + 12345u;
    return saver_seed >> 8;
}
static u64 saver_now(void) { return ticks_to_millisecs(gettime()); }
static char saver_char(void)
{
    static const char s[] = "0123456789ABCDEF<>#$%&*+=?@";
    return s[saver_rand() % (sizeof(s) - 1)];
}

static void drop_reset(int i, bool anywhere)
{
    drop[i].col = saver_rand() % g_cols;
    drop[i].y16 = anywhere ? (int)(saver_rand() % (g_rows * 16)) : -(int)(saver_rand() % (g_rows * 16));
    drop[i].speed = 1 + saver_rand() % 4;       /* 1/16 row a frame: about 4 to 15 rows a second */
    for (int k = 0; k < 8; k++) drop[i].ch[k] = saver_char();
}

void ui_saver_load(void)
{
    FILE *f = fopen(SAVER_SETTING, "r");
    int m;
    if (f && fscanf(f, "%d", &m) == 1 && m >= 0 && m <= 60) saver_min = m;
    if (f) fclose(f);
    saver_idle_since = saver_now();
}

int ui_saver_minutes(void) { return saver_min; }
bool ui_saver_active(void) { return saver_on; }

void ui_saver_set_minutes(int m)
{
    saver_min = m;
    mkdir("sd:/apps", 0777);
    mkdir(GMW_DIR, 0777);
    FILE *f = fopen(SAVER_SETTING, "w");
    if (f) {
        fprintf(f, "%d\n", m);
        fclose(f);
    }
}

/* IPL.SADR byte 0 is the country (WiiBrew "Country Codes"). Where 12-hour is the custom: US, Canada, Mexico, Colombia,
 * Australia, New Zealand, Philippines, India, Egypt, Saudi Arabia, Taiwan, South Korea, Hong Kong, Malaysia. */
bool ui_clock_24h(void)
{
    static int c = -1;
    if (c < 0) {
        static const u8 h12[] = { 49, 18, 36, 21, 65, 95, 155, 169, 170, 174, 128, 136, 144, 156 };
        u8 b[0x1100];
        s32 n = CONF_GetLength("IPL.SADR");
        c = 0;
        if (n >= 1 && n <= (s32)sizeof(b) && CONF_Get("IPL.SADR", b, n) == n) {
            c = 1;
            for (unsigned i = 0; i < sizeof(h12); i++)
                if (b[0] == h12[i]) c = 0;
        }
    }
    return c;
}

static bool saver_pending;
static int saver_hold;
void ui_saver_inhibit(bool on)
{
    saver_hold += on ? 1 : saver_hold > 0 ? -1 : 0;
    if (!saver_hold) saver_idle_since = saver_now();    /* the idle count starts when the job ends */
}
void ui_saver_start(void) { saver_pending = true; }   /* at the next idle poll, once the screen has drawn itself */

static void saver_begin(void)
{
    saver_pending = false;
    if (saver_on || !xfb) return;
    saver_fb = malloc(fb_bytes);
    if (saver_fb) {
        DCInvalidateRange(MEM_K1_TO_K0(xfb), fb_bytes);
        memcpy(saver_fb, MEM_K1_TO_K0(xfb), fb_bytes);
    }
    memcpy(saver_fcache, fcache, sizeof(fcache));
    memcpy(saver_row_gen, row_gen, sizeof(row_gen));
    memcpy(saver_hint, hint, sizeof(hint));
    saver_seed ^= (u32)gettime();
    for (int i = 0; i < SAVER_DROPS; i++) drop_reset(i, true);
    box_x = g_x0 + saver_rand() % (rmode->fbWidth - 2 * g_x0 - BOX_W);
    box_y = g_y0 + saver_rand() % (rmode->xfbHeight - 2 * g_y0 - BOX_H);
    saver_frame = 0;
    saver_on = true;
}

static void saver_stop(void)
{
    saver_on = false;
    if (saver_fb) {
        memcpy(MEM_K1_TO_K0(xfb), saver_fb, fb_bytes);
        DCFlushRange(MEM_K1_TO_K0(xfb), fb_bytes);
        free(saver_fb);
        saver_fb = NULL;
    }
    memcpy(fcache, saver_fcache, sizeof(fcache));
    memcpy(row_gen, saver_row_gen, sizeof(row_gen));
    memcpy(hint, saver_hint, sizeof(hint));
    if (!saver_fb) for (int i = 0; i < 64; i++) row_gen[i]++;   /* nothing kept: let the screen draw itself again */
    cur_bg = -1;
    printf("\x1b[0m");
}

static void saver_box_blit(void);

/* Before each flip: the next frame. */
void ui_saver_draw(void)
{
    if (!saver_on) return;
    saver_frame++;
    /* its saved pixels are last frame's: put back mid-draw they flash old glyphs */
    ptr_hide();

    VIDEO_ClearFrameBuffer(rmode, xfb, wipe_color);     /* the theme's background, out to the edges */
    memset(fcache, 0, sizeof(fcache));
    cur_bg = -1;
    printf("\x1b[0m\x1b[2J");

    box_x += box_dx;                            /* 60 times a second, a pixel at a time */
    box_y += box_dy;
    if (box_y <= g_y0 || box_y >= rmode->xfbHeight - g_y0 - BOX_H) {
        box_dy = -box_dy;
        box_color = 1 + (box_color % 6);
    }
    if (box_x <= g_x0 || box_x >= rmode->fbWidth - g_x0 - BOX_W) {
        box_dx = -box_dx;
        box_color = 1 + (box_color % 6);
    }

    time_t t = time(NULL);
    struct tm tmv;
    char clock[24] = "";
    if (t >= 1000000000 && localtime_r(&t, &tmv))
        strftime(clock, sizeof(clock), ui_clock_24h() ? "%H:%M" : "%I:%M %p", &tmv);

    /* the box is drawn as text in the top corner, copied out, and put back at its pixel position over the rain */
    int fw, fh;
    u8 *fb = ui_framebuffer(&fw, &fh);
    ui_bg(C_BLACK);
    ui_color(box_color, true);
    goto_raw(0, 0);
    fputs("+----------------+", stdout);
    goto_raw(1, 0);
    printf("|%*s%-*s|", (16 - (int)strlen(SAVER_NAME)) / 2, "", 16 - (16 - (int)strlen(SAVER_NAME)) / 2, SAVER_NAME);
    goto_raw(2, 0);
    printf("|%*s%-*s|", (16 - (int)strlen(clock)) / 2, "", 16 - (16 - (int)strlen(clock)) / 2, clock);
    goto_raw(3, 0);
    fputs("+----------------+", stdout);
    ui_reset();

    for (int y = 0; y < BOX_H; y++) {
        u32 *row = (u32 *)(fb + (ui_cell_y(0) + y) * fw * 2) + ui_cell_x(0) / 2;
        memcpy(box_px[y], row, BOX_W * 2);
        for (int x = 0; x < BOX_W / 2; x++) row[x] = wipe_color;
    }

    char one[2] = { 0, 0 };
    for (int i = 0; i < SAVER_DROPS; i++) {
        drop[i].y16 += drop[i].speed;
        int head = drop[i].y16 / 16;
        if (head - 8 >= g_rows) drop_reset(i, false);
        if (!(saver_rand() % 30)) drop[i].ch[saver_rand() % 8] = saver_char();
        for (int k = 0; k < 8; k++) {
            int r = head - k;
            if (r < 0 || r >= g_rows) continue;
            ui_color(k == 0 ? C_WHITE : C_GREEN, k < 4);
            one[0] = drop[i].ch[k];
            goto_raw(r, drop[i].col);
            fputs(one, stdout);
        }
    }
    saver_box_blit();
}

/* Called after the rain is drawn: the box over it. */
static void saver_box_blit(void)
{
    int fw, fh;
    u8 *fb = ui_framebuffer(&fw, &fh);
    for (int y = 0; y < BOX_H; y++)
        memcpy((u32 *)(fb + ((box_y & ~1) + y) * fw * 2) + (box_x & ~1) / 2, box_px[y], BOX_W * 2);
}

/* After each input poll. True: swallow this poll (the press only woke the screen up). */
bool ui_saver_input(bool activity)
{
    u64 now = saver_now();
    if (!saver_idle_since)                      /* the clock counts from the console's start: idle from now on */
        saver_idle_since = now;
    if (saver_last_poll && now - saver_last_poll > 2000)
        saver_idle_since = now;                 /* no polls for a while: a long job was running, not an idle user */
    saver_last_poll = now;
    if (activity) {
        saver_idle_since = now;
        if (saver_on) {
            saver_stop();
            return true;
        }
        return false;
    }
    if (saver_hold) saver_idle_since = now;      /* a long job is running: not idle */
    if (!saver_on && (saver_pending || (saver_min && now - saver_idle_since >= (u64)saver_min * 60000))) saver_begin();
    return saver_on;
}
