/*
 * GodModeWii - boot a burned Wii game disc (DVD-R / DVD+R backup) from a USB DVD drive, the way uLoader 5.1 does it
 * (Hermes, GPL-2.0+; https://github.com/spacemanspiff/uLoader): reload into Hermes' cIOS 222 / 223 / 224 (mload),
 * load uLoader's ehcmodule (USB 2.0, with DVD support) and dip_plugin into it, put the DIP plugin in USB DVD mode
 * ("_DVD"), then TinyLoad runs the game on that cIOS without reloading IOS. res/ehcmodule.bin and res/dip_plugin.bin
 * are uLoader 5.1's embedded modules, byte for byte.
 *
 * With no Hermes cIOS, a d2x (or Waninkoko rev 19+) cIOS does it with its own built-in USB module: its DIP plugin's
 * frag-list mode (IOCTL_DI_FRAG_SET, the one USB Loader GX uses for FAT .iso files) is given one fragment covering
 * the whole disc, in the drive's 2048-byte sectors, so disc sector N is read from the USB DVD's sector N. For a
 * drive on port 1 its EHCI module is patched in memory first (see d2x_port1).
 */
#include <stdio.h>
#include <string.h>
#include <malloc.h>
#include <unistd.h>
#include <gccore.h>
#include <ogc/machine/processor.h>

#include "usbdvd.h"
#include "mload.h"
#include "vfs.h"
#include "ehcmodule_bin.h"
#include "dip_plugin_bin.h"
#include "wadinstall.h"
#include "iospatch.h"

/* Hermes first (uLoader's tested way), then the usual d2x slots. Chosen at menu time, while ES can still be asked:
 * reloading into one of Nintendo's stubs in these slots would hang. */
static const u8 hermes[] = { 222, 223, 224 }, d2x[] = { 249, 250, 251, 248, 247, 246, 245 };
static u8 cands[sizeof(hermes) + sizeof(d2x)];
static int ncands;
static u32 dvd_sectors;                 /* the disc's size, for the d2x fragment */

static bool is_hermes(int ios) { return ios >= 222 && ios <= 224; }

int usbdvd_cios(void)
{
    ncands = 0;
    for (unsigned i = 0; i < sizeof(hermes); i++)
        if (!ios_is_stub(hermes[i])) cands[ncands++] = hermes[i];
    for (unsigned i = 0; i < sizeof(d2x); i++)
        if (!ios_is_stub(d2x[i])) cands[ncands++] = d2x[i];
    return ncands ? cands[0] : 0;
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
            dvd_sectors = (u32)(vfs_usb_raw_size(s) / 2048);
            found = true;
        }
    }
    free(b);
    return found;
}

/* --- uLoader mload_modules.c: load_ehc_module() --- */

typedef struct {
    int base;
    u32 dvd_read_controlling_data, reentry, alloc, sfree, memcpy_, fatal, hash, printf_, enable;
} dip_addrs;

static const dip_addrs dip_table[] = {
    { 36, 0x2022DDAC, 0x20201010 + 1, 0x20200b9c + 1, 0x20200b70 + 1,
      0x20205dc0 + 1, 0x20200048 + 1, 0x20202b4c + 1, 0x20203934 + 1, 0x20209040 },
    { 37, 0x2022DD60, 0x20200F04 + 1, 0x2020096C + 1, 0x2020093C + 1,
      0x20205E54 + 1, 0x20200048 + 1, 0x20202A70 + 1, 0x2020387C + 1, 0x20209030 },
    { 38, 0x2022cdac, 0x20200d38 + 1, 0x202008c4 + 1, 0x20200898 + 1,
      0x20205b80 + 1, 0x20200048 + 1, 0x20202874 + 1, 0x2020365c + 1, 0x20208030 },
    { 57, 0x2022cd60, 0x20200f04 + 1, 0x2020096c + 1, 0x2020093C + 1,
      0x20205EF0 + 1, 0x20200048 + 1, 0x20202944 + 1, 0x20203750 + 1, 0x20208030 },
    { 60, 0x2022cd60, 0x20200f04 + 1, 0x2020096c + 1, 0x2020093C + 1,
      0x20205e00 + 1, 0x20200048 + 1, 0x20202944 + 1, 0x20203750 + 1, 0x20208030 },
};

/* uLoader's test_and_patch_for_port1(): EHCI port 0's device handed to the USB 1.1 controller, port 1's taken. */
static void take_port1(void)
{
    u32 addr = 0, dat = 0;
    mload_getw((void *)0x0D040000, &addr);          /* the EHCI registers */
    addr = (addr & 0xff) + 0x0D040000;
    mload_getw((void *)(addr + 0x44), &dat);
    if ((dat & 0x2001) == 1) mload_setw((void *)(addr + 0x44), 0x2000);
    mload_getw((void *)(addr + 0x48), &dat);
    if ((dat & 0x2000) == 0x2000) mload_setw((void *)(addr + 0x48), 0x1001);
}

/* port: the Wii's USB port the ehcmodule drives, 0 or 1 (uLoader's use_port1, the byte after "EHC_CFG" 12 34 00 01). */
static bool load_ehc_module(int port)
{
    static data_elf elf;
    u8 *ehc = memalign(32, (ehcmodule_bin_size + 31) & ~31u);
    u8 *dip = memalign(32, (dip_plugin_bin_size + 31) & ~31u);
    bool ok = false;
    if (!ehc || !dip) goto out;
    memcpy(ehc, ehcmodule_bin, ehcmodule_bin_size);
    memcpy(dip, dip_plugin_bin, dip_plugin_bin_size);
    for (u32 n = 0; n + 13 < ehcmodule_bin_size; n++) {
        if (!memcmp(ehc + n, "EHC_CFG\0\x12\x34\x00\x01", 12)) {
            ehc[n + 12] = port;
            break;
        }
    }
    DCFlushRange(ehc, ehcmodule_bin_size);

    if (mload_init() < 0) goto out;
    if (port) take_port1();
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

/* 1: the ehcmodule found a DVD drive (2048-byte sectors), 0: a hard disk, -100 / -101: nothing on the port,
 * other < 0: not ready yet. */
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

/* --- d2x: one fragment, the whole disc --- */

typedef struct { u32 offset, sector, count; } fragment;
typedef struct { u32 size, num, maxnum; fragment frag[1]; } fraglist;

static bool d2x_frag(void)
{
    static char di[] ATTRIBUTE_ALIGN(32) = "/dev/di";
    static fraglist fl ATTRIBUTE_ALIGN(32);
    static u8 hdr[32] ATTRIBUTE_ALIGN(32);
    if (!dvd_sectors) return false;
    fl = (fraglist){ dvd_sectors, 1, 1, { { 0, 0, dvd_sectors } } };
    DCFlushRange(&fl, sizeof(fl));
    s32 fd = IOS_Open(di, 0);
    if (fd < 0) return false;
    bool ok = false;
    for (int n = 0; n < 50 && !ok; n++) {           /* the drive spinning up, as uLoader allows */
        memset(inbuf, 0, sizeof(inbuf));
        inbuf[0] = 0xF9 << 24;                      /* FRAG_SET: device 1 = USB, the list, its size */
        inbuf[1] = 1;
        inbuf[2] = (u32)&fl;
        inbuf[3] = sizeof(fl);
        outbuf[0] = 1;
        if (IOS_Ioctl(fd, 0xF9, inbuf, sizeof(inbuf), outbuf, sizeof(outbuf)) == 1 && outbuf[0] == 0) {
            n = 50;                                 /* the device answered: if it's not the disc, waiting won't help */
            memset(inbuf, 0, sizeof(inbuf));        /* and the disc header comes back through it */
            inbuf[0] = 0x8D << 24;
            inbuf[1] = sizeof(hdr);
            inbuf[2] = 0;
            ok = IOS_Ioctl(fd, 0x8D, inbuf, sizeof(inbuf), hdr, sizeof(hdr)) == 1 &&
                 hdr[0x18] == 0x5D && hdr[0x19] == 0x1C && hdr[0x1A] == 0x9E && hdr[0x1B] == 0xA3;
        }
        if (!ok) usleep(500 * 1000);
    }
    IOS_Close(fd);
    return ok;
}

static bool hermes_dvd(int port)
{
    if ((*(vu32 *)0x80003140 & 0xffff) < 4) return false;  /* mload v4 or later, as uLoader asks */
    if (!load_ehc_module(port)) return false;
    static s32 hid = -1;
    if (hid < 0) hid = iosCreateHeap(0x1000);
    if (hid < 0) return false;
    s32 r = -1;
    for (int n = 0; n < 50 && r != 1; n++) {        /* uLoader waits up to 25 s for the drive to spin up */
        r = ums_init_dvd(hid);
        if (r == 0 || r == -20002 || r == -100 || r == -101) return false;  /* a disk, or nothing: the other port */
        if (r != 1) usleep(500 * 1000);
    }
    return r == 1 && di_usb_dvd();
}

/* --- d2x on USB port 1 ---
 * d2x's EHCI module drives port 0 only: at boot it hands ports 1 and 2 to the USB 1.1 controller, and
 * USBStorage_Init and the unplug path name port 0 outright. Each standard build (v6, v7, v8, v10 beta52, v11 beta1 -
 * beta3; Wii and vWii alike) has the same nine halfwords for that at the same offsets from USBStorage_Init's device
 * loop, only the loop sits elsewhere: there they become port 1 (loop from device 1, reset port 1, read PORTSC1).
 * They're checked first, so any other build (v10 beta53-alt's different module) is left alone. The PPC writes IOS
 * memory and the EHCI registers itself, so HW_AHBPROT has to survive the reload into the cIOS. */
static const u32 d2x_loop[] = { 0x137825dc, 0x13782388, 0x13782384, 0x13782394, 0x137823c8, 0x137823c4 };
static const u16 d2x_off[9] = { 0x00, 0x1c, 0x46, 0x58, 0x5c, 0x6c, 0x7c, 0xfc, 0x11c };
static const u16 d2x_old[9] = { 0x2500, 0x2000, 0x3144, 0x3046, 0x3347, 0x2000, 0x2000, 0x2000, 0x2000 };
static const u16 d2x_new[9] = { 0x2501, 0x2001, 0x3148, 0x304a, 0x334b, 0x2001, 0x2001, 0x2001, 0x2001 };

static vu32 *portsc(int port)                       /* EHCI PORTSC0 / 1 (operational registers after CAPLENGTH) */
{
    return (vu32 *)(0xCD040000 + (*(vu32 *)0xCD040000 & 0xff) + 0x44 + 4 * port);
}

static bool d2x_port1(void)
{
    if (!AHBPROT_DISABLED) return false;
    write32(0x0D8B420A, read32(0x0D8B420A) & 0xFFFF);  /* MEM2 protection off, as iospatch does */
    for (unsigned i = 0; i < sizeof(d2x_loop) / sizeof(d2x_loop[0]); i++) {
        vu16 *code = (vu16 *)(0xC0000000 | d2x_loop[i]);  /* uncached */
        int k = 0;
        while (k < 9 && code[d2x_off[k] / 2] == d2x_old[k]) k++;
        if (k < 9) continue;
        for (k = 0; k < 9; k++) code[d2x_off[k] / 2] = d2x_new[k];
        for (k = 0; k < 9; k++) if (code[d2x_off[k] / 2] != d2x_new[k]) return false;
        /* uLoader's port handover (test_and_patch_for_port1): port 0's device to USB 1.1, port 1 back to EHCI */
        u32 v = *portsc(0);
        if ((v & 0x2001) == 1) *portsc(0) = 0x2000;
        v = *portsc(1);
        if (v & 0x2000) *portsc(1) = 0x1001;
        usleep(200 * 1000);
        return true;
    }
    return false;
}

static bool d2x_dvd(int ios)
{
    bool ahb = AHBPROT_DISABLED && !g_is_dolphin && !g_is_vwii;   /* the port registers are the Wii's own */
    for (int port = 0; port < (ahb ? 2 : 1); port++) {
        if (ahb) iospatch_ahbprot();                 /* ES keeps HW_AHBPROT off through the reload */
        if (IOS_ReloadIOS(ios) < 0) return false;
        sleep(1);
        if (port == 0 && ahb && (*portsc(0) & 0x2000)) port = 1;  /* d2x let port 0 go at boot: nothing USB 2.0 there */
        if (port == 1 && !d2x_port1()) return false;
        if (d2x_frag()) return true;
    }
    return false;
}

bool usbdvd_prepare(void)
{
    /* The DVD drive on either USB port, whatever is on the other one. A fresh IOS for every try: the ehcmodule
     * can't be loaded twice, and d2x's module is patched before its first use. */
    for (int i = 0; i < ncands; i++) {
        if (!is_hermes(cands[i])) {
            if (d2x_dvd(cands[i])) return true;
            continue;
        }
        for (int port = 0; port < 2; port++) {
            if (IOS_ReloadIOS(cands[i]) < 0) break;
            sleep(1);
            if (hermes_dvd(port)) return true;
        }
    }
    return false;
}
