/*
 * libmilkdrop: MilkDrop presets for the audio player, through projectM 2.0.1 with Scanff's GX renderer from
 * WiiRadio, as WiiJukebox builds it. 547 presets are built in (the set WiiJukebox ships); the .milk files in a
 * folder can be added to them. projectM draws with GX into the EFB, and the picture is copied into a part of the
 * framebuffer, so the text around it stays as it is.
 */
#ifndef MILKDROP_H
#define MILKDROP_H

#include <gctypes.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Draws the next picture into the YUY2 framebuffer `xfb` (`fb_w` pixels a line) over x, y, w, h (framebuffer
 * pixels; x and w are trimmed to whole 16-pixel steps). `stereo` is the newest `frames` interleaved samples.
 * `preset_dir` (or NULL) is a folder whose .milk files join the built-in presets, read when projectM starts.
 * GX must be initialised (GX_Init) first; the GX state is set again on every call, so other GX users can come in
 * between. Returns false when projectM could not start (milkdrop_status says why). */
bool milkdrop_frame(const s16 *stereo, int frames, void *xfb, int fb_w, int x, int y, int w, int h,
                    const char *preset_dir);
/* A random preset straight away (the presets also change by themselves every 25 seconds, with a 5-second blend). */
void milkdrop_next(void);
/* The preset playing, without ".milk", or why there is none; "" before the first picture. */
void milkdrop_status(char *out, int n);
/* Frees projectM (it starts again on the next milkdrop_frame). */
void milkdrop_stop(void);

#ifdef __cplusplus
}
#endif

#endif
