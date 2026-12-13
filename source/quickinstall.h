#ifndef QUICKINSTALL_H
#define QUICKINSTALL_H

#include <stdbool.h>
#include <stddef.h>

/* A short menu of well-known homebrew apps, each downloaded from its latest GitHub release (checked against the
 * SHA-256 GitHub lists) and unpacked into apps/ on the SD card or a USB drive. */
void quickinstall_run(void);

/* WiiLink's own homebrew that the Open Shop Channel lists (Mail Patcher, AnyGlobe Changer, WSR-Patcher, WiiLink
 * Account Linker): ticked in one list and unpacked onto the SD card or a USB drive, each checked against its MD5. */
void quickinstall_wiilink_apps(void);

/* Priiloader's installer from the Open Shop Channel, unpacked onto the SD card or a USB drive (the drive is asked).
 * True when it was put there; dol gets the path of its program, or "" if it wasn't found where expected. */
bool quickinstall_priiloader(char *dol, size_t n);

#endif
