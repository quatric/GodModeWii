#include <ogcsys.h>
#include <stdio.h>
#include <math.h>
#include <ogc/lwp_watchdog.h>
#include <unistd.h>
#include <wiiuse/wpad.h>
#include <input_wii.h>

#include "input.h"
#include "virt.h"
#include "pointer.h"
#include "ui.h"
#include "sfx.h"
#include "wiilight.h"
#include "alarm.h"
#include "vfs.h"

/* ---- the console's own buttons, for using GodModeWii without a controller ----
 * Power: down.  Reset: A (a tap), 2 (held about a second), HOME (held 2.5 s).  Power while Reset is held: B.
 * A disc ejected: HOME.  Auto: only while no controller, keyboard or mouse is there. */
#define CONBTN_SETTING GMW_DIR "/console_buttons"
static int conbtn_mode; /* 0 auto, 1 always, 2 off */
static volatile int power_presses;

void input_console_load(void)
{
    FILE *f = fopen(CONBTN_SETTING, "r");
    conbtn_mode = 0;
    if (f) {
        int m = fgetc(f) - '0';
        if (m >= 0 && m <= 2) conbtn_mode = m;
        fclose(f);
    }
}

int input_console_mode(void)
{
    return conbtn_mode;
}

void input_console_set_mode(int m)
{
    conbtn_mode = m;
    FILE *f = fopen(CONBTN_SETTING, "w");
    if (f) {
        fputc('0' + m, f);
        fclose(f);
    }
}

bool input_console_nav(void)
{
    if (conbtn_mode) return conbtn_mode == 1;
    return INPUT_DeviceCount() == 0 && !INPUT_KeyboardConnected() && !INPUT_MouseConnected();
}

/* The power button can bounce or re-fire while held: one press a 400 ms, and never more than one queued. */
void input_console_power(void)
{
    static u64 last;
    u64 now = ticks_to_millisecs(gettime());
    if (last && now - last < 400) return;
    last = now;
    power_presses = 1;
}

static u32 console_buttons(void)
{
    static u64 since;
    static bool was, used, home;
    u32 out = 0;
    bool r = SYS_ResetButtonDown() != 0;
    u64 now = ticks_to_millisecs(gettime());
    if (r && !was) {
        since = now;
        used = home = false;
    }
    if (r && !home && !used && now - since >= 2500) {
        out |= WPAD_BUTTON_HOME;
        home = true;
    }
    if (!r && was && !used && !home) out |= now - since < 700 ? WPAD_BUTTON_A : WPAD_BUTTON_2;
    was = r;
    if (power_presses > 0) {
        power_presses--;
        out |= r ? WPAD_BUTTON_B : WPAD_BUTTON_DOWN;
        if (r) used = true; /* this Reset press was for B */
    }
    if (virt_disc_ejected()) out |= WPAD_BUTTON_HOME;
    return out;
}

/* Controllers, keyboard and the optional Wii U / DualShock 3 backends are
 * handled by libwiiinput; everything arrives as WPAD_BUTTON_* bits. */

void input_init(void)
{
    /* the pointer and mouse drive the viewers' cursor */
    INPUT_InitEx(0);
    ptr_begin();

    INPUT_KeyboardMapSet(0x4C, 0);                 /* Delete: unused here */
    INPUT_KeyboardMapSet(0x06, WPAD_BUTTON_PLUS);  /* C: copy */
    INPUT_KeyboardMapSet(0x19, WPAD_BUTTON_MINUS); /* V: cut  */
}

void input_shutdown(void)
{
    wiilight_shutdown();
    /* WPAD_Shutdown frees the Wii Remote state while the Bluetooth stack can
     * still deliver events for it, which crashes in libogc's __wpad_eventCB.
     * Disconnect the remotes first and let their events drain. */
    for (int ch = 0; ch < WPAD_MAX_WIIMOTES; ch++)
        WPAD_Disconnect(ch);
    usleep(300000);
    INPUT_Shutdown();
}

/* 1 and 2 pressed together take a screenshot. A lone 1 or 2 is held back a few frames to see whether the other
 * one follows, then let through. */
static u32 shot_combo(u32 down)
{
    static u32 pending;
    static int age;
    const u32 both = WPAD_BUTTON_1 | WPAD_BUTTON_2;
    u32 now = (down & both) | pending;
    down &= ~both;
    if ((now & both) == both) {
        pending = 0;
        char path[300];
        bool ok = ui_screenshot(path, sizeof(path));
        sfx_play(ok ? SFX_CLICK : SFX_LONGTAP);
        wiilight_pulse();
        return down;
    }
    if (now && !pending) {
        pending = now;
        age = 0;
        return down;
    }
    if (pending && ++age >= 4) {
        down |= pending;
        pending = 0;
    }
    return down;
}

static bool stick_menus = true;
static u32 stick_now, stick_new; /* the left stick as D-pad bits: held, and just pressed */

void input_stick_dpad(bool on)
{
    stick_menus = on;
    stick_now = stick_new = 0;
}

/* The stronger axis only, and it lets go lower than it engages, so a stick near the edge doesn't chatter. */
static void stick_update(void)
{
    u32 was = stick_now;
    float x, y;
    stick_now = 0;
    if (stick_menus && INPUT_Stick(INPUT_STICK_LEFT, &x, &y, NULL) >= (was ? 0.4f : 0.6f)) {
        if (fabsf(x) > fabsf(y))
            stick_now = x > 0 ? WPAD_BUTTON_RIGHT : WPAD_BUTTON_LEFT;
        else
            stick_now = y > 0 ? WPAD_BUTTON_UP : WPAD_BUTTON_DOWN;
    }
    stick_new = stick_now & ~was;
}

static u32 detect(u8 DownOrHeld, bool wait)
{
    ptr_overlay_update(); /* an arrow taken away by a redraw is back before the next frame */
    ui_saver_draw();
    if (wait) VIDEO_WaitVSync();
    ui_flip();

    INPUT_Update();
    stick_update();
    virt_disc_idle();
    ui_hint_update();
    ptr_overlay_update();
    alarm_poll();
    u32 down = INPUT_ButtonsDown() | stick_new;
    if (DownOrHeld == IN_DOWN && conbtn_mode != 2) down |= console_buttons();
    u32 held = INPUT_ButtonsHeld() | stick_now;
    if (ui_saver_input(down || held || (INPUT_MouseButtonsPressed() & INPUT_MOUSE_LEFT)))
        return 0; /* shortcut: pointing alone doesn't count as activity */
    if (DownOrHeld != IN_DOWN) return held;
    down = shot_combo(down);
    /* a click on a footer hint ("B Stop") is that button */
    u32 hint = ui_hint_under();
    if (hint && ((down & WPAD_BUTTON_A) || (INPUT_MouseButtonsPressed() & INPUT_MOUSE_LEFT)))
        down = (down & ~WPAD_BUTTON_A) | hint;
    return down;
}

u32 DetectInput(u8 DownOrHeld)
{
    return detect(DownOrHeld, true);
}

u32 input_poll_nowait(void)
{
    return detect(IN_DOWN, false);
}

static volatile u32 reader_keys; /* 1 and 2 the reader thread saw, until a loading screen takes them */
static volatile bool reader_on;

void input_reader_live(bool on)
{
    reader_on = on;
    reader_keys = 0;
}

/* For the start-up code reader, which runs in its own small thread: no cursor, hint or alarm work. */
u32 input_poll_raw(void)
{
    INPUT_Update();
    u32 down = INPUT_ButtonsDown();
    u32 level = IRQ_Disable();
    reader_keys |= down & (WPAD_BUTTON_1 | WPAD_BUTTON_2);
    IRQ_Restore(level);
    return down;
}

#define DPAD (WPAD_BUTTON_UP | WPAD_BUTTON_DOWN | WPAD_BUTTON_LEFT | WPAD_BUTTON_RIGHT)

u32 input_pressed(void)
{
    static u32 repeat_mask;
    static int hold_frames;

    u32 down = DetectInput(IN_DOWN);
    u32 held = (INPUT_ButtonsHeld() | stick_now) & DPAD;
    if (down & WPAD_BUTTON_A)
        sfx_play(SFX_CLICK);
    else if (down & WPAD_BUTTON_B)
        sfx_play(SFX_LONGTAP);
    else if (down & WPAD_BUTTON_LEFT)
        sfx_play(SFX_PAGEUP);
    else if (down & WPAD_BUTTON_RIGHT)
        sfx_play(SFX_PAGEDOWN);
    else if (down & (WPAD_BUTTON_UP | WPAD_BUTTON_DOWN))
        sfx_play(SFX_UPDOWN); /* TiVo mode only */
    else if (down)
        sfx_play(SFX_MOVEPAGE); /* 1, 2, +, -, HOME */
    if (down) wiilight_pulse(); /* a flash per press, not per auto-repeat */

    if (!held || (down & DPAD)) {
        hold_frames = 0;
        repeat_mask = held;
        return down;
    }

    hold_frames++;
    if (hold_frames > 22 && (hold_frames % 3) == 0) {
        down |= held & repeat_mask;
        if (down & (WPAD_BUTTON_UP | WPAD_BUTTON_DOWN)) sfx_play(SFX_UPDOWN); /* a tick a step, like TiVo */
    }
    return down;
}

/* For a loading screen that pages through tips (#31): 1 or 2 just pressed, from the buttons held, so it works
 * whoever else calls INPUT_Update during the load. Both at once give nothing (that's the screenshot shortcut). */
u32 input_loading_keys(void)
{
    static u32 was;
    const u32 both = WPAD_BUTTON_1 | WPAD_BUTTON_2;
    if (reader_on) { /* that thread calls INPUT_Update; a second caller would race it */
        u32 level = IRQ_Disable();
        u32 k = reader_keys;
        reader_keys = 0;
        IRQ_Restore(level);
        return k == both ? 0 : k;
    }
    INPUT_Update();
    u32 held = INPUT_ButtonsHeld() & both;
    u32 fresh = held & ~was;
    was = held;
    return held == both ? 0 : fresh;
}

bool input_stick(int which, float *x, float *y)
{
    float sx = 0, sy = 0, len = INPUT_Stick(which, &sx, &sy, NULL), dead = 0.15f;
    *x = *y = 0;
    if (len <= dead) return false;
    float k = (len - dead) / (1 - dead) / len; /* from the edge of the dead zone, so slow moves stay slow */
    *x = sx * k;
    *y = sy * k;
    return true;
}

/* 0: no GameCube pad, 1: only GameCube pads, 2: GameCube pads and other controllers */
static int gc_pads(void)
{
    bool gc = false, other = false;
    input_device d;
    for (int i = 0; i < INPUT_DeviceCount(); i++)
        if (INPUT_DeviceGet(i, &d)) {
            if (d.kind == INPUT_DEV_GAMECUBE || d.kind == INPUT_DEV_GCADAPTER)
                gc = true;
            else
                other = true;
        }
    return gc ? (other ? 2 : 1) : 0;
}

const char *input_btn_name(u32 bit)
{
    /* libwiiinput's GameCube mapping: Y is 1, X is 2, Z (and R's click) is +, L's click is - */
    static const struct {
        u32 bit;
        const char *wii, *gc, *both;
    } N[] = {
        {WPAD_BUTTON_1, "1", "Y", "1/Y"},
        {WPAD_BUTTON_2, "2", "X", "2/X"},
        {WPAD_BUTTON_PLUS, "+", "Z", "+/Z"},
        {WPAD_BUTTON_MINUS, "-", "L", "-/L"},
        {WPAD_BUTTON_HOME, "HOME", "Start", "HOME/Start"},
    };
    int g = gc_pads();
    for (size_t i = 0; i < sizeof(N) / sizeof(N[0]); i++)
        if (N[i].bit == bit) return g == 0 ? N[i].wii : g == 1 ? N[i].gc : N[i].both;
    return "?";
}

const char *input_home_name(void)
{
    return input_btn_name(WPAD_BUTTON_HOME);
}

u32 input_held(void)
{
    return INPUT_ButtonsHeld() | stick_now;
}

bool input_dpad_held(void)
{
    return ((INPUT_ButtonsHeld() | stick_now) & DPAD) != 0;
}

bool input_cancel_held(void)
{
    INPUT_Update();
    return (INPUT_ButtonsHeld() & WPAD_BUTTON_B) != 0;
}

void input_wait_cancel_release(void)
{
    for (int i = 0; i < 180 && input_cancel_held(); i++)
        usleep(16000);
}

void input_flush(void)
{
    for (int i = 0; i < 3; i++)
        detect(IN_DOWN, true);
}
