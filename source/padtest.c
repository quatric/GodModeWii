/*
 * Controller test, in the style of the Visual Controller Test on WiiBrew. One panel for the controller that was used last
 * (the list above it shows all of them): its buttons light up while held, its sticks show as a dot in a box, the analog
 * triggers as bars, and a Wii Remote's pointer and battery as numbers. The folded button mask libwiiinput gives is what the
 * rest of GodModeWii sees, so a button that lights here is one the menus can use; the controller's own raw bits are printed
 * under it for any button that has no label here (a Classic Controller's X or ZL, say).
 */
#include <stdio.h>
#include <string.h>
#include <gccore.h>
#include <ogc/lwp_watchdog.h>
#include <wiiuse/wpad.h>
#include <input_wii.h>

#include "padtest.h"
#include "input.h"
#include "pointer.h"
#include "ui.h"

#define MAXDEV 12
#define LISTROWS 5                                   /* controllers shown in the list; the panel can show any of them */
#define LEAVE_MS 2000                                /* HOME held this long leaves */
#define BOXW 11
#define BOXH 5

static const struct { u32 bit; const char *name; } BTN[] = {
    { WPAD_BUTTON_A, "A" }, { WPAD_BUTTON_B, "B" }, { WPAD_BUTTON_1, "1" }, { WPAD_BUTTON_2, "2" },
    { WPAD_BUTTON_PLUS, "+" }, { WPAD_BUTTON_MINUS, "-" }, { WPAD_BUTTON_HOME, "HOME" },
    { WPAD_BUTTON_UP, "Up" }, { WPAD_BUTTON_DOWN, "Down" }, { WPAD_BUTTON_LEFT, "Left" }, { WPAD_BUTTON_RIGHT, "Right" },
    { INPUT_BUTTON_Z, "Z" }, { INPUT_BUTTON_C, "C" },
};
#define NBTN ((int)(sizeof(BTN) / sizeof(BTN[0])))
#define CELL 7                                       /* columns a button cell takes */

static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

static void centred(char *dst, size_t n, const char *s, int w)
{
    int l = (int)strlen(s), left = (w - l) / 2;
    if (left < 0) left = 0;
    snprintf(dst, n, "%*s%s%*s", left, "", s, w - left - l > 0 ? w - left - l : 0, "");
}

static void draw_buttons(int row, int col, u32 held)
{
    for (int i = 0; i < NBTN; i++) {
        int r = row + (i >= 7 ? 1 : 0), c = col + (i >= 7 ? i - 7 : i) * CELL;
        char t[CELL + 1];
        centred(t, sizeof(t), BTN[i].name, CELL - 1);
        if (held & BTN[i].bit) {
            ui_bg(C_GREEN);
            ui_color(C_BLACK, true);
        } else {
            ui_color(C_WHITE, false);
        }
        ui_field(r, c, CELL - 1, "%s", t);
        ui_reset();
    }
}

/* A stick as a dot in a box: the centre is marked, and x/y are printed beside it. */
static void draw_stick(int row, int col, const char *name, float x, float y)
{
    ui_color(C_CYAN, true);
    ui_field(row, col, 22, "%s", name);
    ui_reset();
    int dx = (int)((clampf(x, -1, 1) + 1) * (BOXW - 1) / 2 + 0.5f);
    int dy = (int)((1 - clampf(y, -1, 1)) * (BOXH - 1) / 2 + 0.5f);
    for (int r = 0; r < BOXH; r++) {
        char line[BOXW + 1];
        for (int c = 0; c < BOXW; c++) line[c] = r == BOXH / 2 && c == BOXW / 2 ? '+' : '.';
        line[BOXW] = 0;
        ui_color(C_WHITE, false);
        ui_field(row + 1 + r, col, BOXW, "%s", line);
        if (r == dy) {
            ui_color(C_GREEN, true);
            ui_field(row + 1 + r, col + dx, 1, "O");
        }
        ui_reset();
    }
    ui_field(row + 1 + BOXH, col, 22, "x %+.2f  y %+.2f", (double)x, (double)y);
}

static void draw_trigger(int row, int col, const char *name, float v)
{
    int pct = (int)(clampf(v, 0, 1) * 100 + 0.5f);
    ui_field(row, col, 4, "%s", name);
    ui_bar(row, col + 4, 20, pct, C_GREEN);
    ui_field(row, col + 26, 4, "%3d%%", pct);
}

static void draw_panel(const input_device *d, int n, int focus, const char *leave, int leave_pct)
{
    int cols = ui_cols(), rows = ui_rows();
    ui_clear();
    ui_color(C_CYAN, true);
    ui_field(0, 1, cols - 2, "Controller test");
    ui_reset();

    if (n == 0) {
        ui_field(3, 2, cols - 4, "No controller found.");
        ui_field(4, 2, cols - 4, "Press a button on a Wii Remote, or plug in a pad.");
    }
    int first = focus >= LISTROWS ? focus - LISTROWS + 1 : 0;       /* the list scrolls to keep the one shown in view */
    for (int i = 0; i < LISTROWS && first + i < n; i++) {
        const input_device *x = &d[first + i];
        char bat[24] = "";
        if (x->battery >= 0) snprintf(bat, sizeof(bat), "battery %d%%", x->battery);
        if (first + i == focus) {
            ui_bg(C_CYAN);
            ui_color(C_BLACK, true);
        }
        ui_field(2 + i, 1, cols - 2, "%c %-12s port %d   %s", first + i == focus ? '>' : ' ', x->name, x->port + 1, bat);
        ui_reset();
    }
    if (n > LISTROWS) ui_field(2 + LISTROWS, 1, cols - 2, "%d controllers", n);

    if (n) {
        const input_device *x = &d[focus];
        const int top = 9;
        ui_color(C_WHITE, true);
        ui_field(top, 1, cols - 2, "%s (port %d)", x->name, x->port + 1);
        ui_reset();
        draw_buttons(top + 2, 1, x->held);
        draw_stick(top + 5, 1, "Left stick", x->lx, x->ly);
        draw_stick(top + 5, 26, "Right stick", x->rx, x->ry);
        draw_trigger(top + 5 + BOXH + 3, 1, "L", x->lt);
        draw_trigger(top + 5 + BOXH + 3, 36, "R", x->rt);
        if (x->pointer) ui_field(top + 5 + BOXH + 4, 1, cols - 2, "Pointer x %4d  y %4d", (int)x->px, (int)x->py);
        else ui_field(top + 5 + BOXH + 4, 1, cols - 2, "Pointer: not pointing at the screen");
        ui_field(top + 5 + BOXH + 5, 1, cols - 2, "Raw buttons %08X   extension %08X", (unsigned)x->raw, (unsigned)x->raw_ext);
    }
    ui_color(C_CYAN, true);
    if (leave_pct > 0) {                            /* on the hint's own line: the row above it holds the raw bits */
        ui_field(rows - 2, 1, cols - 2, "Leaving");
        ui_bar(rows - 2, 9, 30, leave_pct, C_YELLOW);
    } else {
        ui_field(rows - 2, 1, cols - 2, "%s", leave);
    }
    ui_reset();
}

static unsigned hash_step(unsigned h, unsigned v) { return (h ^ v) * 16777619u; }

void padtest_run(void)
{
    input_device dev[MAXDEV];
    u32 last_held[MAXDEV] = { 0 };
    float last_stick[MAXDEV][4] = { { 0 } };
    int n = 0, focus = 0;
    unsigned shown = 0;
    bool first = true;
    u64 home_at = 0;
    int shown_pct = -1;

    for (;;) {
        DetectInput(IN_HELD);                                   /* waits for the frame, shows it, polls the controllers */
        int count = INPUT_DeviceCount();
        if (count > MAXDEV) count = MAXDEV;
        int old_n = n;
        n = 0;
        for (int i = 0; i < count; i++)
            if (INPUT_DeviceGet(i, &dev[n])) n++;
        if (n != old_n) memset(last_held, 0, sizeof(last_held));   /* the list changed: positions don't match the old ones */
        if (focus >= n) focus = n ? n - 1 : 0;

        for (int i = 0; i < n; i++) {                           /* the panel follows the controller that was just used */
            float *s = last_stick[i];
            bool moved = (dev[i].lx - s[0]) * (dev[i].lx - s[0]) + (dev[i].ly - s[1]) * (dev[i].ly - s[1]) +
                         (dev[i].rx - s[2]) * (dev[i].rx - s[2]) + (dev[i].ry - s[3]) * (dev[i].ry - s[3]) > 0.04f;
            if ((dev[i].held != last_held[i] && dev[i].held) || moved) focus = i;
            last_held[i] = dev[i].held;
            s[0] = dev[i].lx; s[1] = dev[i].ly; s[2] = dev[i].rx; s[3] = dev[i].ry;
        }

        /* HOME held for two seconds, on any controller or the keyboard, leaves; a shorter press is just a button to test */
        int pct = 0;
        if (INPUT_ButtonsHeld() & WPAD_BUTTON_HOME) {
            u64 now = ticks_to_millisecs(gettime());
            if (!home_at) home_at = now;
            if (now - home_at >= LEAVE_MS) break;
            pct = (int)((now - home_at) * 100 / LEAVE_MS);
            if (pct < 1) pct = 1;
        } else {
            home_at = 0;
        }

        /* redraw only when something on screen changes: the sticks to a coarse step, so noise doesn't make it flicker */
        unsigned sig = 2166136261u;
        sig = hash_step(sig, (unsigned)n);
        sig = hash_step(sig, (unsigned)focus);
        sig = hash_step(sig, (unsigned)(pct / 5));
        for (int i = 0; i < n; i++) {
            sig = hash_step(sig, (unsigned)dev[i].battery);
            if (i != focus) continue;
            sig = hash_step(sig, dev[i].held);
            sig = hash_step(sig, dev[i].raw);
            sig = hash_step(sig, dev[i].raw_ext);
            sig = hash_step(sig, (unsigned)(int)(dev[i].lx * 8));
            sig = hash_step(sig, (unsigned)(int)(dev[i].ly * 8));
            sig = hash_step(sig, (unsigned)(int)(dev[i].rx * 8));
            sig = hash_step(sig, (unsigned)(int)(dev[i].ry * 8));
            sig = hash_step(sig, (unsigned)(int)(dev[i].lt * 50));
            sig = hash_step(sig, (unsigned)(int)(dev[i].rt * 50));
            sig = hash_step(sig, (unsigned)dev[i].pointer);
            sig = hash_step(sig, (unsigned)(int)(dev[i].px / 8));
            sig = hash_step(sig, (unsigned)(int)(dev[i].py / 8));
        }
        if (first || sig != shown || pct != shown_pct) {
            first = false;
            shown = sig;
            shown_pct = pct;
            ptr_hide();
            draw_panel(dev, n, focus, "Hold HOME for 2 seconds to leave. Press everything to test it.", pct);
        }
    }
    ui_wipe();
}
