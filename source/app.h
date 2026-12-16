#ifndef APP_H
#define APP_H

#include <stdbool.h>

#define GMW_VERSION "0.24.0"

enum { EXIT_LOADER, EXIT_MENU, EXIT_POWEROFF, EXIT_RESTART, EXIT_LAUNCH, EXIT_BOOTMII, EXIT_PRIILOADER };

extern volatile bool g_quit_request;
extern volatile bool g_power_request;

/* Runs the interface until the user leaves; returns an EXIT_* code. */
int app_run(void);

/* Repaints the drives or folder listing, for a tool's menu that clears the screen between its screens. */
void app_redraw(void);

#endif
