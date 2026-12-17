/*
 * Safe zone test. Three screens (A or Right: next, Left: back, B: leave):
 *   safe areas   nested outlines at 100% (red, the edge of the picture), 95% (yellow), 90% (green, action safe) and
 *                80% (cyan, title safe), a centre cross and a marker in every corner
 *   grid         a line every 10% of the width and height, the centre lines brighter
 *   white field  the whole picture white with the 100% outline: shows an edge that the TV crops, and any border
 * An outline you cannot see is cut off by the TV (overscan) or pushed off by its picture-size setting.
 */
#include <stdio.h>
#include <string.h>
#include <gccore.h>
#include <wiiuse/wpad.h>

#include "safezone.h"
#include "input.h"
#include "pointer.h"
#include "ui.h"

#define T      "SAFE ZONE TEST"
#define PAGES  3
#define THICK  4 /* outline thickness in pixels: even, so a block stays on the pixel pairs */

#define RED    0xFF2020
#define YELLOW 0xFFE020
#define GREEN  0x20E020
#define CYAN   0x20D8FF
#define WHITE  0xFFFFFF
#define BLACK  0x000000
#define GREY   0x585858

static void rgb_yuv(unsigned rgb, int *y, int *u, int *v)
{
    int r = rgb >> 16 & 255, g = rgb >> 8 & 255, b = rgb & 255;
    *y = 16 + ((66 * r + 129 * g + 25 * b + 128) >> 8);
    *u = 128 + ((-38 * r - 74 * g + 112 * b + 128) >> 8);
    *v = 128 + ((112 * r - 94 * g - 18 * b + 128) >> 8);
}

/* A solid block of the screen: x and w are made even (the framebuffer is YUY2, two pixels share their colour) and the
 * block is cut to the screen. */
static void block(int x, int y, int w, int h, unsigned rgb)
{
    int fw, fh;
    unsigned char *fb = ui_framebuffer(&fw, &fh);
    if (!fb) return;
    if (x < 0) {
        w += x;
        x = 0;
    }
    if (y < 0) {
        h += y;
        y = 0;
    }
    if (x + w > fw) w = fw - x;
    if (y + h > fh) h = fh - y;
    x &= ~1;
    w &= ~1;
    if (w <= 0 || h <= 0) return;
    int yy, u, v;
    rgb_yuv(rgb, &yy, &u, &v);
    unsigned word = (unsigned)yy << 24 | (unsigned)u << 16 | (unsigned)yy << 8 | (unsigned)v;
    for (int r = 0; r < h; r++) {
        unsigned *row = (unsigned *)(fb + (y + r) * fw * 2) + x / 2;
        for (int i = 0; i < w / 2; i++)
            row[i] = word;
    }
}

/* The outline of the rectangle (x0, y0) to (x1, y1), drawn inside it. */
static void outline(int x0, int y0, int x1, int y1, int t, unsigned rgb)
{
    block(x0, y0, x1 - x0, t, rgb);
    block(x0, y1 - t, x1 - x0, t, rgb);
    block(x0, y0, t, y1 - y0, rgb);
    block(x1 - t, y0, t, y1 - y0, rgb);
}

/* The picture's pct percent, centred: its outline in colour rgb. */
static void area(int pct, unsigned rgb)
{
    int fw, fh;
    ui_framebuffer(&fw, &fh);
    int mx = (fw * (100 - pct) / 200) & ~1, my = fh * (100 - pct) / 200;
    outline(mx, my, fw - mx, fh - my, THICK, rgb);
}

/* A short bar either side of the corner, so the corner itself can be seen even when it is cut: an L in each corner. */
static void corner_marks(void)
{
    int fw, fh;
    ui_framebuffer(&fw, &fh);
    const int L = 40;
    block(0, 0, L, THICK, WHITE);
    block(0, 0, THICK, L, WHITE);
    block(fw - L, 0, L, THICK, WHITE);
    block(fw - THICK, 0, THICK, L, WHITE);
    block(0, fh - THICK, L, THICK, WHITE);
    block(0, fh - L, THICK, L, WHITE);
    block(fw - L, fh - THICK, L, THICK, WHITE);
    block(fw - THICK, fh - L, THICK, L, WHITE);
}

static void centre_cross(unsigned rgb)
{
    int fw, fh;
    ui_framebuffer(&fw, &fh);
    block(fw / 2 - 1, fh / 2 - 40, 2, 80, rgb);
    block(fw / 2 - 40, fh / 2 - 1, 80, 2, rgb);
}

static void label(int row, unsigned color_index, const char *s)
{
    int cols = ui_cols();
    ui_bg(C_BLACK);
    ui_color(color_index, true);
    ui_field(row, (cols - (int)strlen(s)) / 2, (int)strlen(s), "%s", s);
    ui_reset();
}

static void page_areas(void)
{
    block(0, 0, 4096, 4096, BLACK);
    area(100, RED);
    area(95, YELLOW);
    area(90, GREEN);
    area(80, CYAN);
    centre_cross(WHITE);
    corner_marks();
    int r = ui_rows() / 2;
    label(r - 4, C_RED, "Red: the edge of the picture (100%)");
    label(r - 3, C_YELLOW, "Yellow: 95%");
    label(r - 2, C_GREEN, "Green: 90%, action safe");
    label(r - 1, C_CYAN, "Cyan: 80%, title safe");
    label(r + 1, C_WHITE, "A line you can't see is cut off by your TV");
    label(r + 2, C_WHITE, "(overscan, or its picture size setting).");
    label(ui_rows() - 3, C_WHITE, "A Next   Left Back   B Quit");
}

static void page_grid(void)
{
    int fw, fh;
    ui_framebuffer(&fw, &fh);
    block(0, 0, 4096, 4096, BLACK);
    for (int i = 1; i < 10; i++) {
        unsigned c = i == 5 ? WHITE : GREY;
        block(fw * i / 10 - 1, 0, 2, fh, c);
        block(0, fh * i / 10 - 1, fw, 2, c);
    }
    outline(0, 0, fw, fh, THICK, RED);
    corner_marks();
    label(ui_rows() / 2, C_WHITE, "Grid: a line every 10% of the picture");
    label(ui_rows() - 3, C_WHITE, "A Next   Left Back   B Quit");
}

static void page_white(void)
{
    int fw, fh;
    ui_framebuffer(&fw, &fh);
    block(0, 0, 4096, 4096, WHITE);
    outline(0, 0, fw, fh, THICK, RED);
    ui_bg(C_WHITE);
    ui_color(C_BLACK, true);
    const char *a = "White field: the red edge should show all the way round,", *b = "with no border outside it.";
    ui_field(ui_rows() / 2, (ui_cols() - (int)strlen(a)) / 2, (int)strlen(a), "%s", a);
    ui_field(ui_rows() / 2 + 1, (ui_cols() - (int)strlen(b)) / 2, (int)strlen(b), "%s", b);
    const char *c = "A Next   Left Back   B Quit";
    ui_field(ui_rows() - 3, (ui_cols() - (int)strlen(c)) / 2, (int)strlen(c), "%s", c);
    ui_reset();
}

void safezone_run(void)
{
    int page = 0;
    bool draw = true;
    for (;;) {
        if (draw) {
            ptr_hide();
            ui_clear();
            if (page == 0)
                page_areas();
            else if (page == 1)
                page_grid();
            else
                page_white();
            draw = false;
        }
        u32 p = input_pressed() | ptr_ui_buttons();
        if (p & (WPAD_BUTTON_B | WPAD_BUTTON_HOME)) break;
        if (p & (WPAD_BUTTON_A | WPAD_BUTTON_RIGHT)) {
            page = (page + 1) % PAGES;
            draw = true;
        }
        if (p & WPAD_BUTTON_LEFT) {
            page = (page + PAGES - 1) % PAGES;
            draw = true;
        }
    }
    ui_wipe();
}
