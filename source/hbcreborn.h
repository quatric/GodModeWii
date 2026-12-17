#ifndef HBCREBORN_H
#define HBCREBORN_H

/* Installs HBC Reborn's latest release from GitHub as LULZ or OHBC: the installed one is updated in place;
 * with both or neither, it asks which. The WAD is
 * checked against the release's SHA256SUMS, kept in GodModeWii/hbc-reborn/, and installed with the usual
 * WAD installer (the Konami code, its checks, save data kept). */
void hbcreborn_install(void);
/* The original open-source Homebrew Channel, FIX94's build 1.1.4-1 (github.com/FIX94/hbc), always as OHBC, the ID
 * its reload stub returns to. Checked against a pinned SHA-256, kept in GodModeWii/hbc-original/. */
void hbc_original_install(void);
/* GodModeWii's forwarder channel (GMWA, by Jaxi: github.com/cmyksoda/godmodewii-forwarder-channel) from its latest
 * release, the Wii or vWii zip for this console, installed as a WAD. */
void gmw_forwarder_install(void);

#endif
