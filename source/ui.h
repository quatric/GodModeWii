#ifndef UI_H
#define UI_H

#include <stdbool.h>
#include <gccore.h>

enum { C_BLACK, C_RED, C_GREEN, C_YELLOW, C_BLUE, C_MAGENTA, C_CYAN, C_WHITE };

void ui_init(void);
int ui_cols(void);
int ui_rows(void);
/* Where text cell (row, col) starts on the framebuffer. The console keeps 5% in from each edge, inside
 * what TVs crop off (overscan). */
int ui_cell_x(int col);
int ui_cell_y(int row);

void ui_clear(void);
/* Clears the whole screen, the border around the text area too: after a viewer drew over it. */
void ui_wipe(void);
/* Like ui_wipe, with a background colour (a YUY2 pixel pair) other than black. */
void ui_wipe_with(unsigned color);
void ui_goto(int row, int col);
void ui_color(int fg, bool bold);
void ui_bg(int bg);
void ui_reset(void);

/* Prints exactly `width` columns at row/col (truncated or padded). */
void ui_ascii(char *dst, size_t n, const char *src);
void ui_field(int row, int col, int width, const char *fmt, ...);
void ui_fill(int row, int col, int width, char c);
void ui_bar(int row, int col, int width, int pct, int color);
void ui_fmt_size(char *out, size_t n, u64 bytes);
/* Pride theme: row i of a list n rows tall gets its rainbow flag stripe as the background (six bands) and a
 * text colour that reads on it. False, and nothing set, with any other theme. */
bool ui_pride_stripe(int i, int n);

/* Dialogs. All of them block and leave the screen for the caller to redraw. */
void ui_message(const char *title, int color, const char *text);
void ui_message_sfx(const char *title, int color, const char *text, int sfx);
/* Several pages of text; L / R (or - / +) flip between them, A closes. */
void ui_message_pages(const char *title, int color, const char *const *pages, int n);
/* The logo, then `text` crawling up through one window, like the Homebrew Channel's credits: A held is faster,
 * 2 pauses, B closes. A line starting with CRAWL_CYAN or CRAWL_YELLOW is in that color. True when `code` was entered.
 */
#define CRAWL_CYAN   '\x01'
#define CRAWL_YELLOW '\x02'

bool ui_crawl_code(const char *title, int color, const char *text, const u32 *code, int code_n);
/* The same, and true (closed) once the button sequence code[] has been entered on the last page. */
bool ui_message_pages_code(const char *title, int color, const char *const *pages, int n, const u32 *code, int code_n);
/* TiVo mode has been switched on or off: "TiVo" in big coloured letters, and what changed. */
void ui_tivo_dialog(bool on, bool saved, bool sounds_on);
/* While on, dialog windows get a red body instead of blue (problem summaries). */
void ui_alert_window(bool on);
bool ui_confirm(const char *title, int color, const char *text);
#define UI_MENU_HOME (-2) /* HOME pressed inside a menu (B / cancel is -1) */
int ui_menu(const char *title, const char **items, const bool *enabled, int n, int start);
int ui_menu_ex(const char *title, const char **items, const bool *enabled, int n, int start, const char *strip);
bool ui_text_input(const char *title, char *buf, int maxlen);
/* Like ui_text_input, but any printable ASCII and an empty result is allowed (editing file
 * lines). */
bool ui_text_edit(const char *title, char *buf, int maxlen);

const char *ui_spell(const char *us); /* US spelling in, the console area's spelling out */
void ui_splash(const char *status);
void ui_splash_gap(const char *status, int gap);
void ui_splash_status(const char *status); /* just the status line of the splash on screen */
void ui_tip_keys(void); /* 1 and 2 page the splash's tip: call it where a long step waits or reports */

/* A loading box with an old-style text progress bar, for loads that take a while. Between begin and
 * end, ticks (from file reads) draw it once the load has run for a moment and animate it; progress
 * shows a percentage instead of the moving block. Nested begins keep the outer label. The screen
 * under the box is left for the caller to redraw. */
void ui_busy_begin(const char *what);
void ui_busy_end(void);
void ui_busy_tick(void);
void ui_busy_progress(u64 done, u64 total);

/* The footer hint lines ("A Open  B Back ...") can be clicked with the pointer or mouse: a poll highlights
 * the one under it and ui_hint_under() says which button it stands for (0: none). */
void ui_hint_update(void);
u32 ui_hint_under(void);

/* The console's framebuffer (YUY2, 2 bytes per pixel), for the image viewer. */
void *ui_framebuffer(int *w, int *h);
float ui_x_stretch(void); /* >1 on a 4:3 TV: stretch what is drawn sideways to keep circles round */
/* An RGBA picture blended onto the screen at pixel (x, y), each pixel scale x scale. */
void ui_blit_rgba(int x, int y, const u8 *rgba, int w, int h, int scale);
/* ui_framebuffer is the back buffer; ui_flip shows it (once per frame, call right after a vsync) and
 * ui_front is the one on screen. */
void ui_flip(void);
/* The screen as GodModeWii/screenshots/shot_NNN.png (1 and 2 pressed together); the file's path in out. */
bool ui_screenshot(char *out, size_t n);
void *ui_front(void);

#ifdef GMW_AUTOTEST
/* Test builds only: saves the framebuffer as sd:/shot_N.yuv (YUY2) and says the viewer should
 * close. */
bool ui_test_dump(void);
#define UI_TEST_SHOT()                                                                                                 \
    if (ui_test_dump()) break
#else
#define UI_TEST_SHOT()                                                                                                 \
    do {                                                                                                               \
    } while (0)
#endif

/* The screensaver: on after ui_saver_minutes() idle minutes (0: never by itself), or now with ui_saver_start. */
void ui_saver_load(void);
int ui_saver_minutes(void);
void ui_saver_set_minutes(int m);
void ui_saver_start(void);
void ui_saver_inhibit(bool on);     /* a long job that draws its own progress: no screensaver meanwhile (nests) */
bool ui_clock_24h(void);            /* the console's country (Wii Settings) writes the time 24-hour; unknown: 12-hour */
bool ui_saver_active(void);         /* callers that draw on their own (FTP) must not while it is on */
void ui_saver_draw(void);           /* input.c: before each flip */
bool ui_saver_input(bool activity); /* input.c: after each poll; true swallows it */

#endif
