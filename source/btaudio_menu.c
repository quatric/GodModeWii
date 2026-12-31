/* HOME > Settings > Bluetooth speakers and headphones. */
#include <gccore.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "btaudio.h"
#include "input.h"
#include "ui.h"

/* Shows progress until the search or connection is over. B gives up. */
static void wait_while(btaudio_state_t busy) {
    char shown[128] = "";
    ui_splash("Starting...");
    while (btaudio_state() == busy) {
        if (strcmp(shown, btaudio_status())) {
            snprintf(shown, sizeof(shown), "%s", btaudio_status());
            ui_splash(shown);
        }
        if (input_cancel_held()) {
            ui_splash_status("Stopping...");
            btaudio_disconnect();
            input_wait_cancel_release();
            break;
        }
        usleep(50000);
    }
    input_flush();
}

static void join(const btaudio_dev_t *d) {
    if (!btaudio_connect(d)) {
        ui_message("BLUETOOTH AUDIO", C_RED, btaudio_status());
        return;
    }
    wait_while(BTA_CONNECTING);
    ui_message("BLUETOOTH AUDIO", btaudio_state() == BTA_PLAYING ? C_GREEN : C_RED, btaudio_status());
}

static void search(void) {
    if (!btaudio_scan()) {
        ui_message("BLUETOOTH AUDIO", C_RED, btaudio_status());
        return;
    }
    wait_while(BTA_SCANNING);
    static btaudio_dev_t dev[16];
    static char label[16][80];
    const char *items[16];
    int n = btaudio_results(dev, 16), shown = 0, map[16];
    /* audio devices (major class 4) first */
    for (int audio = 1; audio >= 0; audio--)
        for (int i = 0; i < n; i++) {
            if ((((dev[i].cls >> 8) & 0x1f) == 4) != audio)
                continue;
            const u8 *a = dev[i].addr; /* stored least significant byte first */
            if (dev[i].name[0])
                ui_ascii(label[shown], sizeof(label[0]), dev[i].name);
            else
                snprintf(label[shown], sizeof(label[0]), "%02x:%02x:%02x:%02x:%02x:%02x", a[5], a[4], a[3], a[2], a[1],
                         a[0]);
            if (!audio)
                strncat(label[shown], " (not audio)", sizeof(label[0]) - strlen(label[shown]) - 1);
            items[shown] = label[shown];
            map[shown++] = i;
        }
    if (!shown) {
        ui_message("BLUETOOTH AUDIO", C_YELLOW, "Nothing found. Put the speaker in pairing mode and search again.");
        return;
    }
    int r = ui_menu("PICK A SPEAKER", items, NULL, shown, 0);
    if (r >= 0)
        join(&dev[map[r]]);
}

void btaudio_menu(void) {
    int sel = 0;
    for (;;) {
        enum { RECONNECT, SEARCH, DISCONNECT, TV, FORGET };
        const char *items[5];
        int code[5], n = 0;
        static char reconnect[80], forget[80], title[64];
        btaudio_dev_t last;
        bool have = btaudio_saved(&last), on = btaudio_state() == BTA_PLAYING;
        char name[48] = "the last speaker";
        if (have && last.name[0])
            ui_ascii(name, sizeof(name), last.name);
        if (have && !on) {
            snprintf(reconnect, sizeof(reconnect), "Connect to %s", name);
            items[n] = reconnect;
            code[n++] = RECONNECT;
        }
        if (!on) {
            items[n] = "Search for speakers and headphones";
            code[n++] = SEARCH;
        } else {
            items[n] = "Disconnect";
            code[n++] = DISCONNECT;
        }
        items[n] = btaudio_tv_muted() ? "TV sound while connected: OFF (select to turn on)"
                                      : "TV sound while connected: ON (select to turn off)";
        code[n++] = TV;
        if (have) {
            snprintf(forget, sizeof(forget), "Forget %s", name);
            items[n] = forget;
            code[n++] = FORGET;
        }
        snprintf(title, sizeof(title), "BLUETOOTH AUDIO: %s", on ? "CONNECTED" : "OFF");
        if (sel >= n)
            sel = 0;
        int r = ui_menu(title, items, NULL, n, sel);
        if (r < 0)
            return;
        sel = r;
        switch (code[r]) {
        case RECONNECT: join(&last); break;
        case SEARCH: search(); break;
        case DISCONNECT: btaudio_disconnect(); break;
        case TV: btaudio_mute_tv(!btaudio_tv_muted()); break;
        case FORGET: btaudio_forget(); break;
        }
    }
}
