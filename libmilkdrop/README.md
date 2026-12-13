# libmilkdrop

The audio player's MilkDrop visualizer: projectM 2.0.1 with Scanff's GX renderer from WiiRadio, built the way
WiiJukebox builds it, with the 547 presets WiiJukebox ships built in.

## Where it comes from

* `projectm/` is WiiJukebox's `client/vendor/projectm/` (<https://github.com/cmyksoda/wiijukebox>), the engine
  subset that WiiJukebox took byte for byte from Scanff's WiiRadio (<https://github.com/scanff/wiiradio>, commit
  `58461f3e228912372051429edcc4fe3c90644657`); WiiJukebox's `vendor/README.md` and `UPSTREAM.json` record every
  file's SHA-256. The preset folders and the manifests are left out here. The engine is LGPL-2.1-or-later
  (`projectm/LICENSE.txt`); Scanff's GX wrapper (`global_gx.cpp`) is marked GPL; omptl keeps its LGPL notice and
  stb_image_aug is public domain.
* `presets/` and `presets.bin` are the 547 presets, packed as GodModeU's libpmsoft packs them
  (`tools/pack-presets.py`, `presets_blob.c`); `presets/README.md` says where each set comes from.
* `milkdrop.cpp` follows WiiJukebox's `client/source/visualizer.cpp`: the same projectM settings (mesh 30 x 20,
  texture 256, 5-second blends), the same boot preset, and a random preset on every start and every 25 seconds.
* `Makefile` follows WiiJukebox's `client/projectm.mk`: GNU C++98, `-fsigned-char` (the parser checks characters
  against EOF), `-D_WII_`.

## Changes to the projectM files (marked `GodModeWii:`)

1. `MilkdropPresetFactory/MilkdropPreset.cpp`: `loadPresetFile` reads a `builtin:/<file name>` path from the presets
   built into the app (`milkdrop_builtin_preset()` in milkdrop.cpp) through a `std::istringstream`. WiiJukebox makes
   the same change in a generated copy of the file at build time (`tools/projectm-embedded-loader.py`); here it is
   made in the file, so the build needs no Python.
2. `Renderer/PerlinNoise.hpp`: the two `noise(x, y)` and `noise(x, y, z)` overloads return their value, which
   upstream left out (GodModeU found it: the result was whatever was left in the register).

## How it differs from WiiJukebox

WiiJukebox shows MilkDrop full screen. Here projectM draws into the EFB at the size of the player's picture, and
`GX_CopyDisp` copies it into that part of the framebuffer, so the player's text stays around it. GX is shared with
the other viewers, so the state projectM needs is set again before every picture. The .milk files in
`GodModeWii/presets/` on the SD card (or the first USB drive) are added to the built-in ones, as GodModeU does.
