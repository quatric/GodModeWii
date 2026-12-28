#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <malloc.h>
#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <fat.h>
#include "ui.h"
#include <sdcard/wiisd_io.h>
#include <sdcard/gcsd.h>
#include <ogc/usb.h>
#include <ogc/usbstorage.h>
#include <ogc/lwp_heap.h>
#include <ogc/isfs.h>
#ifdef HAVE_NTFS
#include <ntfs.h>
#endif
#ifdef HAVE_EXT4
#include <ext2.h>
#endif

#include "vfs.h"
#include "readahead.h"
#include "setting.h"
#include "virt.h"
#include "arcfs.h"
#include "mcard.h"

vfs_dev g_devs[DEV_COUNT] = {
    {"sd:", "sd:/", "SD Card", "SD", true, false, false, 0, 0},
    {"gca:", "gca:/", "SD Gecko (Slot A)", "GCA", false, false, false, 0, 0},
    {"gcb:", "gcb:/", "SD Gecko (Slot B)", "GCB", false, false, false, 0, 0},
    {"usb1:", "usb1:/", "USB Drive 1", "USB1", false, false, false, 0, 0},
    {"usb2:", "usb2:/", "USB Drive 2", "USB2", false, false, false, 0, 0},
    {"usb3:", "usb3:/", "USB Drive 3", "USB3", false, false, false, 0, 0},
    {"usb4:", "usb4:/", "USB Drive 4", "USB4", false, false, false, 0, 0},
    {"usb5:", "usb5:/", "USB Drive 5", "USB5", false, false, false, 0, 0},
    {"usb6:", "usb6:/", "USB Drive 6", "USB6", false, false, false, 0, 0},
    {"usb7:", "usb7:/", "USB Drive 7", "USB7", false, false, false, 0, 0},
    {"usb8:", "usb8:/", "USB Drive 8", "USB8", false, false, false, 0, 0},
    {"nand:", "nand:/", "Wii NAND", "NAND", true, false, false, 0, 0},
    {"seeprom:", "seeprom:/", "SEEPROM", "SEEP", true, false, false, 0, 0},
    {"disc:", "disc:/", "Disc Drive", "DISC", true, false, false, 0, 0},
    {"mca:", "mca:/", "Memory Card A", "MCA", false, false, false, 0, 0},
    {"mcb:", "mcb:/", "Memory Card B", "MCB", false, false, false, 0, 0},
    {"keys:", "keys:/", "Console Keys", "KEYS", true, false, false, 0, 0},
};

bool g_is_vwii, g_is_dolphin, g_nand_full;
const char *g_write_err;
static bool nand_ready;

/* ---------------------------------------------------------------- paths */

/* What both HBCs mount (fail0verflow/hbc, Monsterray/hbc-reborn): libfat's FAT volume of the SD card,
 * the SD Gecko slots and the first USB drive (HBC Reborn: the first two), which is the drive's first FAT
 * partition. Neither reads exFAT, NTFS or ext. */
const char *vfs_hbc_problem(int dev, bool *soft)
{
    if (soft) *soft = false;
    if (dev < 0 || dev >= DEV_COUNT || dev == DEV_NAND || vfs_is_virtual(dev) || !g_devs[dev].mounted)
        return "the Homebrew Channel only loads apps from the SD card or a USB drive";
    const vfs_dev *d = &g_devs[dev];
    if (d->exfat) return "it is exFAT: the Homebrew Channel only loads apps from FAT32 (or FAT16)";
    if (d->ntfs) return "it is NTFS: the Homebrew Channel only loads apps from FAT32 (or FAT16)";
    if (d->ext) return "it is ext: the Homebrew Channel only loads apps from FAT32 (or FAT16)";
    if (dev >= DEV_USB0 && dev <= DEV_USB7) {
        if (strstr(d->note, "WFS") || strstr(d->note, "read-only")) return "the Homebrew Channel can't read this drive";
        if (d->extra_part) return "it isn't the drive's first partition: the Homebrew Channel only looks at that one";
        if (d->drive >= 2) return "the Homebrew Channel only looks at the first USB drive (HBC Reborn: the first two)";
        if (d->drive == 1) {
            if (soft) *soft = true;
            return "it's the second USB drive: only HBC Reborn looks there (the original HBC: first only)";
        }
    }
    return NULL;
}

bool vfs_dev_writable(int dev)
{
    if (dev != DEV_SD && dev != DEV_GCA && dev != DEV_GCB && (dev < DEV_USB0 || dev > DEV_USB7)) return false;
    const vfs_dev *d = &g_devs[dev];
    return d->mounted && !d->ext && !strstr(d->note, "WFS") && !strstr(d->note, "read-only");
}

int vfs_dev_of(const char *path)
{
    for (int i = 0; i < DEV_COUNT; i++)
        if (strncmp(path, g_devs[i].prefix, strlen(g_devs[i].prefix)) == 0) return i;
    return -1;
}

bool vfs_is_virtual(int dev)
{
    return arcfs_dev_pinned(dev) || dev == DEV_SEEPROM || dev == DEV_DISC || dev == DEV_MCA || dev == DEV_MCB ||
           dev == DEV_KEYS;
}

bool vfs_is_card(int dev)
{
    return dev == DEV_MCA || dev == DEV_MCB;
}

void vfs_shown_path(const char *path, char *out, size_t n)
{
    size_t k = 0;
    if (!n) return;
    for (const char *q = path; *q && k + 1 < n; q++)
        if (!(q[0] == '|' && q[1] == '/')) out[k++] = *q;
    out[k] = '\0';
}

bool vfs_is_archive(const char *path)
{
    return arcfs_is_path(path);
}

bool vfs_is_readonly(const char *path)
{
    if (arcfs_is_path(path)) return true;
    int d = vfs_dev_of(path);
    return d >= 0 && ((vfs_is_virtual(d) && !vfs_is_card(d)) || g_devs[d].ext);
}

/* "seeprom:/name" -> "name" ("" for the root) */
static const char *virt_name(const char *path)
{
    const char *s = strchr(path, '/');
    return s ? s + 1 : "";
}

const char *vfs_dev_root(int dev)
{
    return g_devs[dev].root;
}

bool vfs_is_root(const char *path)
{
    int d = vfs_dev_of(path);
    return d >= 0 && strcmp(path, vfs_dev_root(d)) == 0;
}

bool vfs_parent(const char *path, char *out, size_t outsz)
{
    int d = vfs_dev_of(path);
    if (d < 0 || vfs_is_root(path)) return false;
    snprintf(out, outsz, "%s", path);

    char *bar = strrchr(out, '|');
    if (bar) {
        char *rest = bar + 1;
        while (*rest == '/')
            rest++;
        if (!*rest) { /* top of an archive: back to the folder holding it */
            char tmp[VFS_PATH_MAX * 2];
            *bar = '\0';
            snprintf(tmp, sizeof(tmp), "%s", out);
            return vfs_parent(tmp, out, outsz);
        }
        char *sl = strrchr(rest, '/');
        if (sl && sl[1]) {
            *sl = '\0';
            return true;
        }
        if (sl) { /* trailing slash */
            *sl = '\0';
            sl = strrchr(rest, '/');
            if (sl) {
                *sl = '\0';
                return true;
            }
        }
        bar[1] = '/';
        bar[2] = '\0';
        return true;
    }

    char *slash = strrchr(out, '/');
    if (!slash) return false;
    if (slash == strchr(out, '/')) /* "sd:/name" -> "sd:/" */
        slash[1] = '\0';
    else
        *slash = '\0';
    return true;
}

const char *vfs_basename(const char *path)
{
    const char *s = strrchr(path, '/');
    return (s && s[1]) ? s + 1 : path;
}

bool vfs_join(char *out, size_t outsz, const char *dir, const char *name)
{
    size_t dl = strlen(dir);
    int n = snprintf(out, outsz, "%s%s%s", dir, (dl && dir[dl - 1] == '/') ? "" : "/", name);
    return n > 0 && (size_t)n < outsz;
}

bool vfs_is_within(const char *path, const char *dir)
{
    size_t dl = strlen(dir);
    while (dl > 1 && dir[dl - 1] == '/' && dir[dl - 2] != ':')
        dl--;
    if (strncasecmp(path, dir, dl) != 0) return false;
    return path[dl] == '\0' || path[dl] == '/' || dir[dl - 1] == '/';
}

/* "nand:/title" -> "/title" */
static const char *nand_path(const char *path)
{
    return path + 5;
}

/* ---------------------------------------------------------------- USB */

/* libogc's __io_usbstorage only exposes the first drive. To use every USB
 * port (and every LUN of card readers) each drive gets its own handle and
 * its own DISC_INTERFACE, which libfat then mounts as usb1: .. usb4: */

#define USB_CLASS_MASS_STORAGE 0x08
#define USB_IO_MAX_BYTES       (64 * 1024)

typedef struct {
    usbstorage_handle *h;
    u8 lun;
    u32 sector_size;
    u64 sectors;
    bool ok;
    bool hidden; /* USBHide / ustealth: boot signature 55 AB instead of 55 AA */
} usb_slot;

static usb_slot uslot[USB_SLOTS];
/* "USB Drive N", or which drive a further partition is on */
static char usb_dev_name[USB_SLOTS][32];
static usbstorage_handle uhandle[USB_SLOTS];
static int uhandles_open;
static bool usb_inited;

/* libogc's USB storage code carves one 16 KiB transfer buffer per opened drive out
 * of a private 18 KiB heap, so only the first drive can ever be opened (the
 * second fails with -22, IPC_ENOMEM). The Makefile wraps __lwp_heap_allocate /
 * __lwp_heap_free so that, while a drive is being opened, that buffer comes from
 * this pool of MEM2 blocks instead. */
#define USB_XFER_BUF 16384
static u8 *ubuf_pool[USB_SLOTS];
static bool ubuf_used[USB_SLOTS];
static bool ubuf_active;
void *__real___lwp_heap_allocate(heap_cntrl *heap, u32 size);
BOOL __real___lwp_heap_free(heap_cntrl *heap, void *ptr);

void *__wrap___lwp_heap_allocate(heap_cntrl *heap, u32 size)
{
    if (ubuf_active && size == USB_XFER_BUF) {
        for (int i = 0; i < USB_SLOTS; i++) {
            if (ubuf_used[i]) continue;
            if (!ubuf_pool[i]) {
                u32 hi = (u32)SYS_GetArena2Hi() & ~31u;
                u32 blk = hi - USB_XFER_BUF;
                if (blk < (u32)SYS_GetArena2Lo()) break;
                SYS_SetArena2Hi((void *)blk);
                ubuf_pool[i] = (u8 *)blk;
            }
            ubuf_used[i] = true;
            return ubuf_pool[i];
        }
    }
    return __real___lwp_heap_allocate(heap, size);
}

BOOL __wrap___lwp_heap_free(heap_cntrl *heap, void *ptr)
{
    for (int i = 0; i < USB_SLOTS; i++)
        if (ptr && ptr == ubuf_pool[i]) {
            ubuf_used[i] = false;
            return TRUE;
        }
    return __real___lwp_heap_free(heap, ptr);
}
static int usb_seen;      /* mass-storage devices IOS listed */
static char usb_diag[48]; /* why a device could not be used */
static u8 *usb_bounce;
static mutex_t usb_io_lock = LWP_MUTEX_NULL;

/* libogc retries a failed USB command but gives up at once on a timeout,
 * so each transfer gets two more tries. */
static s32 us_xfer(usb_slot *s, sec_t sector, u32 cnt, bool write)
{
    s32 r = -1;
    for (int t = 0; t < 3 && r < 0; t++) {
        if (t) usleep(100000);
        r = write ? USBStorage_Write(s->h, s->lun, sector, cnt, usb_bounce)
                  : USBStorage_Read(s->h, s->lun, sector, cnt, usb_bounce);
    }
    return r;
}

static bool us_rw(int i, sec_t sector, sec_t n, void *rbuf, const void *wbuf)
{
    usb_slot *s = &uslot[i];
    if (!s->ok || !s->sector_size) return false;
    u32 per = USB_IO_MAX_BYTES / s->sector_size;
    if (per == 0) per = 1;
    if (usb_io_lock != LWP_MUTEX_NULL) LWP_MutexLock(usb_io_lock);
    if (!usb_bounce) usb_bounce = memalign(32, USB_IO_MAX_BYTES);
    if (!usb_bounce) {
        if (usb_io_lock != LWP_MUTEX_NULL) LWP_MutexUnlock(usb_io_lock);
        return false;
    }

    u8 *rp = rbuf;
    const u8 *wp = wbuf;
    bool ok = true;
    while (n) {
        u32 cnt = n < per ? n : per;
        u32 bytes = cnt * s->sector_size;
        s32 r;
        if (rbuf) {
            r = us_xfer(s, sector, cnt, false);
            if (r < 0) {
                ok = false;
                break;
            }
            if (sector == 0 && s->hidden && usb_bounce[510] == 0x55 && usb_bounce[511] == 0xAB)
                usb_bounce[511] = 0xAA; /* show the MBR as if the drive were not hidden */
            memcpy(rp, usb_bounce, bytes);
            rp += bytes;
        } else {
            memcpy(usb_bounce, wp, bytes);
            if (sector == 0 && s->hidden && usb_bounce[510] == 0x55 && usb_bounce[511] == 0xAA)
                usb_bounce[511] = 0xAB; /* keep the drive hidden */
            r = us_xfer(s, sector, cnt, true);
            if (r < 0) {
                ok = false;
                break;
            }
            wp += bytes;
        }
        sector += cnt;
        n -= cnt;
    }
    if (usb_io_lock != LWP_MUTEX_NULL) LWP_MutexUnlock(usb_io_lock);
    return ok;
}

static readahead usb_ra;
static mutex_t usb_ra_lock = LWP_MUTEX_NULL;

static void usb_ra_init(void)
{
    if (usb_io_lock == LWP_MUTEX_NULL) LWP_MutexInit(&usb_io_lock, false);
    if (usb_ra_lock != LWP_MUTEX_NULL || LWP_MutexInit(&usb_ra_lock, false) != 0) return;
    usb_ra.buf = memalign(32, RA_SECTORS * 512); /* without it, reads are just not read ahead */
}

static void usb_ra_reset(void)
{
    if (!usb_ra.buf) return;
    LWP_MutexLock(usb_ra_lock);
    ra_reset(&usb_ra);
    LWP_MutexUnlock(usb_ra_lock);
}

static void usb_ra_drop(int i, sec_t sector, sec_t n)
{
    if (!usb_ra.buf) return;
    LWP_MutexLock(usb_ra_lock);
    ra_drop(&usb_ra, i, sector, n);
    LWP_MutexUnlock(usb_ra_lock);
}

static bool usb_ra_fetch(int i, uint64_t sector, uint32_t n, void *buf)
{
    return us_rw(i, (sec_t)sector, n, buf, NULL);
}

static bool us_read(int i, sec_t sector, sec_t n, void *buf)
{
    if (usb_ra.buf && uslot[i].ok && uslot[i].sector_size == 512) {
        LWP_MutexLock(usb_ra_lock);
        bool hit = ra_read(&usb_ra, i, sector, n, uslot[i].sectors, buf, usb_ra_fetch);
        LWP_MutexUnlock(usb_ra_lock);
        if (hit) return true;
    }
    return us_rw(i, sector, n, buf, NULL);
}

static bool us_write(int i, sec_t sector, sec_t n, const void *buf)
{
    usb_ra_drop(i, sector, n);
    bool ok = us_rw(i, sector, n, NULL, buf);
    usb_ra_drop(i, sector, n);
    return ok;
}

#define USB_IFACE(I)                                                                                                   \
    static bool us_startup_##I(DISC_INTERFACE *d)                                                                      \
    {                                                                                                                  \
        (void)d;                                                                                                       \
        return uslot[I].ok;                                                                                            \
    }                                                                                                                  \
    static bool us_inserted_##I(DISC_INTERFACE *d)                                                                     \
    {                                                                                                                  \
        (void)d;                                                                                                       \
        return uslot[I].ok;                                                                                            \
    }                                                                                                                  \
    static bool us_read_##I(DISC_INTERFACE *d, sec_t s, sec_t n, void *b)                                              \
    {                                                                                                                  \
        (void)d;                                                                                                       \
        return us_read(I, s, n, b);                                                                                    \
    }                                                                                                                  \
    static bool us_write_##I(DISC_INTERFACE *d, sec_t s, sec_t n, const void *b)                                       \
    {                                                                                                                  \
        (void)d;                                                                                                       \
        return us_write(I, s, n, b);                                                                                   \
    }                                                                                                                  \
    static bool us_erase_##I(DISC_INTERFACE *d, sec_t s, sec_t n)                                                      \
    {                                                                                                                  \
        (void)d;                                                                                                       \
        (void)s;                                                                                                       \
        (void)n;                                                                                                       \
        return false;                                                                                                  \
    }                                                                                                                  \
    static bool us_flush_##I(DISC_INTERFACE *d)                                                                        \
    {                                                                                                                  \
        (void)d;                                                                                                       \
        return true;                                                                                                   \
    }                                                                                                                  \
    static bool us_shutdown_##I(DISC_INTERFACE *d)                                                                     \
    {                                                                                                                  \
        (void)d;                                                                                                       \
        return true;                                                                                                   \
    }
// clang-format off
USB_IFACE(0)
USB_IFACE(1) USB_IFACE(2) USB_IFACE(3) USB_IFACE(4) USB_IFACE(5) USB_IFACE(6) USB_IFACE(7)
// clang-format on

#define USB_ENTRY(I)                                                                                                   \
    {DEVICE_TYPE_WII_USB, FEATURE_MEDIUM_CANREAD | FEATURE_MEDIUM_CANWRITE | FEATURE_WII_USB,                          \
     us_startup_##I,      us_inserted_##I,                                                                             \
     us_read_##I,         us_write_##I,                                                                                \
     us_erase_##I,        us_flush_##I,                                                                                \
     us_shutdown_##I}
    /* Not const: the drive's size and sector size are filled in when its slot is found (libdvm refuses a disc that
     * says 0 sectors, and sizes its buffers by bytesPerSector). */
    static DISC_INTERFACE usb_iface[USB_SLOTS] = {USB_ENTRY(0), USB_ENTRY(1), USB_ENTRY(2), USB_ENTRY(3),
                                                  USB_ENTRY(4), USB_ENTRY(5), USB_ENTRY(6), USB_ENTRY(7)};

static void usb_close_all(void)
{
    for (int i = 0; i < USB_SLOTS; i++) {
        /* unmounted by name in unmount_fat() */
        uslot[i].ok = false;
        g_devs[DEV_USB0 + i].mounted = false;
        g_devs[DEV_USB0 + i].always_show = false;
        g_devs[DEV_USB0 + i].maybe_wiiu = false;
        g_devs[DEV_USB0 + i].note[0] = '\0';
        g_devs[DEV_USB0 + i].exfat = false;
        g_devs[DEV_USB0 + i].ntfs = false;
        g_devs[DEV_USB0 + i].drive = i;
        g_devs[DEV_USB0 + i].extra_part = false;
        snprintf(usb_dev_name[i], sizeof(usb_dev_name[i]), "USB Drive %d", i + 1);
        g_devs[DEV_USB0 + i].name = usb_dev_name[i];
    }
    usb_seen = 0;
    usb_diag[0] = '\0';
    for (int i = 0; i < uhandles_open; i++)
        USBStorage_Close(&uhandle[i]);
    uhandles_open = 0;
}

/* USB devices IOS can list with the mass-storage filter that are something else: the Wii Speak and the
 * GameCube controller adapter (libwiiinput drives them). */
static bool not_storage(u16 vid, u16 pid)
{
    return vid == 0x057E && (pid == 0x0308 || pid == 0x0337);
}

/* Returns how many volumes (drive / LUN) were found. Devices behind a hub are
 * flattened by IOS, so they show up in the same device list; the hub itself is
 * not mass storage and is skipped by the class filter. */
static struct {
    usbstorage_handle *h;
    u8 lun;
} blank[USB_SLOTS];
static int blank_n;
u8 vfs_scsi_sense[3];
u32 vfs_scsi_got; /* bytes the last command's data phase moved */

int vfs_usb_blank_count(void)
{
    return blank_n;
}

/* One SCSI command over the drive's bulk-only transport (the way vfs_usb_dvd_pfi does it). data is 32-byte
 * aligned; in: device to host. On failure vfs_scsi_sense holds the key / ASC / ASCQ. */
static bool scsi_raw(usbstorage_handle *h, u8 lun, const u8 *cdb, u8 cl, void *data, u32 len, bool in)
{
    u8 *b = memalign(32, 32);
    if (!b) return false;
    memset(b, 0, 32);
    memcpy(b, "USBC", 4);
    u32 tag = ++h->tag;
    b[4] = tag;
    b[5] = tag >> 8;
    b[6] = tag >> 16;
    b[7] = tag >> 24;
    b[8] = len;
    b[9] = len >> 8;
    b[10] = len >> 16;
    b[11] = len >> 24;
    b[12] = in ? 0x80 : 0;
    b[13] = lun;
    b[14] = cl;
    memcpy(b + 15, cdb, cl);
    bool ok = false;
    vfs_scsi_got = 0;
    LWP_MutexLock(h->lock);
    if (USB_WriteBlkMsg(h->usb_fd, h->ep_out, 31, b) == 31) {
        ok = true;
        u8 ep = in ? h->ep_in : h->ep_out;
        for (u32 off = 0; off < len && ok;) {
            u32 n = len - off < 16384 ? len - off : 16384;
            s32 got = USB_WriteBlkMsg(h->usb_fd, ep, n, (u8 *)data + off);
            if (got > 0) vfs_scsi_got += got;
            if (got != (s32)n) {
                /* a short packet ends the data phase of a reply smaller than what was asked for (READ TOC,
                 * CD-TEXT): the status block says whether the command worked */
                if (!in || got < 0) {
                    ok = false;
                    USB_ClearHalt(h->usb_fd, ep);
                }
                break;
            }
            off += n;
        }
        memset(b, 0, 32);
        s32 r = USB_WriteBlkMsg(h->usb_fd, h->ep_in, 13, b);
        if (r != 13) {
            USB_ClearHalt(h->usb_fd, h->ep_in);
            r = USB_WriteBlkMsg(h->usb_fd, h->ep_in, 13, b);
        }
        ok = r == 13 && !memcmp(b, "USBS", 4) && !b[12] && ok;
    }
    LWP_MutexUnlock(h->lock);
    free(b);
    return ok;
}

static bool scsi_sensed(usbstorage_handle *h, u8 lun, const u8 *cdb, u8 cl, void *data, u32 len, bool in)
{
    bool ok = scsi_raw(h, lun, cdb, cl, data, len, in);
    if (!ok && cdb[0] != 0x03) { /* REQUEST SENSE */
        u8 rs[6] = {0x03, 0, 0, 0, 18, 0};
        u8 *sb = memalign(32, 32);
        u32 got = vfs_scsi_got;
        vfs_scsi_sense[0] = vfs_scsi_sense[1] = vfs_scsi_sense[2] = 0;
        if (sb && scsi_raw(h, lun, rs, 6, sb, 18, true)) {
            vfs_scsi_sense[0] = sb[2] & 15;
            vfs_scsi_sense[1] = sb[12];
            vfs_scsi_sense[2] = sb[13];
        }
        free(sb);
        vfs_scsi_got = got;
    }
    return ok;
}

bool vfs_usb_scsi(int bi, const u8 *cdb, u8 cl, void *data, u32 len, bool in)
{
    if (bi < 0 || bi >= blank_n) return false;
    return scsi_sensed(blank[bi].h, blank[bi].lun, cdb, cl, data, len, in);
}

bool vfs_usb_slot_scsi(int slot, const u8 *cdb, u8 cl, void *data, u32 len, bool in)
{
    if (slot < 0 || slot >= USB_SLOTS || !uslot[slot].ok || !uslot[slot].h) return false;
    return scsi_sensed(uslot[slot].h, uslot[slot].lun, cdb, cl, data, len, in);
}

u16 vfs_usb_profile(int slot)
{
    u8 *r = memalign(32, 32);
    if (!r) return 0;
    memset(r, 0, 32);
    static const u8 cfg[10] = {0x46, 0, 0, 0, 0, 0, 0, 0, 8, 0}; /* GET CONFIGURATION: the current profile */
    u16 p = vfs_usb_slot_scsi(slot, cfg, 10, r, 8, true) && vfs_scsi_got >= 8 ? r[6] << 8 | r[7] : 0;
    free(r);
    return p;
}

int vfs_usb_disc_kind(int slot)
{
    if (slot < 0 || slot >= USB_SLOTS || !uslot[slot].ok || uslot[slot].sector_size != 2048) return VFS_DISC_NONE;
    u8 *r = memalign(32, 32);
    if (!r) return VFS_DISC_NONE;
    memset(r, 0, 32);
    static const u8 toc[10] = {0x43, 0, 0, 0, 0, 0, 0, 0, 12, 0}; /* READ TOC: the header and the first track */
    int kind = VFS_DISC_NONE;
    if (vfs_usb_slot_scsi(slot, toc, 10, r, 12, true) && vfs_scsi_got >= 6 && r[3] >= r[2] && r[2] >= 1)
        kind = (r[5] & 0x04) ? VFS_DISC_DATA : VFS_DISC_AUDIO; /* the track's control field: data bit */
    free(r);
    return kind;
}

/* START STOP UNIT with LoEj on every USB optical drive: a slot-loading drive has no eject button. Volumes with a
 * 2048-byte sector, and the drives kept as "no media" (empty / blank; a card reader with no card also lands there and
 * ignores it). Returns how many took it. Remount afterwards: the volumes are gone. */
int vfs_usb_eject(void)
{
    static const u8 ej[6] = {0x1B, 0, 0, 0, 0x02, 0}; /* LoEj=1, Start=0 */
    usbstorage_handle *done_h[USB_SLOTS * 2];
    u8 done_l[USB_SLOTS * 2];
    int dn = 0, ok = 0;
    for (int i = 0; i < USB_SLOTS + blank_n; i++) {
        usbstorage_handle *h;
        u8 lun;
        if (i < USB_SLOTS) {
            if (!uslot[i].ok || !uslot[i].h || uslot[i].sector_size != 2048) continue;
            h = uslot[i].h;
            lun = uslot[i].lun;
        } else {
            h = blank[i - USB_SLOTS].h;
            lun = blank[i - USB_SLOTS].lun;
        }
        bool seen = false;
        for (int j = 0; j < dn; j++)
            seen |= done_h[j] == h && done_l[j] == lun;
        if (seen) continue;
        done_h[dn] = h;
        done_l[dn++] = lun;
        if (scsi_raw(h, lun, ej, 6, NULL, 0, false)) ok++;
    }
    return ok;
}

static int usb_scan_once(void)
{
    static usb_device_entry list[32];
    u8 cnt = 0;
    if (!usb_inited) {
        if (USBStorage_Initialize() < 0) return 0;
        usb_inited = true;
    }
    usb_ra_init();
    usb_ra_reset(); /* the slots may be other drives from here on */
    for (int i = 0; i < USB_SLOTS; i++)
        uslot[i].ok = false;
    for (int i = 0; i < uhandles_open; i++)
        USBStorage_Close(&uhandle[i]);
    uhandles_open = 0;
    blank_n = 0;
    usb_diag[0] = '\0';
    if (USB_GetDeviceList(list, 32, USB_CLASS_MASS_STORAGE, &cnt) < 0) return 0;
    usb_seen = cnt;

    int slot = 0;
    for (int d = 0; d < cnt && slot < USB_SLOTS && uhandles_open < USB_SLOTS; d++) {
        if (not_storage(list[d].vid, list[d].pid)) {
            usb_seen--;
            continue;
        }
        usbstorage_handle *h = &uhandle[uhandles_open];
        memset(h, 0, sizeof(*h));
        ubuf_active = true;
        s32 orr = USBStorage_Open(h, list[d].device_id, list[d].vid, list[d].pid);
        ubuf_active = false;
        if (orr == USBSTORAGE_ENOINTERFACE) { /* no bulk-only storage interface: not a drive at all */
            usb_seen--;
            continue;
        }
        if (orr < 0) {
            snprintf(usb_diag, sizeof(usb_diag), "%04X:%04X cannot be opened (%d)", list[d].vid, list[d].pid, (int)orr);
            continue;
        }

        int first = slot;
        bool kept = false;
        int luns = (int)h->max_lun; /* libogc already stores the LUN count */
        if (luns < 1) luns = 1;
        for (int l = 0; l < luns && slot < USB_SLOTS; l++) {
            u32 ss = 0;
            u64 ns = 0;
            s32 mr = USBStorage_MountLUN(h, l);
            /* A blank disc often makes a burner answer "not ready" or a capacity of nothing: keep it for the burner
             * code (burn.c checks the disc itself) rather than drop it. */
            if (mr < 0 || USBStorage_ReadCapacity(h, l, &ss, &ns) < 0 || ss == 0 || ns < 2) {
                if (mr < 0)
                    snprintf(usb_diag, sizeof(usb_diag), "%04X:%04X not ready (%d)", list[d].vid, list[d].pid, (int)mr);
                if (blank_n < USB_SLOTS) { /* a burner with a blank disc: kept for vfs_usb_scsi */
                    blank[blank_n].h = h;
                    blank[blank_n++].lun = l;
                    kept = true;
                }
                if (!usb_diag[0])
                    snprintf(usb_diag, sizeof(usb_diag), "%04X:%04X has no media", list[d].vid, list[d].pid);
                continue;
            }

            if (ns > UINT32_MAX) {
                if (!usb_diag[0])
                    snprintf(usb_diag, sizeof(usb_diag), "%04X:%04X is over 2 TiB (not supported)", list[d].vid,
                             list[d].pid);
                continue;
            }
            uslot[slot].h = h;
            uslot[slot].lun = l;
            uslot[slot].sector_size = ss;
            uslot[slot].sectors = ns;
            uslot[slot].ok = true;
            uslot[slot].hidden = false;
            /* libogc2 declares these const; usb_iface is this file's own non-const array */
            *(sec_t *)&usb_iface[slot].numberOfSectors = (sec_t)ns;
            *(uint32_t *)&usb_iface[slot].bytesPerSector = ss;
            if (ss >= 512 &&
                ss != 2048) { /* not for discs: an audio CD fails the read, after slow retries and resets */
                /* ustealth / USBHide marks a drive by changing the last MBR byte to 0xAB */
                u8 *mbr = memalign(32, ss);
                if (mbr) {
                    if (USBStorage_Read(h, l, 0, 1, mbr) >= 0 && mbr[510] == 0x55 && mbr[511] == 0xAB)
                        uslot[slot].hidden = true;
                    free(mbr);
                }
            }
            slot++;
        }

        if (slot == first && !kept)
            USBStorage_Close(h); /* nothing usable on it */
        else
            uhandles_open++;
    }

    return slot;
}

bool vfs_usb_raw_read(int slot, u64 off, void *buf, u32 len)
{
    if (slot < 0 || slot >= USB_SLOTS || !uslot[slot].ok) return false;

    u32 ss = uslot[slot].sector_size;
    if (!ss || ss > 32768) return false;
    static u8 *tmp;
    if (!tmp) tmp = malloc(32768);
    if (!tmp) return false;

    u8 *out = buf;
    while (len) {
        u64 sector = off / ss;
        u32 skew = (u32)(off % ss);
        u32 secs = (u32)(((u64)skew + len + ss - 1) / ss);
        if (secs > 32768 / ss) secs = 32768 / ss;
        if (sector + secs > uslot[slot].sectors) return false;
        if (!us_rw(slot, (sec_t)sector, secs, tmp, NULL)) return false;
        u32 n = secs * ss - skew;
        if (n > len) n = len;
        memcpy(out, tmp + skew, n);
        out += n;
        off += n;
        len -= n;
    }
    return true;
}

/* READ DVD STRUCTURE, format 0 (the physical format information, 2048 bytes), by hand over the drive's bulk-only
 * transport: libogc's raw command only reaches its first drive. pfi gets the 2048 bytes, layer 0 or 1. */
bool vfs_usb_dvd_pfi(int slot, int layer, u8 *pfi)
{
    if (slot < 0 || slot >= USB_SLOTS || !uslot[slot].ok || !uslot[slot].h) return false;
    usbstorage_handle *h = uslot[slot].h;
    u8 *b = memalign(32, 2048 + 32); /* [0..31] the CBW / CSW, [32..] the reply */
    if (!b) return false;
    memset(b, 0, 32);
    memcpy(b, "USBC", 4);
    u32 tag = ++h->tag; /* the wire is little-endian, the Wii big */
    b[4] = tag;
    b[5] = tag >> 8;
    b[6] = tag >> 16;
    b[7] = tag >> 24;
    b[8] = 0x04;
    b[9] = 0x08;  /* 0x0804 bytes back */
    b[12] = 0x80; /* device to host */
    b[13] = uslot[slot].lun;
    b[14] = 12;
    b[15] = 0xAD; /* READ DVD STRUCTURE */
    b[21] = layer;
    b[22] = 0x00; /* format: physical */
    b[23] = 0x08;
    b[24] = 0x04; /* allocation length */
    bool ok = false;
    LWP_MutexLock(h->lock);
    if (USB_WriteBlkMsg(h->usb_fd, h->ep_out, 31, b) == 31) {
        u8 *rep = memalign(32, 2052 + 28);
        if (rep && USB_WriteBlkMsg(h->usb_fd, h->ep_in, 2052, rep) == 2052) {
            memcpy(pfi, rep + 4, 2048);
            ok = true;
        } else {
            USB_ClearHalt(h->usb_fd, h->ep_in);
        }
        free(rep);
        memset(b, 0, 32);
        s32 r = USB_WriteBlkMsg(h->usb_fd, h->ep_in, 13, b);
        if (r != 13) {
            USB_ClearHalt(h->usb_fd, h->ep_in);
            r = USB_WriteBlkMsg(h->usb_fd, h->ep_in, 13, b);
        }
        ok = r == 13 && !memcmp(b, "USBS", 4) && !b[12] && ok;
    }
    LWP_MutexUnlock(h->lock);
    free(b);
    return ok;
}

u32 vfs_usb_sector_size(int slot)
{
    return slot >= 0 && slot < USB_SLOTS && uslot[slot].ok ? uslot[slot].sector_size : 0;
}

u64 vfs_usb_raw_size(int slot)
{
    if (slot < 0 || slot >= USB_SLOTS || !uslot[slot].ok) return 0;
    return (u64)uslot[slot].sectors * uslot[slot].sector_size;
}

/* How many mass-storage devices IOS currently lists (cheap: nothing is opened). */
static int usb_device_count(void)
{
    static usb_device_entry list[32];
    u8 cnt = 0;
    if (!usb_inited) {
        if (USBStorage_Initialize() < 0) return 0;
        usb_inited = true;
    }
    if (USB_GetDeviceList(list, 32, USB_CLASS_MASS_STORAGE, &cnt) < 0) return 0;
    int n = 0;
    for (int i = 0; i < cnt; i++)
        n += !not_storage(list[i].vid, list[i].pid);
    return n;
}

/* Drives behind a hub spin up and enumerate one after another, so first wait
 * until the device count stops changing, then open every drive exactly once
 * (IOS does not like a drive being closed and re-opened straight away). */
static bool is_fat_vbr(const u8 *s)
{
    return s[510] == 0x55 && s[511] == 0xAA && (!memcmp(s + 0x36, "FAT", 3) || !memcmp(s + 0x52, "FAT32", 5));
}

static u32 rd32le(const u8 *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24;
}

/* Finds the volume the way FatFs does: a boot sector at sector 0, or else the first
 * MBR or GPT basic data partition that holds a FAT or exFAT one. libdvm treats these
 * discs as 512-byte sectors, so this does too. */
static bool scan_exfat(const DISC_INTERFACE *io, u8 *buf)
{
    static const u8 gpt_basic_data[16] = {0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
                                          0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7};
    u32 start[128];
    int n = 0;
    if (!io->readSectors((DISC_INTERFACE *)io, 0, 1, buf)) return false;
    if (!memcmp(buf + 3, "EXFAT   ", 8)) return true;
    if (is_fat_vbr(buf)) return false;

    if (buf[0x1C2] == 0xEE) {
        if (!io->readSectors((DISC_INTERFACE *)io, 1, 1, buf) || memcmp(buf, "EFI PART", 8)) return false;
        u32 table = rd32le(buf + 72), count = rd32le(buf + 80);
        u32 per_sec = (io->bytesPerSector ? io->bytesPerSector : 512) / 128;
        if (!per_sec) per_sec = 1;
        for (u32 i = 0; i < count && i < 128; i++) {
            if (i % per_sec == 0 && !io->readSectors((DISC_INTERFACE *)io, table + i / per_sec, 1, buf)) break;
            const u8 *e = buf + (i % per_sec) * 128;
            if (!memcmp(e, gpt_basic_data, 16)) start[n++] = rd32le(e + 32);
        }
    } else {
        for (int i = 0; i < 4; i++)
            start[n++] = rd32le(buf + 0x1C6 + i * 16);
    }

    for (int i = 0; i < n; i++) {
        if (!start[i] || !io->readSectors((DISC_INTERFACE *)io, start[i], 1, buf)) continue;
        if (!memcmp(buf + 3, "EXFAT   ", 8)) return true;
        if (is_fat_vbr(buf)) return false;
    }

    return false;
}

/* A buffer for one sector of `io`, never less than `min`: a drive's sector can be 2048 or 4096 bytes (USB DVD
 * drives, 4K hard disks), and a read of "1 sector" fills all of it. */
static u8 *sector_buf(const DISC_INTERFACE *io, u32 min)
{
    return memalign(32, io->bytesPerSector > min ? io->bytesPerSector : min);
}

static bool disc_is_exfat(const DISC_INTERFACE *io)
{
    u8 *buf = sector_buf(io, 4096);
    bool exfat = buf && scan_exfat(io, buf);
    free(buf);
    return exfat;
}

/* Tried after FAT. NTFS-3G refuses a volume Windows left dirty or hibernated (Fast Startup) and
 * it's never forced, since resetting the journal can lose what Windows hadn't written yet. */
static void mount_ntfs(int dev, const char *name, const DISC_INTERFACE *io)
{
#ifdef HAVE_NTFS
    sec_t *parts = NULL;
    int n = ntfsFindPartitions((DISC_INTERFACE *)io, &parts);
    if (n > 0) {
        errno = 0;
        g_devs[dev].ntfs =
            ntfsMount(name, (DISC_INTERFACE *)io, parts[0], 8, 64, NTFS_DEFAULT | NTFS_SHOW_HIDDEN_FILES);
        g_devs[dev].mounted = g_devs[dev].ntfs;
        if (!g_devs[dev].ntfs)
            snprintf(g_devs[dev].note, sizeof(g_devs[dev].note), "%s",
                     errno == EDIRTY ? "NTFS: shut Windows down fully" : "NTFS: can't mount");
    }
    free(parts);
#else
    (void)dev;
    (void)name;
    (void)io;
#endif
}

#ifdef HAVE_EXT4
static bool ext_super(const DISC_INTERFACE *io, sec_t start, u8 *buf)
{
    return io->readSectors((DISC_INTERFACE *)io, start + 2, 1, buf) && buf[0x38] == 0x53 && buf[0x39] == 0xEF;
}

/* Like blkid: ext4 if it uses anything ext3 can't read, ext3 if it has a journal. */
static int ext_version(const u8 *sb)
{
    if ((rd32le(sb + 0x60) & ~0x16u) || (rd32le(sb + 0x64) & ~0x7u)) return 4;
    return rd32le(sb + 0x5C) & 0x4 ? 3 : 2;
}

/* The first sector of an ext2/3/4 volume: at sector 0, an MBR type 0x83 partition, or a GPT
 * "Linux filesystem" partition. Returns its version, or 0 if there is none. */
static int find_ext(const DISC_INTERFACE *io, sec_t *start)
{
    static const u8 gpt_linux[16] = {0xAF, 0x3D, 0xC6, 0x0F, 0x83, 0x84, 0x72, 0x47,
                                     0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4};
    u8 *buf = sector_buf(io, 512), *mbr = sector_buf(io, 512);
    bool found = false;

    if (!buf || !mbr || !io->readSectors((DISC_INTERFACE *)io, 0, 1, mbr)) goto done;
    if ((found = ext_super(io, 0, buf))) {
        *start = 0;
        goto done;
    }
    if (mbr[510] != 0x55 || mbr[511] != 0xAA) goto done;

    if (mbr[0x1C2] == 0xEE && io->readSectors((DISC_INTERFACE *)io, 1, 1, buf) && !memcmp(buf, "EFI PART", 8)) {
        u32 table = rd32le(buf + 72), count = rd32le(buf + 80);
        u32 per_sec = (io->bytesPerSector ? io->bytesPerSector : 512) / 128;
        if (!per_sec) per_sec = 1;
        for (u32 i = 0; i < count && i < 128 && !found; i++) {
            if (i % per_sec == 0 && !io->readSectors((DISC_INTERFACE *)io, table + i / per_sec, 1, mbr)) break;
            const u8 *e = mbr + (i % per_sec) * 128;
            if (!memcmp(e, gpt_linux, 16) && ext_super(io, rd32le(e + 32), buf)) {
                *start = rd32le(e + 32);
                found = true;
            }
        }
        goto done;
    }

    for (int i = 0; i < 4 && !found; i++) {
        sec_t s = rd32le(mbr + 0x1C6 + i * 16);
        if (mbr[0x1C2 + i * 16] == 0x83 && s && ext_super(io, s, buf)) {
            *start = s;
            found = true;
        }
    }
done:;

    int version = found ? ext_version(buf) : 0;
    free(buf);
    free(mbr);
    return version;
}
#endif

/* Read-only: the disc refuses writes and the driver mounts without journal replay. */
static void mount_ext(int dev, const char *name, const DISC_INTERFACE *io)
{
#ifdef HAVE_EXT4
    static bool registered;
    sec_t start;
    int version = find_ext(io, &start);
    if (!version) return;
    if (!registered) registered = dvmRegisterFsDriver(&g_ext2FsDriver);
    DvmDisc *disc = dvmDiscCreate(io);
    if (!disc) return;
    disc->features &= ~FEATURE_MEDIUM_CANWRITE;
    disc = dvmDiscCacheCreate(disc, 8, 64);
    if (dvmMountVolume(name, disc, start, "ext2")) {
        g_devs[dev].ext = version;
        g_devs[dev].mounted = true;
    } else {
        disc->vt->destroy(disc);
        snprintf(g_devs[dev].note, sizeof(g_devs[dev].note), "ext: can't mount");
    }
#else
    (void)dev;
    (void)name;
    (void)io;
#endif
}

static void mount_fat(int dev, const char *name, const DISC_INTERFACE *io)
{
    g_devs[dev].mounted = fatMountSimple(name, io);
    g_devs[dev].exfat = g_devs[dev].mounted && disc_is_exfat(io);
}

/* ---------------------------------------------------------------- more partitions */

/* libfat, libntfs and libdvm each mount one partition of a drive by default. Every other
 * FAT, exFAT or NTFS primary / GPT partition is mounted on a free usbN: name after the
 * drives. (Logical partitions inside an extended partition are not scanned.) */
enum { PK_FAT, PK_EXFAT, PK_NTFS };
#define MAX_PARTS 16

typedef struct {
    sec_t start;
    int kind;
} part_info;

static int part_kind(const DISC_INTERFACE *io, sec_t start, u8 *buf)
{
    if (!start || !io->readSectors((DISC_INTERFACE *)io, start, 1, buf)) return -1;
    if (!memcmp(buf + 3, "NTFS    ", 8)) return PK_NTFS;
    if (!memcmp(buf + 3, "EXFAT   ", 8)) return PK_EXFAT;
    if (is_fat_vbr(buf)) return PK_FAT;
    return -1;
}

static int list_parts(const DISC_INTERFACE *io, part_info *out, int max)
{
    static const u8 gpt_basic_data[16] = {0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
                                          0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7};
    u8 *buf = sector_buf(io, 512), *tab = sector_buf(io, 512);
    int n = 0;
    if (!buf || !tab || !io->readSectors((DISC_INTERFACE *)io, 0, 1, tab) || tab[510] != 0x55 || tab[511] != 0xAA)
        goto done;
    if (is_fat_vbr(tab) || !memcmp(tab + 3, "NTFS    ", 8) || !memcmp(tab + 3, "EXFAT   ", 8))
        goto done; /* no partition table: one volume */

    if (tab[0x1C2] == 0xEE) {
        if (!io->readSectors((DISC_INTERFACE *)io, 1, 1, buf) || memcmp(buf, "EFI PART", 8)) goto done;
        u32 table = rd32le(buf + 72), count = rd32le(buf + 80);
        u32 per_sec = (io->bytesPerSector ? io->bytesPerSector : 512) / 128;
        if (!per_sec) per_sec = 1;

        for (u32 i = 0; i < count && i < 128 && n < max; i++) {
            if (i % per_sec == 0 && !io->readSectors((DISC_INTERFACE *)io, table + i / per_sec, 1, tab)) break;
            const u8 *e = tab + (i % per_sec) * 128;
            if (memcmp(e, gpt_basic_data, 16)) continue;
            sec_t start = rd32le(e + 32);
            int kind = part_kind(io, start, buf);
            if (kind >= 0) {
                out[n].start = start;
                out[n++].kind = kind;
            }
        }
    } else {
        for (int i = 0; i < 4 && n < max; i++) {
            u8 type = tab[0x1BE + i * 16 + 4];
            if (!type || type == 0x05 || type == 0x0F || type == 0x85) continue;
            sec_t start = rd32le(tab + 0x1C6 + i * 16);
            int kind = part_kind(io, start, buf);
            if (kind >= 0) {
                out[n].start = start;
                out[n++].kind = kind;
            }
        }
    }

done:
    free(buf);
    free(tab);
    return n;
}

static bool mount_extra(int dev, const char *name, const DISC_INTERFACE *io, const part_info *pi)
{
    vfs_dev *d = &g_devs[dev];
    if (pi->kind == PK_NTFS) {
#ifdef HAVE_NTFS
        d->ntfs = ntfsMount(name, (DISC_INTERFACE *)io, pi->start, 8, 64, NTFS_DEFAULT | NTFS_SHOW_HIDDEN_FILES);
        d->mounted = d->ntfs;
#endif
    } else {
        d->mounted = fatMount(name, io, pi->start, 4, 64);
        d->exfat = d->mounted && pi->kind == PK_EXFAT;
    }
    return d->mounted;
}

/* Called once the first volume of every drive is mounted. */
static void mount_usb_extras(void)
{
    for (int i = 0; i < USB_SLOTS; i++) {
        vfs_dev *main = &g_devs[DEV_USB0 + i];
        if (!uslot[i].ok || !main->mounted || main->ext || strstr(main->note, "WFS")) continue;
        if (uslot[i].sector_size == 2048 && arcfs_dev_pinned(DEV_USB0 + i)) continue; /* a disc: no partitions */
        part_info parts[MAX_PARTS];
        int n = list_parts(&usb_iface[i], parts, MAX_PARTS);
        bool main_ntfs = main->ntfs, skipped = false;
        for (int p = 0; p < n; p++) {
            /* the first partition of the main volume's kind is the one already mounted */
            if (!skipped && (parts[p].kind == PK_NTFS) == main_ntfs) {
                skipped = true;
                continue;
            }

            int k = -1;
            for (int j = i + 1; j < USB_SLOTS; j++) {
                vfs_dev *c = &g_devs[DEV_USB0 + j];
                if (!uslot[j].ok && !c->mounted && !c->always_show && !c->note[0]) {
                    k = j;
                    break;
                }
            }
            if (k < 0) return;

            char name[8];
            snprintf(name, sizeof(name), "usb%d", k + 1);
            if (!mount_extra(DEV_USB0 + k, name, &usb_iface[i], &parts[p])) continue;
            vfs_dev *d = &g_devs[DEV_USB0 + k];
            d->drive = i;
            d->extra_part = true;
            snprintf(usb_dev_name[k], sizeof(usb_dev_name[k]), "USB Drive %d, part. %d", i + 1, p + 1);
            d->name = usb_dev_name[k];
            snprintf(d->note, sizeof(d->note), "another partition of usb%d:/", i + 1);
        }
    }
}

/* Sleeps in slices so a press of 1 or 2 on the splash is seen within 20 ms (#31). */
static void nap_ms(int ms)
{
    for (; ms > 0; ms -= 20) {
        usleep(20000);
        ui_tip_keys();
    }
}

static void mount_usb(int tries)
{
    int last = -1, stable = 0;
    for (int i = 0; i < tries; i++) {
        int n = usb_device_count();
        stable = (n == last) ? stable + 1 : 0;
        last = n;
        /* a drive is in and the count held; or none, three times running (not the full wait) */
        if (stable >= (n > 0 ? 1 : 2)) break;
        nap_ms(400);
    }

    if (last > 0)
        for (int attempt = 0; attempt < 3; attempt++) {
            if (usb_scan_once() > 0) break;
            nap_ms(500);
        }

    for (int i = 0; i < USB_SLOTS; i++) {
        g_devs[DEV_USB0 + i].drive = i;
        g_devs[DEV_USB0 + i].extra_part = false;
        if (!uslot[i].ok) continue;
        char name[8];
        snprintf(name, sizeof(name), "usb%d", i + 1);
        /* A disc goes to the disc readers first. An audio CD has no sectors the file system drivers can read, so it
         * never reaches them. */
        int disc = vfs_usb_disc_kind(i);
        bool pinned = disc != VFS_DISC_NONE && arcfs_mount_wfs(DEV_USB0 + i, i);
        if (!pinned && disc != VFS_DISC_AUDIO) {
            mount_fat(DEV_USB0 + i, name, &usb_iface[i]);
            if (!g_devs[DEV_USB0 + i].mounted) mount_ntfs(DEV_USB0 + i, name, &usb_iface[i]);
            if (!g_devs[DEV_USB0 + i].mounted && !g_devs[DEV_USB0 + i].note[0])
                mount_ext(DEV_USB0 + i, name, &usb_iface[i]);
        }
        if (!pinned && disc == VFS_DISC_AUDIO) {
            g_devs[DEV_USB0 + i].always_show = true;
            snprintf(g_devs[DEV_USB0 + i].note, sizeof(g_devs[0].note), "audio CD: can't read its tracks");
        } else if (g_devs[DEV_USB0 + i].note[0] && !g_devs[DEV_USB0 + i].mounted) {
            /* NTFS that refused to mount: its note says why */
            g_devs[DEV_USB0 + i].always_show = true;
        } else if (!g_devs[DEV_USB0 + i].mounted && (pinned || arcfs_mount_wfs(DEV_USB0 + i, i))) {
            /* a Wii U formatted drive: shown read-only through the WFS reader */
            g_devs[DEV_USB0 + i].mounted = true;
            if (!strcmp(arcfs_pin_kind(DEV_USB0 + i), "WBFS"))
                snprintf(g_devs[DEV_USB0 + i].note, sizeof(g_devs[0].note), "old WBFS format  read-only");
            else if (!strcmp(arcfs_pin_kind(DEV_USB0 + i), "WFS"))
                snprintf(g_devs[DEV_USB0 + i].note, sizeof(g_devs[0].note), "Wii U WFS volume  read-only");
            else
                snprintf(g_devs[DEV_USB0 + i].note, sizeof(g_devs[0].note), "%.20s  read-only",
                         arcfs_pin_kind(DEV_USB0 + i));
        } else if (g_devs[DEV_USB0 + i].mounted && uslot[i].hidden) {
            snprintf(g_devs[DEV_USB0 + i].note, sizeof(g_devs[0].note), "hidden by ustealth  read / write");
        } else if (!g_devs[DEV_USB0 + i].mounted) {
            /* IOS found it but libfat cannot: exFAT / NTFS / unknown partitioning */
            g_devs[DEV_USB0 + i].always_show = true;
            g_devs[DEV_USB0 + i].maybe_wiiu = true;
            snprintf(g_devs[DEV_USB0 + i].note, sizeof(g_devs[0].note), "unreadable - A for help");
        }
    }

    /* Devices that were listed but never became a volume: say so instead of hiding them. */
    int used = 0;
    for (int i = 0; i < USB_SLOTS; i++)
        if (uslot[i].ok) used = i + 1;
    if (usb_seen > 0 && used < USB_SLOTS) {
        int vols = 0;
        for (int i = 0; i < USB_SLOTS; i++)
            vols += uslot[i].ok;
        if (usb_diag[0] || vols == 0) {
            vfs_dev *d = &g_devs[DEV_USB0 + used];
            d->always_show = true;
            snprintf(d->note, sizeof(d->note), "%s", usb_diag[0] ? usb_diag : "device found but unreadable");
        }
    }
    mount_usb_extras();
}

/* ---------------------------------------------------------------- mounting */

/* An aging SD card fails some reads that work when asked again (a tester's old card stopped a big
 * copy at a different byte each time), and libogc's driver doesn't ask again. */
static bool sd_read(DISC_INTERFACE *d, sec_t sector, sec_t n, void *buf)
{
    (void)d; /* the copy made in mount_sd(); the card is __io_wiisd itself */
    for (int i = 0; i < 3; i++) {
        if (i) usleep(10000);
        if (__io_wiisd.readSectors(&__io_wiisd, sector, n, buf)) return true;
    }
    return false;
}

static void mount_sd(void)
{
    static DISC_INTERFACE sd_iface;
    g_devs[DEV_SD].note[0] = '\0'; /* last card's problem, as mount_gecko does */
    /* libogc2 fills in the card's size on startup: start it before copying, or the copy says 0 sectors */
    __io_wiisd.startup(&__io_wiisd);
    memcpy(&sd_iface, &__io_wiisd, sizeof(sd_iface));
    /* libogc2 declares the callbacks const; sd_iface is this file's own non-const copy */
    *(FN_MEDIUM_READSECTORS *)&sd_iface.readSectors = sd_read;
    mount_fat(DEV_SD, "sd", &sd_iface);
    if (!g_devs[DEV_SD].mounted) mount_ntfs(DEV_SD, "sd", &sd_iface);
    if (!g_devs[DEV_SD].mounted && !g_devs[DEV_SD].note[0]) mount_ext(DEV_SD, "sd", &sd_iface);
    if (!g_devs[DEV_SD].mounted && !g_devs[DEV_SD].note[0] && setting_is_mini())
        snprintf(g_devs[DEV_SD].note, sizeof(g_devs[DEV_SD].note), "the Wii mini has no SD card slot");
}

static void mount_gecko(void)
{
    /* The Wii U has no GameCube memory card slots to probe. */
    if (g_is_vwii) return;
    mount_fat(DEV_GCA, "gca", &__io_gcsda);
    mount_fat(DEV_GCB, "gcb", &__io_gcsdb);
    /* an SD Gecko whose card libfat can't read: list it with why, not leave it out */
    const DISC_INTERFACE *io[2] = {&__io_gcsda, &__io_gcsdb};
    for (int i = 0; i < 2; i++) {
        vfs_dev *d = &g_devs[DEV_GCA + i];
        d->note[0] = '\0';
        d->always_show = false;
        if (!d->mounted && io[i]->isInserted(io[i])) {
            d->always_show = true;
            snprintf(d->note, sizeof(d->note), "SD Gecko: card not readable (FAT32?)");
        }
    }
}

static void unmount_one(int dev, const char *name)
{
#ifdef HAVE_EXT4
    if (g_devs[dev].ext) {
        dvmUnmountVolume(name);
        g_devs[dev].ext = 0;
        return;
    }
#endif
#ifdef HAVE_NTFS
    if (g_devs[dev].ntfs) {
        ntfsUnmount(name, true);
        g_devs[dev].ntfs = false;
        return;
    }
#endif
    fatUnmount(name);
}

static void unmount_fat(void)
{
    unmount_one(DEV_SD, "sd");
    fatUnmount("gca");
    fatUnmount("gcb");
    for (int i = 0; i < USB_SLOTS; i++) {
        char name[8];
        snprintf(name, sizeof(name), "usb%d", i + 1);
        unmount_one(DEV_USB0 + i, name);
    }
    for (int i = 0; i < DEV_NAND; i++)
        g_devs[i].mounted = false;
}

static void nand_stats(void)
{
    static u32 stats[8] __attribute__((aligned(32)));
    memset(stats, 0, sizeof(stats));
    vfs_dev *d = &g_devs[DEV_NAND];
    d->space_known = false;
    if (!nand_ready || ISFS_GetStats(stats) < 0) return;
    /* cluster_size, free, used, bad, reserved clusters ... */
    u64 cs = stats[0];
    d->free = cs * stats[1];
    d->total = cs * (stats[1] + stats[2] + stats[3] + stats[4]);
    if (d->total == 0) d->total = cs * (stats[1] + stats[2]);
    d->space_known = d->total > 0;
}

void vfs_update_space(int dev)
{
    vfs_dev *d = &g_devs[dev];
    if (dev == DEV_NAND) {
        nand_stats();
        return;
    }
    if (dev == DEV_MCA || dev == DEV_MCB) return; /* the memory card module fills in its own space */
    d->space_known = false;
    if (vfs_is_virtual(dev)) return;
    if (!d->mounted) return;
    struct statvfs sv;
    if (statvfs(d->root, &sv) == 0) {
        u64 fr = sv.f_frsize ? sv.f_frsize : sv.f_bsize;
        d->total = (u64)sv.f_blocks * fr;
        d->free = (u64)sv.f_bfree * fr;
        d->space_known = true;
    }
}

void vfs_init(void)
{
    nand_ready = ISFS_Initialize() >= 0;
    g_devs[DEV_NAND].mounted = nand_ready;
    mount_sd();
    mount_gecko();
    mount_usb(8);
    virt_refresh(DEV_SEEPROM);
    virt_disc_peek();
    virt_refresh(DEV_MCA);
    virt_refresh(DEV_MCB);
    virt_refresh(DEV_KEYS);
    for (int i = 0; i < DEV_COUNT; i++)
        vfs_update_space(i);
}

void vfs_unmount_all(void)
{
    arcfs_unpin_all();
    unmount_fat();
}

const char *vfs_foreign_fs(int dev)
{
    if (dev != DEV_SD && (dev < DEV_USB0 || dev >= DEV_USB0 + USB_SLOTS)) return NULL;
    vfs_dev *d = &g_devs[dev];
    if (dev != DEV_SD && (d->extra_part || !uslot[dev - DEV_USB0].ok || uslot[dev - DEV_USB0].sector_size == 2048))
        return NULL; /* a further partition, nothing there, or a CD / DVD drive */
    if (d->exfat) return "exFAT";
    if (d->ntfs) return "NTFS";
    if (d->ext) return d->ext == 4 ? "ext4" : d->ext == 3 ? "ext3" : "ext2";
    if (d->mounted && arcfs_dev_pinned(dev)) return arcfs_pin_kind(dev);
    if (d->mounted) return NULL; /* FAT: the Homebrew Channel reads it */
    if (dev == DEV_SD) return __io_wiisd.isInserted(&__io_wiisd) ? "unreadable" : NULL;
    return "unreadable";
}

bool vfs_drive_io(int dev, const DISC_INTERFACE **io, u64 *sectors, u32 *ss)
{
    if (dev == DEV_SD) {
        if (!__io_wiisd.startup(&__io_wiisd) || !__io_wiisd.isInserted(&__io_wiisd)) return false;
        *io = &__io_wiisd;
        *sectors = __io_wiisd.numberOfSectors;
        *ss = __io_wiisd.bytesPerSector ? __io_wiisd.bytesPerSector : 512;
        return *sectors > 0;
    }
    int s = dev - DEV_USB0;
    if (s < 0 || s >= USB_SLOTS || !uslot[s].ok) return false;
    *io = &usb_iface[s];
    *sectors = uslot[s].sectors;
    *ss = uslot[s].sector_size;
    return true;
}

void vfs_remount(void)
{
    arcfs_unpin_all();
    unmount_fat();
    usb_close_all();
    __io_wiisd.shutdown(&__io_wiisd);
    mount_sd();
    mount_gecko();
    mount_usb(4);
    g_devs[DEV_NAND].mounted = nand_ready;
    virt_refresh(DEV_SEEPROM);
    virt_disc_peek();
    virt_refresh(DEV_MCA);
    virt_refresh(DEV_MCB);
    virt_refresh(DEV_KEYS);
    for (int i = 0; i < DEV_COUNT; i++)
        vfs_update_space(i);
}

void vfs_shutdown(void)
{
    arcfs_unpin_all();
    unmount_fat();
    usb_close_all();
    __io_wiisd.shutdown(&__io_wiisd);
    virt_shutdown();
    if (usb_inited) USBStorage_Deinitialize();
    if (nand_ready) ISFS_Deinitialize();
    nand_ready = false;
}

/* ---------------------------------------------------------------- listing */

static int entry_cmp(const void *a, const void *b)
{
    const vfs_entry *x = a, *y = b;
    if (x->is_dir != y->is_dir) return x->is_dir ? -1 : 1;
    return strcasecmp(x->name, y->name);
}

static bool nand_is_dir(const char *path)
{
    u32 n = 0;
    return ISFS_ReadDir(path, NULL, &n) >= 0;
}

static bool nand_file_size(const char *path, u64 *size)
{
    static fstats st __attribute__((aligned(32)));
    s32 fd = ISFS_Open(path, ISFS_OPEN_READ);
    if (fd < 0) return false;
    bool ok = ISFS_GetFileStats(fd, &st) >= 0;
    if (ok) *size = st.file_length;
    ISFS_Close(fd);
    return ok;
}

bool vfs_list(const char *path, vfs_entry **out, int *count)
{
    *out = NULL;
    *count = 0;
    int dev = vfs_dev_of(path);
    if (dev < 0 || !g_devs[dev].mounted) return false;

    if (arcfs_is_path(path)) {
        if (!arcfs_list(path, out, count)) return false;
        if (*count > 1) qsort(*out, *count, sizeof(vfs_entry), entry_cmp);
        return true;
    }
    if (vfs_is_virtual(dev)) return virt_list(dev, virt_name(path), out, count);

    int cap = 0, n = 0;
    vfs_entry *list = NULL;

    if (dev == DEV_NAND) {
        const char *np = nand_path(path);
        u32 num = 0;
        if (ISFS_ReadDir(np, NULL, &num) < 0) return false;
        if (num) {
            char *buf = memalign(32, num * 13 + 32);
            if (!buf) return false;
            memset(buf, 0, num * 13 + 32);
            u32 got = num;
            if (ISFS_ReadDir(np, buf, &got) < 0) {
                free(buf);
                return false;
            }

            list = calloc(got ? got : 1, sizeof(vfs_entry));
            if (!list) {
                free(buf);
                return false;
            }
            const char *p = buf;
            for (u32 i = 0; i < got; i++) {
                size_t l = strlen(p);
                if (l) {
                    vfs_entry *e = &list[n++];
                    snprintf(e->name, sizeof(e->name), "%s", p);
                    char child[VFS_PATH_MAX];
                    vfs_join(child, sizeof(child), np, p);
                    e->is_dir = nand_is_dir(child);
                    if (!e->is_dir && !nand_file_size(child, &e->size)) e->size = 0;
                }
                p += l + 1;
            }

            free(buf);
        }
    } else {
        DIR *dir = opendir(path);
        if (!dir) return false;
        struct dirent *de;

        while ((de = readdir(dir)) != NULL) {
            ui_busy_tick(); /* a big folder says "Loading..." */
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            if (n == cap) {
                cap = cap ? cap * 2 : 64;
                vfs_entry *nl = realloc(list, cap * sizeof(vfs_entry));
                if (!nl) {
                    free(list);
                    closedir(dir);
                    return false;
                }
                list = nl;
            }

            vfs_entry *e = &list[n];
            memset(e, 0, sizeof(*e));
            snprintf(e->name, sizeof(e->name), "%s", de->d_name);
            char child[VFS_PATH_MAX];
            struct stat st;
            if (vfs_join(child, sizeof(child), path, de->d_name) && stat(child, &st) == 0) {
                e->is_dir = S_ISDIR(st.st_mode);
                e->size = e->is_dir ? 0 : (u64)st.st_size;
                e->mtime = st.st_mtime;
            }
            n++;
        }

        closedir(dir);
    }

    if (n > 1) qsort(list, n, sizeof(vfs_entry), entry_cmp);
    *out = list;
    *count = n;
    return true;
}

/* Files the operating systems drop on FAT volumes: not worth showing. */
bool vfs_is_hidden_name(const char *name)
{
    static const char *const junk[] = {
        "thumbs.db", "desktop.ini",     ".ds_store",  "system volume information", "$recycle.bin",
        ".trashes",  ".spotlight-v100", ".fseventsd", ".temporaryitems",           ".apdisk",
        "__macosx",  "ehthumbs.db",     "found.000",
    };
    if (name[0] == '.') /* dotfiles: .DS_Store, ._*, .Trashes, ... */
        return true;
    for (size_t i = 0; i < sizeof(junk) / sizeof(junk[0]); i++)
        if (!strcasecmp(name, junk[i])) return true;
    return false;
}

bool vfs_list_visible(const char *path, vfs_entry **out, int *count)
{
    if (!vfs_list(path, out, count)) return false;
    int dev = vfs_dev_of(path);
    if (dev < 0 || dev >= DEV_NAND || arcfs_is_path(path)) /* only FAT drives carry this junk */
        return true;
    int k = 0;
    for (int i = 0; i < *count; i++)
        if (!vfs_is_hidden_name((*out)[i].name)) (*out)[k++] = (*out)[i];
    *count = k;
    return true;
}

bool vfs_stat(const char *path, bool *is_dir, u64 *size)
{
    int dev = vfs_dev_of(path);
    if (dev < 0 || !g_devs[dev].mounted) return false;
    if (vfs_is_root(path)) {
        if (is_dir) *is_dir = true;
        if (size) *size = 0;
        return true;
    }

    if (arcfs_is_path(path)) return arcfs_stat(path, is_dir, size);
    if (vfs_is_virtual(dev)) {
        return virt_stat(dev, virt_name(path), is_dir, size);
    }

    if (dev == DEV_NAND) {
        const char *np = nand_path(path);
        if (nand_is_dir(np)) {
            if (is_dir) *is_dir = true;
            if (size) *size = 0;
            return true;
        }
        u64 sz = 0;
        if (!nand_file_size(np, &sz)) return false;
        if (is_dir) *is_dir = false;
        if (size) *size = sz;
        return true;
    }

    struct stat st;
    if (stat(path, &st) != 0) return false;
    if (is_dir) *is_dir = S_ISDIR(st.st_mode);
    if (size) *size = S_ISDIR(st.st_mode) ? 0 : (u64)st.st_size;
    return true;
}

bool vfs_mtime(const char *path, time_t *t)
{
    int dev = vfs_dev_of(path);
    if (dev < 0 || !g_devs[dev].mounted || dev == DEV_NAND || vfs_is_virtual(dev) || arcfs_is_path(path)) return false;
    struct stat st;
    if (stat(path, &st) != 0 || st.st_mtime <= 0) return false;
    *t = st.st_mtime;
    return true;
}

bool vfs_exists(const char *path)
{
    return vfs_stat(path, NULL, NULL);
}

/* ---------------------------------------------------------------- modify */

bool vfs_mkdir(const char *path)
{
    int dev = vfs_dev_of(path);
    if (dev < 0 || vfs_is_virtual(dev) || arcfs_is_path(path)) return false;
    arcfs_flush();
    if (dev == DEV_NAND) return ISFS_CreateDir(nand_path(path), 0, 3, 3, 3) >= 0;
    return mkdir(path, 0777) == 0;
}

bool vfs_remove(const char *path, bool is_dir)
{
    int dev = vfs_dev_of(path);
    if (arcfs_is_path(path)) return false;
    if (vfs_is_card(dev)) return !is_dir && mcard_delete(dev, virt_name(path));
    if (dev < 0 || vfs_is_virtual(dev)) return false;
    arcfs_flush();
    if (dev == DEV_NAND) return ISFS_Delete(nand_path(path)) >= 0;
    if (is_dir ? rmdir(path) == 0 : unlink(path) == 0) return true;
    /* FAT refuses to delete a read-only entry: drop the flag and try again */
    int attr = FAT_getAttr(path);
    if (attr < 0 || !(attr & ATTR_READONLY)) return false;
    if (FAT_setAttr(path, attr & ~ATTR_READONLY) < 0) return false;
    if (is_dir ? rmdir(path) == 0 : unlink(path) == 0) return true;
    FAT_setAttr(path, attr);
    return false;
}

bool vfs_rename(const char *from, const char *to)
{
    int a = vfs_dev_of(from), b = vfs_dev_of(to);
    if (a < 0 || a != b || vfs_is_virtual(a) || arcfs_is_path(from) || arcfs_is_path(to)) return false;
    arcfs_flush();
    if (a == DEV_NAND) return ISFS_Rename(nand_path(from), nand_path(to)) >= 0;
    return rename(from, to) == 0;
}

void vfs_clone_attrs(const char *from, const char *to)
{
    if (vfs_dev_of(from) != DEV_NAND || vfs_dev_of(to) != DEV_NAND) return;
    u32 owner;
    u16 group;
    u8 attr, op, gp, ot;
    if (ISFS_GetAttr(nand_path(from), &owner, &group, &attr, &op, &gp, &ot) >= 0)
        ISFS_SetAttr(nand_path(to), owner, group, attr, op, gp, ot);
}

/* ---------------------------------------------------------------- files */

bool vfs_open_read(vfs_file *f, const char *path)
{
    memset(f, 0, sizeof(*f));
    f->dev = vfs_dev_of(path);
    f->fd = -1;
    if (f->dev < 0) return false;
    if (arcfs_is_path(path)) return arcfs_open(f, path);
    if (vfs_is_virtual(f->dev)) return virt_open(f, f->dev, virt_name(path));
    if (f->dev == DEV_NAND) {
        f->fd = ISFS_Open(nand_path(path), ISFS_OPEN_READ);
        if (f->fd < 0) return false;
        fstats st __attribute__((aligned(32)));
        f->size = ISFS_GetFileStats(f->fd, &st) >= 0 ? st.file_length : 0;
        return true;
    }
    f->fp = fopen(path, "rb");
    if (!f->fp) return false;
    /* off_t is 64 bits here, long only 32: ftell / fseek fail past 2 GiB (a disc image's end) */
    off_t end = fseeko(f->fp, 0, SEEK_END) == 0 ? ftello(f->fp) : -1;
    fseeko(f->fp, 0, SEEK_SET);
    if (end < 0) {
        fclose(f->fp);
        f->fp = NULL;
        return false;
    }
    f->size = (u64)end;
    return true;
}

bool vfs_open_write(vfs_file *f, const char *path)
{
    memset(f, 0, sizeof(*f));
    f->dev = vfs_dev_of(path);
    f->fd = -1;
    g_write_err = NULL;
    if (arcfs_is_path(path)) return false;
    if (vfs_is_card(f->dev)) return mcard_open_write(f, f->dev);
    if (f->dev < 0 || vfs_is_virtual(f->dev)) return false;
    arcfs_flush();
    if (f->dev == DEV_NAND) {
        const char *np = nand_path(path);
        ISFS_Delete(np); /* replace semantics; failure is fine if absent */
        if (ISFS_CreateFile(np, 0, 3, 3, 3) < 0) return false;
        f->fd = ISFS_Open(np, ISFS_OPEN_RW);
        return f->fd >= 0;
    }
    f->fp = fopen(path, "wb");
    return f->fp != NULL;
}

/* newlib's stdio refills 1 KiB at a time; unbuffered, a 128 KiB chunk reaches FAT in one call. */
void vfs_unbuffered(vfs_file *f)
{
    if (f->fp) setvbuf(f->fp, NULL, _IONBF, 0);
}

s32 vfs_read(vfs_file *f, void *buf, u32 len)
{
    ui_busy_tick();
    if (f->arc) return arcfs_read(f, buf, len);
    if (vfs_is_virtual(f->dev)) return virt_read(f, buf, len);
    if (f->dev == DEV_NAND) return ISFS_Read(f->fd, buf, len);
    size_t n = fread(buf, 1, len, f->fp);
    /* A short read can carry the error; failing now keeps errno from the read that failed. The
     * error flag is cleared, as stdio would otherwise fail every later read too, even after a seek:
     * a looping stream would go silent after one bad read near the end of the file. */
    if (ferror(f->fp)) {
        clearerr(f->fp);
        return -1;
    }
    return (s32)n;
}

s32 vfs_write(vfs_file *f, const void *buf, u32 len)
{
    if (f->arc) return -1;
    if (vfs_is_card(f->dev)) return mcard_write(f, buf, len);
    if (vfs_is_virtual(f->dev)) return -1;
    if (f->dev == DEV_NAND) return ISFS_Write(f->fd, buf, len);
    size_t n = fwrite(buf, 1, len, f->fp);
    return (n == len) ? (s32)n : -1;
}

bool vfs_seek(vfs_file *f, u64 off)
{
    if (f->arc) return arcfs_seek(f, off);
    if (vfs_is_virtual(f->dev)) return virt_seek(f, off);
    if (f->dev == DEV_NAND) return off <= 0x7FFFFFFFULL && ISFS_Seek(f->fd, (s32)off, 0) >= 0;
    clearerr(f->fp);
    return fseeko(f->fp, (off_t)off, SEEK_SET) == 0;
}

bool vfs_close_checked(vfs_file *f)
{
    bool ok = true;
    if (f->arc) {
        arcfs_close(f);
        return true;
    }
    if (vfs_is_card(f->dev) && f->ctx) {
        ok = mcard_close_write(f);
    } else if (vfs_is_virtual(f->dev)) {
        virt_close(f);
        return true;
    } else if (f->dev == DEV_NAND) {
        if (f->fd >= 0) ok = ISFS_Close(f->fd) >= 0;
    } else if (f->fp) {
        /* a full drive often only shows up when the last blocks are flushed */
        ok = fflush(f->fp) == 0;
        ok = (fclose(f->fp) == 0) && ok;
    }
    f->fp = NULL;
    f->fd = -1;
    return ok;
}

void vfs_close(vfs_file *f)
{
    vfs_close_checked(f);
}
