#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <malloc.h>
#include <unistd.h>
#include <errno.h>
#include <ogc/lwp_watchdog.h>
#include <di/di.h>
#include <ogc/machine/processor.h>
#include <ogc/cache.h>

#include "virt.h"
#include "seeprom.h"
#include "keys.h"
#include "mcard.h"
#include "iospatch.h"

#define WII_MAGIC 0x5D1C9EA3u
#define GC_MAGIC  0xC2339F3Du
#define DI_BLOCK  0x8000u
#define FST_MAX   (16u * 1024 * 1024)

enum { V_SEEPROM = 1, V_DISC, V_KEYS, V_MCARD, V_BCA };
enum { DISC_NONE, DISC_GC, DISC_WII, DISC_RAW, DISC_DVD };

#define GC_DISC_SIZE 1459978240ULL
#define SECTOR       2048u
#define ERR_MAX      100000

static u8 seeprom_data[SEEPROM_SIZE];
static bool seeprom_ok;

static int disc_kind;
static bool partition_open;
static bool di_started;
static u8 *di_buf; /* 32-byte aligned bounce buffer */
static u8 *fst;    /* file system table of the disc */
static u32 fst_count;
static const char *fst_names;
static int fst_shift;                       /* Wii stores offsets divided by 4 */
static u8 disc_bca[64] ATTRIBUTE_ALIGN(32); /* the disc's burst cutting area, offered as disc.bca */
static bool bca_ok;
static u64 dvd_size;     /* a DVD-Video or data DVD: its size in bytes, from the ISO 9660 volume descriptor */
static u32 part_raw_off; /* Wii data partition, to reopen it after a drive reset */

/* The motor is stopped when the disc isn't needed: at start-up, once nothing has read it for DISC_IDLE_MS,
 * and when a disc is put in while nobody uses it. The next read spins it up again (a stopped drive needs a
 * reset, its disc ID read and the partition opened again). */
#define DISC_IDLE_MS 20000
static volatile bool motor_on;
static volatile u64 disc_used_at;
static bool cover_in;  /* a disc was in at the last look */
static u32 cover_outs; /* times the drive was seen empty: a DVD has no disc ID to tell a swap by */
static u32 dvd_outs;
static u64 cover_seen_at;
static u64 disc_ms(void)
{
    return ticks_to_millisecs(gettime());
}
static bool spin_up(void);
static void di_start(void);
static void disc_forget(void);

/* Parts of the disc that are not in the file table, shown as sys/ and disc.iso */
typedef struct {
    const char *name;
    u64 off;
    u64 size;
} sysfile;
static sysfile sysf[5];
static int sys_n;
static bool iso_ok;

/* Read errors seen while a file is being copied (see virt_disc_tolerate) */
typedef struct {
    u64 disc_off, len;
} errrange;
static bool tol_on;
static bool (*tol_cancel)(void);
static errrange *errs;
static u32 err_n, err_cap;
static u64 err_bytes, err_file_base;
static bool err_overflow;
static u32 consec_fail;

static void set_note(int dev, const char *note)
{
    snprintf(g_devs[dev].note, sizeof(g_devs[dev].note), "%s", note);
}

static u32 be32(const u8 *p)
{
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}

/* ---------------------------------------------------------------- SEEPROM */

static void refresh_seeprom(void)
{
    vfs_dev *d = &g_devs[DEV_SEEPROM];
    d->mounted = false;
    seeprom_ok = false;
    if (g_is_vwii) {
        set_note(DEV_SEEPROM, "not available in vWii");
        return;
    }
    if (g_is_dolphin) {
        set_note(DEV_SEEPROM, "not available in Dolphin");
        return;
    }
    if (!AHBPROT_DISABLED) {
        set_note(DEV_SEEPROM, "needs Homebrew Channel (AHBPROT)");
        return;
    }
    if (!seeprom_read(seeprom_data)) {
        set_note(DEV_SEEPROM, "read failed");
        return;
    }
    seeprom_ok = true;
    d->mounted = true;
    set_note(DEV_SEEPROM, "read-only");
}

/* ---------------------------------------------------------------- disc I/O */

/* One unencrypted read, one try. libogc's DI_UnencryptedRead tries 16 times, and on a disc the
 * drive can't read each try takes seconds: the retrying is done here instead, a bounded number of
 * times. */
static bool unenc_once(void *buf, u32 len, u32 off4)
{
    static u32 cmd[8] ATTRIBUTE_ALIGN(32);
    memset(cmd, 0, sizeof(cmd));
    cmd[0] = (u32)DVD_READ_UNENCRYPTED << 24;
    cmd[1] = len;
    cmd[2] = off4;
    return IOS_Ioctl(di_fd, DVD_READ_UNENCRYPTED, cmd, 0x20, buf, len) == 1;
}

/* off and len must be multiples of 32; buf 32-byte aligned. In the Wii data
 * partition IOS decrypts for us; on a GameCube disc this is a raw read. Copies that keep going
 * past bad sectors (tol_on) use libogc's patient read, which gets more of a scratched disc back. */
static bool raw_read(u64 off, void *buf, u32 len, bool in_partition)
{
    disc_used_at = disc_ms();
    if (!motor_on && !spin_up()) return false;
    if (in_partition) return DI_Read(buf, len, (u32)(off >> 2)) == 0;
    if (tol_on) return DI_UnencryptedRead(buf, len, (u32)(off >> 2)) == 0;
    return unenc_once(buf, len, (u32)(off >> 2));
}

static u64 mounted_id; /* disc ID (first 8 bytes) of the disc that is read in */

/* Spins up the disc that is in the drive, the way libogc's DI_Mount does it (reset, identify,
 * disc ID) but synchronously and a bounded number of times. DI_Mount runs as a chain of callbacks
 * that retries every step 16 times and keeps going after its caller gave up waiting: a second
 * DI_Mount then ran over the first, and the drive reset itself forever. */
static bool last_reset_ok; /* the last drive_up reset the drive and it answered */
/* soft: one reset (one spin-up) and the disc ID asked for twice, for a disc that may be a DVD-Video, which has no
 * Nintendo disc ID: a second reset only spun it up again for nothing (issue #24). hard: as before, a second reset
 * when the ID doesn't come, for a Nintendo disc that was slow to answer. */
static bool drive_up_ex(bool hard)
{
    last_reset_ok = false;
    for (int t = 0; t < 2; t++) {
        if (DI_Reset() != 0) continue;
        last_reset_ok = true;
        DI_DriveID drv;
        DI_Identify(&drv);
        u64 id;
        for (int r = 0; r < (hard ? 1 : 2); r++)
            if (DI_ReadDiscID(&id) == 0) {
                mounted_id = id;
                motor_on = true;
                disc_used_at = disc_ms();
                return true;
            }
        if (!hard) break; /* the drive answered the reset: it is up, with no Nintendo disc ID */
    }
    return false;
}
static bool drive_up(void)
{
    return drive_up_ex(true);
}

static void motor_off(void)
{
    motor_on = false;
    DI_StopMotor();
}

/* After the motor was stopped: up again, the same disc, its partition open. False for another disc (left
 * for refresh_disc to notice) or none. */
static bool spin_up(void)
{
    u64 was = mounted_id;
    if (!drive_up()) return false;
    if (disc_kind != DISC_NONE && mounted_id != was) {
        mounted_id = was;
        motor_off();
        return false;
    }
    if (partition_open && DI_OpenPartition(part_raw_off) != 0) {
        DI_Reset();
        if (DI_ReadDiscID(&mounted_id) != 0 || DI_OpenPartition(part_raw_off) != 0) {
            mounted_id = was;
            return false;
        }
    }
    return true;
}

static void drive_reset(void)
{
    DI_Reset();
    if (partition_open && DI_OpenPartition(part_raw_off) != 0) {
        DI_Reset();
        DI_OpenPartition(part_raw_off);
    }
}

static bool read_retry(u64 off, void *buf, u32 len, bool in_partition)
{
    for (int tries = 0; tries < 3; tries++) {
        if (raw_read(off, buf, len, in_partition)) return true;
        drive_reset();
    }
    return false;
}

/* ---- the whole disc as sectors, for the disc dumper (discdump.c) ---- */

static bool cold = true; /* nothing read since the drive was started or reset */

bool virt_disc_raw_begin(void)
{
    if (g_is_vwii || !AHBPROT_DISABLED) return false;
    di_start();
    if (di_fd < 0) return false;
    g_devs[DEV_DISC].mounted = false; /* read in again when it is next opened */
    disc_forget();
    cold = true;
    if (!di_buf) di_buf = memalign(32, DI_BLOCK);
    u32 cover = 0;
    if (!di_buf || DI_GetCoverRegister(&cover) != 0 || !(cover & DVD_COVER_DISC_INSERTED)) return false;
    if (!drive_up_ex(false)) {          /* a DVD-Video has no Nintendo disc ID; the drive still reads it */
        if (!last_reset_ok) DI_Reset(); /* drive_up_ex already spun it up: another spin-up is for nothing */
        motor_on = true;
    }
    disc_used_at = disc_ms();
    return true;
}

/* Straight to the drive's registers, as CleanRip does (needs HW_AHBPROT off): no IOS read limit in the way.
 * The drive DMAs into a buffer of its own, never the caller's: a read that hangs can finish long after we gave up
 * on it, and must not land in memory that has been reused (or freed) since. A hung drive is hard reset the way
 * CleanRip's init_dvd does it (the DI reset line, then an ID read), and if it still won't answer the drive is
 * marked dead and nothing more is sent to it (virt_disc_raw_dead): a new command over a running one crashes the
 * Wii. ARccOS discs make a drive hang on their bad sectors, so after the first hang the next ones give up sooner. */
#define RR_MAX      (128u * 1024)
#define RR_FIRST_MS 10000
#define RR_NEXT_MS  3000
#define RR_COLD_MS  30000 /* the first read after the drive was started or reset: a DVD-Video takes its time */

static vu32 *const dvd_regs = (vu32 *)0xCD806000;
static u8 *rr_buf;
static bool di_dead;
static u32 hang_run;

static bool dvd_wait(u32 ms)
{
    u64 t0 = disc_ms();
    while (dvd_regs[7] & 1) {
        if (disc_ms() - t0 > ms) return false;
        LWP_YieldThread();
    }
    return true;
}

/* CleanRip's drive reset: spin-up GPIO on, DI reset line low then high, then read the disc ID to wake the drive */
static bool di_recover(void)
{
    cold = true;
    static u8 *id;
    if (!id) id = memalign(32, 32);
    if (!id) return false;
    mask32(0x0D8000E0, 0x10, 0);
    mask32(0x0D800194, 0x400, 0);
    usleep(1000);
    mask32(0x0D800194, 0, 0x400);
    dvd_regs[0] = 0x54;
    dvd_regs[2] = 0xA8000040;
    dvd_regs[3] = 0;
    dvd_regs[4] = 0x20;
    dvd_regs[5] = (u32)id & 0x1FFFFFFF;
    dvd_regs[6] = 0x20;
    DCInvalidateRange(id, 32);
    dvd_regs[7] = 3;
    return dvd_wait(15000);
}

bool virt_disc_raw_dead(void)
{
    return di_dead;
}

/* The disc's physical format (its book type) and its BCA, for the drive info's BCA hint. Bit 0 of the result: the
 * format info was read (book gets its book type); bit 1: the drive returned a BCA (64 bytes in bca). */
int virt_disc_bca(u8 bca[64], u8 *book)
{
    static u8 phys[2048] ATTRIBUTE_ALIGN(32);
    static u8 b[64] ATTRIBUTE_ALIGN(32);
    int res = 0;
    if (g_is_vwii || !AHBPROT_DISABLED) return 0;
    di_start();
    if (di_fd < 0) return 0;
    memset(phys, 0, sizeof(phys));
    if (DI_ReadDVDPhysical(phys) == 0) {
        res |= 1;
        *book = phys[0] >> 4;
    }
    memset(b, 0, sizeof(b));
    if (DI_ReadBCA(b) == 0) {
        res |= 2;
        memcpy(bca, b, 64);
    }
    return res;
}

/* The BCA (64 bytes) of the disc in the Wii's drive, for a dump to keep beside its ISO. Called while the disc is read
 * raw (virt_disc_raw_begin has started the drive). */
bool virt_disc_read_bca(u8 bca[64])
{
    static u8 b[64] ATTRIBUTE_ALIGN(32);
    if (g_is_vwii || !AHBPROT_DISABLED) return false;
    di_start();
    if (di_fd < 0) return false;
    memset(b, 0, sizeof(b));
    if (DI_ReadBCA(b) != 0) return false;
    memcpy(bca, b, 64);
    return true;
}

/* Layer 0's physical format information (READ DVD STRUCTURE, no header) from the Wii's own drive, for the dumper's
 * layerbreak; the same bytes vfs_usb_dvd_pfi gives for a USB drive. False when the drive won't say. */
bool virt_disc_pfi(u8 *out)
{
    static u8 phys[2048] ATTRIBUTE_ALIGN(32);
    if (g_is_vwii || !AHBPROT_DISABLED) return false;
    di_start();
    if (di_fd < 0) return false;
    memset(phys, 0, sizeof(phys));
    if (DI_ReadDVDPhysical(phys) != 0) return false;
    memcpy(out, phys, 2048);
    return true;
}

/* The drive's own identity (the inquiry command, no disc needed): revision, device code and firmware date
 * (0xYYYYMMDD), and whether a disc is in. False when the drive can't be asked. */
bool virt_drive_info(u16 *rev, u16 *dev, u32 *date, bool *disc)
{
    if (g_is_vwii || !AHBPROT_DISABLED) return false;
    di_start();
    if (di_fd < 0) return false;
    DI_DriveID id;
    if (DI_Identify(&id) != 0) return false;
    *rev = id.rev;
    *dev = id.dev_code;
    *date = id.rel_date;
    u32 cover = 0;
    *disc = DI_GetCoverRegister(&cover) == 0 && (cover & DVD_COVER_DISC_INSERTED);
    return true;
}

static bool reg_read(u32 cmd, u32 a, u32 b, void *buf, u32 len)
{
    if (di_dead || len > RR_MAX) return false;
    if (!rr_buf) rr_buf = memalign(32, RR_MAX);
    if (!rr_buf) return false;
    dvd_regs[0] = 0x2E; /* clear the transfer-complete / error flags */
    dvd_regs[1] = 0;
    dvd_regs[2] = cmd;
    dvd_regs[3] = a;
    dvd_regs[4] = b;
    dvd_regs[5] = (u32)rr_buf & 0x1FFFFFFF;
    dvd_regs[6] = len;
    DCInvalidateRange(rr_buf, len);
    dvd_regs[7] = 3;                                                          /* DMA, start */
    if (!dvd_wait(hang_run ? RR_NEXT_MS : cold ? RR_COLD_MS : RR_FIRST_MS)) { /* the drive hung */
        hang_run++;
        if (!di_recover()) di_dead = true;
        return false;
    }
    hang_run = 0;
    cold = false;
    if (dvd_regs[0] & 0x4) return false;
    DCInvalidateRange(rr_buf, len);
    memcpy(buf, rr_buf, len);
    return true;
}

bool virt_disc_raw_read(u32 lba, u32 n, void *buf, bool dvd)
{
    disc_used_at = disc_ms();
    if (dvd) return reg_read(0xD0000000, lba, n, buf, n * SECTOR);      /* the DVD read: sectors */
    return reg_read(0xA8000000, lba << 9, n * SECTOR, buf, n * SECTOR); /* unencrypted read: offset / 4, bytes */
}

/* The error and reset below go to the registers like the reads do. Through IOS (DI_GetError, DI_Reset) a drive that
 * had just failed a read behind IOS's back could leave the call waiting for ever: the lock-up on a scratched disc. */
u32 virt_disc_raw_error(void)
{
    if (di_dead) return 0;
    dvd_regs[0] = 0x2E;
    dvd_regs[1] = 0;
    dvd_regs[2] = 0xE0000000; /* request error: the code comes back in the immediate buffer */
    dvd_regs[3] = 0;
    dvd_regs[4] = 0;
    dvd_regs[7] = 1; /* immediate, start */
    if (!dvd_wait(3000)) {
        if (!di_recover()) di_dead = true;
        return 0;
    }
    return dvd_regs[8];
}

void virt_disc_raw_stop(void)
{
    if (!di_dead) motor_off();
}

/* After an error, and to spin the drive up again: CleanRip's hard reset and an ID read. */
void virt_disc_raw_reset(void)
{
    if (di_dead) return;
    if (!di_recover()) di_dead = true;
    disc_used_at = disc_ms();
}

/* ---- tolerant reads: unreadable sectors become zeros and are written down ---- */

static void err_add(u64 disc_off, u64 len)
{
    err_bytes += len;
    if (err_n && errs[err_n - 1].disc_off + errs[err_n - 1].len == disc_off) {
        errs[err_n - 1].len += len;
        return;
    }
    if (err_n >= ERR_MAX) { /* absurdly damaged: keep counting in the last range */
        errs[err_n - 1].len = disc_off + len - errs[err_n - 1].disc_off;
        err_overflow = true;
        return;
    }
    if (err_n == err_cap) {
        u32 nc = err_cap ? err_cap * 2 : 256;
        errrange *ne = realloc(errs, nc * sizeof(errrange));
        if (!ne) {
            if (err_n) {
                errs[err_n - 1].len = disc_off + len - errs[err_n - 1].disc_off;
                err_overflow = true;
            }
            return;
        }
        errs = ne;
        err_cap = nc;
    }
    errs[err_n].disc_off = disc_off;
    errs[err_n].len = len;
    err_n++;
}

void virt_disc_tolerate(bool on, bool (*cancel)(void))
{
    tol_on = on;
    tol_cancel = on ? cancel : NULL;
    err_n = 0;
    err_bytes = 0;
    err_overflow = false;
    consec_fail = 0;
    if (!on) {
        free(errs);
        errs = NULL;
        err_cap = 0;
    }
}

u32 virt_disc_error_count(void)
{
    return err_n;
}
u64 virt_disc_error_bytes(void)
{
    return err_bytes;
}
bool virt_disc_error_overflow(void)
{
    return err_overflow;
}

bool virt_disc_error_get(u32 i, u64 *file_off, u64 *disc_off, u64 *len)
{
    if (i >= err_n) return false;
    if (file_off) *file_off = errs[i].disc_off - err_file_base;
    if (disc_off) *disc_off = errs[i].disc_off;
    if (len) *len = errs[i].len;
    return true;
}

static s32 disc_read_tolerant(u64 pos, u8 *out, u32 len)
{
    bool part = disc_kind == DISC_WII;
    u32 done = 0;
    while (done < len) {
        if (tol_cancel && tol_cancel()) return done ? (s32)done : -1;

        u64 at = pos + done;
        u64 start = at & ~(u64)(SECTOR - 1);
        u32 skew = (u32)(at - start);
        u32 want = len - done;
        u32 chunk = skew + want;
        if (chunk > DI_BLOCK) chunk = DI_BLOCK;
        u32 rd = (chunk + SECTOR - 1) & ~(SECTOR - 1);
        u32 n = chunk - skew;
        if (n > want) n = want;

        if (raw_read(start, di_buf, rd, part)) {
            memcpy(out + done, di_buf + skew, n);
            consec_fail = 0;
            done += n;
            continue;
        }

        /* something in this block is bad: find out which sectors */
        for (u32 sec = 0; sec < rd; sec += SECTOR) {
            u64 sa = start + sec;
            u64 lo = sa > at ? sa : at, hi = sa + SECTOR < at + n ? sa + SECTOR : at + n;
            if (hi <= lo) continue;

            bool ok = false;
            int tries = consec_fail > 8 ? 1 : 2;
            for (int t = 0; t < tries && !ok; t++) {
                ok = raw_read(sa, di_buf + sec, SECTOR, part);
                if (!ok && (consec_fail < 8 || (consec_fail & 15) == 0)) drive_reset();
            }
            if (ok) {
                consec_fail = 0;
                memcpy(out + done + (lo - at), di_buf + sec + (lo - sa), hi - lo);
            } else {
                consec_fail++;
                memset(out + done + (lo - at), 0, hi - lo);
                err_add(lo, hi - lo);
            }
        }
        done += n;
    }

    return (s32)done;
}

/* Any byte range of a DVD, a few sectors at a time; a failed read resets the drive and tries again. */
static s32 dvd_read_bytes(u64 pos, u8 *out, u32 len)
{
    u32 done = 0;
    while (done < len) {
        u64 at = pos + done;
        u32 lba = (u32)(at / SECTOR), skew = (u32)(at % SECTOR);
        u32 nsec = (skew + (len - done) + SECTOR - 1) / SECTOR;
        if (nsec > DI_BLOCK / SECTOR) nsec = DI_BLOCK / SECTOR;
        bool ok = false;
        for (int t = 0; t < 3 && !ok && !virt_disc_raw_dead(); t++) {
            if (!motor_on) { /* stopped when idle: the DVD read needs no more than a reset */
                DI_Reset();
                cold = true;
                motor_on = true;
            }
            ok = virt_disc_raw_read(lba, nsec, di_buf, true);
            if (!ok) virt_disc_raw_reset();
        }
        if (!ok) return done ? (s32)done : -1;
        u32 n = nsec * SECTOR - skew;
        if (n > len - done) n = len - done;
        memcpy(out + done, di_buf + skew, n);
        done += n;
    }
    return (s32)done;
}

/* Any byte range of the (decrypted) disc file area. */
static s32 disc_read_bytes(u64 pos, void *dst, u32 len)
{
    u8 *out = dst;
    if (disc_kind == DISC_DVD) return dvd_read_bytes(pos, out, len);
    if (tol_on) return disc_read_tolerant(pos, out, len);
    u32 done = 0;
    bool part = disc_kind == DISC_WII;
    while (done < len) {
        u64 at = pos + done;
        u64 start = at & ~(u64)31;
        u32 skew = (u32)(at - start);
        u32 want = len - done;
        u32 chunk = skew + want;
        if (chunk > DI_BLOCK) chunk = DI_BLOCK;
        u32 rd = (chunk + 31) & ~31u;
        if (!read_retry(start, di_buf, rd, part)) return done ? (s32)done : -1;
        u32 n = chunk - skew;
        if (n > want) n = want;
        memcpy(out + done, di_buf + skew, n);
        done += n;
    }
    return (s32)done;
}

static void disc_forget(void)
{
    if (partition_open) {
        DI_ClosePartition();
        partition_open = false;
    }
    free(fst);
    fst = NULL;
    fst_count = 0;
    fst_names = NULL;
    disc_kind = DISC_NONE;
    sys_n = 0;
    iso_ok = false;
    bca_ok = false;
    virt_disc_tolerate(false, NULL);
}

static void sys_add(const char *name, u64 off, u64 size)
{
    if (sys_n < 5 && size) sysf[sys_n++] = (sysfile){name, off, size};
}

/* The parts of the disc that are not files: header, apploader, file table and main.dol. */
static void sys_setup(const u8 *boot)
{
    sys_n = 0;
    bool wii = disc_kind == DISC_WII;
    sys_add("boot.bin", 0, 0x440);
    sys_add("bi2.bin", 0x440, 0x2000);

    u8 *tmp = memalign(32, 0x100);
    if (!tmp) return;
    if (read_retry(0x2440, tmp, 0x20, wii)) {
        u64 sz = 0x20 + (u64)be32(tmp + 0x14) + be32(tmp + 0x18);
        if (be32(tmp + 0x14) && sz < 16u * 1024 * 1024) sys_add("apploader.img", 0x2440, sz);
    }
    u64 fst_o = (u64)be32(boot + 0x424) << fst_shift;
    u64 fst_s = (u64)be32(boot + 0x428) << fst_shift;
    if (fst_s >= 12 && fst_s <= FST_MAX && fst_o) sys_add("fst.bin", fst_o, fst_s);
    u64 dol_o = (u64)be32(boot + 0x420) << fst_shift;
    if (dol_o && read_retry(dol_o, tmp, 0x100, wii)) {
        u64 end = 0x100;
        for (int i = 0; i < 18; i++) {
            u32 off = be32(tmp + i * 4), len = be32(tmp + 0x90 + i * 4);
            if (off && len && (u64)off + len > end) end = (u64)off + len;
        }
        if (end < 64u * 1024 * 1024) sys_add("main.dol", dol_o, end);
    }
    free(tmp);
}

static bool load_fst(u64 fst_off, u32 fst_size)
{
    if (fst_size < 12 || fst_size > FST_MAX) return false;
    u32 alloc = (fst_size + 31) & ~31u;
    fst = memalign(32, alloc);
    if (!fst) return false;
    u32 done = 0;
    while (done < alloc) {
        u32 n = alloc - done > DI_BLOCK ? DI_BLOCK : alloc - done;
        if (!read_retry(fst_off + done, fst + done, n, disc_kind == DISC_WII)) return false;
        done += n;
    }
    fst_count = be32(fst + 8);
    if (fst_count < 1 || fst_count > fst_size / 12) return false;
    fst_names = (const char *)fst + fst_count * 12;
    /* A damaged table must not send the walkers in circles or past the buffer: every name starts inside
     * the string table (which is made to end in a NUL), every directory ends after itself and in bounds. */
    u32 names_size = fst_size - fst_count * 12;
    if (names_size) fst[fst_size - 1] = 0;
    for (u32 i = 1; i < fst_count; i++) {
        const u8 *e = fst + i * 12;
        if ((be32(e) & 0x00FFFFFF) >= names_size) return false;
        if (e[0] && (be32(e + 8) <= i || be32(e + 8) > fst_count)) return false;
    }
    return true;
}

static void di_start(void)
{
    if (di_started) return;
    if (!g_is_dolphin) {
        iospatch_di_readlimit();
        /* Opening a Wii partition makes ES set HW_AHBPROT from the game's TMD, which locks
         * the keys, SEEPROM and later disc reads; this ES patch keeps it off. */
        iospatch_ahbprot();
    }
    DI_UseCache(false);
    DI_Init();
    di_started = true;
}

/* A DVD (DVD-Video, a data DVD) in the Wii's drive: its ISO 9660 / UDF bridge volume is offered as disc.iso, which the
 * archive viewer opens like any disc image. The sectors come from the drive's DVD read, as the disc dumper reads them.
 */
static bool dvd_mount(void)
{
    if (!di_buf) di_buf = memalign(32, DI_BLOCK);
    if (!di_buf) return false;
    motor_on = true;
    disc_used_at = disc_ms();
    cold = true;
    u8 *b = di_buf;
    if (!virt_disc_raw_read(16, 1, b, true) || b[0] != 1 || memcmp(b + 1, "CD001", 5)) return false;
    u32 sectors = b[80] | b[81] << 8 | b[82] << 16 | (u32)b[83] << 24;
    if (!sectors) return false;
    dvd_size = (u64)sectors * SECTOR;
    disc_kind = DISC_DVD;
    dvd_outs = cover_outs;
    fst_shift = 0;
    iso_ok = true;
    g_devs[DEV_DISC].mounted = true;
    set_note(DEV_DISC, "DVD  read-only");
    return true;
}

static void refresh_disc(void)
{
    vfs_dev *d = &g_devs[DEV_DISC];

    /* The disc that is already read in, still in the drive: nothing to do. */
    if (d->mounted && disc_kind != DISC_NONE && di_fd >= 0) {
        u32 cover = 0;
        u64 id;
        if (DI_GetCoverRegister(&cover) == 0 && (cover & DVD_COVER_DISC_INSERTED) &&
            (disc_kind == DISC_DVD ? dvd_outs == cover_outs
             : motor_on            ? DI_ReadDiscID(&id) == 0 && id == mounted_id
                                   : spin_up()))
            return;
    }

    d->mounted = false;
    disc_forget();

    if (g_is_vwii) {
        set_note(DEV_DISC, "not available in vWii");
        return;
    }
    if (!AHBPROT_DISABLED) {
        set_note(DEV_DISC, "needs Homebrew Channel (AHBPROT)");
        return;
    }

    di_start();
    if (di_fd < 0) {
        set_note(DEV_DISC, "drive unavailable");
        return;
    }

    u32 cover = 0;
    if (DI_GetCoverRegister(&cover) != 0 || !(cover & DVD_COVER_DISC_INSERTED)) {
        set_note(DEV_DISC, "no disc");
        return;
    }
    if (!drive_up_ex(false)) {
        /* A DVD-Video has no Nintendo disc ID, but the drive reads it with its DVD read command: one spin-up */
        if (last_reset_ok && dvd_mount()) return;
        /* Not a DVD either: spin it up again, for a Nintendo disc that was slow to give its ID */
        if (!drive_up()) {
            motor_off();
            set_note(DEV_DISC, "unreadable or blank disc");
            return;
        }
    }

    if (!di_buf) di_buf = memalign(32, DI_BLOCK);
    if (!di_buf) return;

    if (!read_retry(0, di_buf, 0x440, false)) {
        motor_off();
        set_note(DEV_DISC, "unreadable or blank disc");
        return;
    }

    char id[7];
    memcpy(id, di_buf, 6);
    for (int i = 0; i < 6; i++)
        if (id[i] < 0x20 || id[i] > 0x7E) id[i] = '?';
    id[6] = '\0';
    u32 wii = be32(di_buf + 0x18), gc = be32(di_buf + 0x1C);
    const char *kind;
    bool want_fst = true;

    /* Before a partition is open. A burned copy has no BCA: the drive refuses, and no disc.bca is offered. */
    bca_ok = (wii == WII_MAGIC || gc == GC_MAGIC) && DI_ReadBCA(disc_bca) == 0;

    if (wii == WII_MAGIC) {
        kind = "Wii";
        /* Partition table -> first data partition (type 0). */
        u8 *pt = di_buf;
        if (!read_retry(0x40000, pt, 0x20, false)) {
            set_note(DEV_DISC, "disc not readable");
            return;
        }

        u32 nparts = be32(pt);
        u64 tbl = (u64)be32(pt + 4) << 2;
        if (nparts == 0 || nparts > 4) {
            set_note(DEV_DISC, "no data partition");
            return;
        }
        if (!read_retry(tbl, pt, 0x20, false)) {
            set_note(DEV_DISC, "disc not readable");
            return;
        }

        u32 raw_off = 0;
        bool found = false;
        for (u32 i = 0; i < nparts; i++)
            if (be32(pt + i * 8 + 4) == 0) {
                raw_off = be32(pt + i * 8);
                found = true;
                break;
            }

        if (!found) {
            set_note(DEV_DISC, "no data partition");
            return;
        }

        if (DI_OpenPartition(raw_off) != 0) {
            DI_Reset();
            if (DI_OpenPartition(raw_off) != 0) {
                set_note(DEV_DISC, "partition open failed");
                return;
            }
        }

        part_raw_off = raw_off;
        partition_open = true;
        disc_kind = DISC_WII;
        fst_shift = 2;
    } else if (gc == GC_MAGIC) {
        kind = "GameCube";
        disc_kind = DISC_GC;
        fst_shift = 0;
    } else {
        /* Not a Nintendo disc as far as the header goes (homebrew, hacked or damaged
         * discs): the drive still hands out its sectors, so offer them as an image. */
        kind = "raw disc";
        disc_kind = DISC_RAW;
        fst_shift = 0;
        want_fst = false;
    }

    u8 boot[0x440];
    bool boot_ok = read_retry(0, di_buf, 0x440, disc_kind == DISC_WII);
    if (boot_ok)
        memcpy(boot, di_buf, sizeof(boot));
    else if (disc_kind == DISC_WII) {
        disc_forget();
        set_note(DEV_DISC, "disc not readable");
        return;
    }

    bool have_fst = false;
    if (want_fst && boot_ok) {
        u64 fst_o = (u64)be32(boot + 0x424) << fst_shift;
        u64 fst_s = (u64)be32(boot + 0x428) << fst_shift;
        have_fst = fst_s <= FST_MAX && load_fst(fst_o, (u32)fst_s);
        if (!have_fst) {
            free(fst);
            fst = NULL;
            fst_count = 0;
        }
        if (disc_kind == DISC_WII && !have_fst) {
            disc_forget();
            set_note(DEV_DISC, "cannot read file table");
            return;
        }
        sys_setup(boot);
    }
    iso_ok = disc_kind != DISC_WII;

    d->mounted = true;
    char note[48];
    if (disc_kind == DISC_RAW)
        snprintf(note, sizeof(note), "unrecognised disc - raw image only");
    else if (!have_fst)
        snprintf(note, sizeof(note), "%s  %s  no file table", id, kind);
    else
        snprintf(note, sizeof(note), "%s  %s  read-only", id, kind);
    set_note(DEV_DISC, note);
}

/* ---------------------------------------------------------------- FST walk */

static bool fst_is_dir(u32 i)
{
    return fst[i * 12] != 0;
}
static u32 fst_name_off(u32 i)
{
    return be32(fst + i * 12) & 0x00FFFFFF;
}
static u32 fst_off(u32 i)
{
    return be32(fst + i * 12 + 4);
}
static u32 fst_len(u32 i)
{
    return be32(fst + i * 12 + 8);
}
static const char *fst_name(u32 i)
{
    return fst_names + fst_name_off(i);
}

/* Resolves "a/b/c" to an FST index; 0 is the root. */
static bool fst_find(const char *rel, u32 *index)
{
    u32 cur = 0;
    char part[VFS_NAME_MAX];
    const char *p = rel;
    while (*p) {
        while (*p == '/')
            p++;
        if (!*p) break;
        size_t l = strcspn(p, "/");
        if (l >= sizeof(part)) return false;
        memcpy(part, p, l);
        part[l] = '\0';
        p += l;
        if (!fst_is_dir(cur)) return false;
        u32 end = cur == 0 ? fst_count : fst_len(cur);
        bool hit = false;
        for (u32 i = cur + 1; i < end;) {
            if (!strcasecmp(fst_name(i), part)) {
                cur = i;
                hit = true;
                break;
            }
            i = fst_is_dir(i) ? fst_len(i) : i + 1;
        }
        if (!hit) return false;
    }

    *index = cur;
    return true;
}

/* sys/, disc.iso and disc.bca are made up: they are not in the file table */
static void norm_rel(const char *rel, char *out, size_t sz)
{
    while (*rel == '/')
        rel++;
    snprintf(out, sz, "%s", rel);
    size_t l = strlen(out);
    while (l && out[l - 1] == '/')
        out[--l] = '\0';
}

static bool fst_has(const char *name)
{
    u32 i;
    return fst && fst_find(name, &i);
}

static bool want_sys_dir(void)
{
    return sys_n > 0 && !fst_has("sys");
}
static bool want_iso(void)
{
    return iso_ok && !fst_has("disc.iso");
}

static bool want_bca(void)
{
    return bca_ok && !fst_has("disc.bca");
}

static const sysfile *sys_lookup(const char *norm)
{
    if (strncasecmp(norm, "sys/", 4) || !want_sys_dir()) return NULL;
    for (int i = 0; i < sys_n; i++)
        if (!strcasecmp(norm + 4, sysf[i].name)) return &sysf[i];
    return NULL;
}

static u64 iso_size(void)
{
    return disc_kind == DISC_DVD ? dvd_size : GC_DISC_SIZE;
}

/* ---------------------------------------------------------------- public */

void virt_refresh(int dev)
{
    if (dev == DEV_SEEPROM)
        refresh_seeprom();
    else if (dev == DEV_DISC)
        refresh_disc();
    else if (dev == DEV_MCA || dev == DEV_MCB)
        mcard_refresh(dev);
    else if (dev == DEV_KEYS)
        keys_refresh();
}

bool virt_list(int dev, const char *rel, vfs_entry **out, int *count)
{
    *out = NULL;
    *count = 0;

    if (dev == DEV_KEYS) return keys_list(rel, out, count);
    if (dev == DEV_MCA || dev == DEV_MCB) return mcard_list(dev, rel, out, count);

    if (dev == DEV_SEEPROM) {
        if (!seeprom_ok || *rel) return seeprom_ok && !*rel;
        vfs_entry *l = calloc(1, sizeof(vfs_entry));
        if (!l) return false;
        snprintf(l[0].name, sizeof(l[0].name), "seeprom.bin");
        l[0].size = SEEPROM_SIZE;
        *out = l;
        *count = 1;
        return true;
    }

    if (!g_devs[DEV_DISC].mounted) return false;
    char norm[VFS_PATH_MAX];
    norm_rel(rel, norm, sizeof(norm));
    if (!strcasecmp(norm, "sys") && want_sys_dir()) {
        vfs_entry *sl = calloc(sys_n, sizeof(vfs_entry));
        if (!sl) return false;
        for (int i = 0; i < sys_n; i++) {
            snprintf(sl[i].name, sizeof(sl[i].name), "%s", sysf[i].name);
            sl[i].size = sysf[i].size;
        }
        *out = sl;
        *count = sys_n;
        return true;
    }

    u32 dir = 0;
    bool root = !*norm;
    if (!root && (!fst || !fst_find(rel, &dir) || !fst_is_dir(dir))) return false;
    if (root && !fst && !want_sys_dir() && !want_iso() && !want_bca()) return false;
    u32 end = !fst ? 0 : (dir == 0 ? fst_count : fst_len(dir));
    u32 n = 0;
    for (u32 i = dir + 1; fst && i < end; i = fst_is_dir(i) ? fst_len(i) : i + 1)
        n++;
    u32 extra = root ? (want_sys_dir() ? 1 : 0) + (want_iso() ? 1 : 0) + (want_bca() ? 1 : 0) : 0;
    vfs_entry *l = calloc(n + extra ? n + extra : 1, sizeof(vfs_entry));
    if (!l) return false;
    u32 k = 0;
    for (u32 i = dir + 1; fst && i < end && k < n; i = fst_is_dir(i) ? fst_len(i) : i + 1) {
        snprintf(l[k].name, sizeof(l[k].name), "%s", fst_name(i));
        l[k].is_dir = fst_is_dir(i);
        l[k].size = l[k].is_dir ? 0 : (u64)fst_len(i);
        k++;
    }

    if (root && want_sys_dir()) {
        snprintf(l[k].name, sizeof(l[k].name), "sys");
        l[k++].is_dir = true;
    }

    if (root && want_iso()) {
        snprintf(l[k].name, sizeof(l[k].name), "disc.iso");
        l[k++].size = iso_size();
    }

    if (root && want_bca()) {
        snprintf(l[k].name, sizeof(l[k].name), "disc.bca");
        l[k++].size = sizeof(disc_bca);
    }

    /* directories first, then by name, like every other drive */
    for (u32 a = 1; a < k; a++) {
        vfs_entry t = l[a];
        u32 b = a;
        while (b > 0 && (l[b - 1].is_dir != t.is_dir ? !l[b - 1].is_dir : strcasecmp(l[b - 1].name, t.name) > 0)) {
            l[b] = l[b - 1];
            b--;
        }
        l[b] = t;
    }

    *out = l;
    *count = k;
    return true;
}

bool virt_stat(int dev, const char *rel, bool *is_dir, u64 *size)
{
    if (dev == DEV_KEYS) return keys_stat(rel, is_dir, size);
    if (dev == DEV_MCA || dev == DEV_MCB) return mcard_stat(dev, rel, is_dir, size);
    if (dev == DEV_SEEPROM) {
        if (!seeprom_ok) return false;
        if (!*rel) {
            if (is_dir) *is_dir = true;
            if (size) *size = 0;
            return true;
        }
        if (strcasecmp(rel, "seeprom.bin")) return false;
        if (is_dir) *is_dir = false;
        if (size) *size = SEEPROM_SIZE;
        return true;
    }

    if (!g_devs[DEV_DISC].mounted) return false;
    char norm[VFS_PATH_MAX];
    norm_rel(rel, norm, sizeof(norm));
    if (!*norm) {
        if (is_dir) *is_dir = true;
        if (size) *size = 0;
        return true;
    }

    u32 i;
    if (fst && fst_find(rel, &i)) {
        if (is_dir) *is_dir = fst_is_dir(i);
        if (size) *size = fst_is_dir(i) ? 0 : (u64)fst_len(i);
        return true;
    }

    if (!strcasecmp(norm, "sys") && want_sys_dir()) {
        if (is_dir) *is_dir = true;
        if (size) *size = 0;
        return true;
    }

    if (!strcasecmp(norm, "disc.iso") && want_iso()) {
        if (is_dir) *is_dir = false;
        if (size) *size = iso_size();
        return true;
    }

    if (!strcasecmp(norm, "disc.bca") && want_bca()) {
        if (is_dir) *is_dir = false;
        if (size) *size = sizeof(disc_bca);
        return true;
    }

    const sysfile *sf = sys_lookup(norm);
    if (!sf) return false;
    if (is_dir) *is_dir = false;
    if (size) *size = sf->size;
    return true;
}

bool virt_open(vfs_file *f, int dev, const char *rel)
{
    bool is_dir;
    u64 size;
    if (!virt_stat(dev, rel, &is_dir, &size) || is_dir) return false;
    f->dev = dev;
    f->size = size;
    f->pos = 0;
    if (dev == DEV_MCA || dev == DEV_MCB) {
        f->vkind = V_MCARD;
        return mcard_open(f, dev, rel);
    }

    if (dev == DEV_KEYS) {
        f->vkind = V_KEYS;
        return keys_open(f, rel);
    }

    if (dev == DEV_SEEPROM) {
        f->vkind = V_SEEPROM;
    } else {
        u32 i;
        char norm[VFS_PATH_MAX];
        norm_rel(rel, norm, sizeof(norm));
        f->vkind = V_DISC;
        if (fst && fst_find(rel, &i)) {
            f->base = (u64)fst_off(i) << fst_shift;
        } else if (!strcasecmp(norm, "disc.iso")) {
            f->base = 0;
        } else if (!strcasecmp(norm, "disc.bca")) {
            f->vkind = V_BCA;
        } else {
            const sysfile *sf = sys_lookup(norm);
            if (!sf) return false;
            f->base = sf->off;
        }
    }

    return true;
}

s32 virt_read(vfs_file *f, void *buf, u32 len)
{
    if (f->pos >= f->size) return 0;
    if (len > f->size - f->pos) len = (u32)(f->size - f->pos);
    s32 n;
    if (f->vkind == V_MCARD) {
        return mcard_read(f, buf, len);
    } else if (f->vkind == V_KEYS) {
        return keys_read(f, buf, len);
    } else if (f->vkind == V_SEEPROM) {
        memcpy(buf, seeprom_data + f->pos, len);
        n = len;
    } else if (f->vkind == V_BCA) {
        memcpy(buf, disc_bca + f->pos, len);
        n = len;
    } else {
        err_file_base = f->base;
        n = disc_read_bytes(f->base + f->pos, buf, len);
    }
    if (n > 0) f->pos += n;
    return n;
}

bool virt_seek(vfs_file *f, u64 off)
{
    f->pos = off > f->size ? f->size : off;
    return true;
}

void virt_close(vfs_file *f)
{
    f->vkind = 0;
}

void virt_shutdown(void)
{
    keys_shutdown();
    mcard_shutdown();
    disc_forget();
    if (di_started) {
        motor_off();
        DI_Close();
        di_started = false;
    }
    free(di_buf);
    di_buf = NULL;
}

/* ---------------------------------------------------------------- spinning down */

/* The eject button: true once when a disc that was in the drive has come out (checked a few times a second,
 * and only once the drive is in use; an empty drive doesn't report the button). */
bool virt_disc_ejected(void)
{
    static u64 last;
    static int was = -1;
    if (di_fd < 0 || g_is_vwii) return false;
    u64 now = ticks_to_millisecs(gettime());
    if (now - last < 300) return false;
    last = now;
    u32 cover = 0;
    if (DI_GetCoverRegister(&cover) != 0) return false;
    int in = (cover & DVD_COVER_DISC_INSERTED) != 0;
    bool out = was == 1 && !in;
    if (!in) cover_outs++;
    was = in;
    return out;
}

void virt_disc_peek(void)
{
    vfs_dev *d = &g_devs[DEV_DISC];
    if (d->mounted) return; /* read in already: the idle check stops it */
    if (g_is_vwii) {
        set_note(DEV_DISC, "not available in vWii");
        return;
    }
    if (!AHBPROT_DISABLED) {
        set_note(DEV_DISC, "needs Homebrew Channel (AHBPROT)");
        return;
    }
    di_start();
    if (di_fd < 0) {
        set_note(DEV_DISC, "drive unavailable");
        return;
    }
    u32 cover = 0;
    cover_in = DI_GetCoverRegister(&cover) == 0 && (cover & DVD_COVER_DISC_INSERTED);
    cover_seen_at = disc_ms();
    if (!cover_in) {
        set_note(DEV_DISC, "no disc");
        return;
    }
    set_note(DEV_DISC, "disc in: open it to read it");
    motor_off(); /* left spinning by whatever ran before */
}

void virt_disc_idle(void)
{
    if (!di_started || di_fd < 0) return;
    u64 t = disc_ms();
    if (t - disc_used_at < 2000 || t - cover_seen_at < 1000) return; /* in use, or looked just now */
    cover_seen_at = t;
    u32 cover = 0;
    if (DI_GetCoverRegister(&cover) != 0) return;
    bool in = cover & DVD_COVER_DISC_INSERTED;
    if (!in) cover_outs++;
    if (in && !cover_in) { /* put in just now: the drive spins it up by itself */
        motor_on = true;
        disc_used_at = t;
    }
    cover_in = in;
    if (motor_on && t - disc_used_at >= DISC_IDLE_MS) motor_off();
}

#ifdef GMW_AUTOTEST
/* "@disc": not read at start-up, then read, stopped once idle, and spun up again by the next reads. */
void virt_disc_autotest(void)
{
    FILE *lg = fopen("sd:/gmwtest.log", "a");
    if (!lg) return;
    virt_disc_peek();
    fprintf(lg, "disc peek: mounted %d note \"%s\" motor %d\n", g_devs[DEV_DISC].mounted, g_devs[DEV_DISC].note,
            motor_on);
    refresh_disc();
    fprintf(lg, "disc read: mounted %d kind %d note \"%s\" motor %d\n", g_devs[DEV_DISC].mounted, disc_kind,
            g_devs[DEV_DISC].note, motor_on);
    if (g_devs[DEV_DISC].mounted && di_buf) {
        disc_used_at = disc_ms() - DISC_IDLE_MS - 1;
        cover_seen_at = 0;
        virt_disc_idle();
        fprintf(lg, "disc idle: motor %d\n", motor_on);
        bool raw = read_retry(0, di_buf, 0x20, false);
        fprintf(lg, "disc raw read after stop: %d motor %d id %.6s\n", raw, motor_on, (const char *)di_buf);
        if (partition_open) {
            disc_used_at = disc_ms() - DISC_IDLE_MS - 1;
            cover_seen_at = 0;
            virt_disc_idle();
            bool part = read_retry(0, di_buf, 0x20, true);
            fprintf(lg, "disc partition read after stop: %d motor %d id %.6s\n", part, motor_on, (const char *)di_buf);
        }
        refresh_disc();
        fprintf(lg, "disc revisit: mounted %d motor %d\n", g_devs[DEV_DISC].mounted, motor_on);
    }
    fclose(lg);
}
#endif
