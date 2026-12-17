/*
 * presets_blob.c - embeds presets.bin (made by tools/pack-presets.py from presets/) in libmilkdrop.
 * From GodModeU's libpmsoft. Public domain (this file only). PRESETS_BIN is the file's absolute path, set by the
 * Makefile.
 */
__asm__("\t.section .rodata.milkdrop_presets,\"a\"\n"
        "\t.balign 4\n"
        "\t.globl milkdrop_presets_bin\n"
        "milkdrop_presets_bin:\n"
        "\t.incbin \"" PRESETS_BIN "\"\n"
        "\t.globl milkdrop_presets_bin_end\n"
        "milkdrop_presets_bin_end:\n"
        "\t.byte 0\n"
        "\t.previous\n");
