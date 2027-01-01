# Changelog

## 0.27.0

- Print pictures, text files and PDFs to a network printer, in color or black and white: Actions > Print. The print screen finds printers or takes an IP address, and sets paper size, copies and pages. Printers that read PDF get the file as it is; others get its text and pictures.

- Dialog windows clear the screen before drawing.
- More bounds, path-length and buffer checks; wiiload and other file replacements keep the old file until the new one is in place.
- Printing was tested in the Dolphin emulator. The printing library has printed from a real Wii, but GodModeWii's print screen has not been tried on one yet.
## 0.26.2

- CDs in a USB drive are dumped to BIN/CUE. Saving one as an ISO read it as data sectors and hung the tool. The files are named after the album (MusicBrainz or CD-TEXT).
- Blu-ray: a disc in a USB drive is dumped as a Blu-ray (no DVD layer or CSS steps), and a BD-R blank can be burned, a split ISO onto one disc. M-DISC works as the DVD+R or BD-R it is.
- Audio CDs: GodModeWii asks before looking one up on MusicBrainz, so it can be skipped.
- Audio player: 1 + Up / Down changes the volume. 1 alone now takes effect when released.
- USB drives: finding free space on a fairly full drive reads ahead 128 KiB at a time instead of 4 KiB, so uploads and copies stall less. The method is from Wii Turbo FTP 1.1.0 by soapdishbandit.
- Many bounds, overflow and error-handling fixes across the archive readers, disc dumping and burning, FTP, USB drives and file tools.
- None of these has been tried on a real Wii yet.

## 0.26.1

- USB CD drives: an audio CD is no longer probed as a FAT, NTFS or ext disk, which could crash GodModeWii or leave it stuck reloading the drives. Its track list is read again too (a reply shorter than asked for counted as a failed command). Not yet tried on a real Wii.
- Wii disc drive: the disc's BCA is read, its mastering record decoded, and it is offered as `disc.bca`.
- New download, `GodModeWii_contentbomb.zip`: starts GodModeWii through ioncodes' Contentbomb exploit, without the Homebrew Channel. Not yet tried on a real Wii.

## 0.25.0

- Quick install: Standby-Fan-Patcher (Open Shop Channel), which keeps the fan on in standby. Its catalog entry is flagged as writing to the NAND (IOS), and the Quick install entry says so.
- Contentbomb: the Homebrew and channels group of the Console menu can now get ioncodes' Contentbomb, a Wii Menu exploit that launches homebrew from the SD Channel browser. Its zip comes from the wii-exploits GitHub release, is checked against the SHA-256 GitHub lists for it, and is unpacked onto the SD card's root.
- Crash reports: when GodModeWii crashes, the crash screen shows as before and the next start asks whether to send a report to Sentry. It holds the error, the registers and call-stack addresses, and the version (no files or names); No deletes it, and nothing is sent without a yes.
- Install WiiLink: the homebrew the WiiLink Patcher gets is now part of the install itself instead of the Quick install list and a question after the set-up wizard's WiiLink step. Once the channels are in, the Mail Patcher (always) and the apps the ticked channels need (AnyGlobe Changer for Forecast, WSR-Patcher for Check Mii Out / Mii Contest, the Account Linker for Domino's and Just Eat) are fetched from the Open Shop Channel into apps/, and the result says if any are missing. The WiiLink Mail Patcher is no longer in Quick install.
- FTP: every socket is closed in blocking mode (and the close retried), as WiiXplorer's server does, so a long client run of thousands of listings and downloads (wget --mirror) no longer uses up the console's sockets; passive ports now go up in sequence.
- Quick install: a new More menu lists 24 finished Wii apps (GodModeWii, GlowWii, PictoCard, PictoChat, BabySmash, Pac the Man X, Little Alchemy 2, Kid Pix, Mini vMac Wii, VBoy Color and more), each fetched from its GitHub release and checked against the SHA-256 GitHub lists for it (GlowWii against one pinned in the app). Bigger zips are allowed per app, up to 40 MiB.
- Disc dump: when it ends, A closes the result box and the spiral as it ended stays on the screen to look at (1 hides it); a second A goes back to the menu.
- FTP: listings (LIST and MLSD) and MDTM give each file's real modified date instead of 1 January 2000, so clients that mirror by timestamp (wget --mirror, rsync-style tools) skip files that haven't changed.

## 0.24.1

- Homebrew Channel icon: the ASCII-art logo in the app's own console font, shrunk with hard pixels so every stroke stays full cyan.
- Exit: the Unmounting... screen names the stage it is on (network, drives, controllers, starting the Homebrew Channel), so a hang on leaving shows where it stopped.
- About / Credits: the crawl glides up smoothly instead of jumping a line at a time, and is laid out as in the approved mockup: the cyan GodModeWii logo first, each credit's name with what it's for in cyan below it, on a black background. Paused shows in the title, and 2 says Resume.
- Install the original Homebrew Channel: FIX94's 1.1.4 always goes in as its own channel (OHBC). It was put in place of an installed LULZ channel under that ID, but its apps go back to OHBC when they exit, so on a Wii without OHBC every exit to the Homebrew Channel hung (in other apps too). HBC Reborn likewise installs only as LULZ or OHBC, the IDs its WADs are built for.

## 0.24.0

- WiiLink installer: the warning boxes are drawn over the drive list, so the Console menu and the channel list don't show around them.
- Hex and text viewers: 1 searches (text with any case, and hex bytes like DE AD BE EF in the hex viewer), with Find next; the match is shown in yellow and the search wraps round to the start. 2 jumps to the end of the file, and from there back to the start. The text viewer searches the part it has loaded (the first 1 MiB).
- Hex editor: a warning before editing save data (a Wii save's folder on the NAND, a data.bin export, .gci / .sav and other save files), since many games check their saves and may call a changed one corrupted.
- GPU test: the whole screen is wiped when it ends, so no band of the last pattern is left above and below the text.
- British spelling never touches a file name or path (favorites.txt, GodModeWii/colors stay as they are), only whole words change, and "centered" becomes "centred" (it was "centreed").
- Updating: the screen is drawn once per stage and then only the percentage line and the bar change, so the tip no longer flashes at every 1%.
- New Safe zone test in the Console menu: outlines at 100%, 95%, 90% (action safe) and 80% (title safe), a grid, and a white field, to see how much of the picture your TV crops.
- New Controller test in the Console menu: every connected controller with its buttons lit while held, sticks, analog triggers, battery and pointer. Hold HOME for 2 seconds to leave.
- Settings > Screensaver opens a list (Off, 1, 2, 5, 10, 30 minutes) instead of cycling through the values.
- Minesweeper has three sizes (Easy 9x9, Medium 16x16, Hard 20x16); - changes the size.
- Fixed the NAND backup and disc dump cancel prompt reopening right after you answered it with B: B is now released before the dump carries on.
- The HBC Reborn forwarder is credited to cmyksoda.
- Reading or browsing a DVD-Video spins the drive up once (it was three times): one reset, and the disc ID asked for twice without spinning up again. A Nintendo disc that is slow to give its ID still gets a second spin-up.
- Exiting waits (up to 15 seconds, B skips) for the start-up update check to stop when it is still setting up the network, instead of leaving while it waits on IOS: a likely cause of the occasional DSI on exit.
- Text fields: + opens an on-screen keyboard (libwiiosk) to point at with the Wii Remote; - now does the jump of 10 that + did. The keyboard only offers the characters the field accepts.
- Settings: "Mark the internet connection as tested" sets the connection-test-passed flag of every connection set up in Wii Settings, like Offline Network Enabler, after copying the file to GodModeWii/net-backups/.
- Audio player: a MilkDrop visualizer (Up / Down), projectM with WiiRadio's GX renderer as WiiJukebox builds it, and the 547 presets WiiJukebox ships built in. A random preset every 25 seconds with a 5-second blend, 2 for another one now, and any .milk files in GodModeWii/presets/ are added. Not yet tried on a real Wii.
- Miis: plaza Miis can be moved to the Mii Parade (- in the plaza's list, for the Mii under the cursor or the marked ones). The database is backed up first; special Miis (gold pants) stay in the plaza. Importing a plaza Mii's file into the Parade now says how to move it.
- Console has "Titles on the Wii": the channels, game channels, DLC and game saves on the NAND with their sizes. A title can be deleted, and before anything is deleted the title is saved as a WAD and its save copied, to the SD card or a USB drive; nothing is deleted unless both backups were made and there is room for them. IOS, the Wii Menu, system channels and the Homebrew Channel can't be deleted.
- "Titles on the Wii" can move a channel to the SD card: it becomes the Wii Menu's own SD card package and runs from the SD Card Menu, and its save stays on the Wii. If the SD card is too full it says how much is needed and changes nothing. A moved channel can be moved back.
- HOME menu: change the country to any country, also ones this Wii's region doesn't offer, as AnyGlobe Changer does, and the region inside it by number (Wii Settings can't set a region for a country from another region). Only those two numbers in SYSCONF change, with a backup on the SD card.
- WiiLink installer: the WiiLink Patcher's server (patcher.wiilink24.com) is trusted, so its tickets, TMDs and patches download (libwiiupdate now trusts GTS Root R4).
- FTP server: the screensaver stays off while the server runs, since drawing it slowed transfers down.
- HOME menu: the Console item is "Console (info, tests, installers)".
- HOME menu: "Set the clock from the internet", "Change the country (AnyGlobe Changer)" and "Mark the connection as tested" moved from Settings to Tools.
- Titles on the Wii: channels show their names; the name was looked for at 0x40 of content 0, but most channels have it at 0x80.
- Titles on the Wii: accented letters in channel names show as plain letters (My Pokemon Ranch) instead of ?.
- Miis: coming back from a Mii list, the Miis menu sits over the drive list again instead of on a black screen.
- Homebrew Channel icon: GodModeWii's ASCII-art logo from the start-up screen, in cyan outline.
- B in the Console menu goes back to "Console and system" instead of closing the HOME menu (HOME still closes it).
- Patched IOS: an IOS whose ES module can't be read is listed as not checked (in yellow) instead of being counted as already patched, which made "Every IOS ... already patched" show on a Wii without them. d2x cIOS: when the only slots left are ones it won't overwrite, it says so instead of "or newer is in slots 248 to 251".
- Console: "Install the original Homebrew Channel" installs FIX94's open-source build 1.1.4-1 from GitHub (checked against its SHA-256) in place of the installed Homebrew Channel, to go back from HBC Reborn.
- Console: "Set up this Wii, step by step" runs the installers in order, each asked first and skippable: a NAND backup (not in vWii), the d2x cIOS, patched IOS, missing system channels, HBC Reborn or the original Homebrew Channel, then WiiLink's channels and WiiLink's own homebrew (Mail Patcher and its other tools) from the Open Shop Channel, and last Priiloader: its installer is downloaded from the Open Shop Channel and can be started as the wizard ends (skipped if Priiloader is already installed). Not available on a Wii mini or under Dolphin.
- Loading screens: 1 and 2 go back and forth through the tips, and the one you pick stays for 8 seconds. It works on the splash screens that show progress (start-up, drive scans, disc reads, updates); a load that doesn't update its screen picks up the press at its next update.
- Console: the WiiLink installer also offers the Wii Speak Channel with the WiiLink Patcher's Wiimmfi patch (your region's first), and the Photo Channel 1.1, unpatched, in whatever version Nintendo's server has.
- Setting the clock from the internet (SNTP): the time request goes out on a connected socket, which hands IOS the server's address as the 8 bytes it takes. It was sent with a 16-byte address, the likely reason no time server answered.
- WiiLink installer: when a channel's ticket can't be had, the message says whether the download failed, what came back wasn't a ticket, or the ticket was for another title, and which server it came from.
- WiiLink installer: Photo Channel 1.1 downloads again; it asked Nintendo's server for the wrong title (HAZA instead of HAYA, 00010002-48415941).
- Disc drive: swapping a DVD for another disc reads the new one; the DVD's disc.iso stayed and opening it retried a mount over and over.
- Set the clock from the internet: when no time server answers, the time comes from the Date header of Nintendo's update server, which the Wii reaches over plain HTTP.
- Loading screens: 1 and 2 page the tips during WiiLink and update downloads and while the drives are mounted at start-up; before, the press was only seen when the status line changed.
- Tips: 60 reworded in plainer words, with menu names that match the screens (the clock is in HOME > Tools now) and Quick install's "three tries in all"; a duplicate clock tip is gone.
- Install patched IOS: the scan's tip no longer shows behind the list of IOS to install.
- Console: an SD Gecko test writes a 4 MB file to the SD Gecko, reads it back and compares it, deletes it and shows the speeds; with no SD Gecko found it says what each slot holds.
- FTP server: Read/write is the first choice and the one already selected, with Read-only below it.
- Menus and lists: the left analog stick (GameCube, Classic Controller, Nunchuk and other pads) moves like the D-pad, including the repeat when held.
- Music player: + shows the visualizer on the whole screen with no text, and + or B goes back (B doesn't stop the song); − alone switches the channel pairs, and both are labeled. The visualizer's name has the bottom line to itself, so a MilkDrop preset's name is no longer cut off, and MilkDrop keeps its preset when the picture changes size.
- Drive list and file browser: the hint names Start for the system menu while a GameCube controller is plugged in (HOME/Start with a Wii Remote too).
- Titles on the Wii: a channel whose files are gone but whose record and ticket stay (what the Wii Menu's own channel delete leaves) says so in the list, and can have that leftover record removed.
- WiiLink and system channel installs: a channel erased in the Wii's own Settings (which leaves its record and ticket) no longer counts as installed, so the menu stops saying "installed by GodModeWii" and it can be installed again.
- Console menu: its 22 items are grouped into Info, Tests, Homebrew and channels, and IOS and cIOS, with Set up this Wii on its own.
- Screensaver: the idle time starts over when a long job ends, so the screensaver no longer comes on the moment an install or download finishes.
- Settings > Console buttons: the choice comes first, with "What the console's buttons do" at the bottom of it; B goes back one step at a time and no box is drawn over another.
- Starting from the GodModeWii channel no longer flashes the screen green: libogc2 clears the top of MEM1 as it starts, where the channel's splash picture still is, so the memory GodModeWii uses ends below it.
- Miis: B goes back to "Console and system" instead of closing the HOME menu, like the Console item.
- Console menu and its groups, and Settings > Console buttons: drawn over the drive list like the other HOME menus, instead of on a black screen.
- MilkDrop: going full screen and back resizes projectM in place instead of building it again, which ran the Wii out of memory ("std::bad_alloc") after a few switches.
- Music player: leaving full screen clears the whole picture, so none of it stays on the screen's edges.
- Music player: with only a GameCube controller plugged in, the keys are named as on it (Y Loop, Z Full screen, X Next preset, L Channels); with a Wii Remote too, both (1/Y).
- Titles on the Wii: leftover records sit at the bottom of the list as "(record only)" in the name column, so the columns stay straight; the hint bar says what it means.
- MilkDrop: projectM stays loaded between songs instead of being freed and started again each time, which leaked memory.
- MilkDrop: each song, and each switch to MilkDrop, starts on a new random preset.
- Boxes and menus reached from the HOME menu (Disc drive info, Console info, the installers and set-up wizard, Check for updates, Format, Eject, Dump a disc, Quick actions, IR remote, Voice memos and more) sit over the drive list instead of on a black screen or over a loading screen, with no tip line left behind them.
- About / Credits: the credits crawl up through the box like the Homebrew Channel's, in one long scroll instead of pages; hold A for faster, 2 pauses, B closes. The easter egg works at any point of it, and no credit lines are cut off any more (three pages were longer than the box).

## 0.23.0

- Console power button as Down: a press is debounced (one per 400 ms), so a bouncing or held button no longer spams Down.
- Menus: holding a d-pad button no longer lets the pointer snap the cursor back to the row under it (the jitter on HOME).
- Fixed a crash when pressing 1 and 2 together (the screenshot shortcut): the picture was read from a doubly converted address.
- DVD-Video and data DVDs in the Wii's drive can be browsed: the disc's ISO 9660 / UDF volume appears as disc.iso (no longer "unreadable or blank disc").
- WiiLink: choose the Wii or the SD card for each channel as you tick it (Forecast and News are always the Wii).
- NAND backup shows BootMii's block display live: a grid of the blocks as they are read, with ECC-corrected and bad blocks marked.
- Every download (updates, cIOS, WADs, the forwarder, Quick install, redump DATs, Wii Office) retries a dropped connection up to three times.
- A success message plays the TiVo thumbs-up instead of the tag-up chime.
- Text that differs between American and British spelling (favorite, color, center) follows the console's area in more places.
- d2x cIOS credits moved to the CREDITS menu (XFlak spelled that way); Console info no longer shows the Console menu behind its box.
- Forwarder install: the right zip's checksum is used on a Wii (the vWii zip's name contains the Wii one's).
- WiiLink: Forecast and News can't be installed to the SD card (they are system channels).
- TiVo sounds: levelled to a similar peak, and one never plays over itself.
- 5 more tips.
- Tips: plainer wording, 25 new tips (two of them hint at easter eggs without saying what they do), and color / colour follows the Wii's area.
- WiiLink: the install step names the channel, and channels this app installed are marked in the list.
- WiiLink channels: "not affiliated" is said once per box; picking a region other than the Wii's asks first; the Select all row is gone.
- Quick install apps now come from the Open Shop Channel catalog (MD5-checked): Priiloader, BootMii Configuration Editor, WiiLink Mail Patcher, Homebrew Browser, LibreShop, SysCheck ModMii Edition, InspectMii, Settings Editor GUI. A dropped download is retried up to three times.
- Patched IOS prompt: one IOS per line.
- NAND backups go to GodModeWii/nand as <serial>_nand.bin (like <serial>_keys.bin); the screensaver stays off while one runs.
- Deleting plays only the confirmation sound.
- Set the clock from the internet: read IPL.CB as a long item (the clock setting is found again).
- DVD dumps: the Wii's own drive is asked for the layerbreak too, so a dual-layer disc gets its .mds.
- Console > Quick install apps: USB Loader GX and WiiFlow Lite, downloaded from their GitHub releases, checked against GitHub's SHA-256 and unpacked into apps/.
- Console > Controller battery levels: each connected controller's battery in percent.
- Reading a DVD-Video no longer spins the drive up a third time before the dump starts.
- The screensaver no longer starts during a disc dump or copy (it could take over the screen the dump draws on: intermittent black screens).
- Screensaver: the bouncing box is drawn on even lines, so an interlaced TV keeps its thin border lines.
- A disc dump that runs to the end with unreadable sectors now plays the "done" sound, not the failure one.

## 0.22.0

- Files menu: "Convert to a Photo Channel JPG" does the same for the marked images (or the one under the cursor), and "Convert every image on the SD card into sd:/photo/" walks the whole card (.jpg, .png, .webp, .bmp, .gif, .tga; originals kept, a taken name gets _2, _3...). Not yet tried on a real Wii.
- Image viewer: 1+2 together saves any picture it shows as `NAME_photo.jpg` beside the file, a baseline (not progressive) JPEG no bigger than 8192x8192 (larger ones are shrunk), which is what the Photo Channel opens. Not yet tried on a real Wii.
- Mii menu: restore a whole Mii database. "Restore a database backup..." lists the backups in `GodModeWii/mii-backups/` (newest first), and an `RFL_DB.dat` opened from a drive offers "Replace the Wii's Miis with this database...". The file must be one the Wii could read; the plaza and Mii Parade counts are shown before you confirm, the current database is copied to `mii-backups` first, and the new one is read back after it is written. Needs the Konami code. Not yet tried on a real Wii.
- Mii files from the 3DS and Wii U (`.cfsd` / `.ffsd`) open and can be added to the Wii's Mii plaza or the Mii Parade, in a folder or one at a time: each is converted to the nearest Wii Mii (parts the Wii lacks fall back to its first, so it looks similar, not identical). A file with a wrong CRC is refused. Not yet tried on a real Wii.
- WiiLink channels: tick as many as you like (one list, with the region or language of each) and choose to install them on the Wii (NAND) or on the SD card (wad2bin, as the SD card install does). A red "NOT AFFILIATED WITH WIILINK" box opens the menu, and the menu and the confirmation say so too. Every WAD is made before anything is installed, so a failed download leaves the console alone. Not yet tried on a real Wii.
- Restore system channels (CONSOLE menu), after system-channel-restorer by thepikachugamer: EULA, Region Select, Set Personal Data, Mii Channel, Photo Channel 1.0, Wii Shop Channel (with IOS61 on a Wii), Internet Channel and IOS58 from Nintendo's update server, each checked against its TMD, and one already up to date is left alone. IOS is only ever the Wii's, at a named version, and a TMD marked for the other console is refused. Not yet tried on a real Wii.
- Opens `pd.dat`, the Japanese Wii's personal data (name, address, phone, e-mail, the kana reading and the PIN), as text. The NAND file is decrypted with this console's device ID (AES-256, key and layout from WiiLink24's set-personal-data); a copy that is already decrypted opens as it is, and one from another console says it can't be read. Not yet tried on a real Wii.
- Install WiiLink channels (CONSOLE menu, next to the d2x cIOS): Forecast, News, Nintendo, Everybody Votes, Check Mii Out / Mii Contest, Wii Room, Photo Prints, Demae and the other food channels, Kirby TV. Each is made the way the WiiLink Patcher makes it (Nintendo's channel from its update server, checked against its TMD, plus the patcher's bsdiff patches from patcher.wiilink24.com), streamed to a WAD in `GodModeWii/wiilink/` and installed with the usual WAD installer, so YAWMM isn't needed. Wii Room Anywhere (the DS one) is left out, and so is the homebrew the patcher also fetches (Mail-Patcher and others). This is not affiliated with WiiLink in any way, and says so before it does anything. Not yet tried on a real Wii.
- Visualizers in the audio player (Up / Down): spectrum bars, an oscilloscope, a scrolling spectrogram, and a stereo goniometer with level meters, for anything it plays. On an audio CD they take the track list's place, and previous / next track moved to - / +. Not yet tried on a real Wii.
- Audio CDs in a USB CD / DVD drive play like a CD player: the track list, previous / next, repeat (off / all / one) and shuffle. The album, artist and track names come from MusicBrainz, looked up by the disc ID or, failing that, by the closest TOC. The disc's CD-TEXT fills the gaps, and the results are cached in `GodModeWii/cdnames/`. Tracks are named after their songs and carry tags when copied off, and a scratched frame plays as silence instead of stopping the track. Based on the CD player in quatric/vibribbon-wii. Not yet tried on a real Wii.
- The image viewer opens Super Smash Bros. Brawl screenshots (`al_*.bin` in `private/wii/app/RSBP/st`): it decrypts them and stretches the 16:9 ones; 1+2 together saves the picture as a `.jpg` beside the `.bin`. Format by WiiDatabase's brawl-screenshot-converter. Not yet tried on a real Wii.

## 0.21.0

- Fixed a crash (Exception DSI) when leaving GodModeWii with a USB keyboard plugged in: the keyboard driver's state was freed while it was still waiting for a key, and the next key press hit freed memory. Also in this release: the HOME menu's groups, the screensaver and Mii QR code fixes, and the cIOS installers' unpatched-ES check. Not yet tried on a real Wii.

## 0.20.5

- Changing the theme in Settings repaints the whole screen straight away; blank parts no longer keep the old theme's colour until you leave the menu. Not yet tried on a real Wii.

## 0.20.4

- Two zips on every release again: GodModeWii.zip for the SD card (extract to its root) and GodModeWii_wiiload.zip for `wiiload`, which doesn't take an app inside a folder called apps. 0.20.0 to 0.20.3 were repacked the same way.

## 0.20.3

- Disc dump from the Wii's drive: after an unreadable sector, once 8 MB read well in a row the drive is spun up again, so it can get back to full speed instead of staying slow. Not yet tried on a real Wii.
- The disc dump spiral is stretched sideways on a 4:3 TV (the picture only covers 640 of the line's 720 pixels), so it is a circle again instead of an egg. Not yet tried on a real TV.

## 0.20.2

- The tip on the splash screen holds still for 8 seconds, so it no longer changes with every percent while updating or downloading.
- The Wii's disc drive says "unreadable or blank disc" when it can't read a disc, since a blank disc looks the same to it.
- Copying a disc to a burner shows "Writing the lead-in..." while the drive prepares the disc, so it doesn't look locked up.

## 0.20.1

- Dumping a DVD-Video (or any non-Nintendo disc) in the Wii's own drive works again, as it did in 0.17.4: the first read after the drive starts waits up to 30 seconds again (0.18.0 cut it to 10, too short for a DVD to spin up, so the disc was reported unreadable). Not yet tried on a real Wii.

## 0.20.0

- Deleting something that would brick the Wii (the NAND's /title and the other top folders, the Wii Menu, its IOS, /sys, /shared1) is now refused straight away, before the "Delete?" question, and a path written with doubled slashes (nand://title) can no longer slip past the brick guard.
- Miis: "Put on this Wii" puts every marked Mii (all of them after marking all), asking plaza or parade once; it used to put only the one under the cursor. With none marked it still puts the highlighted one.
- Miis: after a message such as "The Mii Parade is empty", the screen is cleared before the Miis menu comes back, so the message box no longer stays behind it.
- d2x cIOS install: only wiidev/d2x-cios's release is used now; the fallback to xperia64's installer release is gone (the cIOS was already made inside GodModeWii, the release only supplies the modules and the recipe).
- Connecting to the network gives up after 45 seconds with a message instead of staying on "Connecting..." for ever.
- Releases carry two zips: GodModeWii.zip for the SD card (extract to its root, as before) and GodModeWii_wiiload.zip (the underscore keeps it after GodModeWii.zip in GitHub's list, which is the one older versions' in-app update picks), one GodModeWii folder holding boot.dol, meta.xml and icon.png, for `wiiload GodModeWii_wiiload.zip` (wiiload doesn't take an app inside a folder called apps). Updating from inside the app understands both layouts (0.19.1 and older only the first).
- Disc copy to a burner: before it starts it asks what to do when a sector can't be read: stop (as before) or fill it with 0x55 and go on, for recovering what can be read of a damaged disc. The result says how many sectors were lost. Not yet tried on a real burner or a damaged disc.
- Disc drive info: says whether the drive reads DVDs, going by its firmware date (2008-12-18 doesn't, any other date does).
- USB burners: a blank disc is now found even when the drive answers "not ready" or reports no size for it (many burners do with a blank disc), so the burn and copy items see it. Not yet tried on a real burner.

- Tips: 100+ now (was 13), covering most of what GodModeWii does.

## 0.19.1

- Fixed: choosing a theme did nothing (issue #6). Newer libogc2 builds keep the console colours in a table of a different size, which the theme code no longer recognised; both layouts are found now.
- Tips: one tip is shown under the logo on the loading screens (start-up, drive scans, disc reads), a different one each time.

## 0.19.0

- FTP server: one "Read/write" entry now, which then asks whether uploaded archives are just stored or unpacked onto the SD card or a USB drive (installing apps), instead of four separate modes.
- New "Check for updates now" in Settings: asks GitHub again and offers to install, for when the start-up check doesn't get through. It says if GitHub can't be reached.
- About / credits and other paged boxes: every page is drawn in a window as tall as the longest page, so a shorter page no longer leaves the previous page's window showing around it.
- GPU stress test: now nine patterns, adding big textures read from main memory (RGBA8, RGB565, compressed), textures under fog, the picture fed back into a texture, intersecting planes (depth fighting) and a heavy mesh, since the dots some old consoles show come out under memory and texture load more than under flat colour. A: next, 2: previous, 1: stay on a pattern; the pattern and fps show at the bottom.
- New RAM test in the console menu: writes patterns over the free memory, reads them back, and lists bad words and where. Not yet tried on a real console.

## 0.18.1

- Fixed a wrong claim in three messages (the drive info screen and two "can't read this disc" messages): they said Wii drives made from mid-2008 on don't read DVDs. They now say only that some late drives (the D3-2, from around mid-2009) refuse any disc that isn't Nintendo's.
## 0.18.0

- Redump verification: after a clean dump or disc copy it asks to check the disc against Redump's database (redump.info). The datfile of the disc's system (Wii, GameCube or DVD-Video) is downloaded once and kept in GodModeWii/redump/, read as the XML it is, and the dump's size and SHA-1 are looked up; it says which game matched, or that nothing did. Not yet tried on a real console.
- Disc drive info: a BCA check (an idea of 1nicboy's) for a burned disc that isn't a Nintendo backup: a recordable disc has no BCA, so a drive that returns one for it is making one up, as a modchip does. A hint from one observation, not proof; a stock drive won't read burned discs at all, which it reports as inconclusive.
- Disc drive info (CONSOLE menu): the drive's own firmware date, revision and device code, and whether a disc is in. Not a modchip test: nothing documented tells a chipped drive from a stock one by what it reports.
- Disc dumper: the progress shows a percentage.
- Quick actions (home menu): dumps set up once the way you want (from the Wii's drive or the first USB drive, to the SD card or the first USB drive, 0x55 or stop on an unreadable sector, CSS) and run from one list with no questions. Two come ready: "0x55 on bad sectors" and "stop on a bad sector". Saved in sd:/apps/GodModeWii/quick_actions.txt.
- GPU stress test (CONSOLE menu): flat full-screen colours, depth fog with blending, heavy overdraw and gradients in turn, to look for the dots some old consoles' graphics chip draws under load. Not yet tried on a console that shows them.
- Copy a disc straight to a blank DVD-R / DVD+R in a USB burner (FILES menu, next to the burn-an-ISO item): the disc is read in the Wii's drive (or a USB drive) and written to the burner as it goes, no ISO in between. Sector for sector, at the burner's slowest speed, with the MD5 / SHA-1 of what was read shown at the end. A sector that can't be read stops the copy (the blank is then ruined) rather than burning filler into it. Not yet tried on a real burner.
- Burning: three drive commands sent a stray byte after their data in the command's control byte; fixed.
- Disc drive stress test and disc dumper: after a read error (a scratched disc) the drive's error code and the reset now go to the drive's registers with time limits, like the reads, instead of through IOS, where a drive that had just failed a read could leave the call waiting for ever. A drive that still won't answer ends the test with a message to power the Wii off and on. Not yet tried on a scratched disc.
- Sketchpad: "Colour" reads "Color" on a USA console.

## 0.17.9

**USB drives** (fixes a crash at start-up, "Exception (DSI) occurred" while looking for drives)
- A USB drive whose sectors are larger than 512 bytes (4K hard disks, USB DVD drives) overflowed the 512-byte buffers the ext and partition probes read it into, and GodModeWii crashed on start-up. Those buffers now hold a whole sector of the drive.
- The USB drives' size and sector size are now handed to the FAT / exFAT / ext driver (libdvm), which refused a drive that reported 0 sectors, so FAT and exFAT USB drives didn't mount in the release builds.

## 0.17.8

**d2x cIOS and patched IOS installers: more brick safety** (compared with the d2x cIOS installer's source and ModMii / SysCheck practice)
- Neither installer ever writes the IOS the Wii Menu boots with (read from the Wii Menu's own TMD), nor the IOS GodModeWii is running on; the cIOS installer skips such a slot and says so instead of stopping.
- After each install the IOS is read back from the NAND, like SysCheck: the cIOS must show the d2x revision, a patched IOS its version with the ES patches in place, or the install is reported as failed.
- A patched IOS whose ES module can't be read is left alone instead of being reinstalled blind.
- Both confirmations remind you to have a NAND backup (BootMii) and Priiloader first.

## 0.17.7

**d2x cIOS and patched IOS installers** (fixes to 0.17.5 / 0.17.6; checked against Nintendo's server, not yet on a real console)
- vWii: the vWii's IOS are downloaded from title 00000007-xx. 0.17.5 and 0.17.6 asked for 00000001-xx, where the vWii versions do not exist, so a vWii install would have stopped at the first download (nothing installed).
- A TMD whose vWii flag doesn't match the console is refused, whatever its title ID says.
- Replacing an older d2x cIOS (say revision 21010) compared its version with the base IOS's version and refused; it now compares with the revision being installed.
- `ciosmaps.xml` is read the way the official d2x installer reads it (with mxml; every declared group, base, content, module, patch and patch-size count checked, every module loaded; anything off refuses the whole file) instead of scanning its text. A recipe for the other console type is refused.
- The Wii and vWii patched-IOS version tables were checked against the server: each is its latest version.

## 0.17.6

- CONSOLE menu: install GodModeWii's forwarder channel (GMWA, by Jaxi, github.com/cmyksoda/godmodewii-forwarder-channel) from its latest GitHub release: the Wii or the vWii zip for this console, checked against GitHub's SHA-256, the WAD in it checked to be GMWA, then the usual WAD installer. The release's WADs are already fakesigned and made per console, so nothing is converted. Not yet tried on a real console.

## 0.17.5

**CONSOLE menu**
- Install the latest d2x cIOS with one click, over the network, for the Wii and the vWii (slots 249, 250, 251 and 248 from base IOS 56, 57, 58 and 38, as wii.hacks.guide/cios does). The d2x release comes from GitHub (wiidev/d2x-cios, or xperia64's installer release) and the IOS from Nintendo's update server, each checked. d2x is by davebaol, Xflak and contributors.
- Install patched IOS: scans the IOS of ModMii's set (missing, stubbed, unpatched) and installs them patched, each at its last version for this console type, never older than the installed one, never the IOS running now.
- Not yet tried on a real console: both installers go through the usual WAD installer and its brick checks, but have a BootMii NAND backup first.

**Browsing discs and drives**
- TiVo MFS database objects now show as their object dump (mfs-utils' dump object by ID: attributes by their schema names) instead of the listing ID's raw bytes.

**Disc dumper**
- The disc's name (game ID and title, or the volume name) shows while dumping.
- A drive that hangs on a bad sector (ARccOS-style protection) no longer crashes the Wii: reads use a private DMA buffer and a hung drive is hard reset the way CleanRip does it. If it doesn't come back the dump stops with what it has and says to power cycle. Not yet tried on real ARccOS discs.

## 0.17.4

**Browsing discs and drives**
- TiVo MFS drives (Series 1, 2, 3, Premiere, Roamio) and images of them open as folders: recordings and database objects are files to copy off. Read-only; only the first drive of a two-drive TiVo is read. Not yet tried on a real TiVo drive.

## 0.17.3

**Browsing discs** (images, and discs in a USB CD / DVD drive; not yet tried on real discs)
- ISO 9660 (with Joliet long names), UDF (1.02 to 2.5: physical, sparable and metadata partitions) and classic HFS (Mac OS Standard, with resource forks as `.rsrc`) data discs and `.iso` / `.img` / `.bin` images open like folders. Raw 2352 / 2336 byte CD sector dumps work too.
- Audio CDs in a USB drive show their tracks as `Track NN.wav`, to play or copy.

**Disc dumper**
- A disc it can't identify (a data DVD / CD in the Wii's own drive) can now be dumped raw, sector by sector, the way CleanRip would: pick the disc size and go. A drive that refuses the disc in its firmware (late Wiis) still can't read it.
- The drive stress test can leave out the stop and spin-up cycles.

## 0.17.2

**Burned discs in a USB DVD drive**
- **HOME > Discs > Boot a burned game disc in a USB DVD drive** starts a Wii backup (DVD-R / DVD+R) from an external drive, the way uLoader does it. It needs a cIOS:
  - Hermes' cIOS 222 / 223 / 224 (rev 4 or later): uLoader 5.1's USB and DVD modules are loaded into it. The drive can be on either USB port.
  - d2x in slots 245 - 251: its own USB module reads the whole disc. With AHBPROT (the Homebrew Channel's default, Wii only) a drive on port 1 works too, for d2x v6 - v11 beta3 (not v10 beta53-alt).
  - Other USB drives can stay plugged in. Slots holding Nintendo's stub IOS are skipped. USB hubs aren't supported.
- **HOME > Discs > Eject the disc in a USB DVD drive**, for slot-loading drives with no eject button.
- **HOME > Discs > Burn a dumped ISO to DVD-R** writes a dump from `GodModeWii/dumps` to a blank DVD-R or DVD+R in a USB burner, and is offered after a dump when one is plugged in.

Booting from a USB DVD drive and burning are untested on real hardware.

**Disc dumper**
- No retries by default, like CleanRip: a block the drive can't read is filled with 0x55 and listed at once (resets and re-reads hung the Wii on ARccOS discs). **+** raises it while dumping.
- A DVD-Video is dumped raw (still scrambled) by default; libdvdcss is the second choice, since ARccOS discs hang the decryption.
- A DVD dump from a USB drive also writes a `.mds` (Alcohol 120% v1.3) laid out like DVD Decrypter's, with the layerbreak, so ImgBurn and Alcohol pick it up. A dual-layer disc whose drive won't give the layerbreak gets none, and the `.txt` says so.
- The dumping screen shows the game ID.

**Fixes**
- Screensaver: the pointer arrow no longer flashes the last frame's text over the clock.
- TiVo sounds: HOME plays one sound, not two.
- **Exit and power > Boot Priiloader** is always listed, marked when Priiloader isn't detected.

**Full Changelog**: https://github.com/quatric/GodModeWii/compare/v0.17.1...v0.17.2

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

## 0.16.0

- Remote control: the IR remote in the HOME menu sends TV and AV codes from the sensor bar, mapped to any controller's buttons in named presets. One irdb.dat holds all of Flipper-IRDB.
- Wiiload over a USB Gecko, an overscan safe zone, and gold pants for Miis.
- Photo Channel formats: Motion-JPEG AVI and MOV videos, 3DS MPO photos, M4A (AAC) music.
- BRSAR: every wave sound is listed by name and plays; the sequence player has a reverb.
- A 2-menu option deletes WADs after they install. The UI is double-buffered, so redraws no longer show as blips.

## 0.15.1

- Importing saves no longer starts the game first; Miis import into the plaza or the Mii Parade, from files or a folder.
- The drive list repaints after leaving a folder, and a WAD install that only backed up the save doesn't wait for A.

## 0.15.0

- HAL HPS streams, HAL SSM sound banks and standalone BRWAR wave archives open.
- Wii Remotes are disconnected before the Wii shuts the controller library down on exit.
- The README was rewritten shorter and plainer, with reference material moved to docs/.

## 0.14.0

- WAD and NAND backups, data.bin saves, and file-operation fixes (moves no longer delete skipped files).
- Easter eggs: TiVo sounds and a TiVo mode, the Pride theme, Bad Block Sweeper, the Game Disc and "Oh hi Mark".
- Alarm sleep noise; big BRRES files show every model with only its own animations.

## 0.13.0

- Clock and calendar, alarm clock, calculator, sketchpad, voice memos (Wii Speak) and a time in the top bar.
- Colour themes, sound effects, a pointer, and the disc slot light.
- Boot game discs with TinyLoad; pen tablets and microphones through libwiiinput.

## 0.12.0

- Wii Menu themes: install .csm and .mym themes (dangerous), and build a mym on the original Wii Menu downloaded from NUS.
- Wiiload puts any other file at the root of the drive, asking before replacing one, and installs zips only when the name ends in .zip.
- The image viewer opens Photoshop .psd / .psb; the audio viewer plays tracker modules (.mod, .s3m, .xm, .it).

## 0.11.0

- BRRES animations (CHR0 bones, PAT0, SCN0, VIS0, SRT0, CLR0), BMP and TGA images, a BMG message viewer, and Donkey Kong: Barrel Blast models.
- wad2bin keeps the banner's IMET header whole; Disk usage no longer carries another tool's name.

## 0.10.2

- The Miis screens show each Mii's head and shoulders again, as in 0.10.0, drawn by MiiKit.

## 0.10.1

- Miis are drawn on the Wii by MiiKit from its own face models and bodies, instead of being fetched from a server. American spelling throughout.

## 0.10.0

- Miis with their faces: the Miis list and a viewer for .miigx / .mii / .rcd / .rsd files and RFL_DB.dat.
- HSF and HSD models and textures, Excite Truck / Excitebots models, Mario Party 4 - 8 .bin archives, and looping BRSAR sequences.
- WADs install to the SD card the wad2bin way; the drive list pages with D-Pad Left / Right.
- One failed read no longer silences the rest of a file; Mobiclip plays without dropping frames.

## 0.9.1

- AHBPROT stays off after opening a Wii disc's partition, so the keys, SEEPROM and disc stay readable.

## 0.9.0

- A alone installs WADs and launches programs, and installs every marked WAD at once.
- The splash says what it is waiting for, the Konami screen no longer blinks, problem pages turn with the D-pad, and the source was tidied with no change to behaviour.

## 0.8.0

- Reads ext2 / ext3 / ext4 (read-only) and mounts NTFS (read and write) on SD cards and USB drives.
- UTF-8 names show in ASCII; FTP shows client addresses the right way round and sends downloads without losing bytes; the network comes up without blocking.

## 0.7.0

- Reads USBHide drives, restarts to the Wii U menu, has a browsable problem list, deletes read-only FAT files, and remembers the risk override.
- Input moved to libwiiinput; the README has a Download section.

## 0.6.0

- Checks GitHub for a newer release at boot and offers to install it (B skips).
- Ships a compressed self-extracting boot.dol; controller and keyboard input through libwiiinput; the FTP screen redraws in place and always shows the port.

## 0.5.0

- The clipboard can be cleared from the actions menu, or with 1 on the Paste row.

## 0.4.0

- The FTP install server unpacks uploaded zip / 7z / rar files onto the SD card or USB drive in the right folders.
- Reads Wii U WFS volumes, read-only, from raw USB drives and images (keys from sd:/wfs).

## 0.3.0

- Opens U8, LZ10 / LZ11, WAD, content.bin, data.bin and VFF files read-only.
- Disc copies tolerate read errors and write a log; GameCube sys/ and raw disc.iso.

## 0.2.2

- FTP sends data in adaptive slices so larger listings and files don't stall, shuts the data connection down gracefully, and logs commands on screen.

## 0.2.1

- A new icon (the in-app logo), and AHBPROT is requested in meta.xml.

## 0.2.0

- USB: every drive gets its own transfer buffer, up to 8 volumes behind hubs, and drives that can't be read are shown with the reason.
- GameCube memory cards: read-only drives with GCI saves, and restore / delete.
- Optional Wii U GamePad, Wii U Pro Controller and PS3 SIXAXIS support; a text viewer; Homebrew Channel icon.
- OS junk files and dotfiles are hidden in listings; one Konami prompt on the first risky action.
