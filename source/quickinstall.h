#ifndef QUICKINSTALL_H
#define QUICKINSTALL_H

#include <stdbool.h>
#include <stddef.h>

/* A short menu of well-known homebrew apps, each downloaded from its latest GitHub release (checked against the
 * SHA-256 GitHub lists) and unpacked into apps/ on the SD card or a USB drive. */
void quickinstall_run(void);

/* Contentbomb (ioncodes/wii-exploits), a Wii Menu exploit that launches homebrew from the SD card's SD Channel browser:
 * its zip from the latest GitHub release (checked against the SHA-256 GitHub lists for it) unpacked onto the SD card.
 */
void quickinstall_contentbomb(void);

/* WiiLink's own homebrew, which the WiiLink Patcher fetches to finish an install (so it is part of Install WiiLink, not
 * of the Quick install list): the Mail Patcher always, plus what the picked channels need. These bits say which. */
#define WLAPP_AGC    1u /* AnyGlobe Changer (Forecast Channel) */
#define WLAPP_WSR    2u /* WSR-Patcher (Check Mii Out / Mii Contest Channel) */
#define WLAPP_LINKER 4u /* WiiLink Account Linker (Food Channel: Domino's, Just Eat) */

/* The names of the apps quickinstall_wiilink_apps() gets for these needs, comma separated, in out. */
void quickinstall_wiilink_app_names(unsigned needs, char *out, size_t n);

/* Gets the Mail Patcher and the apps for needs from the Open Shop Channel (each checked against its MD5) and unpacks
 * them into apps/ on drive dev. Returns how many could not be got (0 when the install is finished), or -1 when the
 * app list could not be fetched. done gets a line for each one that was put there. */
int quickinstall_wiilink_apps(unsigned needs, int dev, char *done, size_t dn);

/* Priiloader's installer from the Open Shop Channel, unpacked onto the SD card or a USB drive (the drive is asked).
 * True when it was put there; dol gets the path of its program, or "" if it wasn't found where expected. */
bool quickinstall_priiloader(char *dol, size_t n);

#endif
