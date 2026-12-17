/*
 * Console info: the model and settings from setting.txt, boot2's version (ES and the SEEPROM's two
 * counters), and the tools that go with them. See sysinfo.h.
 */
#include <stdio.h>
#include <string.h>
#include <ogc/es.h>

#include "sysinfo.h"
#include "app.h"
#include "setting.h"
#include "seeprom.h"
#include "nanddump.h"
#include "iospatch.h"
#include "hbcreborn.h"
#include "quickinstall.h"
#include "setupwiz.h"
#include "launch.h"
#include <input_wii.h>
#include <wiiuse/wpad.h>
#include "cios.h"
#include "gputest.h"
#include "safezone.h"
#include "padtest.h"
#include "virt.h"
#include "ui.h"
#include "risk.h"
#include "discdump.h"
#include <stdlib.h>
#include <malloc.h>
#include <ogc/isfs.h>
#include <ogc/lwp_watchdog.h>
#include "vfs.h"
#include "titlemgr.h"

static void show_info(void)
{
    char msg[1200], v[48];
    int p = 0, model = setting_model();
    char m[32] = "?";
    setting_get("MODEL", m, sizeof(m));
    p += snprintf(msg + p, sizeof(msg) - p, "Model:     %s (%s)\n", setting_model_name(model), m);
    if (setting_get("AREA", v, sizeof(v))) {
        char g[16] = "?", vid[16] = "?";
        setting_get("GAME", g, sizeof(g));
        setting_get("VIDEO", vid, sizeof(vid));
        p += snprintf(msg + p, sizeof(msg) - p, "Region:    %s  (games %s, video %s)\n", v, g, vid);
    }
    char code[8], serno[16];
    if (setting_get("CODE", code, sizeof(code)) && setting_get("SERNO", serno, sizeof(serno)))
        p += snprintf(msg + p, sizeof(msg) - p, "Serial:    %s%s\n", code, serno);
    u32 id = 0;
    if (ES_GetDeviceID(&id) >= 0) p += snprintf(msg + p, sizeof(msg) - p, "Console ID: %08X\n", (unsigned)id);

    u32 b2 = 0;
    if (!g_is_vwii && ES_GetBoot2Version(&b2) >= 0)
        p += snprintf(msg + p, sizeof(msg) - p, "boot2:     v%u (ES)\n", (unsigned)b2);
    /* the SEEPROM keeps two copies of boot2's counter: version, then an update tag */
    u8 seep[SEEPROM_SIZE];
    if (!g_is_dolphin && !g_is_vwii && AHBPROT_DISABLED && seeprom_read(seep)) {
        p += snprintf(msg + p, sizeof(msg) - p, "SEEPROM:   boot2 counters");
        for (int i = 0; i < 2; i++) {
            const u8 *c = seep + 0x48 + i * 10;
            u32 tag = (u32)c[4] << 24 | (u32)c[5] << 16 | (u32)c[6] << 8 | c[7];
            p += snprintf(msg + p, sizeof(msg) - p, "%s v%u (tag %u)", i ? "," : "", c[0], (unsigned)tag);
        }
        p += snprintf(msg + p, sizeof(msg) - p, "\n");
    }
    if (model == MODEL_MINI)
        p += snprintf(msg + p, sizeof(msg) - p, "\nA Wii mini: no SD card slot, Wi-Fi or GameCube ports.\n");
    else if (model == MODEL_FAMILY)
        p += snprintf(msg + p, sizeof(msg) - p, "\nA Wii Family Edition: no GameCube ports.\n");
    snprintf(msg + p, sizeof(msg) - p, "\nboot1 and the boot blocks: \"Check boot1 / boot2\".");
    ui_message("CONSOLE INFO", C_CYAN, msg);
}

/* ---- NAND write test (Risky Mode): a file in /tmp written, read back, compared and deleted ---- */

#define NT_PATH  "/tmp/gmw_nandtest.bin"
#define NT_BLOCK 0x4000

static u32 nt_word(u32 i)
{
    u32 x = i * 2654435761u + 0x9E3779B9u;
    x ^= x >> 15;
    return x * 0x85EBCA6Bu;
}

static int nand_write_test(u32 mb, char *msg, size_t mn, FILE *lg)
{
    u32 *buf = memalign(32, NT_BLOCK);
    if (!buf) {
        snprintf(msg, mn, "Out of memory.");
        return -1;
    }

    u32 blocks = mb * (1u << 20) / NT_BLOCK, bad = 0;
    s32 r = 0;
    ISFS_Delete(NT_PATH);
    u64 t0 = ticks_to_millisecs(gettime()), tw = 0;
    int fd = -1;
    if ((r = ISFS_CreateFile(NT_PATH, 0, 3, 3, 0)) < 0 || (fd = ISFS_Open(NT_PATH, ISFS_OPEN_WRITE)) < 0) {
        snprintf(msg, mn, "Couldn't create %s (%d).", NT_PATH, fd < 0 && r >= 0 ? fd : r);
        free(buf);
        return -1;
    }

    for (u32 b = 0; b < blocks && r >= 0; b++) {
        for (u32 i = 0; i < NT_BLOCK / 4; i++)
            buf[i] = nt_word(b * (NT_BLOCK / 4) + i);
        r = ISFS_Write(fd, buf, NT_BLOCK);
        if (r == NT_BLOCK)
            r = 0;
        else if (r >= 0)
            r = -1;
        if (!lg && (b & 15) == 15) ui_busy_progress((u64)b + 1, (u64)blocks * 2);
    }
    ISFS_Close(fd);
    tw = ticks_to_millisecs(gettime()) - t0;
    if (r < 0) {
        ISFS_Delete(NT_PATH);
        snprintf(msg, mn, "Writing failed (%d) - the NAND may be full, or failing.", (int)r);
        free(buf);
        return -1;
    }

    t0 = ticks_to_millisecs(gettime());
    fd = ISFS_Open(NT_PATH, ISFS_OPEN_READ);
    for (u32 b = 0; b < blocks && fd >= 0; b++) {
        if (ISFS_Read(fd, buf, NT_BLOCK) != NT_BLOCK) {
            bad += NT_BLOCK / 4;
            continue;
        }
        for (u32 i = 0; i < NT_BLOCK / 4; i++)
            if (buf[i] != nt_word(b * (NT_BLOCK / 4) + i)) bad++;
        if (!lg && (b & 15) == 15) ui_busy_progress((u64)blocks + b + 1, (u64)blocks * 2);
    }
    u64 tr = ticks_to_millisecs(gettime()) - t0;
    if (fd >= 0) ISFS_Close(fd);
    s32 del = ISFS_Delete(NT_PATH);
    free(buf);

    snprintf(
        msg, mn,
        "Wrote and read back %u MB in /tmp.\n\nWrite: %u KB/s\nRead:  %u KB/s\nWords that came back wrong: %u\n%s\n\n%s",
        (unsigned)mb, tw ? (unsigned)((u64)mb * 1024 * 1000 / tw) : 0, tr ? (unsigned)((u64)mb * 1024 * 1000 / tr) : 0,
        (unsigned)bad,
        del < 0 ? "The test file couldn't be deleted (it goes at the next boot: /tmp is cleared)."
                : "The test file was deleted.",
        fd < 0 ? "The file couldn't be opened again to read it."
        : bad  ? "Data came back different from what was written: the NAND is failing. Back it up now."
               : "Everything came back as written.");
    if (lg) fprintf(lg, "nandtest: mb %u bad %u fd %d del %d\n", (unsigned)mb, (unsigned)bad, fd, (int)del);
    return bad || fd < 0 ? 1 : 0;
}

static void nand_test_menu(void)
{
    const char *T = "NAND WRITE TEST";
    if (!risk_ensure_unlocked()) return;
    if (!ui_confirm(
            T, C_YELLOW,
            "Write a test file to the NAND's /tmp, read it back, compare it and delete it. It shows "
            "whether the NAND still keeps what is written and how fast it is.\n\nEvery write wears the NAND a little: "
            "run it when you suspect the NAND, not for fun. Nothing else on the NAND is touched."))
        return;
    const char *sizes[] = {"4 MB (quick)", "16 MB", "64 MB"};
    static const u32 mbs[] = {4, 16, 64};
    int k = ui_menu("TEST SIZE", sizes, NULL, 3, 0);
    if (k < 0) return;
    char msg[500];
    ui_busy_begin("Testing the NAND...");
    int r = nand_write_test(mbs[k], msg, sizeof(msg), NULL);
    ui_busy_end();
    ui_message(T, r == 0 ? C_GREEN : r > 0 ? C_RED : C_YELLOW, msg);
}

#ifdef GMW_AUTOTEST
void sysinfo_nandtest_autotest(void)
{
    FILE *lg = fopen("sd:/gmwtest.log", "a");
    if (!lg) return;
    char msg[500];
    nand_write_test(2, msg, sizeof(msg), lg);
    fclose(lg);
}
#endif

/* What the disc drive says about itself. Not a modchip test: a chip is firmware in the drive, and nothing documented
 * tells a chipped drive from a stock one by what it reports (see the text). */
static void bca_check(void)
{
    u8 bca[64] = {0}, book = 0xFF;
    ui_splash("Reading the disc's BCA...");
    int r = virt_disc_bca(bca, &book);
    bool any = false;
    for (int i = 0; i < 64; i++)
        any |= bca[i] != 0;
    bool recordable = (r & 1) && (book == 1 || book == 2 || book == 3 || book == 9 || book == 0xA || book == 0xE);
    char m[500];
    int col = C_CYAN;
    if (!(r & 1)) {
        snprintf(m, sizeof(m),
                 "The drive wouldn't give the disc's format information, so there is nothing to conclude. A stock "
                 "drive won't read a burned disc at all.");
    } else if (!recordable) {
        snprintf(m, sizeof(m),
                 "This is a pressed disc (book type %X), which has a BCA of its own when it is a Nintendo original. "
                 "Run this on a burned disc that is not a Nintendo backup.",
                 book);
    } else if ((r & 2) && any) {
        snprintf(
            m, sizeof(m),
            "A recordable disc (book type %X) with a BCA: it starts %02X %02X %02X %02X %02X %02X %02X %02X.\n\n"
            "A burned disc has none, so the drive is making one up. That is how a modchip makes a burned Wii game pass "
            "(the BCA of New Super Mario Bros. Wii is the usual one). Likely a modded drive.",
            book, bca[0], bca[1], bca[2], bca[3], bca[4], bca[5], bca[6], bca[7]);
        col = C_YELLOW;
    } else {
        snprintf(m, sizeof(m),
                 "A recordable disc (book type %X) and no BCA from the drive, as it should be. No sign of a modchip "
                 "from this test (a chip that only fakes a BCA for Wii game discs would not show here).",
                 book);
        col = C_GREEN;
    }
    app_redraw(); /* the result sits over the drive list, not the splash */
    ui_message("BCA CHECK", col, m);
}

static void drive_info(void)
{
    u16 rev, dev;
    u32 date;
    bool disc;
    ui_splash("Asking the disc drive...");
    if (!virt_drive_info(&rev, &dev, &date, &disc)) {
        app_redraw();
        ui_message("DISC DRIVE INFO", C_RED,
                   "The disc drive can't be asked here (not available in vWii, and it needs the drive "
                   "access GodModeWii gets on a Wii).");
        return;
    }
    char m[800];
    snprintf(
        m, sizeof(m),
        "What the drive reports:\n\n  Firmware date   %04x-%02x-%02x\n  Revision        %04X\n  Device code     %04X\n  Disc            %s\n  DVD reading     %s\n\n"
        "This is the drive's own ID. Compare it with another console of the same make, or with the drive chip databases "
        "(wiidrives.com). It can't say whether a modchip is fitted: a chip is patched firmware, and no documented value "
        "separates a chipped drive from a stock one.",
        (unsigned)(date >> 16), (unsigned)(date >> 8 & 0xFF), (unsigned)(date & 0xFF), (unsigned)rev, (unsigned)dev,
        disc ? "inserted" : "none",
        date == 0x20081218 ? "no (firmware date 2008-12-18)" : "yes (firmware date isn't 2008-12-18)");
    app_redraw();
    ui_message("DISC DRIVE INFO", C_CYAN, m);
    app_redraw(); /* one box at a time */
    if (disc &&
        ui_confirm(
            "BCA CHECK", C_CYAN,
            "Run the BCA check on the disc in the drive?\n\nPut in a burned disc that is not a copy of a "
            "Nintendo original (a data DVD-R will do). A recordable disc has no BCA, so a drive that returns one for "
            "it is answering for the disc itself, which is what a drive modchip does for a burned Wii game. A guess "
            "from one observation, not proof (idea: 1nicboy)."))
        bca_check();
}

/* The HOME Menu's four bars for a status-report battery byte (about 0xC0 with fresh batteries), using the
 * thresholds of Nintendo's WPAD library: 4 from 0x55, 3 from 0x44, 2 from 0x33, 1 from 0x03. */
static int battery_bars(int raw)
{
    return raw >= 0x55 ? 4 : raw >= 0x44 ? 3 : raw >= 0x33 ? 2 : raw >= 0x03 ? 1 : 0;
}

static size_t battery_line(char *m, size_t size, const char *name, int port, int raw)
{
    int pct = raw * 100 / 0xC0, bars = battery_bars(raw);
    if (pct > 100) pct = 100;
    return snprintf(m, size, "%-13s %d   %3d%%   [%.*s%.*s]\n", name, port, pct, bars, "||||", 4 - bars, "----");
}

/* Battery of each connected controller, as the Wii Remote reports it: a percentage (0 - 100%, finer than the HOME
 * menu's four bars, the same 0 - 192 reading PowerCheck uses) and the four bars beside it. */
static void battery_show(void)
{
    char m[700];
    size_t n = 0;
    m[0] = '\0';
    for (int i = 0, c = INPUT_DeviceCount(); i < c && n + 60 < sizeof(m); i++) {
        input_device d;
        if (!INPUT_DeviceGet(i, &d) || d.battery < 0) continue;
        if (d.kind == INPUT_DEV_WIIMOTE)
            n += battery_line(m + n, sizeof(m) - n, d.name, d.port + 1, WPAD_BatteryLevel(d.port));
        else
            n += snprintf(m + n, sizeof(m) - n, "%-13s %d   %3d%%\n", d.name, d.port + 1, d.battery);
    }
    /* The Balance Board has a channel of its own, which the input library doesn't list. */
    u32 type = 0;
    if (n + 60 < sizeof(m) && WPAD_Probe(WPAD_BALANCE_BOARD, &type) == WPAD_ERR_NONE)
        n += battery_line(m + n, sizeof(m) - n, "Balance Board", 1, WPAD_BatteryLevel(WPAD_BALANCE_BOARD));
    if (!m[0])
        snprintf(m, sizeof(m),
                 "No connected controller reports a battery level.\n\nPress a button on each Wii Remote first.");
    ui_message("CONTROLLER BATTERY", C_CYAN, m);
}

/* #67: an SD Gecko checked end to end: a test file written, read back and compared, then removed, with speeds. */
static void gecko_test(void)
{
    const char *T = "SD GECKO TEST";
    int devs[2], n = 0;
    const char *names[2];
    for (int d = DEV_GCA; d <= DEV_GCB; d++)
        if (g_devs[d].mounted && !vfs_is_readonly(g_devs[d].root)) {
            devs[n] = d;
            names[n++] = g_devs[d].name;
        }
    if (!n) {
        char msg[640];
        snprintf(
            msg, sizeof(msg),
            "No SD Gecko with a readable card was found.\n\nSlot A: %s\nSlot B: %s\n\n"
            "An SD Gecko goes in a GameCube memory card slot (only Wiis that have them). The card has to be FAT32. "
            "Insert it before starting GodModeWii, or use Remount drives in the HOME menu.",
            g_devs[DEV_GCA].note[0] ? g_devs[DEV_GCA].note : "nothing found",
            g_devs[DEV_GCB].note[0] ? g_devs[DEV_GCB].note : "nothing found");
        ui_message(T, C_YELLOW, msg);
        return;
    }
    int r = n == 1 ? 0 : ui_menu("WHICH SD GECKO?", names, NULL, n, 0);
    if (r < 0) return;
    int dev = devs[r];
    char q[300], path[VFS_PATH_MAX];
    snprintf(path, sizeof(path), "%sGodModeWii-gecko-test.bin", g_devs[dev].root);
    snprintf(q, sizeof(q),
             "Write a 4 MB test file to %s, read it back and compare it, then delete it?\n\nNothing "
             "else on the card is touched. It needs 4 MB free.",
             g_devs[dev].name);
    if (!ui_confirm(T, C_CYAN, q)) return;

    const u32 SZ = 4u * 1024 * 1024, CH = 64u * 1024;
    u8 *buf = memalign(32, CH), *rd = memalign(32, CH);
    if (!buf || !rd) {
        free(buf);
        free(rd);
        ui_message(T, C_RED, "Out of memory.");
        return;
    }
    const char *fail = NULL;
    u64 t0 = gettime(), tw = 0, tr = 0;
    vfs_file f;
    ui_busy_begin("Writing the test file...");
    if (!vfs_open_write(&f, path))
        fail = "Couldn't create the test file (is the card write-protected?).";
    else {
        vfs_unbuffered(&f);
        for (u32 done = 0; done < SZ && !fail; done += CH) {
            for (u32 i = 0; i < CH; i++)
                buf[i] = (u8)((done + i) * 2654435761u >> 24);
            if (vfs_write(&f, buf, CH) != (s32)CH) fail = "Writing failed part way (is the card full?).";
            ui_busy_progress(done + CH, SZ * 2);
        }
        if (!vfs_close_checked(&f) && !fail) fail = "Closing the test file failed.";
    }
    tw = gettime() - t0;
    u32 bad = 0;
    if (!fail) {
        t0 = gettime();
        if (!vfs_open_read(&f, path))
            fail = "Couldn't open the test file again to read it.";
        else {
            vfs_unbuffered(&f);
            for (u32 done = 0; done < SZ && !fail; done += CH) {
                if (vfs_read(&f, rd, CH) != (s32)CH) {
                    fail = "Reading it back failed part way.";
                    break;
                }
                for (u32 i = 0; i < CH; i++)
                    if (rd[i] != (u8)((done + i) * 2654435761u >> 24)) bad++;
                ui_busy_progress(SZ + done + CH, SZ * 2);
            }
            vfs_close(&f);
        }
        tr = gettime() - t0;
    }
    ui_busy_end();
    vfs_remove(path, false);
    free(buf);
    free(rd);

    char msg[400];
    u32 wms = ticks_to_millisecs(tw), rms = ticks_to_millisecs(tr);
    if (fail)
        snprintf(msg, sizeof(msg), "%s\n\n%s", g_devs[dev].name, fail);
    else
        snprintf(msg, sizeof(msg), "%s\n\nWrite: %u KB/s\nRead: %u KB/s\n\n%s", g_devs[dev].name,
                 wms ? (unsigned)(4096u * 1000 / wms) : 0, rms ? (unsigned)(4096u * 1000 / rms) : 0,
                 bad ? "The data read back was DIFFERENT from what was written." : "All 4 MB read back the same.");
    if (bad) {
        size_t l = strlen(msg);
        snprintf(msg + l, sizeof(msg) - l, " (%u bytes differ)", (unsigned)bad);
    }
    ui_message(T, fail || bad ? C_RED : C_GREEN, msg);
}

enum {
    C_INFO,
    C_BOOT,
    C_SETTING,
    C_BATTERY,
    C_DRIVE,
    C_PADTEST,
    C_SAFEZONE,
    C_GPU,
    C_RAM,
    C_GECKO,
    C_DISC_STRESS,
    C_NAND_WRITE,
    C_HBC_REBORN,
    C_HBC_ORIGINAL,
    C_GMW_CHANNEL,
    C_QUICK,
    C_WIILINK,
    C_SYSCH,
    C_TITLES,
    C_CIOS,
    C_PATCHED_IOS,
    C_COUNT
};

static const char *const ITEM_NAME[C_COUNT] = {
    "Show console info (model, region, boot2)",
    "Check boot1 / boot2 (reads the NAND chip)",
    "Edit setting.txt (region, model, serial)",
    "Controller battery levels",
    "Disc drive info (firmware ID)",
    "Controller test (buttons, sticks, triggers)",
    "Safe zone test (TV overscan, corners)",
    "GPU stress test (dots, fog, textures)",
    "RAM test (bad memory, dots, crashes)",
    "SD Gecko test (write, read back, speed)",
    "Disc drive stress test (Risky Mode)",
    "NAND write test (Risky Mode)",
    "Install / update HBC Reborn (latest, from GitHub)",
    "Install the original Homebrew Channel (1.1.4, FIX94)",
    "Install the GodModeWii channel (forwarder, from GitHub)",
    "Quick install apps (Priiloader, Homebrew Browser, ...)",
    "Install WiiLink channels (not affiliated with WiiLink)",
    "Restore system channels (EULA, Mii, Shop, ...)",
    "Titles on the Wii (delete, move to the SD card)",
    "Install the latest d2x cIOS (1 click, Wii or vWii)",
    "Install patched IOS (scan, then the missing ones)",
};

static bool item_on(int id)
{
    switch (id) {
    case C_BOOT:
        return !g_is_dolphin && !g_is_vwii;
    case C_DRIVE:
    case C_GECKO:
    case C_DISC_STRESS:
        return !g_is_vwii;
    case C_CIOS:
    case C_PATCHED_IOS:
    case C_WIILINK:
    case C_SYSCH:
    case C_TITLES:
        return !g_is_dolphin;
    default:
        return true;
    }
}

static void item_run(int id)
{
    switch (id) {
    case C_INFO:
        app_redraw(); /* the menu would show through behind the info box */
        show_info();
        break;
    case C_BOOT: {
        char out[700];
        int ok = nanddump_boot_report(out, sizeof(out));
        app_redraw();
        ui_message(ok == 0 ? "BOOT1 / BOOT2" : "BOOT1 / BOOT2: COULDN'T READ", ok == 0 ? C_CYAN : C_RED, out);
        break;
    }
    case C_SETTING:
        setting_editor();
        break;
    case C_BATTERY:
        app_redraw(); /* as for the console info: no menu behind the box */
        battery_show();
        break;
    case C_DRIVE:
        drive_info();
        break;
    case C_PADTEST:
        padtest_run();
        break;
    case C_SAFEZONE:
        safezone_run();
        break;
    case C_GPU:
        gputest_run();
        break;
    case C_RAM:
        memtest_run();
        break;
    case C_GECKO:
        gecko_test();
        break;
    case C_DISC_STRESS:
        discdump_stress_test();
        break;
    case C_NAND_WRITE:
        nand_test_menu();
        break;
    case C_HBC_REBORN:
        hbcreborn_install();
        break;
    case C_HBC_ORIGINAL:
        hbc_original_install();
        break;
    case C_GMW_CHANNEL:
        gmw_forwarder_install();
        break;
    case C_QUICK:
        quickinstall_run();
        break;
    case C_WIILINK:
        wiilink_install();
        break;
    case C_SYSCH:
        sysch_restore();
        break;
    case C_TITLES:
        titlemgr_run();
        break;
    case C_CIOS:
        cios_install();
        break;
    case C_PATCHED_IOS:
        ios_patched_install();
        break;
    }
}

typedef struct {
    const char *entry, *title;
    int n;
    int ids[8];
} group_t;

static const group_t GROUPS[] = {
    {"Info...", "INFO", 5, {C_INFO, C_BOOT, C_DRIVE, C_BATTERY, C_SETTING}},
    {"Tests...", "TESTS", 7, {C_PADTEST, C_SAFEZONE, C_GPU, C_RAM, C_GECKO, C_DISC_STRESS, C_NAND_WRITE}},
    {"Homebrew and channels...",
     "HOMEBREW AND CHANNELS",
     7,
     {C_HBC_REBORN, C_HBC_ORIGINAL, C_GMW_CHANNEL, C_QUICK, C_WIILINK, C_SYSCH, C_TITLES}},
    {"IOS and cIOS...", "IOS AND cIOS", 2, {C_CIOS, C_PATCHED_IOS}},
};
#define NGROUPS ((int)(sizeof(GROUPS) / sizeof(GROUPS[0])))

/* One group's items; true when HOME was pressed, to leave every menu. */
static bool group_run(const group_t *g)
{
    int sel = 0;
    for (;;) {
        const char *items[8];
        bool on[8];
        for (int i = 0; i < g->n; i++) {
            items[i] = ITEM_NAME[g->ids[i]];
            on[i] = item_on(g->ids[i]);
        }
        app_redraw(); /* over the drive list, as the HOME menu is */
        int r = ui_menu_ex(g->title, items, on, g->n, sel, "A Select   B Back");
        if (r < 0) return r == UI_MENU_HOME;
        sel = r;
        app_redraw(); /* each item's own box or screen starts clean, not over this menu */
        item_run(g->ids[r]);
    }
}

bool sysinfo_run(void)
{
    int sel = 0;
    for (;;) {
        const char *items[NGROUPS + 1];
        bool on[NGROUPS + 1];
        for (int i = 0; i < NGROUPS; i++) {
            items[i] = GROUPS[i].entry;
            on[i] = true;
        }
        items[NGROUPS] = "Set up this Wii, step by step (cIOS, IOS, HBC, Priiloader...)";
        on[NGROUPS] = !g_is_dolphin;
        app_redraw();
        int r = ui_menu_ex("CONSOLE", items, on, NGROUPS + 1, sel, "A Select   B Back");
        if (r < 0) return r == UI_MENU_HOME;
        sel = r;
        if (r == NGROUPS) {
            setupwiz_run();
            if (launch_pending()) return true; /* Priiloader's installer: leave the menus so it can start */
            continue;
        }
        if (group_run(&GROUPS[r])) return true;
    }
}
