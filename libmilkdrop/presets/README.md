# Built-in MilkDrop presets

These 547 presets are the ones the WiiJukebox build embeds
(<https://github.com/cmyksoda/wiijukebox>, commit `54c623b`), copied byte for byte: WiiJukebox's
`client/vendor/projectm/presets/` and `presets-extra/`, minus the 111 names in its
`excluded-presets.txt`. Each file keeps its original name, which credits its author.

Where WiiJukebox got them (from its `client/vendor/README.md`, where the SHA-256 of every file is recorded in
`UPSTREAM.json` and `EXTRA.json`):

* 565 presets from Scanff's WiiRadio, <https://github.com/scanff/wiiradio>, commit
  `58461f3e228912372051429edcc4fe3c90644657`, the presets of projectM 2.0.1.
* 93 more from the official projectM releases on <https://sourceforge.net/projects/projectm/files/>, mostly
  `projectM-complete-2.0.1-Source.tar.gz` (SHA-256
  `c7e474002d718a9ef440e5eb99a2f84792e9bf0ceab3715aaa438e94c9a45fff`), the rest from libprojectM 0.99 and 1.0 and
  the 2.0.0 MilkDrop 2 preset pack, MilkDrop 1.x presets only, with no shader code.
* Left out: 13 that produced NaN or infinity in a host run of the engine, and 98 removed after a preset tour on a real
  Wii (duplicates, low quality, broken or too slow).

After adding or removing a preset here, run `python3 libmilkdrop/tools/pack-presets.py` and commit `presets.bin` too.
