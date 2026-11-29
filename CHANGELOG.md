# Changelog

## Unreleased

- Boot a burned Wii game disc (DVD-R / DVD+R backup) from a USB DVD drive, the way uLoader does it: GodModeWii loads Hermes' cIOS 222 / 223 / 224 with uLoader 5.1's ehcmodule and dip_plugin, sets the DIP plugin to USB DVD mode, then TinyLoad runs the game on that cIOS. Without a Hermes cIOS, a d2x cIOS (245 - 251) does it too, through its DIP plugin's frag-list mode with one fragment covering the whole disc. Slots holding Nintendo's stub IOS are skipped. Other USB drives can stay plugged in: with Hermes the DVD drive can be on either port (port 0 is tried, then port 1 through uLoader's use_port1 switch); with d2x (v6 - v11 beta3, not v10 beta53-alt) port 1 works too when GodModeWii has AHBPROT (HBC's default, not on vWii): its EHCI module, which only knows port 0, is patched in memory after the nine instructions are checked. Untested on hardware.
- Eject the disc in a USB DVD drive from the Discs menu (START STOP UNIT), for slot-loading drives with no eject button.
- A DVD-Video is dumped raw (still scrambled) unless you pick libdvdcss in the menu, which is now the second choice: ARccOS discs can't be recognised and hang the decryption.
- The disc dumper retries 0 times by default, like CleanRip: a block the drive can't read is filled with 0x55 and listed at once, with no resets or re-reads (those hung the Wii on ARccOS discs). + raises it while dumping.
- A DVD dump from a USB drive also writes a `.mds` (Alcohol 120% v1.3) laid out like DVD Decrypter's, with the layerbreak in each layer's physical format information, so ImgBurn and Alcohol pick it up. A dual-layer disc whose drive won't give the layerbreak gets none, and the `.txt` says so.

## 0.17.1

- The version number is right. The 0.17.0 release was built with the program still saying 0.16.0, so the updater kept offering it. Nothing else changed from 0.17.0.

**Full Changelog**: https://github.com/quatric/GodModeWii/compare/v0.17.0...v0.17.1

## 0.17.0

**IR remote**
- The Logitech Harmony IR archive's 259,000 remotes, sorted by device type, join the list. Release builds make `irdb.dat` from it (5.4 MB).
- Search the remote list by maker and model: every word typed, in any order.
- The sensor bar transmitter is rebased on OptimizeIR's blaster.

**Find files and favorites**
- **Actions > Find files in this folder** searches every name below it (any case, `*` and `?` wildcards, hold **B** to stop) and goes to the one picked.
- A .dol, .elf or app folder added from the Actions menu shows up in **HOME > Favorite apps** to start from anywhere. Favorites are read again each time HOME opens, so an SD card mounted later still counts.

**Miis**
- **Mii Parade** (the Miis the Wii has met) and the Miis on each Wii Remote, with an M / F mark in the list.
- **-** on a Mii: a QR code of its 74 bytes, on screen or saved as a PNG, and a copy to a Wii Remote.
- Mii QR codes in the 3DS / Wii U format, so Mii Maker scans them.

**Disc dumper**
- GameCube, Wii SL/DL, DVD-Video, data CDs/DVDs and USB drives, with CleanRip-style retries. Unreadable sectors are filled with 0x55 and listed in a `.log`; FAT32 parts; CRC32 / MD5 / SHA-1 for redump.info.
- A DVD-Video can be dumped decrypted (libdvdcss) or raw.
- **+** and **-** set the retries per sector while dumping.
- The drive isn't spun up at start-up, and stops after 20 s without reads.

**Files and archives**
- Mail: a MIME message (Wii Message Board mail, `.eml`, `.msg`) opens as its headers and decoded text, with attachments listed.
- Zip files and folders from the Actions menu.
- Emulated NANDs (SNEEK / UNEEK, neek2o, `nand/`, `emunand/`) show up on the drive list and open as folders.
- Hex compare with the copied file, replace a file with the copied one, and inject it at an offset.
- Title info for WADs, TMDs, tickets, installed titles and Wii U TMDs.

**System**
- **Brick guard:** NAND changes that stop the Wii starting (the Wii Menu, its IOS, their tickets, `/sys`, `/shared1`, `SYSCONF`, the top folders) are refused.
- Development consoles' programs and WADs: Error 002 is patched out of dev-kit ELFs and DOLs, and RVT WADs are converted on install.
- Console buttons work the menus without a controller (Power, Reset, disc eject). Auto / Always / Off in Settings.
- Console screen: model, boot2 info, boot1 / boot2 check, `setting.txt` editor, HBC Reborn installer.
- HW_AHBPROT is turned off at start-up when the loader left it on.
- One FTP server entry in HOME, with read-only, read/write and install servers in its own menu.

**Other**
- Text screensaver (character rain with the name and time bouncing over it) after idle minutes set in Settings. It's slower and calmer, and the box moves every frame.
- Every button makes a sound and the Wii's light flashes on a press.
- The calendar's months turn with **-** and **+**.
- Fixes on libogc2: text colours (everything was grey), and the screen layout (everything was a row lower and a column right).
- Relicensed to GPL-3.0-or-later. The credits page lists everyone and where their work is used.

**Full Changelog**: https://github.com/quatric/GodModeWii/compare/v0.16.0...v0.17.0
