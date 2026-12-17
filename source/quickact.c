/*
 * Quick actions menu. An action is a disc dump with its settings fixed (discdump.h's dump_preset_t); it is run from
 * the list with A and set up, changed or deleted from the entries below the list. Two are there to begin with:
 * "0x55 on unreadable sectors" (what CleanRip does) and "stop on an unreadable sector". The file is only written
 * once the list is changed. One line an action: "dump <src> <target> <stop_on_bad> <css>" (numbers as in
 * dump_preset_t).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "quickact.h"
#include "app.h"
#include "discdump.h"
#include "ui.h"
#include "vfs.h"

#define FILE_NAME GMW_DIR "/quick_actions.txt"
#define MAXQ      12
#define T         "QUICK ACTIONS"

static dump_preset_t qa[MAXQ];
static int nqa;
static bool loaded;

static void defaults(void)
{
    qa[0] = (dump_preset_t){1, 1, false, false};
    qa[1] = (dump_preset_t){1, 1, true, false};
    nqa = 2;
}

static void load(void)
{
    loaded = true;
    nqa = 0;
    FILE *f = fopen(FILE_NAME, "r");
    if (!f) {
        defaults();
        return;
    }
    char line[96];
    while (nqa < MAXQ && fgets(line, sizeof(line), f)) {
        int s, t, b, c;
        if (sscanf(line, "dump %d %d %d %d", &s, &t, &b, &c) == 4 && s >= 0 && s <= 2 && t >= 0 && t <= 2)
            qa[nqa++] = (dump_preset_t){s, t, b != 0, c != 0};
    }
    fclose(f);
}

static bool save(void)
{
    FILE *f = fopen(FILE_NAME, "w");
    if (!f) {
        ui_message(T, C_RED, "Couldn't save the list on the SD card (" GMW_DIR "/).");
        return false;
    }
    for (int i = 0; i < nqa; i++)
        fprintf(f, "dump %d %d %d %d\n", qa[i].src, qa[i].target, qa[i].stop_on_bad, qa[i].css);
    return fclose(f) == 0;
}

static void label(const dump_preset_t *p, char *out, size_t n)
{
    static const char *const src[] = {"any drive (ask)", "Wii drive", "USB drive"};
    static const char *const dst[] = {"ask where", "to SD", "to USB"};
    snprintf(out, n, "Dump: %s, %s, %s%s", src[p->src], dst[p->target],
             p->stop_on_bad ? "stop on a bad sector" : "0x55 on bad sectors", p->css ? ", CSS" : "");
}

/* The four questions; false when backed out of. */
static bool configure(dump_preset_t *p)
{
    const char *s[] = {"Ask each time", "The Wii's disc drive", "The first USB CD / DVD drive"};
    int r = ui_menu("DUMP FROM", s, NULL, 3, p->src);
    if (r < 0) return false;
    p->src = r;
    const char *t[] = {"Ask each time", "The SD card", "The first writable USB drive"};
    if ((r = ui_menu("SAVE THE ISO ON", t, NULL, 3, p->target)) < 0) return false;
    p->target = r;
    const char *b[] = {"Fill it with 0x55, log it and go on", "Stop the dump there (CleanRip's way)"};
    if ((r = ui_menu("UNREADABLE SECTORS", b, NULL, 2, p->stop_on_bad)) < 0) return false;
    p->stop_on_bad = r == 1;
    const char *c[] = {"Raw, still scrambled (safe with ARccOS discs)", "Decrypt the CSS with libdvdcss"};
    if ((r = ui_menu("DVD-VIDEO", c, NULL, 2, p->css)) < 0) return false;
    p->css = r == 1;
    return true;
}

static void edit(int i)
{
    const char *it[] = {"Run it", "Change its settings", "Delete it"};
    int r = ui_menu("QUICK ACTION", it, NULL, 3, 0);
    if (r == 0) {
        discdump_run_preset(&qa[i]);
    } else if (r == 1) {
        dump_preset_t p = qa[i];
        if (configure(&p)) {
            qa[i] = p;
            save();
        }
    } else if (r == 2 && ui_confirm(T, C_YELLOW, "Delete this quick action?")) {
        for (int k = i; k + 1 < nqa; k++)
            qa[k] = qa[k + 1];
        nqa--;
        save();
    }
}

void quick_actions_run(void)
{
    if (!loaded) load();
    int sel = 0;
    for (;;) {
        static char labels[MAXQ][110];
        const char *items[MAXQ + 2];
        int n = 0;
        for (int i = 0; i < nqa; i++) {
            label(&qa[i], labels[i], sizeof(labels[i]));
            items[n++] = labels[i];
        }
        int add = n, manage = n + 1;
        items[n++] = "Add a dump action...";
        items[n++] = "Change or delete an action...";
        bool on[MAXQ + 2];
        for (int i = 0; i < n; i++)
            on[i] = true;
        on[add] = nqa < MAXQ;
        on[manage] = nqa > 0;
        app_redraw();
        int r = ui_menu(T, items, on, n, sel);
        if (r < 0) return;
        sel = r;
        if (r < nqa) {
            discdump_run_preset(&qa[r]);
        } else if (r == add) {
            dump_preset_t p = {0, 0, false, false};
            if (configure(&p)) {
                qa[nqa++] = p;
                save();
            }
        } else {
            const char *pick[MAXQ];
            for (int i = 0; i < nqa; i++)
                pick[i] = labels[i];
            int k = ui_menu("WHICH ACTION", pick, NULL, nqa, 0);
            if (k >= 0) edit(k);
        }
    }
}
