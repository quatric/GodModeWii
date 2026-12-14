#ifndef SWEEPER_H
#define SWEEPER_H

/* Bad Block Sweeper, the easter egg behind the Konami code (no START) on the drive list: Minesweeper on a
 * 16 x 16 board with 40 "bad blocks" (Medium; - switches to Easy 9 x 9 with 10, or Hard 20 x 16 with 70). They're made up:
 * the NAND is never read. */
void sweeper_run(void);

#endif
