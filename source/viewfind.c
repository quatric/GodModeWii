/*
 * Search for the hex and text viewers (#65): text (case aside) or hex bytes like "DE AD BE EF", forward from where
 * the viewer is, wrapping round to the start. A file is read in pieces, so any size can be searched; hold B to stop.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <malloc.h>

#include "viewfind.h"
#include "ui.h"
#include "input.h"

#define CHUNK (256u * 1024)

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    c = tolower(c);
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* "DE AD be ef", "deadbeef", "0xDEADBEEF": the bytes, or 0 if it isn't whole hex bytes. */
static int parse_hex(const char *s, u8 *out, int max)
{
    int n = 0, half = -1;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    for (; *s; s++) {
        if (*s == ' ' || *s == ',') continue;
        int v = hexval((unsigned char)*s);
        if (v < 0 || n >= max) return 0;
        if (half < 0)
            half = v;
        else {
            out[n++] = (u8)(half << 4 | v);
            half = -1;
        }
    }
    return half < 0 ? n : 0;
}

bool viewfind_ask(viewfind_t *q, bool hex_ok, bool *next)
{
    *next = false;
    const char *items[4];
    int code[4], n = 0;
    char nx[110];
    if (q->len) {
        snprintf(nx, sizeof(nx), "Find next: %s%s", q->hex ? "" : "\"", q->typed);
        if (!q->hex) strncat(nx, "\"", sizeof(nx) - strlen(nx) - 1);
        items[n] = nx;
        code[n++] = 0;
    }
    items[n] = "Search for text (any case)";
    code[n++] = 1;
    if (hex_ok) {
        items[n] = "Search for hex bytes (like DE AD BE EF)";
        code[n++] = 2;
    }
    int r = ui_menu("SEARCH", items, NULL, n, 0);
    if (r < 0) return false;
    if (code[r] == 0) {
        *next = true;
        return true;
    }

    bool hex = code[r] == 2;
    char buf[80];
    snprintf(buf, sizeof(buf), "%s", q->hex == hex ? q->typed : "");
    for (;;) {
        ui_clear();
        if (!ui_text_edit(hex ? "HEX BYTES TO FIND" : "TEXT TO FIND", buf, hex ? 70 : 60) || !buf[0]) return false;
        viewfind_t t;
        memset(&t, 0, sizeof(t));
        t.hex = hex;
        if (hex) {
            t.len = parse_hex(buf, t.pat, sizeof(t.pat));
            if (!t.len) {
                ui_message("SEARCH", C_YELLOW, "Type whole bytes in hex, two digits each, like DE AD BE EF.");
                continue;
            }
        } else {
            t.len = (int)strlen(buf);
            if (t.len > (int)sizeof(t.pat)) t.len = sizeof(t.pat);
            memcpy(t.pat, buf, t.len);
            t.any_case = true;
        }
        snprintf(t.typed, sizeof(t.typed), "%s", buf);
        *q = t;
        return true;
    }
}

static bool match_at(const u8 *p, const viewfind_t *q)
{
    if (!q->any_case) return !memcmp(p, q->pat, q->len);
    for (int i = 0; i < q->len; i++)
        if (tolower(p[i]) != tolower(q->pat[i])) return false;
    return true;
}

static bool scan(const u8 *b, u32 n, const viewfind_t *q, u32 *at)
{
    if (n < (u32)q->len) return false;
    for (u32 i = 0; i + q->len <= n; i++)
        if (match_at(b + i, q)) {
            *at = i;
            return true;
        }
    return false;
}

bool viewfind_mem(const u8 *buf, u32 len, u32 from, const viewfind_t *q, u32 *at)
{
    u32 a;
    if (from < len && scan(buf + from, len - from, q, &a)) {
        *at = from + a;
        return true;
    }
    u32 upto = from + q->len - 1 < len ? from + q->len - 1 : len;
    if (scan(buf, upto, q, &a)) {
        *at = a;
        return true;
    }
    ui_message("SEARCH", C_YELLOW, "Not found.");
    return false;
}

/* [lo, hi) of the file; false if not there or stopped. */
static bool scan_file(vfs_file *f, u64 lo, u64 hi, u64 total, u64 *done, const viewfind_t *q, u8 *buf, u64 *at,
                      bool *stopped)
{
    u64 pos = lo;
    while (pos < hi && pos + q->len <= f->size) {
        if (input_cancel_held()) {
            *stopped = true;
            return false;
        }
        u64 want = hi - pos + q->len - 1;
        if (want > CHUNK) want = CHUNK;
        if (pos + want > f->size) want = f->size - pos;
        vfs_seek(f, pos);
        s32 got = vfs_read(f, buf, (u32)want);
        if (got < q->len) return false;
        u32 a;
        if (scan(buf, (u32)got, q, &a) && pos + a < hi) {
            *at = pos + a;
            return true;
        }
        u64 step = (u64)got - (q->len - 1);
        pos += step;
        *done += step;
        ui_busy_progress(*done, total);
    }
    return false;
}

bool viewfind_file(vfs_file *f, u64 from, const viewfind_t *q, u64 *at)
{
    u8 *buf = memalign(32, CHUNK + 32);
    if (!buf) {
        ui_message("SEARCH", C_RED, "Out of memory.");
        return false;
    }
    if (from > f->size) from = f->size;
    u64 done = 0;
    bool stopped = false, ok;
    ui_busy_begin("Searching... (hold B to stop)");
    ok = scan_file(f, from, f->size, f->size, &done, q, buf, at, &stopped) ||
         (!stopped && from && scan_file(f, 0, from, f->size, &done, q, buf, at, &stopped));
    ui_busy_end();
    free(buf);
    if (!ok) ui_message("SEARCH", C_YELLOW, stopped ? "Stopped." : "Not found.");
    return ok;
}
