/*
 * GodModeWii - boot a burned Wii game disc (DVD-R / DVD+R backup) from a USB DVD drive, the way uLoader 5.1 does it
 * (Hermes, GPL-2.0+; https://github.com/spacemanspiff/uLoader): reload into Hermes' cIOS 222 / 223 / 224 (mload),
 * load uLoader's ehcmodule (USB 2.0, with DVD support) and dip_plugin into it, put the DIP plugin in USB DVD mode
 * ("_DVD"), then TinyLoad runs the game on that cIOS without reloading IOS. res/ehcmodule.bin and res/dip_plugin.bin
 * are uLoader 5.1's embedded modules, byte for byte.
 */
#include <stdio.h>
#include <string.h>
#include <malloc.h>
#include <unistd.h>
#include <gccore.h>

#include "usbdvd.h"
#include "mload.h"
#include "vfs.h"
#include "ehcmodule_bin.h"
#include "dip_plugin_bin.h"

static const int cios_list[3] = { 222, 223, 224 };

int usbdvd_cios(void)
{
    for (int i = 0; i < 3; i++) {
        u32 size = 0;
        if (ES_GetStoredTMDSize(0x0000000100000000ULL | cios_list[i], &size) >= 0 && size) return cios_list[i];
    }
    return 0;
}

bool usbdvd_find(char id[7])
{
    u8 *b = memalign(32, 2048);
    if (!b) return false;
    bool found = false;
    for (int s = 0; s < USB_SLOTS && !found; s++) {
        if (vfs_usb_sector_size(s) != 2048 || !vfs_usb_raw_read(s, 0, b, 2048)) continue;
        if (b[0x18] == 0x5D && b[0x19] == 0x1C && b[0x1A] == 0x9E && b[0x1B] == 0xA3) {
            memcpy(id, b, 6);
            id[6] = 0;
            found = true;
        }
    }
    free(b);
    return found;
}

/* --- uLoader mload_modules.c: load_ehc_module() --- */

typedef struct { int base; u32 dvd_read_controlling_data, reentry, alloc, sfree, memcpy_, fatal, hash, printf_, enable; } dip_addrs;

static const dip_addrs dip_table[] = {
    { 36, 0x2022DDAC, 0x20201010 + 1, 0x20200b9c + 1, 0x20200b70 + 1, 0x20205dc0 + 1, 0x20200048 + 1, 0x20202b4c + 1, 0x20203934 + 1, 0x20209040 },
    { 37, 0x2022DD60, 0x20200F04 + 1, 0x2020096C + 1, 0x2020093C + 1, 0x20205E54 + 1, 0x20200048 + 1, 0x20202A70 + 1, 0x2020387C + 1, 0x20209030 },
    { 38, 0x2022cdac, 0x20200d38 + 1, 0x202008c4 + 1, 0x20200898 + 1, 0x20205b80 + 1, 0x20200048 + 1, 0x20202874 + 1, 0x2020365c + 1, 0x20208030 },
    { 57, 0x2022cd60, 0x20200f04 + 1, 0x2020096c + 1, 0x2020093C + 1, 0x20205EF0 + 1, 0x20200048 + 1, 0x20202944 + 1, 0x20203750 + 1, 0x20208030 },
    { 60, 0x2022cd60, 0x20200f04 + 1, 0x2020096c + 1, 0x2020093C + 1, 0x20205e00 + 1, 0x20200048 + 1, 0x20202944 + 1, 0x20203750 + 1, 0x20208030 },
};

static bool load_ehc_module(void)
{
    static data_elf elf;
    u8 *ehc = memalign(32, (ehcmodule_bin_size + 31) & ~31u);
    u8 *dip = memalign(32, (dip_plugin_bin_size + 31) & ~31u);
    bool ok = false;
    if (!ehc || !dip) goto out;
    memcpy(ehc, ehcmodule_bin, ehcmodule_bin_size);
    memcpy(dip, dip_plugin_bin, dip_plugin_bin_size);
    DCFlushRange(ehc, ehcmodule_bin_size);

    if (mload_init() < 0) goto out;
    if (mload_elf(ehc, &elf) < 0 || mload_run_thread(elf.start, elf.stack, elf.size_stack, elf.prio) < 0) goto close;
    usleep(350 * 1000);

    int base = mload_get_IOS_base();
    for (unsigned i = 0; i < sizeof(dip_table) / sizeof(dip_table[0]); i++) {
        const dip_addrs *a = &dip_table[i];
        if (a->base != base) continue;
        /* the plugin's header: its entry point stays, then 0, the IOS addresses it calls into */
        u32 *hdr = (u32 *)dip, entry = hdr[0];
        u32 v[10] = { entry, 0, a->dvd_read_controlling_data, a->reentry, a->alloc, a->sfree, a->memcpy_, a->fatal,
                      a->hash, a->printf_ };
        memcpy(hdr, v, sizeof(v));
        DCFlushRange(dip, dip_plugin_bin_size);
        mload_seek(0x1377E000, SEEK_SET);           /* the plugin into Starlet memory */
        mload_write(dip, dip_plugin_bin_size);
        static u32 en[8] ATTRIBUTE_ALIGN(32);
        en[0] = entry;
        mload_seek(a->enable, SEEK_SET);            /* and switched on */
        mload_write(en, 4);
        ok = true;
    }
close:
    mload_close();
out:
    free(ehc);
    free(dip);
    return ok;
}

/* --- uLoader usbstorage2.c: the ehcmodule's /dev/usb123 --- */

#define UMS_BASE                 (('U' << 24) | ('M' << 16) | ('S' << 8))
#define USB_IOCTL_UMS_INIT       (UMS_BASE + 0x1)
#define USB_IOCTL_UMS_GET_CAPACITY (UMS_BASE + 0x2)
#define USB_IOCTL_UMS_WATCHDOG   (UMS_BASE + 0x80)

/* 1: the ehcmodule found a DVD drive (2048-byte sectors), 0: a hard disk, < 0: nothing yet. */
static s32 ums_init_dvd(s32 hid)
{
    static char fs[] ATTRIBUTE_ALIGN(32) = "/dev/usb123";
    s32 fd = IOS_Open(fs, 0);
    if (fd < 0) return fd;
    s32 ret = IOS_IoctlvFormat(hid, fd, USB_IOCTL_UMS_INIT, ":");
    if (ret >= 0) {
        if (ret > 1) ret = 0;
        u32 ss = 0;
        if (!IOS_IoctlvFormat(hid, fd, USB_IOCTL_UMS_GET_CAPACITY, ":i", &ss)) ret = -1;
        else if (ret == 1 && ss != 2048) ret = -20002;
        if (ret == 1) IOS_IoctlvFormat(hid, fd, USB_IOCTL_UMS_WATCHDOG, "i:", 0);  /* off before the game, as uLoader */
    }
    IOS_Close(fd);
    return ret;
}

/* --- uLoader wdvd.c: the DIP plugin's USB mode --- */

static u32 inbuf[8] ATTRIBUTE_ALIGN(32), outbuf[8] ATTRIBUTE_ALIGN(32);

static s32 di_cmd(s32 fd, u32 cmd, u32 a1)
{
    memset(inbuf, 0, sizeof(inbuf));
    inbuf[0] = cmd << 24;
    inbuf[1] = a1;
    return IOS_Ioctl(fd, cmd, inbuf, sizeof(inbuf), outbuf, sizeof(outbuf));
}

static bool di_usb_dvd(void)
{
    static char di[] ATTRIBUTE_ALIGN(32) = "/dev/di";
    s32 fd = IOS_Open(di, 0);
    if (fd < 0) return false;
    memset(inbuf, 0, sizeof(inbuf));
    inbuf[0] = 0xF4 << 24;                          /* SETUSBMODE, "_DVD", partition 0 */
    inbuf[1] = 1;
    memcpy(&inbuf[2], "_DVD\0", 6);
    s32 ret = IOS_Ioctl(fd, 0xF4, inbuf, sizeof(inbuf), outbuf, sizeof(outbuf));
    if (ret != 1) {                                 /* an old cIOS 222 */
        inbuf[0] = 0xFE << 24;
        ret = IOS_Ioctl(fd, 0xFE, inbuf, sizeof(inbuf), outbuf, sizeof(outbuf));
    }
    bool ok = false;
    if (ret == 1) {
        di_cmd(fd, 0x8A, 1);                        /* RESET */
        for (int i = 0; i < 100 && !ok; i++) {      /* the USB DVD's cover status: bit 1 is a disc */
            if (di_cmd(fd, 0x13, 0) == 1 && (outbuf[0] & 2)) ok = true;
            else usleep(100 * 1000);
        }
    }
    IOS_Close(fd);
    return ok;
}

bool usbdvd_prepare(void)
{
    int cios = 0;
    for (int i = 0; i < 3 && !cios; i++) {
        if (IOS_ReloadIOS(cios_list[i]) < 0) continue;
        sleep(1);
        if ((*(vu32 *)0x80003140 & 0xffff) < 4) continue;   /* mload v4 or later, as uLoader asks */
        cios = cios_list[i];
    }
    if (!cios || !load_ehc_module()) return false;

    s32 hid = iosCreateHeap(0x1000);
    if (hid < 0) return false;
    s32 r = -1;
    for (int n = 0; n < 50 && r != 1; n++) {        /* uLoader waits up to 25 s for the drive to spin up */
        r = ums_init_dvd(hid);
        if (r != 1) usleep(500 * 1000);
    }
    return r == 1 && di_usb_dvd();
}
