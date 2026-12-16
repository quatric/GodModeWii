/* The audio player's visualizers: spectrum bars, an oscilloscope, a spectrogram, a stereo goniometer, and MilkDrop
 * presets through projectM (libmilkdrop). */
#ifndef VIZ_H
#define VIZ_H

#include <gctypes.h>

enum { VIZ_OFF, VIZ_BARS, VIZ_SCOPE, VIZ_SPECTROGRAM, VIZ_STEREO, VIZ_MILKDROP, VIZ_MODES };

/* The stereo frames just handed to the output; `start` is how many came before them since the last seek (a
 * different count than expected starts afresh). */
void viz_feed(const s16 *stereo, u32 frames, u64 start);
/* Draws over text cells [row0, row1) x [col0, col1); `at` is the frame being heard, in viz_feed's count. */
void viz_draw(int mode, int row0, int row1, int col0, int col1, u64 at, u32 rate);
const char *viz_name(int mode);
/* The whole screen, with no margins and nothing else drawn: the player's full-screen mode. */
void viz_draw_full(int mode, u64 at, u32 rate);
void viz_next_preset(void);             /* MilkDrop: a random preset now */
/* Frees the picture, and projectM: call it when the player closes. */
void viz_free(void);

#endif
