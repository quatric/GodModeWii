#include "bca.h"

#include <stdio.h>
#include <string.h>

static const char *plant_name(const char *code)
{
    static const char *const PLANTS[][2] = {
        {"KGSC", "Kinki General Services"},       {"SCKG", "Kinki General Services"},
        {"GKCS", "Kinki General Services"},       {"MBUT", "Media Business Unit Tsuyama"},
        {"NVUT", "Media Business Unit Tsuyama"},  {"MDMC", "Matsushita Disc Manufacturing"},
        {"PDMC", "Panasonic Disc Manufacturing"}, {"PDSC", "Panasonic Disc Services"},
        {"PMUK", "Panasonic Manufacturing UK"},
    };
    for (size_t i = 0; i < sizeof(PLANTS) / sizeof(PLANTS[0]); i++)
        if (!strcmp(code, PLANTS[i][0])) return PLANTS[i][1];
    return "unknown plant";
}

static bool leap(unsigned y)
{
    return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}

/* days after 2000-01-01 */
static void date_of(unsigned days, unsigned *y, unsigned *m, unsigned *d)
{
    static const unsigned char LEN[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    for (*y = 2000; days >= 365u + leap(*y); (*y)++)
        days -= 365u + leap(*y);
    for (*m = 1;; (*m)++) {
        unsigned n = LEN[*m - 1] + (*m == 2 && leap(*y));
        if (days < n) break;
        days -= n;
    }
    *d = days + 1;
}

bool bca_format(const uint8_t *dump, size_t len, char *out, size_t cap)
{
    if (len != 64 && len != 188 && len != 192) return false;
    const uint8_t *r = dump + len - 16;

    bool empty = true;
    for (int i = 0; i < 16; i++)
        empty &= r[i] == 0;
    if (empty) {
        snprintf(out, cap, "No mastering record: its 16 bytes are all zero.");
        return true;
    }

    char check = !r[0] && !r[1] && !r[2] && r[3] <= 1 ? (char)('0' + r[3]) : '?';
    char plant[5];
    for (int i = 0; i < 4; i++)
        plant[i] = r[4 + i] > ' ' && r[4 + i] < 0x7F ? (char)r[4 + i] : '?';
    plant[4] = '\0';
    unsigned y, m, d;
    date_of((unsigned)r[9] << 8 | r[10], &y, &m, &d);

    int n = snprintf(out, cap,
                     "Check value   %c  (anti-piracy)\nPlant         %s  %s\nBatch serial  %02X\n"
                     "Date          %04u-%02u-%02u\nTime          %02u:%02u\nDisc number   %lu\n\nRecord:",
                     check, plant, plant_name(plant), r[8], y, m, d, r[11], r[12],
                     (unsigned long)r[13] << 16 | (unsigned long)r[14] << 8 | r[15]);
    for (int i = 0; i < 16 && n > 0 && (size_t)n < cap; i++)
        n += snprintf(out + n, cap - n, "%s%02X", i % 8 ? " " : "\n  ", r[i]);
    return true;
}
