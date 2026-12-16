#ifndef INPUT_H
#define INPUT_H

#include <gccore.h>
#include <wiiuse/wpad.h>

/* All controllers are folded into WPAD_BUTTON_* bits (see input.c). */
#define IN_DOWN 0
#define IN_HELD 1

void input_init(void);
void input_shutdown(void);

/* Raw poll; waits for vsync like GlowWii's DetectInput(). */
u32 DetectInput(u8 down_or_held);

/* Edge-triggered presses plus auto-repeat on the D-Pad, for scrolling. */
u32 input_pressed(void);

/* Like DetectInput(IN_DOWN) but without waiting for vsync. */
u32 input_poll_nowait(void);

/* A bare poll (no vsync wait, no cursor, hint or alarm handling) for the thread that reads the
 * start-up code. */
u32 input_poll_raw(void);

/* Drops presses made while the program was busy (so they don't act on what comes next). */
void input_flush(void);

/* 1 or 2 just pressed alone, for the tips on a loading screen; reads the controllers itself, or takes what the
 * start-up reader thread saw while it is live. */
u32 input_loading_keys(void);
void input_reader_live(bool on);

/* Non-blocking check used by long operations to allow cancelling. */
bool input_cancel_held(void);
/* Waits (up to about 3 s) for B to be let go. Call it after a prompt that B answered "No", or the same press still counts as
 * "hold B to stop" and the prompt opens again at once. */
void input_wait_cancel_release(void);
/* The buttons held, with the left stick as the D-pad (for screens that act while a direction is held). */
u32 input_held(void);
/* The system menu button for the hints: "Start" with only GameCube pads plugged in, "HOME/Start" with others too. */
const char *input_home_name(void);
/* A Wii Remote button's name for the hints, as input_home_name: Y for 1 while only GameCube pads are plugged in. */
const char *input_btn_name(u32 bit);
bool input_dpad_held(void);
/* Whether the left stick moves like the D-pad (on by default); a screen that reads the sticks itself turns it off. */
void input_stick_dpad(bool on);
/* A stick (INPUT_STICK_LEFT / RIGHT) outside its dead zone, -1..1 with y up; false while it rests. */
bool input_stick(int which, float *x, float *y);

/* The console's Power / Reset / Eject buttons as a controller (see input.c): mode 0 auto (no controller
 * connected), 1 always, 2 off; saved on the SD card. */
void input_console_load(void);
int  input_console_mode(void);
void input_console_set_mode(int mode);
bool input_console_nav(void);           /* Power / Reset are for the menus now, not for leaving */
void input_console_power(void);         /* from the power button callback */

#endif
