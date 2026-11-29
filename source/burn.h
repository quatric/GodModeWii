#ifndef BURN_H
#define BURN_H
#include <stdbool.h>
#include <gctypes.h>

/* Write a dumped ISO (GodModeWii/dumps, .partN.iso sets included) to a blank DVD-R / DVD+R in a USB burner. */
void burn_run(void);

/* A burn fed as the data comes (discdump.c's disc-to-disc copy): opens the blank disc in the first USB burner for
 * `secs` sectors at `kbps` (DVD 1x = 1385), then the data in order, then close. Close with complete false leaves
 * the disc unfinished (ruined) and ejects it; true pads, finalizes, ejects and says so in msg. Frees the stream. */
typedef struct burn_stream burn_stream_t;
burn_stream_t *burn_stream_open(u32 secs, u32 kbps, char *msg, size_t mn);
bool burn_stream_write(burn_stream_t *s, const unsigned char *buf, u32 bytes);   /* whole sectors, 32-byte aligned */
bool burn_stream_close(burn_stream_t *s, bool complete, char *msg, size_t mn);
/* Burn the ISO a dump just made; asks first. Does nothing without a burner holding a blank disc. */
void burn_offer(const char *iso_path);

#endif
