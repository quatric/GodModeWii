#ifndef DISCDUMP_H
#define DISCDUMP_H
#include <stdbool.h>

/* Dump a disc to an ISO, the way CleanRip does: GameCube and Wii discs from the Wii's drive, and DVDs / CDs
 * (DVD-Video decrypted with libdvdcss when built WITH_DVDCSS=1) from the Wii's drive or a USB one. Unreadable
 * sectors are retried, then filled with 0x55 and logged, or stop the dump. Split into 4 GB parts on FAT32. */
void discdump_run(void);
/* A quick action's way of dumping (quickact.c): where from and to (0: ask), what to do with an unreadable sector, and
 * whether to decrypt a DVD-Video's CSS. No questions beyond that. */
typedef struct {
    int src;                /* 0 ask, 1 the Wii's disc drive, 2 the first USB CD / DVD drive */
    int target;             /* 0 ask, 1 the SD card, 2 the first writable USB drive */
    bool stop_on_bad;       /* else 0x55 in the sector, logged, and on */
    bool css;
} dump_preset_t;
void discdump_run_preset(const dump_preset_t *p);
/* Reads a disc and writes it to the blank DVD-R in a USB burner as it goes, no ISO in between. */
void discdump_copy_run(void);

/* Risky Mode: seeks and reads all over the disc to find a failing drive. */
void discdump_stress_test(void);

#endif
