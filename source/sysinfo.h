#ifndef SYSINFO_H
#define SYSINFO_H

/* SYSTEM > Console: model, region and boot2 info; the boot1 / boot2 check; the setting.txt editor; HBC Reborn. */
#include <stdbool.h>

/* The CONSOLE menu. Returns true when it was left with HOME (close every menu), false with B (go back). */
bool sysinfo_run(void);

#endif
