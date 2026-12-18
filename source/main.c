/*
 * GodModeWii - a GodMode9-style, text-only file manager for the Wii and the
 * Wii U's vWii mode. See README.md for credits and the brick-risk warning.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <gccore.h>
#include <ogc/es.h>
#include <ogc/ipc.h>
#include <ogc/wiilaunch.h>
#include <ogc/lwp_watchdog.h>
#include <ogc/libversion.h>
#include <wiiuse/wpad.h>
#include <wiiupdate.h>
#include <network.h>

#include "app.h"
#include "filetools.h"
#include "favorites.h"
#include "zipwrite.h"
#include "ui.h"
#include "pda.h"
#include "sfx.h"
#include "wiilight.h"
#include "colors.h"
#include "alarm.h"
#include "input.h"
#include "vfs.h"
#include "risk.h"
#include "ftp.h"
#include "iospatch.h"
#include "ahbprot.h"
#include "launch.h"
#include "arcfs.h"
#include "irremote.h"
#include "bootopts.h"
#include "pointer.h"

/* Stay on the IOS the loader started us with (IOS58 under the Homebrew
 * Channel). Reloading IOS would drop the HW_AHBPROT access the NAND
 * permission patch needs. Same trick as FSToolBox-Mod. */
s32 __IOS_LoadStartupIOS(void)
{
    return 0;
}

#ifdef _LIBOGC2_REVISION_
extern void *__myArena1Hi;

/* libogc2 clears the top 1 MiB of MEM1 (its kernel heap) as it starts, which turned a forwarder's splash picture
 * there green: the arena ends below it. */
void __SYS_PreInit(void)
{
    if (*(u32 *)0x80003110 > 0x81700000) __myArena1Hi = (void *)0x81700000;
}
#endif

/* Reset and Power leave, unless they are working the menus (no controller there, or set to always) */
static void on_reset(void)
{
    if (!input_console_nav()) g_quit_request = true;
}
static void on_power(void)
{
    if (input_console_nav()) {
        input_console_power();
        return;
    }
    g_quit_request = true;
    g_power_request = true;
}

static bool detect_dolphin(void)
{
    s32 fd = IOS_Open("/dev/dolphin", IPC_OPEN_NONE);
    if (fd >= 0) {
        IOS_Close(fd);
        return true;
    }
    return false;
}

/* From Priiloader: the vWii NandLoader titles only exist on a Wii U. */
static bool detect_vwii(void)
{
    u32 x = 0;
    s32 ret = ES_GetTitleContentsCount(0x0000000100000200ll, &x);
    return ret >= 0 && x > 0;
}

/* exit() returns through the stub HBC leaves behind. A forwarder channel leaves none, so HBC is
 * then started by title ID, newest first, as USB Loader GX does. */
static void exit_to_loader(void)
{
    static const u64 hbc[] = {0x000100014F484243ll, 0x000100014C554C5All, 0x00010001AF1BF516ll, 0x000100014A4F4449ll,
                              0x0001000148415858ll};
    if (!memcmp((const void *)0x80001804, "STUBHAXX", 8)) exit(0);
    ui_splash_status("Starting the Homebrew Channel...");
    WII_Initialize();
    for (size_t i = 0; i < sizeof(hbc) / sizeof(hbc[0]); i++)
        WII_LaunchTitle(hbc[i]);
    SYS_ResetSystem(SYS_RETURNTOMENU, 0, 0);
}

/* Asking GitHub whether a newer release is out runs on its own thread from start-up on, so the start isn't held
 * up by the network; the app asks about it once it's in (update_poll), and any failure just stays quiet. */
static bool update_asked;

/* Called from the browser's idle loop: true when the user chose to install the update that came in. */
bool update_poll(void)
{
    if (update_asked || WIIUPDATE_State() == WIIUPDATE_CHECKING) return false;
    update_asked = true;
    if (!WIIUPDATE_TakeNotice()) return false;
    char text[300];
    if (WIIUPDATE_CanInstall()) {
        snprintf(text, sizeof text,
                 "%s\n\nUpdate now? GodModeWii will download it, install it over this copy and "
                 "return to the loader.",
                 WIIUPDATE_Message());
        return ui_confirm("UPDATE AVAILABLE", C_GREEN, text);
    }
    snprintf(text, sizeof text, "%s\n\nDownload it from\n%s", WIIUPDATE_Message(), WIIUPDATE_Url());
    ui_message("UPDATE AVAILABLE", C_GREEN, text);
    return false;
}

/* A crash is saved on the card as a small record (registers and call-stack addresses: no files, names or drive
 * contents); nothing leaves the Wii unless the user says yes at the next start. */
#define CRASH_DSN "https://985ab75a63b7d4b4827b9a39793bd00f@o107347.ingest.us.sentry.io/4512624568303616"

static void crash_report_init(void)
{
    WIIUPDATE_CrashInit("GodModeWii", GMW_VERSION, CRASH_DSN, GMW_DIR "/crash.bin");
}

/* If the last run crashed, ask whether to send the report. No keeps nothing: the record is deleted. */
static void crash_report_offer(void)
{
    if (!WIIUPDATE_CrashPending()) return;
    if (!ui_confirm("GODMODEWII CRASHED", C_RED,
                    "GodModeWii crashed the last time it ran. Send the crash report to help fix it?\n\n"
                    "It holds the error, the program's registers and the call-stack addresses, the version, and "
                    "the Wii's IP address as any internet request does. No files or names.")) {
        WIIUPDATE_CrashDiscard();
        return;
    }
    WIIUPDATE_Wait(30000); /* the start-up update check, if it is still running */
    ui_splash("Sending the crash report...");
    int st = WIIUPDATE_CrashSend();
    app_redraw();
    if (st >= 200 && st < 300)
        ui_message("CRASH REPORT SENT", C_GREEN, "Thank you.");
    else if (st >= 400 && st < 500 && st != 429)
        ui_message("CRASH REPORT", C_RED, "The report was refused, so it was dropped.");
    else
        ui_message("CRASH REPORT", C_RED, "Couldn't send it. You'll be asked again the next time it starts.");
}

/* The "Check for updates now" menu item: asks GitHub again (the start-up check can fail quietly) and says what it
 * found. True when there is a newer one and the user chose to install it. */
bool update_manual(void)
{
    WIIUPDATE_Wait(30000); /* the start-up check, if it is still running */
    ui_splash("Checking for updates...");
    if (WIIUPDATE_Start("quatric", "GodModeWii", GMW_VERSION) < 0) {
        app_redraw(); /* the boxes sit over the drive list, not the splash */
        ui_message("UPDATE", C_RED, "Couldn't start the check.");
        return false;
    }
    while (WIIUPDATE_State() == WIIUPDATE_CHECKING)
        if (DetectInput(IN_DOWN) & WPAD_BUTTON_B) {
            WIIUPDATE_Cancel();
            app_redraw();
            ui_message("UPDATE", C_YELLOW, "Cancelled.");
            return false;
        }
    update_asked = true; /* this answer replaces the start-up one */
    app_redraw();
    wiiupdate_state st = WIIUPDATE_State();
    char text[300];
    if (st == WIIUPDATE_UP_TO_DATE) {
        snprintf(text, sizeof text, "GodModeWii %s is the newest release.", GMW_VERSION);
        ui_message("UPDATE", C_GREEN, text);
        return false;
    }
    if (st != WIIUPDATE_AVAILABLE) {
        ui_message("UPDATE", C_RED,
                   "Couldn't reach GitHub (no network, or it didn't answer). Check the Wi-Fi and try again.");
        return false;
    }
    WIIUPDATE_TakeNotice();
    if (WIIUPDATE_CanInstall()) {
        snprintf(text, sizeof text,
                 "%s\n\nUpdate now? GodModeWii will download it, install it over this copy and "
                 "return to the loader.",
                 WIIUPDATE_Message());
        return ui_confirm("UPDATE AVAILABLE", C_GREEN, text);
    }
    snprintf(text, sizeof text, "%s\n\nDownload it from\n%s", WIIUPDATE_Message(), WIIUPDATE_Url());
    ui_message("UPDATE AVAILABLE", C_GREEN, text);
    return false;
}

/* Download and install the update update_poll found. B cancels the download. Returns true when it is installed. */
bool install_update(void)
{
    if (WIIUPDATE_Install() < 0) return false;

    wiiupdate_install_state st, drawn = WIIUPDATE_INSTALL_DONE;
    int shown = -1;

    while ((st = WIIUPDATE_InstallState()) == WIIUPDATE_INSTALL_DOWNLOADING || st == WIIUPDATE_INSTALL_EXTRACTING) {
        int pct = WIIUPDATE_Progress();
        if (pct != shown) {
            char status[96];
            snprintf(status, sizeof status, "%s %s...  %d%%%s",
                     st == WIIUPDATE_INSTALL_DOWNLOADING ? "Downloading" : "Installing", WIIUPDATE_Latest(), pct,
                     st == WIIUPDATE_INSTALL_DOWNLOADING ? "   B  Cancel" : "");
            if (st != drawn) { /* the whole splash once per stage, then only the line and the bar */
                ui_splash(status);
                drawn = st;
            } else {
                ui_splash_status(status);
            }
            ui_bar(ui_rows() / 2 + 3, (ui_cols() - 50) / 2, 50, pct, C_GREEN);
            shown = pct;
        }
        ui_tip_keys();
        if (DetectInput(IN_DOWN) & WPAD_BUTTON_B) WIIUPDATE_Cancel();
    }

    WIIUPDATE_Wait(5000);
    ui_splash("");

    char text[200];
    if (st == WIIUPDATE_INSTALL_DONE) {
        snprintf(text, sizeof text, "GodModeWii %s is installed. Press A to return to the loader.", WIIUPDATE_Latest());
        ui_message("UPDATED", C_GREEN, text);
        return true;
    }

    snprintf(text, sizeof text, "The update could not be installed (%s). This copy is unchanged.",
             WIIUPDATE_InstallError());
    app_redraw();
    ui_message("UPDATE FAILED", C_RED, text);
    return false;
}

int main(int argc, char **argv)
{
    ui_init();
    ui_splash("Starting...");

    g_is_dolphin = detect_dolphin();
    g_is_vwii = detect_vwii();

    SYS_SetResetCallback(on_reset);
    SYS_SetPowerCallback(on_power);

    /* Started without HW_AHBPROT off (no <ahb_access/>, a forwarder, another loader): turn it off. */
    if (!AHBPROT_DISABLED && !g_is_dolphin) ahbprot_disable();

    /* NAND permissions: the same ISFS patch FSToolBox-Mod applies, and only
     * that one (the hash / identify / setuid patches are not needed here). */
    /* the scan is pointless (and very slow) in an emulator */
    if (AHBPROT_DISABLED && !g_is_dolphin) g_nand_full = iospatch_isfs() > 0;

    input_init();
    wiilight_init();
    WIIUPDATE_SetAppPath(argc > 0 ? argv[0] : NULL);
    WIIUPDATE_SetUserAgent("GodModeWii/" GMW_VERSION
                           " ( https://github.com/quatric/GodModeWii )"); /* MusicBrainz asks for it */
#ifndef GMW_AUTOTEST
    WIIUPDATE_Start("quatric", "GodModeWii", GMW_VERSION); /* in the background; see update_poll */
#endif

    ui_splash("Looking for drives...");
    u64 began = ticks_to_millisecs(gettime());
    risk_startup_poll_begin();
    vfs_init();
    bool toggled = risk_startup_poll_end(2000, began);
    risk_load_forced();

    /* what is kept on the card, now that it's mounted: sounds, light, theme, alarm */
    sfx_load_setting();
    ui_saver_load();
    input_console_load();
    ptr_ir_load_setting();
    wiilight_load_setting();
    colors_load();
    alarm_load();
    sfx_play(SFX_STARTUP); /* the soft tick of B; in TiVo mode, the TiVo Central chime */
    wiilight_pattern(WL_DISC_CLOSE);

    if (toggled) {
        bool saved = risk_toggle_forced();
        if (!saved)
            ui_message("RISKY MODE", C_RED, "Could not save the setting. Is the SD card writable?");
        else if (risk_forced())
            ui_message(
                "RISKY MODE FORCED ON", C_RED,
                "Dangerous permissions are now ALWAYS enabled, and stay that way every time this program starts. "
                "Nothing will ask for a warning or code first.");
        else
            ui_message("RISKY MODE OFF", C_GREEN,
                       "Dangerous permissions are no longer forced. Risky changes ask for the warning and code again.");
    }
    /* already forced on from an earlier start: no dialog again (it was shown when it was turned on) */

#ifndef GMW_AUTOTEST
    crash_report_init();
    crash_report_offer();
#endif

    /* 1 (Y on other pads) held while starting: straight to the IR remote */
    if (irremote_shortcut_held()) irremote_run(true);

#ifdef GMW_AUTOTEST
    /* Test builds only: open each path listed in sd:/gmwtest.txt (the viewers dump the screen),
     * then stop. */
    {
        extern bool media_open(const char *path);

        FILE *tf = fopen("sd:/gmwtest.txt", "r");
        char line[512];

        while (tf && fgets(line, sizeof line, tf)) {
            line[strcspn(line, "\r\n")] = 0;
            if (!line[0]) continue;
            /* the next layout opens paused on this frame */
            if (!strncmp(line, "@frame ", 7)) {
                extern int g_lyt_test_frame;
                g_lyt_test_frame = atoi(line + 7);
                continue;
            }
            /* "@wad2bin <wad> <keys> [null]": a wad2bin conversion with fixed keys */
            if (!strncmp(line, "@wad2bin ", 9)) {
                extern void wad2bin_autotest(const char *wad, const char *keyfile, bool null_key);
                char wad[256], keyf[256], nk[8] = "";
                if (sscanf(line + 9, "%255s %255s %7s", wad, keyf, nk) >= 2)
                    wad2bin_autotest(wad, keyf, !strcmp(nk, "null"));
                continue;
            }
            /* "@waddump <title folder or content.bin> <out.wad>": a WAD backup */
            if (!strncmp(line, "@waddump ", 9)) {
                extern void waddump_autotest(const char *src, const char *out);
                char src[400], dst[256];
                if (sscanf(line + 9, "%399s %255s", src, dst) == 2) waddump_autotest(src, dst);
                continue;
            }
            /* "@waddumppart <source> <out.wad> <part> <per>": one part of a DLC backup (per 0: one WAD) */
            if (!strncmp(line, "@waddumppart ", 13)) {
                extern void waddump_part_autotest(const char *src, const char *out, int part, int per);
                char src[400], dst[256];
                int part, per;
                if (sscanf(line + 13, "%399s %255s %d %d", src, dst, &part, &per) == 4)
                    waddump_part_autotest(src, dst, part, per);
                continue;
            }
            /* "@wadsplit <wad> <dir> <per>", "@wadlayout <wad>", "@wadinstall <wad>" (to the NAND, no questions) */
            if (!strncmp(line, "@wadsplit ", 10)) {
                extern void wadsplit_autotest(const char *wad, const char *dir, int per);
                char wad[256], dir[256];
                int per;
                if (sscanf(line + 10, "%255s %255s %d", wad, dir, &per) == 3) wadsplit_autotest(wad, dir, per);
                continue;
            }
            if (!strncmp(line, "@wadlayout ", 11)) {
                extern void wadlayout_autotest(const char *wad);
                wadlayout_autotest(line + 11);
                continue;
            }
            if (!strncmp(line, "@wadinstall ", 12)) {
                extern void wadinstall_autotest(const char *wad);
                wadinstall_autotest(line + 12);
                continue;
            }
            /* "@copy" / "@move <source> <target folder> [skip|overwrite]": a paste, logged */
            if (!strncmp(line, "@copy ", 6) || !strncmp(line, "@move ", 6)) {
                extern void ops_autotest(const char *src, const char *dst_dir, bool cut, const char *policy);
                char src[256], dst[256], pol[16] = "overwrite";
                if (sscanf(line + 6, "%255s %255s %15s", src, dst, pol) >= 2)
                    ops_autotest(src, dst, line[1] == 'm', pol);
                continue;
            }
            /* "@databin <title id> <out>": a save exported as data.bin with a test console's keys */
            if (!strncmp(line, "@databin ", 9)) {
                extern void databin_autotest(const char *tid, const char *out);
                char t[32], dst[256];
                if (sscanf(line + 9, "%31s %255s", t, dst) == 2) databin_autotest(t, dst);
                continue;
            }
            /* "@dbimport <data.bin>": a save copied back to the NAND */
            if (!strncmp(line, "@dbimport ", 10)) {
                extern void databin_import_autotest(const char *path);
                char src[400];
                if (sscanf(line + 10, "%399s", src) == 1) databin_import_autotest(src);
                continue;
            }
            /* "@theme install|convert <path>": the Wii Menu theme installer, answering yes */
            if (!strncmp(line, "@theme ", 7)) {
                extern void theme_autotest(const char *cmd, const char *path);
                char cmd[16], tp[400];
                if (sscanf(line + 7, "%15s %399s", cmd, tp) == 2) theme_autotest(cmd, tp);
                continue;
            }
            /* "@colors <n>": theme n, then a sample screen saved like a viewer's */
            if (!strncmp(line, "@colors ", 8)) {
                extern void colors_autotest(int i);
                extern bool ui_test_dump(void);
                colors_autotest(atoi(line + 8));
                ui_clear();
                ui_bg(C_BLUE);
                ui_color(C_WHITE, true);
                ui_field(0, 0, ui_cols() - 1, " GodModeWii  theme test");
                ui_reset();
                ui_goto(2, 2);
                ui_color(C_CYAN, true);
                printf("Heading");
                ui_goto(3, 2);
                ui_color(C_WHITE, false);
                printf("normal text");
                ui_goto(4, 2);
                ui_bg(C_CYAN);
                ui_color(C_BLACK, false);
                printf(" selected row ");
                ui_reset();
                ui_goto(5, 2);
                ui_color(C_GREEN, true);
                printf("done");
                ui_goto(6, 2);
                ui_color(C_YELLOW, true);
                printf("warning");
                ui_goto(7, 2);
                ui_color(C_RED, true);
                printf("error");
                ui_goto(8, 0);
                ui_bg(C_GREEN);
                ui_color(C_BLACK, false);
                printf(" green bar ");
                ui_reset();
                ui_test_dump();
                continue;
            }
            /* "@irremote": every device in irdb.xml read and encoded, a timed send, the remote's screen */
            if (!strcmp(line, "@irremote")) {
                extern void irremote_autotest(void);
                irremote_autotest();
                continue;
            }
            /* "@pride": the Pride theme on the drive list, a folder and a dialog */
            if (!strcmp(line, "@pride")) {
                extern void app_pride_autotest(void);
                app_pride_autotest();
                continue;
            }
            /* "@clock" / "@alarm": the clock and calendar, the alarm's screen, saved like a viewer's */
            if (!strcmp(line, "@clock")) {
                extern void clock_run(void);
                clock_run();
                continue;
            }
            /* "@saver": a screen, the screensaver over it, and the screen back after a press */
            if (!strcmp(line, "@saver")) {
                ui_clear();
                ui_color(C_YELLOW, true);
                ui_field(4, 4, 40, "The screen under the screensaver");
                ui_reset();
                ui_test_dump();
                ui_saver_start();
                for (int i = 0; i < 120; i++)
                    DetectInput(IN_DOWN);
                ui_test_dump();
                ui_saver_input(true);
                DetectInput(IN_DOWN);
                ui_test_dump();
                continue;
            }
            if (!strcmp(line, "@draw")) {
                draw_run();
                continue;
            }
            if (!strcmp(line, "@alarm")) {
                extern void alarm_menu(void);
                alarm_menu();
                continue;
            }
            /* "@calc KEY KEY ...": the calculator's keys by label, each answer logged, the screen saved */
            if (!strncmp(line, "@calc ", 6)) {
                extern void calc_autotest(const char *keys);
                calc_autotest(line + 6);
                continue;
            }
            /* "@zip <out.zip> <path>": that file or folder zipped; "@fav <path>": made a favorite, the list logged */
            if (!strncmp(line, "@zip ", 5)) {
                char outp[VFS_PATH_MAX], src[VFS_PATH_MAX], err[VFS_PATH_MAX + 96] = "";
                if (sscanf(line + 5, "%511s %511s", outp, src) == 2) {
                    char *pp[1] = {src};
                    bool ok = zip_create(pp, 1, outp, err, sizeof(err));
                    FILE *lf = fopen("sd:/gmwtest.log", "a");
                    if (lf) {
                        fprintf(lf, "zip: %d %s\n", ok, err);
                        fclose(lf);
                    }
                }
                continue;
            }
            if (!strncmp(line, "@fav ", 5)) {
                char prog[VFS_PATH_MAX];
                bool ok = fav_program(line + 5, prog, sizeof(prog)) && fav_add(prog);
                FILE *lf = fopen("sd:/gmwtest.log", "a");
                if (lf) {
                    fprintf(lf, "fav: %d count %d\n", ok, fav_count());
                    for (int i = 0; i < fav_count(); i++)
                        fprintf(lf, "fav: %s = %s\n", fav_name(i), fav_path(i));
                    fclose(lf);
                }
                continue;
            }
            /* "@titleinfo <path>": a title's info screen (a WAD, TMD, ticket or a NAND / emuNAND title folder) */
            if (!strncmp(line, "@titleinfo ", 11)) {
                titleinfo_show(line + 11);
                continue;
            }
            /* "@miis": the Mii plaza and parade, a QR code on the screen and as a PNG */
            if (!strcmp(line, "@miis")) {
                extern void mii_autotest(void);
                mii_autotest();
                continue;
            }
            /* "@sweeper": Bad Block Sweeper's board, from the bad blocks of a nand.bin on the card */
            if (!strcmp(line, "@sweeper")) {
                extern void sweeper_autotest(void);
                sweeper_autotest();
                continue;
            }
            /* "@tivo": TiVo mode on (its dialog saved like a viewer's), a few of its sounds, then off again */
            if (!strcmp(line, "@tivo") || !strcmp(line, "@tivo once")) {
                FILE *lg = fopen("sd:/gmwtest.log", "a"); /* as loaded at start (it's saved on the card) */
                if (lg) {
                    fprintf(lg, "tivo at start: %d\n", sfx_tivo());
                    fclose(lg);
                }
                for (int k = 0; k < (line[5] ? 1 : 2); k++) {
                    bool saved = sfx_tivo_toggle();
                    ui_tivo_dialog(sfx_tivo(), saved, sfx_enabled());
                    sfx_wait();
                    if (sfx_tivo()) {
                        static const int ids[] = {SFX_CLICK, SFX_LONGTAP, SFX_PAGEUP, SFX_PAGEDOWN, SFX_UPDOWN};
                        for (int j = 0; j < 5; j++) {
                            sfx_play(ids[j]);
                            sfx_wait();
                        }
                    }
                }
                continue;
            }
            /* "@discdump [part MB] [bad lba] [bad count] [stop]": the disc dumper */
            if (!strncmp(line, "@discdump", 9)) {
                extern void discdump_autotest(const char *args);
                discdump_autotest(line + 9);
                continue;
            }
            if (!strncmp(line, "@discstress ", 12)) {
                extern void discdump_stress_autotest(const char *args);
                discdump_stress_autotest(line + 12);
                continue;
            }
            if (!strcmp(line, "@nandtest")) {
                extern void sysinfo_nandtest_autotest(void);
                sysinfo_nandtest_autotest();
                continue;
            }
            if (!strcmp(line, "@saves")) {
                extern void savemgr_autotest(void);
                savemgr_autotest();
                continue;
            }
            if (!strcmp(line, "@disc")) {
                extern void virt_disc_autotest(void);
                virt_disc_autotest();
                continue;
            }
            /* "@setting": setting.txt read, a field written and put back; "@hbcreborn <ID>": that install */
            if (!strcmp(line, "@setting")) {
                extern void setting_autotest(void);
                setting_autotest();
                continue;
            }
            if (!strncmp(line, "@hbcreborn ", 11)) {
                extern void hbcreborn_autotest(const char *id);
                hbcreborn_autotest(line + 11);
                continue;
            }
            if (!strncmp(line, "@text ", 6)) {
                extern void app_textview_autotest(const char *path);
                app_textview_autotest(line + 6);
                continue;
            }
            /* one wiiload upload (sent from the PC), logged */
            if (!strcmp(line, "@wiiload")) {
                extern bool wiiload_run(char *launch, size_t launchsz);
                char prog[512] = "";
                wiiload_run(prog, sizeof prog);
                continue;
            }

            bool ok = media_open(line);
            /* note how far into the path it got: each archive level, then the file */
            FILE *lg = fopen("sd:/gmwtest.log", "a");
            if (lg) {
                char part[512];
                for (char *bar = strchr(line, '|'); bar; bar = strchr(bar + 1, '|')) {
                    snprintf(part, sizeof part, "%.*s|/", (int)(bar - line), line);
                    vfs_entry *list;
                    int n = -1;
                    bool listed = vfs_list_visible(part, &list, &n);
                    fprintf(lg, "  list %s: %s (%d)%s%s\n", part, listed ? "ok" : "failed", n, listed ? "" : " ",
                            listed ? "" : arcfs_error());
                    if (listed) free(list);
                }
                vfs_file vf;
                bool rd = vfs_open_read(&vf, line);
                if (rd) vfs_close(&vf);
                fprintf(lg, "%s: viewer %s, file %s\n", line, ok ? "opened" : "failed", rd ? "readable" : "unreadable");
                fclose(lg);
            }
        }

        if (tf) fclose(tf);

        FILE *done = fopen("sd:/gmwtest.done", "w");
        if (done) fclose(done);
        vfs_shutdown();
        for (;;)
            VIDEO_WaitVSync();
    }
#endif
    int mode = app_run();

    ui_splash("Unmounting...");
    risk_lock();
    WIIUPDATE_Cancel(); /* a check still running is dropped */
    /* ...but its thread can be inside a call that doesn't look at the cancel (the network's DHCP set-up, a DNS
     * lookup), and leaving while it waits on IOS can end in a DSI on exit (issue #9, seen in other apps that use
     * libwiiupdate too). Wait for it to end, up to 15 s; B leaves at once. */
    u64 t0 = gettime();
    WIIUPDATE_Wait(300);
    if (ticks_to_millisecs(diff_ticks(t0, gettime())) >= 300) {
        ui_splash("Waiting for the update check to stop...   B  Exit now");
        for (int i = 0; i < 150; i++) {
            u64 t1 = gettime();
            WIIUPDATE_Wait(100);
            if (ticks_to_millisecs(diff_ticks(t1, gettime())) < 100) break; /* it returned early: the thread ended */
            if (DetectInput(IN_DOWN) & WPAD_BUTTON_B) break;
        }
        ui_splash("Unmounting...");
    }
    /* Each stage names itself, so a hang on a real Wii says where it stopped. */
    ui_splash_status("Unmounting... (network)");
    ftp_net_shutdown();
    ui_splash_status("Unmounting... (drives)");
    vfs_shutdown();
    ui_splash_status("Unmounting... (controllers)");
    input_shutdown();

    switch (mode) {
    case EXIT_POWEROFF:
        SYS_ResetSystem(SYS_POWEROFF, 0, 0);
        break;
    case EXIT_RESTART:
        /* the vWii NandLoader hands control back to the Wii U menu */
        if (g_is_vwii) WII_LaunchTitle(0x0000000100000200ll);
        SYS_ResetSystem(SYS_RESTART, 0, 0);
        break;
    case EXIT_MENU:
        priiloader_magic(false); /* the Wii Menu itself, even when Priiloader autoboots something else */
        SYS_ResetSystem(SYS_RETURNTOMENU, 0, 0);
        break;
    case EXIT_PRIILOADER:
        priiloader_magic(true);
        SYS_ResetSystem(SYS_RETURNTOMENU, 0, 0);
        break;
    case EXIT_BOOTMII:
        bootmii_boot(); /* only comes back if IOS254 wouldn't load */
        SYS_ResetSystem(SYS_RETURNTOMENU, 0, 0);
        break;
    case EXIT_LAUNCH:
        launch_go(); /* only comes back if nothing was loaded */
        SYS_ResetSystem(SYS_RETURNTOMENU, 0, 0);
        break;
    default:
        exit_to_loader();
    }
    return 0;
}
