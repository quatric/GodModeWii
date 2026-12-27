#!/usr/bin/env python3
"""Builds GodModeWii_contentbomb.zip: ioncodes' Contentbomb exploit set up to start GodModeWii.

usage: package_contentbomb.py <contentbomb.zip> <app dir> <output.zip>

Contentbomb's loader starts boot.elf, else boot.dol, from the root of the SD card. Its own boot.elf (the HackMii
installer) is left out and GodModeWii's compressed boot.dol takes its place. The app folder goes in too, so
GodModeWii finds its files and is in the Homebrew Channel afterwards.
"""

import hashlib
import struct
import sys
from pathlib import Path
from zipfile import ZIP_DEFLATED, ZipFile, ZipInfo

# github.com/ioncodes/wii-exploits, release "latest" (GPL-3.0). The tag moves: check a new build before pinning it.
UPSTREAM_SHA256 = "b0be0bf942b0048aacee5b8d7af287a21587009e292cef71279194bd5291ff56"
CHANNELS = [f"private/wii/title/A00{i}/content.bin" for i in range(3)]

# Where Contentbomb's loader (libpwn) reads the file to, and the top of MEM1, which it keeps for itself.
STAGE = 0x81200000
LOADER = 0x817C0000

NOTICE = """GodModeWii started through Contentbomb

Contentbomb is by ioncodes: https://github.com/ioncodes/wii-exploits (GPL-3.0, source at that address).

1. Extract this zip to the root of a FAT32 SD card. It replaces boot.dol there. Remove any boot.elf in the root,
   which Contentbomb would start instead.
2. On the Wii Menu open Wii Options, Data Management, Channels, SD Card and find the Contentbomb tiles (move right
   once if only 1 shows).
3. Press Back, then Yes.
"""


def check_loads(dol: bytes) -> None:
    """The loader refuses a .dol that lands on the copy it is reading from or on itself."""
    end = STAGE + len(dol)
    if end > LOADER:
        sys.exit(f"boot.dol is {len(dol)} bytes: too big for Contentbomb's loader")
    ranges = [
        (struct.unpack_from(">I", dol, 0x48 + i * 4)[0], struct.unpack_from(">I", dol, 0x90 + i * 4)[0])
        for i in range(18)
    ]
    ranges.append(struct.unpack_from(">II", dol, 0xD8))  # bss
    for address, size in ranges:
        for low, high in ((STAGE, end), (LOADER, 0x81800000)):
            if size and address < high and low < address + size:
                sys.exit(f"boot.dol section {address:#x}+{size:#x} overlaps Contentbomb's loader")


def add(zf: ZipFile, name: str, data: bytes) -> None:
    info = ZipInfo(name)
    info.create_system = 0
    info.external_attr = 0x20 << 16  # 2.x menus skip a content.bin without just the FAT Archive bit
    zf.writestr(info, data, compress_type=ZIP_DEFLATED, compresslevel=9)


def main() -> None:
    upstream, app, output = map(Path, sys.argv[1:4])
    digest = hashlib.sha256(upstream.read_bytes()).hexdigest()
    if digest != UPSTREAM_SHA256:
        sys.exit(f"contentbomb.zip is {digest}, not the pinned build")
    dol = (app / "boot.dol").read_bytes()
    check_loads(dol)

    with ZipFile(upstream) as src, ZipFile(output, "w") as zf:
        for name in CHANNELS:
            add(zf, name, src.read(name))
        add(zf, "boot.dol", dol)
        add(zf, "CONTENTBOMB.txt", NOTICE.encode())
        for path in sorted(app.iterdir()):
            add(zf, f"apps/GodModeWii/{path.name}", path.read_bytes())


if __name__ == "__main__":
    main()
