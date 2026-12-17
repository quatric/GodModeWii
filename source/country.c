/* Change the Wii's country to any country the System Menu knows, even one its region's Wii Settings doesn't
 * offer (what AnyGlobe Changer does). The country is byte 0 of IPL.SADR, a "big array" item in SYSCONF, and the
 * region inside the country is byte 1 (#71: a country from another region can't be given its region in Wii
 * Settings, so it is picked here too, by number). The place names and the map location are left as they are.
 * SYSCONF is backed up next to the program's settings first, as the clock tool does. */
#include <gccore.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "country.h"
#include "risk.h"
#include "ui.h"

#define T       "COUNTRY"
#define SYSCONF "/shared2/sys/SYSCONF"

typedef struct {
    u8 code;
    const char *name;
} country_t;

/* WiiBrew "Country Codes", sorted by name */
static const country_t countries[] = {
    {64, "Albania"},
    {8, "Anguilla"},
    {9, "Antigua and Barbuda"},
    {10, "Argentina"},
    {11, "Aruba"},
    {65, "Australia"},
    {66, "Austria"},
    {113, "Azerbaijan"},
    {12, "Bahamas"},
    {176, "Bahrain"},
    {13, "Barbados"},
    {67, "Belgium"},
    {14, "Belize"},
    {15, "Bolivia"},
    {68, "Bosnia and Herzegovina"},
    {69, "Botswana"},
    {16, "Brazil"},
    {17, "British Virgin Islands"},
    {70, "Bulgaria"},
    {18, "Canada"},
    {19, "Cayman Islands"},
    {117, "Chad"},
    {20, "Chile"},
    {160, "China"},
    {21, "Colombia"},
    {22, "Costa Rica"},
    {71, "Croatia"},
    {72, "Cyprus"},
    {73, "Czech Republic"},
    {74, "Denmark"},
    {120, "Djibouti"},
    {23, "Dominica"},
    {24, "Dominican Republic"},
    {25, "Ecuador"},
    {170, "Egypt"},
    {26, "El Salvador"},
    {119, "Eritrea"},
    {75, "Estonia"},
    {76, "Finland"},
    {77, "France"},
    {27, "French Guiana"},
    {78, "Germany"},
    {79, "Greece"},
    {28, "Grenada"},
    {29, "Guadeloupe"},
    {30, "Guatemala"},
    {31, "Guyana"},
    {32, "Haiti"},
    {33, "Honduras"},
    {144, "Hong Kong"},
    {80, "Hungary"},
    {81, "Iceland"},
    {169, "India"},
    {152, "Indonesia"},
    {82, "Ireland"},
    {83, "Italy"},
    {34, "Jamaica"},
    {1, "Japan"},
    {177, "Jordan"},
    {173, "Kuwait"},
    {84, "Latvia"},
    {85, "Lesotho"},
    {86, "Liechtenstein"},
    {87, "Lithuania"},
    {88, "Luxembourg"},
    {145, "Macao"},
    {89, "Macedonia"},
    {156, "Malaysia"},
    {115, "Mali"},
    {90, "Malta"},
    {35, "Martinique"},
    {114, "Mauritania"},
    {36, "Mexico"},
    {91, "Montenegro"},
    {37, "Montserrat"},
    {92, "Mozambique"},
    {93, "Namibia"},
    {94, "Netherlands"},
    {38, "Netherlands Antilles"},
    {95, "New Zealand"},
    {39, "Nicaragua"},
    {116, "Niger"},
    {96, "Norway"},
    {171, "Oman"},
    {40, "Panama"},
    {41, "Paraguay"},
    {42, "Peru"},
    {155, "Philippines"},
    {97, "Poland"},
    {98, "Portugal"},
    {172, "Qatar"},
    {99, "Romania"},
    {100, "Russia"},
    {174, "Saudi Arabia"},
    {101, "Serbia"},
    {153, "Singapore"},
    {102, "Slovakia"},
    {103, "Slovenia"},
    {121, "Somalia"},
    {104, "South Africa"},
    {136, "South Korea"},
    {105, "Spain"},
    {43, "St. Kitts and Nevis"},
    {44, "St. Lucia"},
    {45, "St. Vincent and the Grenadines"},
    {118, "Sudan"},
    {46, "Suriname"},
    {106, "Swaziland"},
    {107, "Sweden"},
    {108, "Switzerland"},
    {175, "Syria"},
    {128, "Taiwan"},
    {154, "Thailand"},
    {47, "Trinidad and Tobago"},
    {109, "Turkey"},
    {48, "Turks and Caicos Islands"},
    {168, "United Arab Emirates"},
    {110, "United Kingdom"},
    {49, "United States"},
    {50, "Uruguay"},
    {51, "US Virgin Islands"},
    {52, "Venezuela"},
    {111, "Zambia"},
    {112, "Zimbabwe"},
};
#define N_COUNTRIES (int)(sizeof(countries) / sizeof(countries[0]))

static const char *name_of(u8 code)
{
    for (int i = 0; i < N_COUNTRIES; i++)
        if (countries[i].code == code) return countries[i].name;
    return NULL;
}

/* The English name of the region stored with it (slot 1 of the region names, UTF-16BE at 0x884), or "" */
static void region_name(const u8 *sadr, u16 sz, char *out, size_t n)
{
    size_t o = 0;
    if (sz >= 0x884 + 0x80)
        for (int i = 0; i < 64 && o + 1 < n; i++) {
            u16 c = sadr[0x884 + i * 2] << 8 | sadr[0x885 + i * 2];
            if (!c) break;
            out[o++] = c >= 0x20 && c < 0x7F ? (char)c : '?';
        }
    out[o] = 0;
}

/* IPL.SADR's data in the SYSCONF image: a big array (type 1), name, then a 2-byte length less one */
static u8 *find_sadr(u8 *b, u16 *sz)
{
    u16 n = b[4] << 8 | b[5];
    if (memcmp(b, "SCv0", 4) || n > 0x400) return NULL;
    for (u16 i = 0; i < n; i++) {
        u16 off = b[6 + i * 2] << 8 | b[7 + i * 2];
        if (off < 6 || off > 0x4000 - 12) continue;
        u8 t = b[off], len = (t & 0x1F) + 1;
        if (t >> 5 != 1 || len != 8 || memcmp(b + off + 1, "IPL.SADR", 8)) continue;
        u16 size = (b[off + 9] << 8 | b[off + 10]) + 1;
        if (size < 2 || off + 11 + size > 0x4000) return NULL;
        if (sz) *sz = size;
        return b + off + 11;
    }
    return NULL;
}

void country_run(void)
{
    u8 *b = memalign(32, 0x4000);
    s32 fd = b ? ISFS_Open(SYSCONF, ISFS_OPEN_READ) : -1;
    bool rd = fd >= 0 && ISFS_Read(fd, b, 0x4000) == 0x4000;
    if (fd >= 0) ISFS_Close(fd);
    u16 sz = 0;
    u8 *sadr = rd ? find_sadr(b, &sz) : NULL;
    if (!sadr) {
        free(b);
        ui_message(T, C_RED, "The system settings (SYSCONF) couldn't be read.");
        return;
    }

    u8 cur = sadr[0], cur_rg = sadr[1];
    const char *items[N_COUNTRIES];
    int start = 0;
    for (int i = 0; i < N_COUNTRIES; i++) {
        items[i] = countries[i].name;
        if (countries[i].code == cur) start = i;
    }
    char msg[900], rn[72];
    const char *cn = name_of(cur);
    char unk[24];
    if (!cn) {
        snprintf(unk, sizeof(unk), "code %u", cur);
        cn = unk;
    }
    region_name(sadr, sz, rn, sizeof(rn));
    snprintf(msg, sizeof(msg),
             "This Wii's country: %s\nThe region inside it: %s%snumber %u%s\n\nPick the country on the "
             "next screen (the same one to change only the region). Any country can be picked, also ones that this "
             "Wii's region doesn't offer in Wii Settings. Then the region inside it is picked.",
             cn, rn, rn[0] ? " (" : "", cur_rg, rn[0] ? ")" : "");
    ui_message(T, C_CYAN, msg);
    int c = ui_menu(T, items, NULL, N_COUNTRIES, start);
    if (c < 0) {
        free(b);
        return;
    }

/* the region, by number: a country from another region can't be given one in Wii Settings. The names the Wii
 * Menu shows for each number aren't known here, so only the stored one's is shown. */
#define N_RG 65
    static char rlab[N_RG][64];
    const char *ritems[N_RG];
    bool same = countries[c].code == cur;
    snprintf(rlab[0], sizeof(rlab[0]), same ? "Keep region %u%s%s%s" : "Keep region number %u%s%s%s", cur_rg,
             rn[0] ? " (" : "", rn, rn[0] ? ")" : "");
    ritems[0] = rlab[0];
    for (int i = 1; i < N_RG; i++) {
        snprintf(rlab[i], sizeof(rlab[i]), "Region number %d", i);
        ritems[i] = rlab[i];
    }
    int rsel = ui_menu("REGION INSIDE THE COUNTRY", ritems, NULL, N_RG, cur_rg && cur_rg < N_RG && same ? cur_rg : 0);
    if (rsel < 0) {
        free(b);
        return;
    }
    u8 new_rg = rsel == 0 ? cur_rg : (u8)rsel;
    if (same && new_rg == cur_rg) {
        free(b);
        return;
    }

    char rtxt[96];
    if (new_rg == cur_rg)
        snprintf(rtxt, sizeof(rtxt), "The region stays number %u.", cur_rg);
    else
        snprintf(rtxt, sizeof(rtxt), "The region becomes number %u (it was %u).", new_rg, cur_rg);
    snprintf(msg, sizeof(msg),
             "Change the country from %s to %s?\n\n%s Only these two numbers in SYSCONF change; "
             "the place names stored with them stay until Wii Settings writes new ones. Channels that go by the "
             "country (Forecast, News, the Shop, WiiConnect24 and WiiLink) use the new one. Some of them may not work "
             "with a country from another region.\n\nThe old SYSCONF is kept at sd:/GodModeWii/SYSCONF.bak.",
             cn, countries[c].name, rtxt);
    if (same)
        snprintf(msg, sizeof(msg),
                 "Change the region inside %s from number %u to %u?\n\nOnly that number in "
                 "SYSCONF changes. The old SYSCONF is kept at sd:/GodModeWii/SYSCONF.bak.",
                 cn, cur_rg, new_rg);
    if (!ui_confirm(T, C_YELLOW, msg) || !risk_ensure_unlocked()) {
        free(b);
        return;
    }

    FILE *bk = fopen("sd:/GodModeWii/SYSCONF.bak", "wb");
    bool backed = bk && fwrite(b, 1, 0x4000, bk) == 0x4000;
    if (bk) fclose(bk);
    if (!backed && !ui_confirm(T, C_RED,
                               "SYSCONF couldn't be backed up to the SD card. Change the country "
                               "anyway, with no backup?")) {
        free(b);
        return;
    }

    sadr[0] = countries[c].code;
    sadr[1] = new_rg;
    fd = ISFS_Open(SYSCONF, ISFS_OPEN_RW);
    bool ok = fd >= 0 && ISFS_Write(fd, b, 0x4000) == 0x4000;
    if (fd >= 0) ISFS_Close(fd);
    /* read it back, so a write that didn't take isn't reported as done */
    if (ok) {
        memset(b, 0, 0x4000);
        fd = ISFS_Open(SYSCONF, ISFS_OPEN_READ);
        ok = fd >= 0 && ISFS_Read(fd, b, 0x4000) == 0x4000;
        if (fd >= 0) ISFS_Close(fd);
        u8 *again = ok ? find_sadr(b, NULL) : NULL;
        ok = again && again[0] == countries[c].code && again[1] == new_rg;
    }
    free(b);
    if (!ok) {
        ui_message(T, C_RED,
                   "SYSCONF couldn't be written, or didn't keep the change (NAND permissions: start from "
                   "the Homebrew Channel). The backup is on the SD card if anything looks wrong.");
        return;
    }
    snprintf(msg, sizeof(msg),
             "The country is now %s, region number %u.\n\nThe Wii Menu and the channels see it the "
             "next time they start.",
             countries[c].name, new_rg);
    ui_message(T, C_GREEN, msg);
}
