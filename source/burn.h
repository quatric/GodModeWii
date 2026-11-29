#ifndef BURN_H
#define BURN_H
#include <stdbool.h>

/* Write a dumped ISO (GodModeWii/dumps, .partN.iso sets included) to a blank DVD-R / DVD+R in a USB burner. */
void burn_run(void);
/* Burn the ISO a dump just made; asks first. Does nothing without a burner holding a blank disc. */
void burn_offer(const char *iso_path);

#endif
