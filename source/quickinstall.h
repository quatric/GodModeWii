#ifndef QUICKINSTALL_H
#define QUICKINSTALL_H

/* A short menu of well-known homebrew apps, each downloaded from its latest GitHub release (checked against the
 * SHA-256 GitHub lists) and unpacked into apps/ on the SD card or a USB drive. */
void quickinstall_run(void);

#endif
