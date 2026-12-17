/*
 * Set up this Wii (#15): runs the installers GodModeWii already has, one after the other, in the order a softmod
 * guide would. Each step says what it does and asks first; it can be skipped, and B or Stop ends the wizard. The
 * installers keep all their own checks (a Wii mini refused, the NAND guards, checksums, their own confirmations).
 * No USB loader or media player is offered: the steps are the essentials, as agreed on the issue. Priiloader comes
 * last: its installer is downloaded and, if wanted, started as GodModeWii closes, since only it can install itself.
 */
#include <stdio.h>
#include <string.h>

#include "setupwiz.h"
#include "app.h"
#include "setting.h"
#include "nanddump.h"
#include "cios.h"
#include "hbcreborn.h"
#include "quickinstall.h"
#include "bootopts.h"
#include "launch.h"
#include "ui.h"
#include "vfs.h"

#define T "SET UP THIS WII"

typedef enum { ST_NAND, ST_CIOS, ST_IOS, ST_SYSCH, ST_HBC, ST_WIILINK, ST_PRII, ST_N } step_t;

static const struct {
    const char *name, *about;
    bool on_vwii;
} STEPS[ST_N] = {
    [ST_NAND] = {"Back up the NAND",
                 "A copy of the Wii's whole NAND and its keys, so it can be put back with BootMii if anything goes "
                 "wrong. Strongly suggested before the installs that follow. It takes a few minutes and about "
                 "529 MB on the SD card or USB drive.",
                 false},
    [ST_CIOS] = {"Install the latest d2x cIOS",
                 "The cIOS that USB loaders, Nintendont's helpers and many homebrew apps need, built on the console "
                 "into slots 248 to 251 the way the d2x installer does it.",
                 true},
    [ST_IOS] = {"Install patched IOS",
                "Scans the IOS this console needs and installs the missing, stubbed or unpatched ones as patched IOS.",
                true},
    [ST_SYSCH] = {"Restore system channels",
                  "Puts back system channels that are missing (EULA, Region Select, Mii Channel, Wii Shop, Internet "
                  "Channel and others) from Nintendo's update server. You pick which.",
                  true},
    [ST_HBC] = {"Install a Homebrew Channel",
                "HBC Reborn (the latest, from GitHub, updating the one installed now) or the original open-source "
                "Homebrew Channel (FIX94's 1.1.4-1, as its own channel, OHBC).",
                true},
    [ST_WIILINK] = {"Install WiiLink",
                    "WiiLink's channels, made like the WiiLink Patcher makes them (not affiliated with WiiLink), then "
                    "WiiLink's own homebrew from the Open Shop Channel, like the Mail Patcher.",
                    true},
    [ST_PRII] = {"Install Priiloader",
                 "Priiloader starts before the Wii Menu, so holding RESET at power-on opens a menu that can start "
                 "the Homebrew Channel even if the Wii Menu breaks. Its installer comes from the Open Shop Channel; "
                 "at the end you can start it, and it installs Priiloader itself.",
                 true},
};

/* 0 do it, 1 skip, -1 stop */
static int ask_step(int i, int shown, int total)
{
    char title[64], text[600];
    snprintf(title, sizeof(title), "STEP %d OF %d: %s", shown, total, STEPS[i].name);
    for (char *c = title; *c; c++)
        if (*c >= 'a' && *c <= 'z') *c -= 32;
    snprintf(text, sizeof(text), "%s", STEPS[i].about);
    app_redraw();
    ui_message(title, C_CYAN, text);
    const char *opts[] = {"Do this step", "Skip it", "Stop the wizard"};
    app_redraw();
    int r = ui_menu(title, opts, NULL, 3, 0);
    return r == 0 ? 0 : r == 1 ? 1 : -1;
}

void setupwiz_run(void)
{
    if (g_is_dolphin) {
        ui_message(T, C_RED, "This needs a real Wii: there is no NAND to install to under an emulator.");
        return;
    }
    if (setting_is_mini()) {
        ui_message(T, C_RED,
                   "This is a Wii mini; the installers aren't known to be safe there, so the wizard doesn't run.");
        return;
    }

    bool use[ST_N];
    int total = 0;
    for (int i = 0; i < ST_N; i++) {
        use[i] = !g_is_vwii || STEPS[i].on_vwii;
        total += use[i];
    }
    char intro[700];
    snprintf(intro, sizeof(intro),
             "This runs the usual set-up steps one after the other:\n\n%s"
             "- d2x cIOS\n- Patched IOS\n- Missing system channels\n- A Homebrew Channel\n- WiiLink\n- Priiloader\n\n"
             "Each step says what it does and asks first, and you can skip it. The installers ask again before they "
             "change anything. Keep the Wii plugged in and don't turn it off while one runs.%s",
             use[ST_NAND] ? "- A NAND backup (suggested first)\n" : "",
             g_is_vwii ? "\n\nInside the Wii U's vWii, the NAND backup is left out (BootMii doesn't run there)." : "");
    app_redraw();
    if (!ui_confirm(T, C_YELLOW, intro)) return;

    int shown = 0, done = 0, skipped = 0;
    char log[600] = "", prii[VFS_PATH_MAX] = "";
    bool prii_put = false;
    size_t ll = 0;
    for (int i = 0; i < ST_N; i++) {
        if (!use[i]) continue;
        shown++;
        int a = ask_step(i, shown, total);
        if (a < 0) break;
        if (a == 1) {
            skipped++;
            ll += snprintf(log + ll, sizeof(log) - ll, "Skipped: %s\n", STEPS[i].name);
            continue;
        }
        app_redraw();
        switch (i) {
        case ST_NAND:
            nanddump_menu();
            break;
        case ST_CIOS:
            cios_install();
            break;
        case ST_IOS:
            ios_patched_install();
            break;
        case ST_SYSCH:
            sysch_restore();
            break;
        case ST_HBC: {
            const char *h[] = {"HBC Reborn (latest, from GitHub)", "The original Homebrew Channel (1.1.4, FIX94)",
                               "Leave the Homebrew Channel as it is"};
            app_redraw();
            int c = ui_menu("WHICH HOMEBREW CHANNEL?", h, NULL, 3, 0);
            if (c == 0)
                hbcreborn_install();
            else if (c == 1)
                hbc_original_install();
            break;
        }
        case ST_WIILINK: {
            wiilink_install();
            app_redraw();
            if (ui_confirm("WIILINK'S HOMEBREW", C_CYAN,
                           "Also install WiiLink's own homebrew (the Mail Patcher and its other tools)? They come from "
                           "the Open Shop Channel, and you tick which ones."))
                quickinstall_wiilink_apps();
            break;
        }
        case ST_PRII:
            if (priiloader_present()) {
                ui_message("PRIILOADER", C_GREEN,
                           "Priiloader is already installed in front of the Wii Menu, so "
                           "there is nothing to do here. To update it, start its installer from the Homebrew Channel.");
                break;
            }
            prii_put = quickinstall_priiloader(prii, sizeof(prii));
            break;
        }
        done++;
        if (ll + 80 < sizeof(log)) ll += snprintf(log + ll, sizeof(log) - ll, "Ran: %s\n", STEPS[i].name);
    }
    if (!done && !skipped) return;
    char end[900];
    snprintf(end, sizeof(end),
             "%s\nEach installer showed what it did as it went. To run one again on its own, it is "
             "in the Console menu.%s",
             log,
             prii_put && !prii[0] ? "\n\nPriiloader's installer is in apps/priiloader on the drive. Start it from the "
                                    "Homebrew Channel to install Priiloader."
                                  : "");
    app_redraw();
    ui_message("SET-UP FINISHED", C_GREEN, end);
    if (prii[0]) {
        app_redraw();
        if (ui_confirm("START PRIILOADER'S INSTALLER?", C_YELLOW,
                       "GodModeWii closes and starts Priiloader's installer, which asks before it installs. Follow "
                       "its own prompts.\n\nIf you'd rather do it later, it is in the Homebrew Channel."))
            launch_prepare(prii);
    }
}
