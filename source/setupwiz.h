#ifndef SETUPWIZ_H
#define SETUPWIZ_H

/* Set up this Wii (#15): the usual softmod steps in order, each one the installer GodModeWii already has, asked
 * before it runs and skippable: a NAND backup, d2x cIOS, patched IOS, missing system channels, a Homebrew Channel
 * (HBC Reborn or FIX94's original), then WiiLink's channels and its homebrew from the Open Shop Channel. */
void setupwiz_run(void);

#endif
