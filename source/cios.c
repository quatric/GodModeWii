/*
 * One-click d2x cIOS and patched IOS installers. See cios.h.
 *
 * Credits: the d2x cIOS is by davebaol, XFlak, and the d2x contributors (github.com/wiidev/d2x-cios); the cIOS
 * recipe (ciosmaps.xml: which Nintendo IOS, which bytes patched, which modules added) and the way it is built on
 * the console are the d2x cIOS installer's (github.com/xperia64/d2x-cios-installer, davebaol's d2x-cios-installer);
 * the set and slots are the ones wii.hacks.guide/cios installs; the IOS patches (fakesign, ES_Identify, NAND
 * permissions, version check) are those of libWiiSharp / Sharpii (github.com/mogzol), as ModMii (XFlak) uses them.
 * Nintendo's IOS comes from its update server (NUS) and is checked against its own TMD before anything is changed.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <malloc.h>
#include <ctype.h>
#include <gccore.h>
#include <ogc/es.h>
#include <ogc/isfs.h>
#include <ogc/lwp_watchdog.h>
#include <network.h>
#include <poll.h>

#include "cios.h"
#include "app.h"
#include "netget.h"
#include "wiiupdate.h"
#include "wadinstall.h"
#include "wad2bin.h"
#include "ftp.h"
#include "ui.h"
#include "vfs.h"
#include "input.h"
#include "aes.h"
#include "sha1.h"
#include "archive.h"
#include "iospatch.h"
#include "risk.h"
#include "quickinstall.h"
#include "setting.h"
#include <mxml.h>
#include <bzlib.h>
#include <ogc/conf.h>

#define NUS_CAP (12u * 1024 * 1024)
static u32 g_cap = NUS_CAP; /* the most one NUS download may be (raised for the WiiLink channels) */
#define MAXC      72
#define CERTS_LEN 0xA00u
#define REC       0x24u  /* one TMD content record */
#define RECS      0x1E4u /* the first one */

extern bool wad_make_certs(const u8 *sys, u32 len, u8 out[CERTS_LEN]);       /* waddump.c */
extern bool hbc_fakesign(u8 *sig_start, const u8 *body, u32 len, u8 *field); /* hbcreborn.c */
extern int hbc_pick_drive(void);                                             /* hbcreborn.c */

static const char *const NUS_HOSTS[] = {"nus.cdn.shop.wii.com", "ccs.cdn.wup.shop.nintendo.net"};

static void put16(u8 *p, u32 v)
{
    p[0] = (u8)(v >> 8);
    p[1] = (u8)v;
}
static void put32(u8 *p, u32 v)
{
    put16(p, v >> 16);
    put16(p + 2, v);
}
static void put64(u8 *p, u64 v)
{
    put32(p, (u32)(v >> 32));
    put32(p + 4, (u32)v);
}
static u32 up64(u32 v)
{
    return (v + 63) & ~63u;
}

/* ------------------------------------------------------------------ screen */

static const char *g_title = "";
static const char *g_l1 = "";
static int g_step, g_steps = 1;

static void say(const char *l2, int pct)
{
    ui_splash(g_title);
    int r = ui_rows() / 2 + 1, cols = ui_cols();
    ui_field(r, 0, cols - 1, "%*s%s", (cols - (int)strlen(g_l1)) / 2, "", g_l1);
    ui_field(r + 1, 0, cols - 1, "%*s%s", (cols - (int)strlen(l2)) / 2, "", l2);
    ui_bar(r + 2, (cols - 50) / 2, 50, pct, C_GREEN);
}

static int net_pg(u32 got, long want)
{
    static u64 last;
    u64 t = ticks_to_millisecs(gettime());
    if (t - last >= 200) {
        last = t;
        char l2[80];
        snprintf(l2, sizeof(l2), "%u KB   (hold B to stop)", (unsigned)(got / 1024));
        int sub = want > 0 ? (int)((u64)got * 100 / (u64)want) : 0;
        say(l2, (g_step * 100 + sub) / g_steps);
    }
    ui_tip_keys();
    return input_cancel_held();
}

static int gh_pg(void *ctx, long long done, long long total)
{
    (void)ctx;
    return net_pg((u32)done, (long)total);
}

static void fail(const char *msg)
{
    app_redraw(); /* the box sits over the drive list, not a progress splash */
    ui_alert_window(true);
    ui_message(g_title, C_RED, msg);
    ui_alert_window(false);
}

/* ------------------------------------------------------------------ network */

/* Plain HTTP GET (NUS has no HTTPS): the body, malloc'd; NULL on any failure or when B is held. */
static u8 *http_get(const char *host, const char *path, u32 *outlen)
{
    struct hostent *he = net_gethostbyname(host);
    if (!he || he->h_length != 4 || !he->h_addr_list || !he->h_addr_list[0]) return NULL;
    s32 s = net_socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (s < 0) return NULL;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(80);
    memcpy(&a.sin_addr, he->h_addr_list[0], 4);

    u8 *buf = NULL;
    u32 got = 0, capb = 0;
    bool ok = false;
    if (net_connect(s, (struct sockaddr *)&a, sizeof(a)) < 0) goto out;

    char req[256];
    int rl =
        snprintf(req, sizeof(req),
                 "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: wii libnup/1.0\r\nConnection: close\r\n\r\n", path, host);
    for (int sent = 0; sent < rl;) {
        s32 r = net_send(s, req + sent, rl - sent, 0);
        if (r <= 0) goto out;
        sent += r;
    }

    char head[2048];
    u32 hl = 0;
    long want = -1;
    bool body = false;
    for (;;) {
        struct pollsd sd = {s, POLLIN, 0};
        if (net_poll(&sd, 1, 15000) <= 0) break;
        if (!body) {
            s32 r = net_recv(s, head + hl, sizeof(head) - 1 - hl, 0);
            if (r <= 0) break;
            hl += r;
            head[hl] = '\0';
            char *end = strstr(head, "\r\n\r\n");
            if (!end) {
                if (hl >= sizeof(head) - 1) break;
                continue;
            }
            int st = 0;
            if (sscanf(head, "HTTP/%*d.%*d %d", &st) != 1 || st != 200) break;
            for (char *l = strstr(head, "\r\n"); l && l < end; l = strstr(l + 2, "\r\n"))
                if (!strncasecmp(l + 2, "content-length:", 15)) want = strtol(l + 17, NULL, 10);
            if (want > (long)g_cap) break;
            capb = want >= 0 ? (u32)want + 16 : 0x10000;
            buf = malloc(capb);
            u32 extra = hl - (u32)(end + 4 - head);
            if (!buf || extra > capb) break;
            memcpy(buf, end + 4, extra);
            got = extra;
            body = true;
        } else {
            if (want < 0 && capb - got < 0x4000) {
                if (capb >= g_cap) break;
                u8 *nb = realloc(buf, capb * 2);
                if (!nb) break;
                buf = nb;
                capb *= 2;
            }
            u32 room = capb - got;
            s32 r = net_recv(s, buf + got, room > 0x8000 ? 0x8000 : room, 0);
            if (r < 0) break;
            if (r == 0) {
                ok = want < 0 || got == (u32)want;
                break;
            }
            got += r;
        }
        if (body) {
            if (net_pg(got, want)) break;
            if (want >= 0 && got >= (u32)want) {
                ok = true;
                break;
            }
        }
    }
out:
    net_close(s);
    if (!ok) {
        free(buf);
        return NULL;
    }
    *outlen = got;
    return buf;
}

static u8 *nus_get(const char *path, u32 *len)
{
    for (size_t h = 0; h < sizeof(NUS_HOSTS) / sizeof(NUS_HOSTS[0]); h++) {
        u8 *b = http_get(NUS_HOSTS[h], path, len);
        if (b || input_cancel_held()) return b;
    }
    return NULL;
}

static bool net_up(void)
{
    ui_splash("Connecting...");
    if (!ftp_net_start()) return false;
    WIIUPDATE_Wait(15000);
    return true;
}

/* ------------------------------------------------------------------ NAND */

static u8 *isfs_read(const char *path, u32 *len)
{
    static fstats st ATTRIBUTE_ALIGN(32);
    s32 fd = ISFS_Open(path, ISFS_OPEN_READ);
    if (fd < 0) return NULL;
    if (ISFS_GetFileStats(fd, &st) < 0 || !st.file_length || st.file_length > (8u << 20)) {
        ISFS_Close(fd);
        return NULL;
    }
    u32 n = st.file_length;
    u8 *b = memalign(32, (n + 31) & ~31u);
    if (!b || ISFS_Read(fd, b, n) != (s32)n) {
        ISFS_Close(fd);
        free(b);
        return NULL;
    }
    ISFS_Close(fd);
    *len = n;
    return b;
}

/* The installed TMD of IOS `slot` (malloc'd, 32-aligned), NULL when it isn't installed. */
static u8 *stored_tmd(u32 slot)
{
    u64 tid = 0x0000000100000000ull | slot;
    u32 size = 0;
    if (ES_GetStoredTMDSize(tid, &size) < 0 || !size) return NULL;
    u8 *tmd = memalign(32, (size + 31) & ~31u);
    if (tmd && ES_GetStoredTMD(tid, (signed_blob *)tmd, size) < 0) {
        free(tmd);
        tmd = NULL;
    }
    return tmd;
}

static int ios_ver(u32 slot)
{
    u8 *t = stored_tmd(slot);
    int v = t ? be16(t + 0x1DC) : -1;
    free(t);
    return v;
}

/* The IOS the Wii Menu (title 1-2) boots with; -1 when its TMD can't be read. Never written by these installers. */
static int sm_ios(void)
{
    u8 *t = stored_tmd(2);
    int v = t && be32(t + 0x184) == 1 ? (int)be32(t + 0x188) : -1;
    free(t);
    return v;
}

static const char BACKUP_TIP[] =
    "\n\nHave a NAND backup (BootMii) and Priiloader first, as wii.hacks.guide and ModMii advise.";

/* ------------------------------------------------------------------ the ES patches (libWiiSharp's IosPatcher) */

typedef struct {
    u8 pat[6];
    u8 n;  /* pattern length */
    u8 at; /* offset the new bytes go to */
    u8 nv;
    u8 val[2];
} patt_t;

static const patt_t PATS[] = {
    {{0x20, 0x07, 0x23, 0xA2}, 4, 1, 1, {0x00}},             /* fakesign */
    {{0x20, 0x07, 0x4B, 0x0B}, 4, 1, 1, {0x00}},             /* fakesign */
    {{0x28, 0x03, 0xD1, 0x23}, 4, 2, 2, {0x00, 0x00}},       /* ES_Identify */
    {{0x42, 0x8B, 0xD0, 0x01, 0x25, 0x66}, 6, 2, 1, {0xE0}}, /* NAND permissions */
    {{0xD2, 0x01, 0x4E, 0x56}, 4, 0, 1, {0xE0}},             /* version check */
};

/* Patches (or only counts, when !apply) every spot of `d` the four patches change; the count. */
static int es_patch(u8 *d, u32 n, bool apply)
{
    int hits = 0;
    for (u32 i = 0; i + 6 < n; i++) {
        for (size_t k = 0; k < sizeof(PATS) / sizeof(PATS[0]); k++) {
            const patt_t *p = &PATS[k];
            if (memcmp(d + i, p->pat, p->n)) continue;
            if (apply) memcpy(d + i + p->at, p->val, p->nv);
            hits++;
            i += p->n;
            break;
        }
    }
    return hits;
}

/* The ES module: the content with "$IOSVersion: ... ES:" in it. */
static bool is_es(const u8 *d, u32 n)
{
    for (u32 i = 0; i + 64 < n; i++) {
        if (memcmp(d + i, "$IOSVersion:", 12)) continue;
        u32 j = i + 12;
        while (j < n && d[j] == ' ')
            j++;
        if (j + 3 <= n && !memcmp(d + j, "ES:", 3)) return true;
    }
    return false;
}

/* 1 when the installed IOS's ES module has none of the patchable spots left, 0 when it has some, -1 when it
 * couldn't be read. */
static int es_state(u32 slot)
{
    u8 *tmd = stored_tmd(slot);
    if (!tmd) return -1;
    int n = be16(tmd + 0x1DE), res = -1;
    u32 mn = 0;
    u8 *map = load_content_map(&mn); /* a stock IOS's ES is a shared content (type 0x8001), in /shared1 */
    for (int i = n - 1; i >= 0 && res < 0; i--) {
        const u8 *rec = tmd + RECS + REC * i;
        char path[80];
        if (be16(rec + 6) & 0x8000) {
            u32 k = 0;
            while (k < mn && memcmp(map + k * 28 + 8, rec + 0x10, 20))
                k++;
            if (k == mn) continue;
            snprintf(path, sizeof(path), "/shared1/%.8s.app", (const char *)(map + k * 28));
        } else {
            snprintf(path, sizeof(path), "/title/00000001/%08x/content/%08x.app", (unsigned)slot, (unsigned)be32(rec));
        }
        u32 len;
        u8 *d = isfs_read(path, &len);
        if (!d) continue;
        if (is_es(d, len)) res = es_patch(d, len, false) == 0;
        free(d);
    }
    free(map);
    free(tmd);
    return res;
}

/* Checks that need no download: refuse a Wii mini, an unreadable Wii Menu TMD (nothing would be protected) and
 * a loader that left AHBPROT on (ES would refuse the ticket only after the download). */
static bool nand_guards(int smi)
{
    if (setting_is_mini()) {
        fail("This is a Wii mini; these installers aren't known to be safe there, so nothing was installed.");
        return false;
    }
    if (smi < 0) {
        fail("The Wii Menu's TMD can't be read, so its IOS can't be protected. Nothing was installed.");
        return false;
    }
    if (!AHBPROT_DISABLED) {
        fail("The hardware isn't unlocked (AHBPROT is on). Start GodModeWii from the Homebrew Channel, then try "
             "again.");
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------ ciosmaps.xml */

/* Read the way the d2x cIOS installer's getCiosMaps (libios.c) reads it: with mxml, the XML library the installer
 * uses; every count the file declares (ciosgroupscount, basescount, contentscount, modulescount, patchscount, a
 * patch's size) is checked against what is there, every module is loaded from the release, and any mismatch refuses
 * the whole file (the installer exits there). Nothing is looked at by position or by text search. */

typedef struct {
    u32 off, n;
    u8 *orig, *neu;
} xpatch_t;
typedef struct {
    u32 cid;
    xpatch_t *p;
    int np;
    bool is_mod;
    const u8 *mod; /* the module's .app (owned by the cache) */
    u32 modsize;
    u16 tmdid;
} xent_t;
typedef struct {
    int ios, ver, ne, nmod;
    xent_t *e;
} xbase_t;
typedef struct {
    char name[64];
    int rev, nb;
    xbase_t *b;
} xgroup_t;
typedef struct {
    char name[16];
    u8 *d;
} xmod_t;
typedef struct {
    xgroup_t *g;
    int ng, nm;
    xmod_t mods[16];
} xmaps_t;

static void xmaps_free(xmaps_t *m)
{
    for (int i = 0; i < m->ng; i++) {
        for (int j = 0; j < m->g[i].nb; j++) {
            xbase_t *b = &m->g[i].b[j];
            for (int k = 0; k < b->ne; k++) {
                for (int q = 0; q < b->e[k].np; q++) {
                    free(b->e[k].p[q].orig);
                    free(b->e[k].p[q].neu);
                }
                free(b->e[k].p);
            }
            free(b->e);
        }
        free(m->g[i].b);
    }
    free(m->g);
    for (int i = 0; i < m->nm; i++)
        free(m->mods[i].d - 4);
    memset(m, 0, sizeof(*m));
}

static u8 *zip_file(archive_t *a, const char *path, u32 *len)
{
    int i = archive_find(a, path);
    if (i < 0 || a->tree.n[i].is_dir || a->tree.n[i].size > (4u << 20)) return NULL;
    u32 sz = (u32)a->tree.n[i].size;
    u8 *b = calloc(1, sz + 1);
    if (!b) return NULL;
    if (a->read(a, &a->tree.n[i], 0, b, sz) != (int32_t)sz) {
        free(b);
        return NULL;
    }
    *len = sz;
    return b;
}

/* A whole decimal (or, base 16, "0x.." hex) number in 0..max; the installer's atoi / strtoul without the silence on
 * junk. */
static bool xnum(const char *s, int base, long min, long max, long *out)
{
    if (!s || !*s) return false;
    char *e;
    long v = base == 10 ? strtol(s, &e, 10) : (long)strtoul(s, &e, base);
    if (*e || v < min || v > max) return false;
    *out = v;
    return true;
}

/* "0x66,0x69,..." into exactly n bytes (getSplitStrings and strtoul(.., 16)). */
static u8 *xbytes(const char *s, u32 n)
{
    if (!s) return NULL;
    u8 *b = malloc(n);
    if (!b) return NULL;
    for (u32 i = 0; i < n; i++) {
        const char *c = strchr(s, ',');
        char tok[8];
        size_t tl = c ? (size_t)(c - s) : strlen(s);
        long v;
        if (tl == 0 || tl >= sizeof(tok) || (!c && i + 1 != n) || (c && i + 1 == n)) goto bad;
        memcpy(tok, s, tl);
        tok[tl] = '\0';
        if (!xnum(tok, 16, 0, 255, &v)) goto bad;
        b[i] = (u8)v;
        s = c ? c + 1 : s + tl;
    }
    return b;
bad:
    free(b);
    return NULL;
}

/* The module's .app out of the release, once per name. */
static bool xmodule(xmaps_t *m, archive_t *za, const char *group, const char *name, const u8 **d, u32 *n)
{
    for (int i = 0; i < m->nm; i++)
        if (!strcmp(m->mods[i].name, name)) {
            *d = m->mods[i].d;
            *n = be32(m->mods[i].d - 4);
            return true;
        }
    char path[160];
    u32 len = 0;
    if (m->nm >= 16 || strlen(name) >= sizeof(m->mods[0].name)) return false;
    snprintf(path, sizeof(path), "apps/d2x-cios-installer/%s/%s.app", group, name);
    u8 *f = zip_file(za, path, &len);
    if (!f || !len) {
        free(f);
        return false;
    }
    /* kept with its length in the 4 bytes before it */
    u8 *k = malloc(len + 4);
    if (!k) {
        free(f);
        return false;
    }
    put32(k, len);
    memcpy(k + 4, f, len);
    free(f);
    snprintf(m->mods[m->nm].name, sizeof(m->mods[m->nm].name), "%s", name);
    m->mods[m->nm++].d = k + 4;
    *d = k + 4;
    *n = len;
    return true;
}

#define XFAIL(...)                                                                                                     \
    do {                                                                                                               \
        snprintf(err, en, __VA_ARGS__);                                                                                \
        goto bad;                                                                                                      \
    } while (0)
#define XATTR(var, node, key)                                                                                          \
    const char *var = mxmlElementGetAttr(node, key);                                                                   \
    if (!var) XFAIL("ciosmaps.xml: a <%s> has no %s attribute.", mxmlGetElement(node), key)

static bool parse_maps(const char *xml, archive_t *za, xmaps_t *m, char *err, size_t en)
{
    memset(m, 0, sizeof(*m));
    mxml_node_t *root = mxmlLoadString(NULL, xml, MXML_NO_CALLBACK);
    if (!root) XFAIL("ciosmaps.xml isn't valid XML.");
    mxml_node_t *groups = mxmlFindElement(root, root, "ciosmaps", NULL, NULL, MXML_DESCEND_FIRST);
    if (!groups) XFAIL("ciosmaps.xml has no <ciosmaps>.");

    long ngd, nbd, ncd, nmd, npd, v;
    XATTR(a0, groups, "ciosgroupscount");
    if (!xnum(a0, 10, 1, 8, &ngd)) XFAIL("ciosmaps.xml: bad ciosgroupscount.");
    m->g = calloc((size_t)ngd, sizeof(xgroup_t));
    if (!m->g) XFAIL("Out of memory.");

    for (mxml_node_t *gn = mxmlFindElement(groups, groups, "ciosgroup", NULL, NULL, MXML_DESCEND_FIRST); gn;
         gn = mxmlFindElement(gn, groups, "ciosgroup", NULL, NULL, MXML_NO_DESCEND)) {
        if (m->ng >= ngd) XFAIL("ciosmaps.xml: invalid ciosgroupscount %ld.", ngd);
        xgroup_t *g = &m->g[m->ng++];
        XATTR(a1, gn, "basescount");
        XATTR(a2, gn, "version");
        XATTR(a3, gn, "name");
        if (!xnum(a1, 10, 1, 32, &nbd) || !xnum(a2, 10, 1, 65535, &v) || !*a3 || strlen(a3) >= sizeof(g->name))
            XFAIL("ciosmaps.xml: bad ciosgroup attributes.");
        g->rev = (int)v;
        snprintf(g->name, sizeof(g->name), "%s", a3);
        g->b = calloc((size_t)nbd, sizeof(xbase_t));
        if (!g->b) XFAIL("Out of memory.");

        for (mxml_node_t *bn = mxmlFindElement(gn, gn, "base", NULL, NULL, MXML_DESCEND_FIRST); bn;
             bn = mxmlFindElement(bn, gn, "base", NULL, NULL, MXML_NO_DESCEND)) {
            if (g->nb >= nbd) XFAIL("ciosmaps.xml: invalid basescount %ld for %s.", nbd, g->name);
            xbase_t *b = &g->b[g->nb++];
            XATTR(b1, bn, "ios");
            XATTR(b2, bn, "version");
            XATTR(b3, bn, "contentscount");
            XATTR(b4, bn, "modulescount");
            long ios, bver;
            if (!xnum(b1, 10, 1, 255, &ios) || !xnum(b2, 10, 1, 65535, &bver) || !xnum(b3, 10, 1, 64, &ncd) ||
                !xnum(b4, 10, 0, 16, &nmd))
                XFAIL("ciosmaps.xml: bad <base> attributes in %s.", g->name);
            b->ios = (int)ios;
            b->ver = (int)bver;
            b->e = calloc((size_t)ncd, sizeof(xent_t));
            if (!b->e) XFAIL("Out of memory.");

            for (mxml_node_t *cn = mxmlFindElement(bn, bn, "content", NULL, NULL, MXML_DESCEND_FIRST); cn;
                 cn = mxmlFindElement(cn, bn, "content", NULL, NULL, MXML_NO_DESCEND)) {
                if (b->ne >= ncd) XFAIL("ciosmaps.xml: invalid contentscount %ld for IOS%d.", ncd, b->ios);
                xent_t *x = &b->e[b->ne++];
                XATTR(c1, cn, "id");
                if (!xnum(c1, 16, 0, 0x7FFFFFFF, &v)) XFAIL("ciosmaps.xml: bad content id in IOS%d.", b->ios);
                x->cid = (u32)v;
                const char *pc = mxmlElementGetAttr(cn, "patchscount");
                npd = 0;
                if (pc && !xnum(pc, 10, 0, 64, &npd))
                    XFAIL("ciosmaps.xml: bad patchscount in IOS%d content %x.", b->ios, (unsigned)x->cid);
                x->p = calloc(npd ? (size_t)npd : 1, sizeof(xpatch_t));
                if (!x->p) XFAIL("Out of memory.");

                for (mxml_node_t *pn = mxmlFindElement(cn, cn, "patch", NULL, NULL, MXML_DESCEND_FIRST); pn;
                     pn = mxmlFindElement(pn, cn, "patch", NULL, NULL, MXML_NO_DESCEND)) {
                    if (x->np >= npd) break; /* the installer reads patchscount of them */
                    xpatch_t *q = &x->p[x->np++];
                    XATTR(p1, pn, "offset");
                    XATTR(p2, pn, "size");
                    XATTR(p3, pn, "originalbytes");
                    XATTR(p4, pn, "newbytes");
                    long off, sz;
                    if (!xnum(p1, 16, 0, 0x7FFFFFFF, &off) || !xnum(p2, 10, 1, 256, &sz))
                        XFAIL("ciosmaps.xml: bad patch in IOS%d content %x.", b->ios, (unsigned)x->cid);
                    q->off = (u32)off;
                    q->n = (u32)sz;
                    q->orig = xbytes(p3, q->n);
                    q->neu = xbytes(p4, q->n);
                    if (!q->orig || !q->neu)
                        XFAIL("ciosmaps.xml: invalid size attribute %ld for IOS%d content %x patch %d.", sz, b->ios,
                              (unsigned)x->cid, x->np);
                }
                if (x->np < npd)
                    XFAIL("ciosmaps.xml: only %d/%ld patches for IOS%d content %x.", x->np, npd, b->ios,
                          (unsigned)x->cid);

                const char *mn = mxmlElementGetAttr(cn, "module");
                if (mn) {
                    if (b->nmod >= nmd) XFAIL("ciosmaps.xml: invalid modulescount %ld for IOS%d.", nmd, b->ios);
                    XATTR(m1, cn, "tmdmoduleid");
                    if (!xnum(m1, 10, -1, 65535, &v)) XFAIL("ciosmaps.xml: bad tmdmoduleid for module %s.", mn);
                    x->tmdid = (u16)v;
                    x->is_mod = true;
                    if (!xmodule(m, za, g->name, mn, &x->mod, &x->modsize))
                        XFAIL("The d2x release has no %s module for %s (IOS%d).", mn, g->name, b->ios);
                    b->nmod++;
                }
            }
            if (b->ne < ncd) XFAIL("ciosmaps.xml: only %d/%ld contents for IOS%d.", b->ne, ncd, b->ios);
            if (b->nmod < nmd) XFAIL("ciosmaps.xml: only %d/%ld modules for IOS%d.", b->nmod, nmd, b->ios);
        }
        if (g->nb < nbd) XFAIL("ciosmaps.xml: only %d/%ld bases for %s.", g->nb, nbd, g->name);
    }
    if (m->ng < ngd) XFAIL("ciosmaps.xml: only %d/%ld groups.", m->ng, ngd);

    mxmlDelete(root);
    return true;
bad:
    if (root) mxmlDelete(root);
    xmaps_free(m);
    return false;
}

typedef struct {
    const xgroup_t *g;
    const xbase_t *x;
} cx_t;

#define FAIL(...)                                                                                                      \
    do {                                                                                                               \
        snprintf(err, en, __VA_ARGS__);                                                                                \
        goto bad;                                                                                                      \
    } while (0)

/* IOS `ios` (version `ver`, or the latest when 0) of Nintendo's update server, made into a WAD for slot `dst`:
 * with `cx` as a d2x cIOS (patched and given the modules), without as a patched IOS (the ES module patched).
 * `installed` is the version now in the slot (-1 none); an older one than it is refused unless it is a stub
 * (then err starts with "skip"). The WAD is malloc'd; NULL with err filled. */
static u8 *build_wad(u32 ios, int ver, u32 dst, const cx_t *cx, int installed, bool stub, u32 *wad_len, char *err,
                     size_t en)
{
    u8 *t0 = NULL, *c0 = NULL, *tmd = NULL, *tik = NULL, *certsys = NULL, *wad = NULL;
    u8 *cd[MAXC] = {0};
    u32 cn[MAXC] = {0}, cc[MAXC] = {0};
    int nc = 0;
    char path[160];
    u32 l0 = 0, l1 = 0;

    /* Nintendo serves the vWii's IOS under title 00000007-xx (their TMD and ticket name 00000001-xx inside), the Wii's
     * under 00000001-xx: with the wrong one the versions 404 (checked against the server) */
    const u32 major = g_is_vwii ? 7 : 1;
    g_step = 0;
    g_steps = 3;
    snprintf(path, sizeof(path), ver > 0 ? "/ccs/download/%08x%08x/tmd.%d" : "/ccs/download/%08x%08x/tmd",
             (unsigned)major, (unsigned)ios, ver);
    g_l1 = "Getting the IOS's TMD";
    if (!(t0 = nus_get(path, &l0)))
        FAIL(input_cancel_held() ? "Stopped. Nothing was installed."
                                 : "Couldn't get IOS%u's TMD from Nintendo's update server.",
             (unsigned)ios);
    if (l0 < RECS || be32(t0) != 0x10001) FAIL("IOS%u's TMD is not what was expected.", (unsigned)ios);
    int n = be16(t0 + 0x1DE);
    u32 tl0 = RECS + REC * (u32)n;
    if (n < 1 || n + 8 > MAXC || l0 < tl0 || be32(t0 + 0x18C) != 1 || be32(t0 + 0x190) != ios)
        FAIL("IOS%u's TMD is for a different title.", (unsigned)ios);
    int got_ver = be16(t0 + 0x1DC);
    if (ver > 0 && got_ver != ver)
        FAIL("The server's IOS%u is version %d, not the expected %d.", (unsigned)ios, got_ver, ver);
    /* byte 0x183 of the TMD is the vWii flag: a Wii IOS on a vWii (or the reverse) bricks, whatever the title ID
     * says */
    if ((t0[0x183] != 0) != g_is_vwii)
        FAIL("IOS%u from the server is for the %s, not this console, so nothing was installed.", (unsigned)ios,
             g_is_vwii ? "Wii" : "vWii");
    int target = cx ? cx->g->rev : got_ver; /* what the slot will hold */
    if (installed > target && !stub)
        FAIL("skip: IOS%u v%d is installed, newer than v%d", (unsigned)ios, installed, target);

    snprintf(path, sizeof(path), "/ccs/download/%08x%08x/cetk", (unsigned)major, (unsigned)ios);
    g_l1 = "Getting the IOS's ticket";
    if (!(c0 = nus_get(path, &l1)) || l1 < 0x2A4 || be32(c0) != 0x10001 || be32(c0 + 0x1DC) != 1 ||
        be32(c0 + 0x1E0) != ios)
        FAIL("Couldn't get IOS%u's ticket from Nintendo's update server.", (unsigned)ios);

    tmd = calloc(1, RECS + REC * MAXC + 32);
    tik = calloc(1, 0x2A4 + 32);
    if (!tmd || !tik) FAIL("Out of memory.");
    memcpy(tmd, t0, tl0);
    memcpy(tik, c0, 0x2A4);
    free(t0);
    free(c0);
    t0 = c0 = NULL;

    /* the title key */
    u8 ck[16], key[16], iv[16];
    int ci = tik[0x1F1] > 2 ? 0 : tik[0x1F1];
    if (!arc_common_key(ci, ck)) FAIL("The ticket uses a common key that isn't known.");
    aes128_t dec;
    aes128_init_dec(&dec, ck);
    memset(iv, 0, 16);
    memcpy(iv, tik + 0x1DC, 8);
    aes128_cbc_decrypt(&dec, iv, tik + 0x1BF, key, 16);
    aes128_init_dec(&dec, key);

    /* the contents: downloaded, decrypted, checked against the TMD, patched */
    g_steps = n + 2;
    u32 freecid = 0;
    int es_i = -1;
    for (int i = 0; i < n; i++) {
        u8 *rec = tmd + RECS + REC * (u32)i;
        u32 cid = be32(rec);
        u32 idx = be16(rec + 4);
        u64 size = be64(rec + 8);
        if (!size || size > (8u << 20)) FAIL("A content of IOS%u has an odd size.", (unsigned)ios);
        u32 enc = ((u32)size + 15) & ~15u;

        char l[48];
        snprintf(l, sizeof(l), "Downloading IOS%u, part %d of %d", (unsigned)ios, i + 1, n);
        g_l1 = l;
        g_step = i + 1;
        snprintf(path, sizeof(path), "/ccs/download/%08x%08x/%08x", (unsigned)major, (unsigned)ios, (unsigned)cid);
        u32 cl = 0;
        u8 *c = nus_get(path, &cl);
        if (!c || cl < enc) {
            free(c);
            FAIL(input_cancel_held() ? "Stopped. Nothing was installed." : "Couldn't download part %d of IOS%u.", i + 1,
                 (unsigned)ios);
        }

        u8 *d = malloc(enc + 32);
        if (!d) {
            free(c);
            FAIL("Out of memory.");
        }
        memset(iv, 0, 16);
        put16(iv, idx);
        aes128_cbc_decrypt(&dec, iv, c, d, enc);
        free(c);
        cd[nc] = d;
        cn[nc] = enc;
        cc[nc++] = cid;

        u8 h[20];
        sha1_t s;
        sha1_init(&s);
        sha1_update(&s, d, (size_t)size);
        sha1_final(&s, h);
        if (memcmp(h, rec + 16, 20))
            FAIL("Part %d of IOS%u doesn't match its TMD, so nothing was installed.", i + 1, (unsigned)ios);
        if (cid > freecid) freecid = cid;

        if (cx) {
            const xent_t *x = i < cx->x->ne ? &cx->x->e[i] : NULL;
            if (x && x->np) {
                if (x->is_mod || x->cid != cid)
                    FAIL("The cIOS recipe doesn't line up with IOS%u's contents.", (unsigned)ios);
                for (int j = 0; j < x->np; j++) {
                    const xpatch_t *q = &x->p[j];
                    if ((u64)q->off + q->n > size || memcmp(d + q->off, q->orig, q->n))
                        FAIL(
                            "IOS%u isn't the version the cIOS recipe expects (a patch doesn't fit), so nothing was installed.",
                            (unsigned)ios);
                    memcpy(d + q->off, q->neu, q->n);
                }
                sha1_init(&s);
                sha1_update(&s, d, (size_t)size);
                sha1_final(&s, rec + 16);
                if (be16(rec + 6) == 0x8001) put16(rec + 6, 1);
            }
        } else if (es_i < 0 && is_es(d, (u32)size)) {
            es_i = i;
        }
    }
    if (!cx) {
        if (es_i < 0) FAIL("IOS%u has no ES module to patch.", (unsigned)ios);
        u8 *rec = tmd + RECS + REC * (u32)es_i;
        /* every IOS in both version tables has exactly 4 spots; anything else is an unknown build */
        if (es_patch(cd[es_i], (u32)be64(rec + 8), true) != 4)
            FAIL("IOS%u's ES module isn't the build the patches were made for, so nothing was installed.",
                 (unsigned)ios);
        sha1_t s;
        sha1_init(&s);
        sha1_update(&s, cd[es_i], (size_t)be64(rec + 8));
        sha1_final(&s, rec + 16);
        if (be16(rec + 6) == 0x8001) put16(rec + 6, 1);
    }

    /* the cIOS modules, as the d2x installer's addModule adds them */
    if (cx) {
        for (int i = 0; i < cx->x->ne; i++) {
            const xent_t *x = &cx->x->e[i];
            if (!x->is_mod) continue;
            u32 ml = x->modsize;
            u32 padded = (ml + 31) & ~31u;
            u8 *d = calloc(1, padded + 32);
            int num = be16(tmd + 0x1DE);
            if (!d || num + 1 > MAXC) {
                free(d);
                FAIL("Out of memory.");
            }
            memcpy(d, x->mod, ml);
            u32 t = (u32)(u16)x->tmdid;
            if (t < (u32)num)
                memcpy(tmd + RECS + REC * (u32)num, tmd + RECS + REC * t, REC);
            else
                t = (u32)num;
            u8 *rec = tmd + RECS + REC * t;
            put32(rec, ++freecid);
            put16(rec + 4, (u32)num);
            put16(rec + 6, 1);
            put64(rec + 8, padded);
            sha1_t s;
            sha1_init(&s);
            sha1_update(&s, d, padded);
            sha1_final(&s, rec + 16);
            put16(tmd + 0x1DE, (u32)num + 1);
            cd[nc] = d;
            cn[nc] = padded;
            cc[nc++] = freecid;
        }
        put16(tmd + 0x1DC, (u32)cx->g->rev);
    }

    /* the title: the slot's ID (the title key encrypted again for it), then fakesigned */
    u8 newid[8] = {0, 0, 0, 1, 0, 0, 0, (u8)dst};
    bool moved = dst != ios;
    if (moved) {
        memcpy(tik + 0x1DC, newid, 8);
        memcpy(tmd + 0x18C, newid, 8);
        memset(iv, 0, 16);
        memcpy(iv, newid, 8);
        aes128_enc_t e;
        aes128_init_enc(&e, ck);
        aes128_cbc_encrypt(&e, iv, key, tik + 0x1BF, 16);
        memset(&e, 0, sizeof(e));
        if (!hbc_fakesign(tik, tik + 0x140, 0x164, tik + 0x262)) FAIL("Couldn't fakesign the ticket.");
    }
    int num = be16(tmd + 0x1DE);
    u32 tl = RECS + REC * (u32)num;
    g_l1 = "Signing";
    if (!hbc_fakesign(tmd, tmd + 0x140, tl - 0x140, tmd + 0x1E2)) FAIL("Couldn't fakesign the TMD.");

    /* the WAD */
    u32 sl;
    if (!(certsys = isfs_read("/sys/cert.sys", &sl))) FAIL("Couldn't read the certificates (/sys/cert.sys).");
    u32 data = 0;
    for (int i = 0; i < num; i++)
        data += up64((u32)((be64(tmd + RECS + REC * (u32)i + 8) + 15) & ~15ull));
    u32 total = 0x40 + up64(CERTS_LEN) + up64(0x2A4) + up64(tl) + data;
    wad = calloc(1, total + 64);
    if (!wad) FAIL("Out of memory for the WAD (%u KB).", (unsigned)(total / 1024));
    put32(wad, 0x20);
    put32(wad + 4, 0x49730000);
    put32(wad + 8, CERTS_LEN);
    put32(wad + 16, 0x2A4);
    put32(wad + 20, tl);
    put32(wad + 24, data);

    u32 at = 0x40;
    if (!wad_make_certs(certsys, sl, wad + at)) FAIL("Couldn't pick the certificates out of /sys/cert.sys.");
    at += up64(CERTS_LEN);
    memcpy(wad + at, tik, 0x2A4);
    at += up64(0x2A4);
    memcpy(wad + at, tmd, tl);
    at += up64(tl);

    aes128_enc_t enc;
    aes128_init_enc(&enc, key);
    for (int i = 0; i < num; i++) {
        const u8 *rec = tmd + RECS + REC * (u32)i;
        u32 cid = be32(rec), len = (u32)((be64(rec + 8) + 15) & ~15ull);
        int k = 0;
        while (k < nc && cc[k] != cid)
            k++;
        if (k == nc || cn[k] < len) FAIL("Content %08x went missing while building the WAD.", (unsigned)cid);
        memset(iv, 0, 16);
        put16(iv, be16(rec + 4));
        aes128_cbc_encrypt(&enc, iv, cd[k], wad + at, len);
        at += up64(len);
    }

    memset(&enc, 0, sizeof(enc));
    memset(&dec, 0, sizeof(dec));
    memset(key, 0, 16);
    memset(ck, 0, 16);
    for (int i = 0; i < nc; i++)
        free(cd[i]);
    free(tmd);
    free(tik);
    free(certsys);
    *wad_len = at;
    return wad;
bad:
    for (int i = 0; i < nc; i++)
        free(cd[i]);
    free(t0);
    free(c0);
    free(tmd);
    free(tik);
    free(certsys);
    free(wad);
    return NULL;
}

/* The WAD to <drive>/GodModeWii/<sub>/<name>, then the usual install. 0 when installed. */
static int save_and_install(int dev, const char *sub, const char *name, u8 *wad, u32 len, char *msg, size_t mn)
{
    char dir[VFS_PATH_MAX], path[VFS_PATH_MAX];
    snprintf(dir, sizeof(dir), "%sGodModeWii", g_devs[dev].root);
    if (!vfs_exists(dir)) vfs_mkdir(dir);
    snprintf(dir, sizeof(dir), "%sGodModeWii/%s", g_devs[dev].root, sub);
    if (!vfs_exists(dir)) vfs_mkdir(dir);
    vfs_file f;
    bool good = vfs_join(path, sizeof(path), dir, name) && vfs_open_write(&f, path);
    if (good) {
        good = vfs_write(&f, wad, len) == (s32)len;
        good = vfs_close_checked(&f) && good;
    }
    free(wad);
    if (!good) {
        snprintf(msg, mn, "Couldn't save the WAD as %s.", name);
        return -1;
    }
    return wad_install_one(path, msg, mn);
}

/* ------------------------------------------------------------------ GitHub */

static const char *json_val(const char *p, const char *key, char *out, size_t n)
{
    char k[40];
    snprintf(k, sizeof(k), "\"%s\"", key);
    const char *s = strstr(p, k);
    if (!s) return NULL;
    s = strchr(s + strlen(k), ':');
    if (!s) return NULL;
    while (*++s == ' ') {
    }
    if (*s != '"') return NULL;
    size_t i = 0;
    for (s++; *s && *s != '"' && i + 1 < n; s++)
        out[i++] = *s;
    out[i] = '\0';
    return *s == '"' ? s + 1 : NULL;
}

static bool has_ci(const char *s, const char *w)
{
    size_t n = strlen(w);
    for (; *s; s++)
        if (!strncasecmp(s, w, n)) return true;
    return false;
}

/* The d2x release zip for this console (the vWii one inside the vWii) of a repository's latest release:
 * its bytes (malloc'd) and the SHA-256 its API entry lists, if any. */
static u8 *get_release_zip(const char *repo, bool vwii, size_t *len, char *tag, size_t tn, bool *have_sum, u8 sum[32])
{
    char url[200];
    snprintf(url, sizeof(url), "https://api.github.com/repos/%s/releases/latest", repo);
    char *json = NULL;
    g_l1 = "Asking GitHub for the latest d2x release";
    g_step = 0;
    g_steps = 1;
    if (net_get_retry(url, "application/vnd.github+json", &json, NULL, 512 * 1024, gh_pg, NULL) < 0) return NULL;
    json_val(json, "tag_name", tag, tn);
    char burl[400] = "", name[96] = "";
    *have_sum = false;
    for (const char *p = json; (p = json_val(p, "browser_download_url", burl, sizeof(burl)));) {
        const char *sl = strrchr(burl, '/');
        if (!sl) continue;
        snprintf(name, sizeof(name), "%s", sl + 1);
        size_t nl = strlen(name);
        if (nl < 5 || strcasecmp(name + nl - 4, ".zip") || !has_ci(name, "d2x") || has_ci(name, "vwii") != vwii)
            continue;
        /* the "digest" the API lists for this asset sits between its "name" and its download URL */
        const char *q = strstr(json, name);
        const char *end = strstr(q ? q : json, "browser_download_url");
        const char *dg = q ? strstr(q, "\"digest\"") : NULL;
        char hex[96];
        if (dg && end && dg < end && json_val(dg, "digest", hex, sizeof(hex)) && !strncmp(hex, "sha256:", 7) &&
            strlen(hex + 7) == 64) {
            *have_sum = true;
            for (int i = 0; i < 32; i++) {
                unsigned v = 0;
                if (sscanf(hex + 7 + i * 2, "%2x", &v) != 1) {
                    *have_sum = false;
                    break;
                }
                sum[i] = (u8)v;
            }
        }
        free(json);
        char *zip = NULL;
        static char l[120];
        snprintf(l, sizeof(l), "Downloading %s", name);
        g_l1 = l;
        if (net_get_retry(burl, NULL, &zip, len, 4u << 20, gh_pg, NULL) < 0) {
            g_l1 = NULL;
            return NULL;
        }
        g_l1 = NULL;
        return (u8 *)zip;
    }
    free(json);
    return NULL;
}

/* ------------------------------------------------------------------ the d2x cIOS */

static const struct {
    int base, slot;
} CIOS_SET[] = {{56, 249}, {57, 250}, {58, 251}, {38, 248}};
#define NCIOS ((int)(sizeof(CIOS_SET) / sizeof(CIOS_SET[0])))

void cios_install(void)
{
    g_title = "D2X CIOS";
    if (g_is_dolphin) {
        fail("There is no NAND to install an IOS to under an emulator.");
        return;
    }
    int dev = hbc_pick_drive();
    if (dev < 0) {
        fail("The WAD for each IOS is saved to the SD card or a USB drive first, and there is no writable one.");
        return;
    }
    if (!nand_guards(sm_ios())) return;
    if (!net_up()) return;

    char tag[40] = "";
    u8 sum[32];
    bool have_sum = false;
    size_t zl = 0;
    static const char *const REPOS[] = {"wiidev/d2x-cios"};
    u8 *zip = NULL;
    for (int r = 0; r < 1 && !zip; r++) {
        zip = get_release_zip(REPOS[r], g_is_vwii, &zl, tag, sizeof(tag), &have_sum, sum);
        if (!zip && input_cancel_held()) {
            fail("Stopped. Nothing was installed.");
            return;
        }
    }
    if (!zip) {
        fail("Couldn't download the d2x cIOS release from GitHub (wiidev/d2x-cios). Is the network up?");
        return;
    }

    if (have_sum) {
        u8 got[32];
        WIIUPDATE_Sha256(zip, zl, got);
        if (memcmp(got, sum, 32)) {
            free(zip);
            fail(
                "The downloaded d2x release doesn't match the checksum GitHub lists for it, so nothing was installed.");
            return;
        }
    }

    archive_t *za = archive_open_memory(zip, zl, "d2x.zip");
    if (!za) {
        fail("The downloaded d2x release isn't a zip file this can read.");
        return;
    }
    u32 xl = 0;
    char *xml = (char *)zip_file(za, "apps/d2x-cios-installer/ciosmaps.xml", &xl);
    if (!xml) {
        archive_close(za);
        fail("The d2x release has no ciosmaps.xml (the cIOS recipe), so it can't be installed from here.");
        return;
    }

    xmaps_t maps;
    char perr[300] = "";
    bool ok = parse_maps(xml, za, &maps, perr, sizeof(perr));
    free(xml);
    if (!ok) {
        archive_close(za);
        char m[420];
        snprintf(
            m, sizeof(m),
            "The cIOS recipe in the d2x release is not what the d2x installer accepts, so nothing was installed:\n\n%s",
            perr);
        fail(m);
        return;
    }

    /* the group for this console: the vWii recipe only inside a vWii, the Wii one only on a Wii */
    const xgroup_t *grp = &maps.g[0];
    const xbase_t *xb[NCIOS];
    if (has_ci(grp->name, "vwii") != g_is_vwii) {
        xmaps_free(&maps);
        archive_close(za);
        fail("The release's cIOS recipe is for the other console type (Wii / vWii), so nothing was installed.");
        return;
    }

    for (int i = 0; i < NCIOS; i++) {
        xb[i] = NULL;
        for (int j = 0; j < grp->nb; j++)
            if (grp->b[j].ios == CIOS_SET[i].base) xb[i] = &grp->b[j];
        if (!xb[i]) {
            char m[120];
            snprintf(m, sizeof(m), "The cIOS recipe has no base IOS%d, so nothing was installed.", CIOS_SET[i].base);
            xmaps_free(&maps);
            archive_close(za);
            fail(m);
            return;
        }
    }

    /* which of the slots */
    char list[400] = "";
    int todo = 0, skipped = 0;
    bool want[NCIOS];
    int run = IOS_GetVersion(), smi = sm_ios();
    for (int i = 0; i < NCIOS; i++) {
        int have = ios_ver(CIOS_SET[i].slot);
        want[i] = have < grp->rev;
        if (want[i] && (CIOS_SET[i].slot == run || CIOS_SET[i].slot == smi)) {
            /* never overwrite the IOS this runs on or the one the Wii Menu boots with */
            want[i] = false;
            skipped++;
            char one[96];
            snprintf(one, sizeof(one), "(IOS%d skipped: %s)  ", CIOS_SET[i].slot,
                     CIOS_SET[i].slot == run ? "GodModeWii runs on it" : "the Wii Menu boots with it");
            strncat(list, one, sizeof(list) - strlen(list) - 1);
        }
        if (!want[i]) continue;
        todo++;
        char one[96];
        snprintf(one, sizeof(one), "IOS%d (base IOS%d)%s  ", CIOS_SET[i].slot, CIOS_SET[i].base,
                 have >= 0 ? " replaces the cIOS there" : "");
        strncat(list, one, sizeof(list) - strlen(list) - 1);
    }
    char q[900];
    if (!todo && skipped) {
        /* a slot left alone isn't "or newer is installed" (#10) */
        snprintf(q, sizeof(q),
                 "Nothing was installed. The other slots already hold the d2x cIOS %s (revision %d) "
                 "or newer, and these were left alone:\n\n%s",
                 tag, grp->rev, list);
        app_redraw();
        ui_message(g_title, C_YELLOW, q);
        goto done;
    }
    if (!todo) {
        snprintf(q, sizeof(q),
                 "Nothing to install: the d2x cIOS %s (revision %d) or newer is in slots 248 to 251.\n\n%s", tag,
                 grp->rev, list);
        app_redraw();
        ui_message(g_title, C_GREEN, q);
        goto done;
    }
    snprintf(
        q, sizeof(q),
        "Install the d2x cIOS %s (revision %d) for the %s?\n\n%s\n\nNintendo's IOS is downloaded over the network, "
        "checked, patched and given the d2x modules as the d2x cIOS installer does, then installed to slots 248 to "
        "251, as wii.hacks.guide/cios does. Slots 248 to 251 hold no official IOS.%s",
        tag, grp->rev, g_is_vwii ? "vWii (the Wii U's)" : "Wii", list, BACKUP_TIP);
    app_redraw();
    if (!ui_confirm(g_title, C_YELLOW, q) || !risk_ensure_unlocked()) goto done;

    char summary[700] = "";
    for (int i = 0; i < NCIOS; i++) {
        if (!want[i]) continue;
        char what[64], msg[600], err[300] = "";
        snprintf(what, sizeof(what), "IOS%d", CIOS_SET[i].slot);
        cx_t cx = {grp, xb[i]};
        u32 wl;
        int have = ios_ver(CIOS_SET[i].slot);
        u8 *wad = build_wad(CIOS_SET[i].base, xb[i]->ver, CIOS_SET[i].slot, &cx, have, false, &wl, err, sizeof(err));
        if (!wad) {
            snprintf(msg, sizeof(msg), "%s was not installed:\n\n%s%s", what, err,
                     summary[0] ? "\n\nAlready installed:\n" : "");
            strncat(msg, summary, sizeof(msg) - strlen(msg) - 1);
            fail(msg);
            goto done;
        }

        char file[48];
        snprintf(file, sizeof(file), "cIOS%d-base%d-d2x-%s.wad", CIOS_SET[i].slot, CIOS_SET[i].base, tag);
        say("Installing...", 100);
        int r = save_and_install(dev, "cios", file, wad, wl, msg, sizeof(msg));
        if (r == 0 && ios_ver(CIOS_SET[i].slot) != grp->rev) {
            /* read back like SysCheck: ES said yes, the NAND must agree */
            snprintf(msg, sizeof(msg), "The install reported success, but the NAND doesn't show IOS%d as revision %d.",
                     CIOS_SET[i].slot, grp->rev);
            r = -1;
        }
        if (r != 0) {
            char m[900];
            snprintf(m, sizeof(m), "%s was not installed:\n\n%s%s", what, msg,
                     summary[0] ? "\n\nAlready installed:\n" : "");
            strncat(m, summary, sizeof(m) - strlen(m) - 1);
            fail(m);
            goto done;
        }

        char line[48];
        snprintf(line, sizeof(line), "IOS%d (base %d) rev %d\n", CIOS_SET[i].slot, CIOS_SET[i].base, grp->rev);
        strncat(summary, line, sizeof(summary) - strlen(summary) - 1);
    }
    snprintf(q, sizeof(q), "Installed the d2x cIOS %s:\n\n%s\nThe WADs stay in GodModeWii/cios/.", tag, summary);
    app_redraw();
    ui_message("D2X CIOS INSTALLED", C_GREEN, q);
done:
    xmaps_free(&maps);
    archive_close(za);
}

/* ------------------------------------------------------------------ patched IOS */

/* The IOS ModMii patches by default, each with the version Nintendo's last Wii update left of it; in the vWii only
 * the four it has (their vWii versions). The version is always named: the update server also holds the vWii
 * ones under the same title IDs, so "the latest" could be the wrong console's. */
static const struct {
    u8 ios;
    u16 ver;
} WII_SET[] = {{31, 3608}, {33, 3608}, {34, 3608}, {35, 3608}, {36, 3608}, {37, 5663}, {38, 4124},
               {53, 5663}, {55, 5663}, {56, 5662}, {57, 5919}, {58, 6176}, {61, 5662}};
static const struct {
    u8 ios;
    u16 ver;
} VWII_SET[] = {{38, 4380}, {56, 5918}, {57, 6175}, {58, 6432}};
#define NWII ((int)(sizeof(WII_SET) / sizeof(WII_SET[0])))

typedef struct {
    int ios, ver, have;
    bool stub;
    const char *why; /* NULL = nothing to do */
} scan_t;

void ios_patched_install(void)
{
    g_title = "PATCHED IOS";
    if (g_is_dolphin) {
        fail("There is no NAND to install an IOS to under an emulator.");
        return;
    }
    int dev = hbc_pick_drive();
    if (dev < 0) {
        fail("The WAD for each IOS is saved to the SD card or a USB drive first, and there is no writable one.");
        return;
    }

    ISFS_Initialize();
    int run = IOS_GetVersion(), smi = sm_ios(), todo = 0;
    if (!nand_guards(smi)) return;
    ui_splash("Checking the installed IOS...");
    scan_t sc[16];
    int ns = g_is_vwii ? (int)(sizeof(VWII_SET) / sizeof(VWII_SET[0])) : NWII;
    char list[600] = "", skip[480] = "";
    int n_unread = 0; /* installed IOS whose ES module couldn't be read: neither "patched" nor "to do" */
    for (int i = 0; i < ns; i++) {
        scan_t *s = &sc[i];
        s->ios = g_is_vwii ? VWII_SET[i].ios : WII_SET[i].ios;
        s->ver = g_is_vwii ? VWII_SET[i].ver : WII_SET[i].ver;
        s->have = ios_ver((u32)s->ios);
        s->stub = s->have >= 0 && ios_is_stub((u8)s->ios);
        s->why = NULL;
        if (s->ios == run || s->ios == smi) { /* the IOS this runs on and the Wii Menu's are left alone */
            char one[64];
            snprintf(one, sizeof(one), "IOS%d skipped: %s\n", s->ios,
                     s->ios == run ? "GodModeWii runs on it" : "the Wii Menu boots with it");
            strncat(skip, one, sizeof(skip) - strlen(skip) - 1);
            continue;
        }
        int es = s->have >= 0 && !s->stub ? es_state((u32)s->ios) : 0;
        if (s->have < 0)
            s->why = "not installed";
        else if (s->stub)
            s->why = "a stub";
        else if (es == 0)
            s->why = "not patched";
        /* es == -1: its ES module couldn't be read, so it's left alone rather than rewritten blind, and said so:
         * counting it as patched made "Every IOS ... already patched" show on a Wii that had none of them (#10) */
        if (!s->why && es < 0) {
            char one[64];
            snprintf(one, sizeof(one), "IOS%d: its ES module couldn't be read\n", s->ios);
            strncat(skip, one, sizeof(skip) - strlen(skip) - 1);
            n_unread++;
        }
        if (!s->why) continue;
        todo++;
        char one[64];
        snprintf(one, sizeof(one), "IOS%d (%s)\n", s->ios, s->why);
        strncat(list, one, sizeof(list) - strlen(list) - 1);
    }

    app_redraw(); /* the scan's splash and its tip would show around the box */
    char q[1100];
    if (!todo && n_unread) {
        snprintf(q, sizeof(q),
                 "Nothing was installed, but %d IOS couldn't be checked, so whether they are patched is not "
                 "known.\n\nNot checked:\n%s",
                 n_unread, skip);
        ui_message(g_title, C_YELLOW, q);
        return;
    }
    if (!todo) {
        snprintf(q, sizeof(q),
                 "Every IOS this checks is installed and already patched (fakesign, ES_Identify, NAND permissions, "
                 "version check). Nothing to do.%s%s",
                 skip[0] ? "\n\nNot checked:\n" : "", skip);
        ui_message(g_title, C_GREEN, q);
        return;
    }
    snprintf(
        q, sizeof(q),
        "Install these as patched IOS for the %s?\n\n%s\n\nEach is the latest version of Nintendo's own IOS for "
        "this console type, downloaded over the network and checked against its TMD, with the ES module patched "
        "(fakesign, ES_Identify, NAND permissions, version check), then installed over the old one. Never an older "
        "version; the IOS running now and the Wii Menu's IOS are skipped.\n\nPatches as in libWiiSharp / Sharpii, the "
        "set as in ModMii.%s%s%s",
        g_is_vwii ? "vWii (the Wii U's)" : "Wii", list, BACKUP_TIP, skip[0] ? "\n\n" : "", skip);
    if (!ui_confirm(g_title, C_YELLOW, q) || !risk_ensure_unlocked()) return;
    if (!net_up()) return;

    char done[600] = "", skipped[300] = "", unread[200] = "";
    int ok = 0;
    for (int i = 0; i < ns; i++) {
        scan_t *s = &sc[i];
        if (!s->why) continue;
        char err[300] = "", msg[600], what[24], file[48];
        snprintf(what, sizeof(what), "IOS%d", s->ios);
        u32 wl;
        u8 *wad = build_wad((u32)s->ios, s->ver, (u32)s->ios, NULL, s->have, s->stub, &wl, err, sizeof(err));
        if (!wad) {
            if (!strncmp(err, "skip", 4)) {
                snprintf(msg, sizeof(msg), "%s\n", err + 6);
                strncat(skipped, msg, sizeof(skipped) - strlen(skipped) - 1);
                continue;
            }
            snprintf(msg, sizeof(msg), "%s was not installed:\n\n%s%s", what, err,
                     done[0] ? "\n\nInstalled so far:\n" : "");
            strncat(msg, done, sizeof(msg) - strlen(msg) - 1);
            fail(msg);
            return;
        }

        snprintf(file, sizeof(file), "%s-patched.wad", what);
        say("Installing...", 100);
        int r = save_and_install(dev, "patched-ios", file, wad, wl, msg, sizeof(msg));
        if (r == 0) {
            /* read back like SysCheck: the version and the patches must be on the NAND; -1 means the ISFS
             * permissions don't allow reading the ES module back, which says nothing about the install */
            int st = es_state((u32)s->ios);
            if (ios_ver((u32)s->ios) != s->ver || st == 0) {
                snprintf(msg, sizeof(msg), "The install reported success, but the NAND doesn't show IOS%d v%d patched.",
                         s->ios, s->ver);
                r = -1;
            } else if (st < 0) {
                snprintf(msg, sizeof(msg), "IOS%d  ", s->ios);
                strncat(unread, msg, sizeof(unread) - strlen(unread) - 1);
            }
        }
        if (r != 0) {
            char m[900];
            snprintf(m, sizeof(m), "%s was not installed:\n\n%s%s", what, msg,
                     done[0] ? "\n\nInstalled so far:\n" : "");
            strncat(m, done, sizeof(m) - strlen(m) - 1);
            fail(m);
            return;
        }
        ok++;
        snprintf(msg, sizeof(msg), "%s  ", what);
        strncat(done, msg, sizeof(done) - strlen(done) - 1);
    }
    snprintf(q, sizeof(q), "Installed %d patched IOS: %s%s%s%s%s\n\nThe WADs stay in GodModeWii/patched-ios/.", ok,
             done, unread[0] ? "\n\nInstalled, but couldn't be read back to check the patches: " : "", unread,
             skipped[0] ? "\n\nSkipped:\n" : "", skipped);
    app_redraw();
    ui_message("PATCHED IOS INSTALLED", C_GREEN, q);
}

/* ------------------------------------------------------------------ WiiLink channels */

/* The WiiLink channels as the WiiLink Patcher (github.com/WiiLink24/WiiLink-Patcher-GUI, data/patches.json) makes
 * them: the channel from Nintendo's update server, bsdiff patches from patcher.wiilink24.com applied to chosen
 * contents, sometimes the patcher's own ticket or TMD. Made here, streamed to a WAD on the SD card or USB drive and
 * installed with the usual WAD installer. Not affiliated with WiiLink in any way. */

#define WL_URL "https://patcher.wiilink24.com"
#define WL_CAP (16u * 1024 * 1024) /* the biggest content of the channels offered here is 14.5 MB */

typedef struct {
    const char *name;   /* shown, and the WAD's file name */
    const char *folder; /* the patcher server's folder; NULL for an unpatched channel */
    u64 tid;
    u16 ver;
    bool tmd, tik; /* the patcher's own TMD / ticket replace Nintendo's */
    u8 np;
    struct {
        const char *file;
        u8 idx;
    } p[9];
} wl_t;

#define T(n, f, t, v, tm, tk, ...)                                                                                     \
    {                                                                                                                  \
        n, f, t##ull, v, tm, tk, 0,                                                                                    \
        {                                                                                                              \
            __VA_ARGS__                                                                                                \
        }                                                                                                              \
    }
static const wl_t WL_FORECAST[3] = {
    T("Forecast Channel (USA)", "forecast", 0x0001000248414645, 7, 0, 0, {"Forecast_1", 1}, {"Forecast_5", 5}),
    T("Forecast Channel (PAL)", "forecast", 0x0001000248414650, 7, 0, 0, {"Forecast_1", 1}, {"Forecast_5", 5}),
    T("Forecast Channel (Japan)", "forecast", 0x000100024841464a, 7, 0, 0, {"Forecast_1", 1}, {"Forecast_5", 5}),
};
static const wl_t WL_NEWS[3] = {
    T("News Channel (USA)", "news", 0x0001000248414745, 7, 0, 0, {"News_1", 1}),
    T("News Channel (PAL)", "news", 0x0001000248414750, 7, 0, 0, {"News_1", 1}),
    T("News Channel (Japan)", "news", 0x000100024841474a, 7, 0, 0, {"News_1", 1}),
};
static const wl_t WL_NC[3] = {
    T("Nintendo Channel (USA)", "nc", 0x0001000148415445, 1792, 0, 1, {"NC_1_USA", 1}),
    T("Nintendo Channel (PAL)", "nc", 0x0001000148415450, 1792, 0, 1, {"NC_1_PAL", 1}),
    T("Nintendo Channel (Japan)", "nc", 0x000100014841544a, 1792, 0, 0, {"NC_1_Japan", 1}),
};
static const wl_t WL_EVC[3] = {
    T("Everybody Votes Channel (USA)", "evc", 0x0001000148414a45, 512, 0, 1, {"EVC_1_USA", 1}),
    T("Everybody Votes Channel (PAL)", "evc", 0x0001000148414a50, 512, 0, 1, {"EVC_1_PAL", 1}),
    T("Everybody Votes Channel (Japan)", "evc", 0x0001000148414a4a, 512, 0, 0, {"EVC_1_Japan", 1}),
};
static const wl_t WL_CMOC[3] = {
    T("Check Mii Out Channel (USA)", "cmoc", 0x0001000148415045, 512, 0, 1, {"CMOC_1_USA", 1}, {"CMOC_4_USA", 4}),
    T("Mii Contest Channel (PAL)", "cmoc", 0x0001000148415050, 512, 0, 1, {"CMOC_1_PAL", 1}, {"CMOC_4_PAL", 4}),
    T("Check Mii Out Channel (Japan)", "cmoc", 0x000100014841504a, 512, 0, 0, {"CMOC_1_Japan", 1}, {"CMOC_4_Japan", 4}),
};
#define WIINOMA(n, L)                                                                                                  \
    T("Wii Room (" n ")", "WiinoMa", 0x000100014843494a, 1025, 1, 0, {"WiinoMa_0_Universal", 0},                       \
      {"WiinoMa_1_Universal", 1}, {"WiinoMa_2_" L, 2})
static const wl_t WL_ROOM[9] = {
    T("Wii no Ma (Japanese)", "WiinoMa", 0x000100014843494a, 1025, 0, 0, {"WiinoMa_1_Universal", 1},
      {"WiinoMa_2_Japan", 2}),
    WIINOMA("English", "English"),
    WIINOMA("Spanish", "Spanish"),
    WIINOMA("French", "French"),
    WIINOMA("German", "German"),
    WIINOMA("Italian", "Italian"),
    WIINOMA("Dutch", "Dutch"),
    T("Wii Room (Portuguese)", "WiinoMa", 0x000100014843494a, 1025, 1, 0, {"WiinoMa_0_Universal", 0},
      {"WiinoMa_1_Portuguese", 1}, {"WiinoMa_2_Portuguese", 2}, {"WiinoMa_3_Portuguese", 3},
      {"WiinoMa_4_Portuguese", 4}, {"WiinoMa_D_Portuguese", 13}),
    T("Wii Room (Russian)", "WiinoMa", 0x000100014843494a, 1025, 1, 0, {"WiinoMa_0_Universal", 0},
      {"WiinoMa_1_Russian", 1}, {"WiinoMa_2_Russian", 2}, {"WiinoMa_3_Russian", 3}, {"WiinoMa_4_Russian", 4},
      {"WiinoMa_9_Russian", 9}, {"WiinoMa_C_Russian", 12}, {"WiinoMa_D_Russian", 13}, {"WiinoMa_E_Russian", 14}),
};
static const wl_t WL_PRINTS[2] = {
    T("Digicam Print Channel (Japanese)", "Digicam", 0x000100014843444a, 1024, 0, 0, {"Digicam_1_Japan", 1}),
    T("Photo Prints Channel (English)", "Digicam", 0x000100014843444a, 1024, 1, 0, {"Digicam_0_English", 0},
      {"Digicam_1_English", 1}, {"Digicam_2_English", 2}),
};
static const wl_t WL_DEMAE[2] = {
    T("Demae Channel (Japanese)", "Demae", 0x000100014843484a, 512, 0, 0, {"Demae_1_Japan", 1}),
    T("Food Channel Standard (English)", "Demae", 0x000100014843484a, 512, 1, 0, {"Demae_0_English", 0},
      {"Demae_1_English", 1}, {"Demae_2_English", 2}),
};
static const wl_t WL_KIRBY[1] = {
    T("Kirby TV Channel", "ktv", 0x0001000148434d50, 257, 1, 1, {"ktv_2", 2}),
};
static const wl_t WL_DOMINOS[1] = {
    T("Food Channel Dominos (English)", "Dominos", 0x000100014843484a, 512, 1, 0, {"Dominos_0", 0}, {"Dominos_1", 1},
      {"Dominos_2", 2}),
};
/* Extras: the Photo Channel 1.1 as Nintendo's server has it (version 0: whichever is newest there), and the Wii Speak
 * Channel with the patcher's Wiimmfi patch */
static const wl_t WL_PHOTO[1] = {
    T("Photo Channel 1.1", NULL, 0x0001000248415941, 0, 0, 0, {0}),
};
static const wl_t WL_SPEAK[3] = {
    T("Wii Speak Channel (USA)", "ws", 0x0001000148434645, 512, 0, 0, {"WiiSpeak_1_USA", 1}),
    T("Wii Speak Channel (PAL)", "ws", 0x0001000148434650, 512, 0, 0, {"WiiSpeak_1_PAL", 1}),
    T("Wii Speak Channel (Japan)", "ws", 0x000100014843464a, 512, 0, 0, {"WiiSpeak_1_Japan", 1}),
};
static const wl_t WL_EATER[1] = {
    T("Food Channel Just Eat (English)", "eater", 0x000100014843484a, 512, 1, 0, {"JustEat_0_English", 0},
      {"JustEat_1_English", 1}, {"JustEat_2_English", 2}),
};
/* what some of them need besides: Region Select (Everybody Votes), the EULA (inside the vWii), the Internet Channel
 * (Domino's); each the console's own region */
static const wl_t WL_REGSEL[3] = {
    T("Region Select (USA)", "regsel", 0x0001000848414c45, 2, 0, 0, {"RegSel_1", 1}),
    T("Region Select (PAL)", "regsel", 0x0001000848414c50, 2, 0, 0, {"RegSel_1", 1}),
    T("Region Select (Japan)", "regsel", 0x0001000848414c4a, 2, 0, 0, {"RegSel_1", 1}),
};
static const wl_t WL_EULA[3] = {
    T("EULA (USA)", NULL, 0x0001000848414b45, 3, 0, 0, {0}),
    T("EULA (PAL)", NULL, 0x0001000848414b50, 3, 0, 0, {0}),
    T("EULA (Japan)", NULL, 0x0001000848414b4a, 3, 0, 0, {0}),
};
static const wl_t WL_INET[3] = {
    T("Internet Channel (USA)", NULL, 0x0001000148414445, 1024, 0, 0, {0}),
    T("Internet Channel (PAL)", NULL, 0x0001000148414450, 1024, 0, 0, {0}),
    T("Internet Channel (Japan)", NULL, 0x000100014841444a, 1024, 0, 0, {0}),
};
#undef T
#undef WIINOMA

typedef struct {
    const char *name;
    const wl_t *v; /* the variants (region or language) */
    int nv;
    bool by_region; /* the variants are USA / PAL / Japan: the console's is offered first */
    bool regional;  /* one of the "regional" channels: the WiiLink Address Settings WAD goes with it */
    int extra;      /* 1 Region Select, 2 Internet Channel */
    const char *vname[9];
    unsigned apps; /* WLAPP_* bits: the homebrew the WiiLink Patcher also gets for this channel */
} wl_group_t;

#define NV(a) ((int)(sizeof(a) / sizeof((a)[0])))
static const wl_group_t WL_GROUPS[] = {
    {"Forecast Channel", WL_FORECAST, 3, true, false, 0, {"USA", "PAL (Europe)", "Japan"}, WLAPP_AGC},
    {"News Channel", WL_NEWS, 3, true, false, 0, {"USA", "PAL (Europe)", "Japan"}},
    {"Nintendo Channel", WL_NC, 3, true, false, 0, {"USA", "PAL (Europe)", "Japan"}},
    {"Everybody Votes Channel", WL_EVC, 3, true, false, 1, {"USA", "PAL (Europe)", "Japan"}},
    {"Check Mii Out / Mii Contest Channel", WL_CMOC, 3, true, false, 0, {"USA", "PAL (Europe)", "Japan"}, WLAPP_WSR},
    {"Wii Room (Wii no Ma)",
     WL_ROOM,
     9,
     false,
     true,
     0,
     {"Japanese", "English", "Spanish", "French", "German", "Italian", "Dutch", "Portuguese", "Russian"}},
    {"Photo Prints (Digicam) Channel", WL_PRINTS, 2, false, true, 0, {"Japanese", "English"}},
    {"Food Channel: Demae (standard)", WL_DEMAE, 2, false, true, 0, {"Japanese", "English"}},
    {"Kirby TV Channel", WL_KIRBY, 1, false, true, 0, {"Kirby TV Channel"}},
    {"Food Channel: Domino's (US, Canada)", WL_DOMINOS, 1, false, true, 2, {"English"}, WLAPP_LINKER},
    {"Food Channel: Just Eat (some of Europe)", WL_EATER, 1, false, true, 0, {"English"}, WLAPP_LINKER},
    {"Wii Speak Channel (Wiimmfi)", WL_SPEAK, 3, true, false, 0, {"USA", "PAL (Europe)", "Japan"}},
    {"Photo Channel 1.1 (from Nintendo, unpatched)", WL_PHOTO, 1, false, false, 0, {"Photo Channel 1.1"}},
};
#define NWLG NV(WL_GROUPS)

static int wl_region(void) /* 0 USA, 1 PAL, 2 Japan; the console's (Korea and China: USA) */
{
    int r = CONF_GetRegion();
    return r == CONF_REGION_EU ? 1 : r == CONF_REGION_JP ? 2 : 0;
}

/* Content 0 on the NAND, or the whole title in content.bin on the SD card: the Wii Menu's own channel delete
 * removes the contents but leaves the TMD and ticket, which alone don't make it installed. */
static bool wl_has_content(u64 tid, const u8 *tmd, u32 size)
{
    u16 n = be16(tmd + 0x1DE);
    for (u16 i = 0; i < n && 0x1E4 + (u32)(i + 1) * 0x24 <= size; i++) {
        const u8 *r = tmd + 0x1E4 + i * 0x24;
        if (be16(r + 4) != 0) continue;
        if (be16(r + 6) & 0x8000) return true; /* shared: kept in /shared1 */
        char p[64] ATTRIBUTE_ALIGN(32);        /* straight through ISFS: the nand: drive may still be locked */
        snprintf(p, sizeof(p), "/title/%08x/%08x/content/%08x.app", (unsigned)(tid >> 32), (unsigned)tid,
                 (unsigned)be32(r));
        s32 fd = ISFS_Open(p, ISFS_OPEN_READ);
        if (fd >= 0) {
            ISFS_Close(fd);
            return true;
        }
        break;
    }
    char a[5], p[64];
    w2b_tid_ascii(tid, a);
    snprintf(p, sizeof(p), "sd:/private/wii/title/%s/content.bin", a);
    return vfs_exists(p);
}

static int wl_ver(u64 tid)
{
    u32 size = 0;
    if (ES_GetStoredTMDSize(tid, &size) < 0 || !size) return -1;
    u8 *tmd = memalign(32, (size + 31) & ~31u);
    int v = -1;
    if (tmd && ES_GetStoredTMD(tid, (signed_blob *)tmd, size) >= 0 && wl_has_content(tid, tmd, size))
        v = be16(tmd + 0x1DC);
    free(tmd);
    return v;
}

/* ---- bsdiff4 (the format Python's bsdiff4 writes, which the patcher's patches are in) */

typedef struct {
    bz_stream s;
    bool open;
} bzr_t;

static bool bzr_open(bzr_t *r, const u8 *p, u32 n)
{
    memset(r, 0, sizeof(*r));
    r->s.next_in = (char *)p;
    r->s.avail_in = n;
    r->open = BZ2_bzDecompressInit(&r->s, 0, 0) == BZ_OK;
    return r->open;
}

static bool bzr_read(bzr_t *r, u8 *out, u32 n)
{
    r->s.next_out = (char *)out;
    r->s.avail_out = n;
    while (r->s.avail_out) {
        u32 in0 = r->s.avail_in, out0 = r->s.avail_out;
        int rc = BZ2_bzDecompress(&r->s);
        if (rc != BZ_OK && rc != BZ_STREAM_END) return false;
        if (rc == BZ_STREAM_END) return r->s.avail_out == 0;
        if (r->s.avail_in == in0 && r->s.avail_out == out0) return false; /* no progress: truncated */
    }
    return true;
}

static void bzr_close(bzr_t *r)
{
    if (r->open) BZ2_bzDecompressEnd(&r->s);
    r->open = false;
}

static s64 offtin(const u8 *b)
{
    u64 y = b[7] & 0x7F;
    for (int i = 6; i >= 0; i--)
        y = y * 256 + b[i];
    return b[7] & 0x80 ? -(s64)y : (s64)y;
}

/* `old` patched with the bsdiff4 patch `pt`: the new bytes (memalign'd, 16 spare), NULL when the patch is bad or
 * doesn't fit. */
static u8 *bspatch(const u8 *old, u32 oldlen, const u8 *pt, u32 ptl, u32 *newlen)
{
    if (ptl < 32 || memcmp(pt, "BSDIFF40", 8)) return NULL;
    s64 cl = offtin(pt + 8), dl = offtin(pt + 16), nl = offtin(pt + 24);
    if (cl < 0 || dl < 0 || nl < 0 || nl > (s64)WL_CAP || cl > (s64)ptl - 32 || dl > (s64)ptl - 32 - cl) return NULL;
    u8 *nw = memalign(32, (u32)nl + 32);
    if (!nw) return NULL;
    memset(nw, 0, (u32)nl + 32);
    bzr_t c, d, e;
    bool oc = bzr_open(&c, pt + 32, (u32)cl), od = bzr_open(&d, pt + 32 + cl, (u32)dl),
         oe = bzr_open(&e, pt + 32 + cl + dl, ptl - 32 - (u32)cl - (u32)dl);
    bool ok = oc && od && oe;
    s64 np = 0, op = 0;
    while (ok && np < nl) {
        u8 b[24];
        s64 ct[3];
        ok = bzr_read(&c, b, 24);
        if (!ok) break;
        for (int i = 0; i < 3; i++)
            ct[i] = offtin(b + i * 8);
        if (ct[0] < 0 || ct[1] < 0 || ct[0] > nl - np) {
            ok = false;
            break;
        }
        if (!bzr_read(&d, nw + np, (u32)ct[0])) {
            ok = false;
            break;
        }
        for (s64 i = 0; i < ct[0]; i++)
            if (op <= INT64_MAX - i && op + i >= 0 && op + i < (s64)oldlen) nw[np + i] = (u8)(nw[np + i] + old[op + i]);
        np += ct[0];
        if (op > INT64_MAX - ct[0]) {
            ok = false;
            break;
        }
        op += ct[0];
        if (ct[1] > nl - np) {
            ok = false;
            break;
        }
        if (!bzr_read(&e, nw + np, (u32)ct[1])) {
            ok = false;
            break;
        }
        np += ct[1];
        if ((ct[2] > 0 && op > INT64_MAX - ct[2]) || (ct[2] < 0 && op < INT64_MIN - ct[2])) {
            ok = false;
            break;
        }
        op += ct[2];
    }
    bzr_close(&c);
    bzr_close(&d);
    bzr_close(&e);
    if (!ok) {
        free(nw);
        return NULL;
    }
    *newlen = (u32)nl;
    return nw;
}

/* ---- one channel to a WAD */

static char *lower_dup(const char *s)
{
    char *r = strdup(s);
    for (char *p = r; p && *p; p++)
        *p = (char)tolower((unsigned char)*p);
    return r;
}

/* A file of the patcher's server (HTTPS), malloc'd. */
static u8 *wl_get(const char *url, u32 *len, u32 max)
{
    char *d = NULL;
    size_t n = 0;
    if (net_get_retry(url, NULL, &d, &n, max, gh_pg, NULL) < 0) return NULL;
    *len = (u32)n;
    return (u8 *)d;
}

/* The channel `t` as a WAD at `path`: Nintendo's contents, checked against their TMD, patched, encrypted again with
 * the title key and written one at a time (the biggest title is 44 MB; it isn't held in memory). */
/* A title whose table version is 0 takes whichever version Nintendo's server has; the one built is kept here, so the
 * check after the install knows what to look for. */
static struct {
    u64 tid;
    u16 ver;
} wl_got[8];
static int wl_ngot;
static void wl_got_set(u64 tid, u16 ver)
{
    for (int i = 0; i < wl_ngot; i++)
        if (wl_got[i].tid == tid) {
            wl_got[i].ver = ver;
            return;
        }
    if (wl_ngot < 8) wl_got[wl_ngot].tid = tid, wl_got[wl_ngot++].ver = ver;
}
static u16 wl_want(const wl_t *t)
{
    if (t->ver) return t->ver;
    for (int i = 0; i < wl_ngot; i++)
        if (wl_got[i].tid == t->tid) return wl_got[i].ver;
    return 0;
}

static bool wl_build(const wl_t *t, const char *path, char *err, size_t en)
{
    u8 *t0 = NULL, *tmd = NULL, *tik = NULL, *certsys = NULL, *c = NULL, *pt = NULL, *zero = NULL, *hd = NULL;
    char *lf = t->folder ? lower_dup(t->folder) : NULL;
    vfs_file f;
    bool opened = false;
    char url[260], tid16[17];
    u32 l = 0;
    u8 *raw = NULL;
    snprintf(tid16, sizeof(tid16), "%016llx", (unsigned long long)t->tid);

    g_cap = WL_CAP;
    g_step = 0;
    g_steps = 3;
    g_l1 = "Getting the TMD";
    if (t->ver)
        snprintf(url, sizeof(url), "/ccs/download/%s/tmd.%u", tid16, (unsigned)t->ver);
    else
        snprintf(url, sizeof(url), "/ccs/download/%s/tmd", tid16);
    g_cap = 64 * 1024;
    t0 = nus_get(url, &l);
    g_cap = WL_CAP;
    if (!t0)
        FAIL(input_cancel_held() ? "Stopped. Nothing was installed."
                                 : "Couldn't get the TMD from Nintendo's update server.");
    if (l < RECS || be32(t0) != 0x10001) FAIL("The TMD from Nintendo is not what was expected.");
    int n = be16(t0 + 0x1DE);
    u32 tl = RECS + REC * (u32)n;
    if (n < 1 || n > MAXC || l < tl || be32(t0 + 0x18C) != (u32)(t->tid >> 32) || be32(t0 + 0x190) != (u32)t->tid ||
        (t->ver && be16(t0 + 0x1DC) != t->ver))
        FAIL("Nintendo's TMD is for a different title or version.");
    wl_got_set(t->tid, be16(t0 + 0x1DC));

    /* byte 0x183 of the TMD is the vWii flag: a Wii IOS on a vWii (or the reverse) bricks, whatever the title ID says
     */
    if ((t->tid >> 32) == 1 && (t0[0x183] != 0) != g_is_vwii)
        FAIL("%s from the server is for the %s, not this console, so nothing was installed.", t->name,
             g_is_vwii ? "Wii" : "vWii");

    tmd = calloc(1, tl + 32);
    tik = calloc(1, 0x2A4 + 32);
    if (!tmd || !tik) FAIL("Out of memory.");
    memcpy(tmd, t0, tl);

    g_l1 = "Getting the ticket";
    if (t->tik) {
        snprintf(url, sizeof(url), WL_URL "/%s/%s.tik", lf, tid16);
        raw = wl_get(url, &l, 64 * 1024);
    } else {
        g_cap = 64 * 1024;
        snprintf(url, sizeof(url), "/ccs/download/%s/cetk", tid16);
        raw = nus_get(url, &l);
        g_cap = WL_CAP;
    }
    /* each way it can fail says which, so a report tells where to look (#44) */
    if (!raw)
        FAIL("Couldn't download the ticket for %s from %s.", t->name,
             t->tik ? "the WiiLink Patcher's server (patcher.wiilink24.com)" : "Nintendo's update server");
    if (l < 0x2A4 || be32(raw) != 0x10001)
        FAIL("What came back as the ticket for %s isn't a ticket (%u bytes, from %s).", t->name, (unsigned)l,
             t->tik ? "the WiiLink Patcher's server" : "Nintendo's update server");
    if (be32(raw + 0x1DC) != (u32)(t->tid >> 32) || be32(raw + 0x1E0) != (u32)t->tid)
        FAIL("The ticket for %s is for another title (%08X-%08X).", t->name, (unsigned)be32(raw + 0x1DC),
             (unsigned)be32(raw + 0x1E0));
    memcpy(tik, raw, 0x2A4);
    free(raw);
    raw = NULL;

    bool fake = t->p[0].file != NULL || t->tmd || t->tik;
    if (t->tmd) { /* the patcher's TMD: the same title and contents, the patched ones' hashes */
        g_l1 = "Getting the patched TMD";
        snprintf(url, sizeof(url), WL_URL "/%s/%s.tmd", lf, t->folder);
        raw = wl_get(url, &l, 64 * 1024);
        if (!raw || l < tl || be32(raw) != 0x10001 || be16(raw + 0x1DE) != n ||
            be32(raw + 0x18C) != be32(tmd + 0x18C) || be32(raw + 0x190) != be32(tmd + 0x190))
            FAIL("Couldn't get the patched TMD for %s.", t->name);
        memcpy(tmd, raw, tl);
        free(raw);
        raw = NULL;
    }

    u8 ck[16], key[16], iv[16];
    int ci = tik[0x1F1] > 2 ? 0 : tik[0x1F1];
    if (!arc_common_key(ci, ck)) FAIL("The ticket uses a common key that isn't known.");
    aes128_t dec;
    aes128_enc_t enc;
    aes128_init_dec(&dec, ck);
    memset(iv, 0, 16);
    memcpy(iv, tik + 0x1DC, 8);
    aes128_cbc_decrypt(&dec, iv, tik + 0x1BF, key, 16);
    aes128_init_dec(&dec, key);
    aes128_init_enc(&enc, key);

    /* the head (WAD header, certificates, ticket, TMD) is written last: its room is zeros until then */
    u32 head = 0x40 + up64(CERTS_LEN) + up64(0x2A4) + up64(tl);
    if (!vfs_open_write(&f, path)) FAIL("Couldn't create the WAD file on the drive.");
    opened = true;
    zero = memalign(32, 4096);
    if (!zero) FAIL("Out of memory.");
    memset(zero, 0, 4096);
    for (u32 w = 0; w < head; w += 4096)
        if (vfs_write(&f, zero, head - w < 4096 ? head - w : 4096) < 0) FAIL("Couldn't write to the drive.");

    g_steps = n + 1;
    u32 data = 0;
    for (int i = 0; i < n; i++) {
        const u8 *orec = t0 + RECS + REC * (u32)i; /* Nintendo's record: what to download and check */
        u8 *frec = tmd + RECS + REC * (u32)i;      /* the final one */
        u32 cid = be32(orec), idx = be16(orec + 4);
        u64 size = be64(orec + 8);
        if (!size || size > WL_CAP || idx != (u32)i) FAIL("A content of %s has an odd size or order.", t->name);
        u32 enc_n = ((u32)size + 15) & ~15u;

        char lb[64];
        snprintf(lb, sizeof(lb), "%s: part %d of %d", t->folder ? t->folder : "Downloading", i + 1, n);
        g_l1 = lb;
        g_step = i + 1;
        snprintf(url, sizeof(url), "/ccs/download/%s/%08x", tid16, (unsigned)cid);
        u32 cl = 0;
        c = nus_get(url, &cl);
        if (!c || cl < enc_n)
            FAIL(input_cancel_held() ? "Stopped. Nothing was installed." : "Couldn't download part %d of %s.", i + 1,
                 t->name);
        memset(iv, 0, 16);
        put16(iv, idx);
        aes128_cbc_decrypt(&dec, iv, c, c, enc_n);
        u8 h[20];
        sha1_t sh;
        sha1_init(&sh);
        sha1_update(&sh, c, (size_t)size);
        sha1_final(&sh, h);
        if (memcmp(h, orec + 16, 20))
            FAIL("Part %d of %s doesn't match its TMD, so nothing was installed.", i + 1, t->name);

        u32 csize = (u32)size;
        for (int j = 0; j < (int)(sizeof(t->p) / sizeof(t->p[0])) && t->p[j].file; j++) {
            if (t->p[j].idx != idx) continue;
            snprintf(url, sizeof(url), WL_URL "/bsdiff/%s/%s.bsdiff", lf, t->p[j].file);
            u32 pl = 0;
            pt = wl_get(url, &pl, WL_CAP);
            if (!pt)
                FAIL(input_cancel_held() ? "Stopped. Nothing was installed."
                                         : "Couldn't get the patch for part %d of %s.",
                     i + 1, t->name);
            u8 *nw = bspatch(c, csize, pt, pl, &csize);
            free(pt);
            pt = NULL;
            if (!nw) FAIL("The patch for part %d of %s doesn't fit it, so nothing was installed.", i + 1, t->name);
            free(c);
            c = nw;
            sha1_init(&sh);
            sha1_update(&sh, c, csize);
            sha1_final(&sh, h);
            if (!t->tmd) { /* Nintendo's TMD, with the patched content's size and hash */
                put64(frec + 8, csize);
                memcpy(frec + 16, h, 20);
            }
        }
        if (t->tmd) {
            sha1_init(&sh);
            sha1_update(&sh, c, csize);
            sha1_final(&sh, h);
            if (be32(frec) != cid || be16(frec + 4) != idx || be64(frec + 8) != csize || memcmp(h, frec + 16, 20))
                FAIL("Part %d of %s doesn't match the patcher's TMD, so nothing was installed.", i + 1, t->name);
        }

        u32 len = (csize + 15) & ~15u;
        memset(c + csize, 0, len - csize);
        memset(iv, 0, 16);
        put16(iv, idx);
        aes128_cbc_encrypt(&enc, iv, c, c, len);
        if (vfs_write(&f, c, len) != (s32)len) FAIL("Couldn't write to the drive.");
        if (up64(len) > len && vfs_write(&f, zero, up64(len) - len) < 0) FAIL("Couldn't write to the drive.");
        data += up64(len);
        free(c);
        c = NULL;
    }

    g_l1 = "Signing";
    if (t->tik && !hbc_fakesign(tik, tik + 0x140, 0x164, tik + 0x262)) FAIL("Couldn't fakesign the ticket.");
    if (fake && !hbc_fakesign(tmd, tmd + 0x140, tl - 0x140, tmd + 0x1E2)) FAIL("Couldn't fakesign the TMD.");

    u32 sl;
    if (!(certsys = isfs_read("/sys/cert.sys", &sl))) FAIL("Couldn't read the certificates (/sys/cert.sys).");
    hd = calloc(1, head + 32);
    if (!hd) FAIL("Out of memory.");
    put32(hd, 0x20);
    put32(hd + 4, 0x49730000);
    put32(hd + 8, CERTS_LEN);
    put32(hd + 16, 0x2A4);
    put32(hd + 20, tl);
    put32(hd + 24, data);
    u32 at = 0x40;
    if (!wad_make_certs(certsys, sl, hd + at)) FAIL("Couldn't pick the certificates out of /sys/cert.sys.");
    at += up64(CERTS_LEN);
    memcpy(hd + at, tik, 0x2A4);
    at += up64(0x2A4);
    memcpy(hd + at, tmd, tl);
    u8 *hdal = memalign(32, head);
    if (!hdal) FAIL("Out of memory.");
    memcpy(hdal, hd, head);
    free(hd);
    hd = hdal;
    if (!vfs_seek(&f, 0) || vfs_write(&f, hd, head) != (s32)head) FAIL("Couldn't write to the drive.");
    bool good = vfs_close_checked(&f);
    opened = false;
    memset(&enc, 0, sizeof(enc));
    memset(&dec, 0, sizeof(dec));
    memset(key, 0, 16);
    memset(ck, 0, 16);
    free(t0);
    free(tmd);
    free(tik);
    free(certsys);
    free(zero);
    free(hd);
    free(lf);
    if (!good) {
        snprintf(err, en, "Couldn't finish writing the WAD.");
        vfs_remove(path, false);
        return false;
    }
    return true;
bad:
    if (opened) {
        vfs_close(&f);
        vfs_remove(path, false);
    }
    free(raw);
    free(c);
    free(pt);
    free(t0);
    free(tmd);
    free(tik);
    free(certsys);
    free(zero);
    free(hd);
    free(lf);
    return false;
}

/* One title built and saved to <drive>/GodModeWii/wiilink/; its path in path. 0 when built. */
static int wl_stage_title(int dev, const char *sub, const char *tag, const wl_t *t, char *path, size_t pn, char *msg,
                          size_t mn)
{
    char dir[VFS_PATH_MAX], file[96];
    snprintf(dir, sizeof(dir), "%sGodModeWii", g_devs[dev].root);
    if (!vfs_exists(dir)) vfs_mkdir(dir);
    snprintf(dir, sizeof(dir), "%sGodModeWii/%s", g_devs[dev].root, sub);
    if (!vfs_exists(dir)) vfs_mkdir(dir);
    snprintf(file, sizeof(file), "%s%s.wad", t->name, tag);
    for (char *p = file; *p; p++)
        if (!isalnum((unsigned char)*p) && *p != ' ' && *p != '-' && *p != '(' && *p != ')' && *p != '.') *p = '_';
    if (!vfs_join(path, pn, dir, file)) {
        snprintf(msg, mn, "The file name for %s is too long.", t->name);
        return -1;
    }
    return wl_build(t, path, msg, mn) ? 0 : -1;
}

static const char WL_DISCLAIMER[] =
    "GodModeWii has nothing to do with the WiiLink team: it only does what the WiiLink Patcher "
    "(github.com/WiiLink24/WiiLink-Patcher-GUI) does: the channel comes from Nintendo's update server and the "
    "patches from patcher.wiilink24.com. WiiLink does not support, review or maintain this option; don't ask them "
    "for help with it, and don't report its problems to them.";

/* One row of the WiiLink menu is a channel (or a channel with its languages / regions). */
typedef struct {
    const wl_t *t;
    bool spd; /* the WiiLink Address Settings WAD instead of a table entry */
    bool sd;  /* installed to the SD card instead of the NAND */
} wl_job_t;

/* A title two channels both need goes to the NAND if either of them does. */
static void wl_add_job(wl_job_t *jobs, int *nj, const wl_t *t, bool spd, bool sd)
{
    for (int i = 0; i < *nj; i++)
        if (jobs[i].spd == spd && (spd || jobs[i].t == t || jobs[i].t->tid == t->tid)) {
            jobs[i].sd = jobs[i].sd && sd;
            return;
        }
    jobs[*nj].t = t;
    jobs[*nj].spd = spd;
    jobs[*nj].sd = sd;
    (*nj)++;
}

/* The channels this app installed, so the menu can tell them from ones that came another way. */
#define WL_MARKS GMW_DIR "/wiilink-installed.txt"
static void wl_mark(u64 tid)
{
    FILE *f = fopen(WL_MARKS, "a");
    if (!f) return;
    fprintf(f, "%016llx\n", (unsigned long long)tid);
    fclose(f);
}

static bool wl_marked(u64 tid)
{
    FILE *f = fopen(WL_MARKS, "r");
    if (!f) return false;
    char l[40];
    bool hit = false;
    while (!hit && fgets(l, sizeof(l), f))
        hit = strtoull(l, NULL, 16) == tid;
    fclose(f);
    return hit && wl_ver(tid) >= 0; /* and still on the Wii */
}

static void wl_refresh_marks(bool *inst)
{
    for (int i = 0; i < NWLG; i++) {
        inst[i] = false;
        for (int k = 0; k < WL_GROUPS[i].nv && !inst[i]; k++)
            inst[i] = wl_marked(WL_GROUPS[i].v[k].tid);
    }
}

void wiilink_install(void)
{
    g_title = "INSTALL WIILINK";
    if (g_is_dolphin) {
        fail("There is no NAND to install a channel to under an emulator.");
        return;
    }
    ISFS_Initialize();
    if (!nand_guards(sm_ios())) return;
    app_redraw(); /* the Console menu would show through around the warning box */
    ui_alert_window(true);
    bool agreed = ui_confirm("NOT AFFILIATED WITH WIILINK", C_RED, WL_DISCLAIMER);
    ui_alert_window(false);
    if (!agreed) return;

    int vsel[NWLG]; /* the variant picked for each channel, -1 when it isn't ticked */
    for (int i = 0; i < NWLG; i++)
        vsel[i] = -1;
    bool sdsel[NWLG] = {false}; /* where each ticked channel goes: the SD card or the Wii's NAND */
    const int ROW_GO = NWLG, NROWS = NWLG + 1;
    char label[NWLG + 1][96];
    const char *items[NWLG + 1];
    bool on[NWLG + 1];
    for (int i = 0; i < NROWS; i++) {
        items[i] = label[i];
        on[i] = true;
    }
    bool netted = false, inst[NWLG];
    wl_refresh_marks(inst);
    int sel = 0;
    for (;;) {
        int nsel = 0;
        for (int i = 0; i < NWLG; i++) {
            const wl_group_t *g = &WL_GROUPS[i];
            if (vsel[i] >= 0) {
                nsel++;
                snprintf(label[i], sizeof(label[i]), "[x] %s%s%s  (%s)", g->name, g->nv > 1 ? " - " : "",
                         g->nv > 1 ? g->vname[vsel[i]] : "", sdsel[i] ? "SD card" : "Wii");
            } else {
                snprintf(label[i], sizeof(label[i]), "[ ] %s%s", g->name, inst[i] ? "  (installed by GodModeWii)" : "");
            }
        }
        snprintf(label[ROW_GO], sizeof(label[ROW_GO]), "Install the %d selected", nsel);
        on[ROW_GO] = nsel > 0;
        app_redraw();
        sel = ui_menu_ex("WIILINK CHANNELS", items, on, NROWS, sel, "A Tick   B Back");
        if (sel < 0) return;
        if (sel < NWLG) {
            const wl_group_t *g = &WL_GROUPS[sel];
            if (vsel[sel] >= 0) {
                vsel[sel] = -1;
                continue;
            }
            int vi = 0;
            if (g->nv > 1) {
                bool von[9];
                for (int i = 0; i < 9; i++)
                    von[i] = true;
                app_redraw();
                vi = ui_menu_ex(g->name, (const char **)g->vname, von, g->nv, g->by_region ? wl_region() : 0,
                                "A Select   B Back");
                if (vi < 0) continue;
                if (g->by_region && vi != wl_region()) {
                    char w[200];
                    snprintf(w, sizeof(w),
                             "This Wii is set to %s, and you picked %s.\n\nInstall the channel for the wrong region?",
                             g->vname[wl_region()], g->vname[vi]);
                    if (!ui_confirm(g->name, C_YELLOW, w)) continue;
                }
            }
            /* Forecast and News are system channels: they can only live on the NAND. The others can go either way. */
            bool sd = false;
            if ((g->v[vi].tid >> 32) != 0x00010002) {
                static const char *const WHERE[2] = {"The Wii (NAND)", "The SD card (runs only from this card)"};
                bool won[2] = {true, true};
                app_redraw();
                int w = ui_menu_ex(g->name, WHERE, won, 2, 0, "A Select   B Back");
                if (w < 0) continue;
                sd = w == 1;
                if (sd && (!g_devs[DEV_SD].mounted || vfs_is_readonly(vfs_dev_root(DEV_SD)))) {
                    fail("Insert a writable SD card: a title installed to the SD card only runs from the SD card.");
                    continue;
                }
            }
            sdsel[sel] = sd;
            vsel[sel] = vi;
            /* Domino's and Just Eat are the same title ID: only one of them can be on the Wii */
            for (int j = 0; j < NWLG; j++)
                if (j != sel && vsel[j] >= 0 && WL_GROUPS[j].v[vsel[j]].tid == g->v[vi].tid) vsel[j] = -1;
            continue;
        }
        /* Install the ticked channels */
        bool any_sd = false;
        for (int i = 0; i < NWLG; i++)
            any_sd = any_sd || (vsel[i] >= 0 && sdsel[i]);
        int dev;
        if (any_sd) {
            dev = DEV_SD;
            if (!g_devs[DEV_SD].mounted || vfs_is_readonly(vfs_dev_root(DEV_SD))) {
                fail("Insert a writable SD card: a title installed to the SD card only runs from the SD card.");
                continue;
            }
        } else {
            dev = hbc_pick_drive();
            if (dev < 0) {
                fail("The WAD for each channel is saved to the SD card or a USB drive first, and there is no "
                     "writable one.");
                continue;
            }
        }
        wl_job_t jobs[NWLG * 4];
        int nj = 0, reg = wl_region();
        unsigned needs = 0; /* the homebrew the picked channels need, besides the Mail Patcher */
        for (int i = 0; i < NWLG; i++) {
            if (vsel[i] < 0) continue;
            const wl_group_t *g = &WL_GROUPS[i];
            needs |= g->apps;
            if (g_is_vwii) wl_add_job(jobs, &nj, &WL_EULA[reg], false, sdsel[i]);
            if (g->extra == 1) wl_add_job(jobs, &nj, &WL_REGSEL[g->by_region ? vsel[i] : reg], false, sdsel[i]);
            if (g->extra == 2) wl_add_job(jobs, &nj, &WL_INET[reg], false, sdsel[i]);
            wl_add_job(jobs, &nj, &g->v[vsel[i]], false, sdsel[i]);
            if (g->regional && reg != 2) wl_add_job(jobs, &nj, NULL, true, false);
        }

        char list[900] = "";
        for (int i = 0; i < nj; i++) {
            strncat(list, jobs[i].spd ? "WiiLink Address Settings" : jobs[i].t->name, sizeof(list) - strlen(list) - 1);
            strncat(list, jobs[i].sd ? "  -> SD card\n" : "  -> Wii\n", sizeof(list) - strlen(list) - 1);
        }
        char apps[200];
        quickinstall_wiilink_app_names(needs, apps, sizeof(apps));
        char q[1900];
        snprintf(q, sizeof(q),
                 "Install:\n\n%s\nEach channel is downloaded from Nintendo's "
                 "update server (checked against its TMD) and patched with the WiiLink Patcher's patches. It replaces "
                 "the channel of the same title ID if there is one.\n\nTo finish the install, the homebrew the "
                 "WiiLink Patcher also gets comes from the Open Shop Channel into apps/ on the %s: %s.%s",
                 list, dev == DEV_SD ? "SD card" : "drive", apps, BACKUP_TIP);
        app_redraw(); /* the channel list would show through around the box */
        ui_alert_window(true);
        bool go = ui_confirm("INSTALL WIILINK", C_RED, q);
        ui_alert_window(false);
        if (!go || !risk_ensure_unlocked()) continue;
        if (!netted && !(netted = net_up())) return;

        /* build every WAD first, then install: nothing is touched on the console if a download fails */
        char paths[NWLG * 4][VFS_PATH_MAX];
        char *pp[NWLG * 4];
        char msg[600];
        bool bad = false;
        for (int i = 0; i < nj && !bad; i++) {
            pp[i] = paths[i];
            if (jobs[i].spd) {
                g_cap = WL_CAP;
                g_step = 0;
                g_steps = 1;
                g_l1 = "Downloading WiiLink Address Settings";
                u32 sl = 0;
                u8 *w = wl_get(WL_URL "/spd/WiiLink_SPD.wad", &sl, 8u << 20);
                if (!w || sl < 0x40 || be32(w) != 0x20 || be32(w + 4) != 0x49730000) {
                    free(w);
                    fail("Couldn't get WiiLink Address Settings from the patcher's server. Nothing was installed.");
                    bad = true;
                    break;
                }
                char dir[VFS_PATH_MAX];
                snprintf(dir, sizeof(dir), "%sGodModeWii", g_devs[dev].root);
                if (!vfs_exists(dir)) vfs_mkdir(dir);
                snprintf(dir, sizeof(dir), "%sGodModeWii/wiilink", g_devs[dev].root);
                if (!vfs_exists(dir)) vfs_mkdir(dir);
                vfs_file f;
                bool good = vfs_join(paths[i], VFS_PATH_MAX, dir, "WiiLink Address Settings.wad") &&
                            vfs_open_write(&f, paths[i]);
                if (good) {
                    good = vfs_write(&f, w, sl) == (s32)sl;
                    good = vfs_close_checked(&f) && good;
                }
                free(w);
                if (!good) {
                    fail("Couldn't save the WiiLink Address Settings WAD. Nothing was installed.");
                    bad = true;
                }
            } else if (wl_stage_title(dev, "wiilink", " (WiiLink)", jobs[i].t, paths[i], VFS_PATH_MAX, msg,
                                      sizeof(msg)) != 0) {
                char m[900];
                snprintf(m, sizeof(m), "%s could not be made:\n\n%s\n\nNothing was installed.", jobs[i].t->name, msg);
                fail(m);
                bad = true;
            }
        }
        if (bad) continue;

        char done[900] = "";
        char *pp_sd[NWLG * 4];
        int nsd = 0;
        for (int i = 0; i < nj; i++)
            if (jobs[i].sd) pp_sd[nsd++] = paths[i];
        if (nsd) {
            /* wad2bin: content on the SD card, ticket and TMD on the NAND; asks for its own go-ahead */
            wad_install_sd(pp_sd, nsd);
            for (int i = 0; i < nj; i++) {
                if (!jobs[i].sd) continue;
                if (wl_ver(jobs[i].t->tid) == wl_want(jobs[i].t)) {
                    strncat(done, jobs[i].t->name, sizeof(done) - strlen(done) - 1);
                    strncat(done, "  (SD card)\n", sizeof(done) - strlen(done) - 1);
                    wl_mark(jobs[i].t->tid);
                } else {
                    char m[900];
                    snprintf(m, sizeof(m), "The NAND doesn't show %s v%u after the SD install.", jobs[i].t->name,
                             (unsigned)wl_want(jobs[i].t));
                    fail(m);
                    bad = true;
                }
            }
            if (bad) continue;
        }
        for (int i = 0; i < nj && !bad; i++) {
            if (jobs[i].sd) continue;
            const char *name = jobs[i].spd ? "WiiLink Address Settings" : jobs[i].t->name;
            char what[100];
            snprintf(what, sizeof(what), "Installing %s...", name);
            say(what, 100);
            int r = wad_install_one(paths[i], msg, sizeof(msg));
            if (r == 0 && !jobs[i].spd && wl_ver(jobs[i].t->tid) != wl_want(jobs[i].t)) {
                snprintf(msg, sizeof(msg), "The install reported success, but the NAND doesn't show %s v%u.", name,
                         (unsigned)wl_want(jobs[i].t));
                r = -1;
            }
            if (r != 0) {
                char m[1500];
                snprintf(m, sizeof(m), "%s was not installed:\n\n%s%s%s", name, msg,
                         done[0] ? "\n\nInstalled so far:\n" : "", done);
                fail(m);
                bad = true;
            } else {
                strncat(done, name, sizeof(done) - strlen(done) - 1);
                strncat(done, "  (Wii)\n", sizeof(done) - strlen(done) - 1);
                if (!jobs[i].spd) wl_mark(jobs[i].t->tid);
            }
        }
        wl_refresh_marks(inst);
        if (bad) continue;

        /* the channels are in; the install isn't finished until the homebrew that goes with them is on the drive */
        char got[400];
        int miss = quickinstall_wiilink_apps(needs, dev, got, sizeof(got));
        if (miss) {
            snprintf(q, sizeof(q),
                     "The channels are installed, but the install is not finished: the homebrew the WiiLink Patcher "
                     "also gets (%s) was not all put on the drive.\n\nInstalled:\n\n%s\n%s%sRun Install WiiLink "
                     "again to get the apps (ticking the same channels reinstalls them).",
                     apps, done, got[0] ? "Apps put on the drive:\n" : "", got);
            app_redraw();
            ui_message("WIILINK: APPS MISSING", C_YELLOW, q);
            continue;
        }
        snprintf(q, sizeof(q),
                 "Installed:\n\n%s\nThe WADs stay in GodModeWii/wiilink/. Homebrew from the Open Shop Channel, put "
                 "in apps/ on the %s:\n\n%s",
                 done, dev == DEV_SD ? "SD card" : "drive", got);
        app_redraw();
        ui_message("WIILINK INSTALLED", C_GREEN, q);
    }
}

/* ------------------------------------------------------------------ system channel restorer */

/* Restores the system channels that get lost to region changes, bad installs and some homebrew, the way
 * system-channel-restorer (github.com/Naim2000/system-channel-restorer) does: the latest of each from Nintendo's update
 * server, checked against its TMD, installed with the usual WAD installer. Nothing is patched. Photo Channel 1.1 (which
 * that tool builds a dummy title for) is not offered here. */

enum { SC_REGION, SC_FREE, SC_SHOP }; /* how the region letter is made */
enum { SCF_NOKR = 1, SCF_JPONLY = 2, SCF_NOVWII = 4, SCF_WIIONLY = 8, SCF_FORCEVWII = 16 };

typedef struct {
    const char *name;
    const char *desc;
    u64 base;
    u8 kind, flags;
    u64 pre; /* a title that has to be there first (an IOS, Wii only), or 0 */
    const char *pre_name;
    u16 pre_ver; /* the version of it to install: an IOS is always named, never "the latest" */
    u16 ver;     /* the same for the title itself; 0 = the latest */
} sc_t;

static const sc_t SC_LIST[] = {
    {"EULA",
     "Often missing after an unfinished region change. It stands out when the User Agreements button asks for a "
     "Wii System Update.",
     0x0001000848414B00ull, SC_REGION, 0, 0, NULL, 0, 0},
    {"Region Select",
     "A hidden channel that Mario Kart Wii and the Everybody Votes Channel start. Ideal after a region "
     "change.",
     0x0001000848414C00ull, SC_REGION, SCF_NOVWII, 0, NULL, 0, 0},
    {"Set Personal Data", "A hidden channel only some Japanese channels use (Digicam Print, Demae).",
     0x000100084843434Aull, SC_FREE, SCF_JPONLY, 0, NULL, 0, 0},
    {"Mii Channel",
     "The stock Mii Channel. On the vWii it brings back what was removed (Wii Remote transfer, Wii Friends, "
     "the Mii Parade) and replaces a hacked one.",
     0x0001000248414341ull, SC_FREE, SCF_NOKR | SCF_FORCEVWII, 0, NULL, 0, 0},
    {"Photo Channel 1.0", "Doesn't read SDHC (over 2 GB) cards.", 0x0001000248414141ull, SC_FREE, SCF_NOKR, 0, NULL, 0,
     0},
    {"Wii Shop Channel", "The Wii Shop Channel; on the Wii IOS61 comes with it.", 0x0001000248414200ull, SC_SHOP, 0,
     0x000000010000003Dull, "IOS61", 5662, 0},
    {"Internet Channel", "The Opera browser. It doesn't support modern encryption, so a lot of sites won't load.",
     0x0001000148414400ull, SC_REGION, SCF_NOKR, 0, NULL, 0, 0},
    {"IOS58",
     "The part of the 4.3 update that mattered: what the Homebrew Channel needs to use IOS58 (re-run the HackMii "
     "installer afterwards).",
     0x000000010000003Aull, SC_FREE, SCF_WIIONLY, 0, NULL, 0, 6176},
};
#define NSC ((int)(sizeof(SC_LIST) / sizeof(SC_LIST[0])))

static u64 sc_tid(const sc_t *c)
{
    int r = CONF_GetRegion();
    switch (c->kind) {
    case SC_REGION:
        return c->base | (r == CONF_REGION_JP ? 'J' : r == CONF_REGION_EU ? 'P' : r == CONF_REGION_KR ? 'K' : 'E');
    case SC_SHOP:
        return c->base | (r == CONF_REGION_KR ? 'K' : 'A');
    default:
        return c->base;
    }
}

static bool sc_offered(const sc_t *c)
{
    int r = CONF_GetRegion();
    if ((c->flags & SCF_NOKR) && r == CONF_REGION_KR) return false;
    if ((c->flags & SCF_JPONLY) && r != CONF_REGION_JP) return false;
    if ((c->flags & SCF_NOVWII) && g_is_vwii) return false;
    if ((c->flags & SCF_WIIONLY) && g_is_vwii) return false;
    return true;
}

/* The latest version Nintendo's update server has of a title, or -1. */
static int sc_latest(u64 tid)
{
    char url[64];
    snprintf(url, sizeof(url), "/ccs/download/%016llx/tmd", (unsigned long long)tid);
    u32 l = 0, cap = g_cap;
    g_cap = 64 * 1024;
    u8 *t = nus_get(url, &l);
    g_cap = cap;
    int v = -1;
    if (t && l >= RECS && be32(t) == 0x10001 && be32(t + 0x18C) == (u32)(tid >> 32) && be32(t + 0x190) == (u32)tid)
        v = be16(t + 0x1DC);
    free(t);
    return v;
}

/* The latest of one title installed unless the NAND already has that (or newer) and force is off. 0 when it is
 * there afterwards, 1 when it already was, -1 on failure with msg filled in. */
static int sc_install_title(int dev, u64 tid, int fixed, const char *name, bool force, char *msg, size_t mn)
{
    g_l1 = "Asking for the latest version";
    g_step = 0;
    g_steps = 1;
    say("", 0);
    int ver = fixed ? fixed : sc_latest(tid);
    if (ver < 0) {
        snprintf(msg, mn, "Nintendo's update server has no %s (or couldn't be reached).", name);
        return -1;
    }
    int have = wl_ver(tid);
    if (!force && have >= ver) return 1;
    wl_t t = {name, NULL, tid, (u16)ver, false, false, 0, {{0}}};
    char path[VFS_PATH_MAX];
    if (wl_stage_title(dev, "restore", "", &t, path, sizeof(path), msg, mn) != 0) return -1;
    say("Installing...", 100);
    if (wad_install_one(path, msg, mn) != 0) return -1;
    if (wl_ver(tid) != ver) {
        snprintf(msg, mn, "The install reported success, but the NAND doesn't show %s v%d.", name, ver);
        return -1;
    }
    return 0;
}

void sysch_restore(void)
{
    g_title = "RESTORE SYSTEM CHANNELS";
    if (g_is_dolphin) {
        fail("There is no NAND to restore a channel to under an emulator.");
        return;
    }
    ISFS_Initialize();
    if (!nand_guards(sm_ios())) return;

    const sc_t *list[NSC];
    int n = 0;
    for (int i = 0; i < NSC; i++)
        if (sc_offered(&SC_LIST[i])) list[n++] = &SC_LIST[i];
    if (!n) {
        fail("There is nothing to restore on this console.");
        return;
    }
    bool pick[NSC] = {false};
    char label[NSC][80];
    const char *items[NSC + 1];
    bool on[NSC + 1];
    for (int i = 0; i <= n; i++) {
        on[i] = true;
        items[i] = i < n ? label[i] : "";
    }
    char go_label[64];
    items[n] = go_label;
    bool netted = false;
    int sel = 0;
    for (;;) {
        int np = 0;
        for (int i = 0; i < n; i++) {
            np += pick[i];
            snprintf(label[i], sizeof(label[i]), "[%c] %s", pick[i] ? 'x' : ' ', list[i]->name);
        }
        snprintf(go_label, sizeof(go_label), "Restore the %d selected", np);
        on[n] = np > 0;
        app_redraw();
        sel = ui_menu_ex("RESTORE SYSTEM CHANNELS", items, on, n + 1, sel, "A Tick   B Back");
        if (sel < 0) return;
        if (sel < n) {
            pick[sel] = !pick[sel];
            app_redraw();
            ui_message(list[sel]->name, C_CYAN, list[sel]->desc);
            continue;
        }
        int dev = hbc_pick_drive();
        if (dev < 0) {
            fail(
                "The WAD for each channel is saved to the SD card or a USB drive first, and there is no writable one.");
            continue;
        }
        char q[1400], names[600] = "";
        for (int i = 0; i < n; i++) {
            if (!pick[i]) continue;
            strncat(names, list[i]->name, sizeof(names) - strlen(names) - 1);
            if (list[i]->pre && !g_is_vwii) {
                strncat(names, " (with ", sizeof(names) - strlen(names) - 1);
                strncat(names, list[i]->pre_name, sizeof(names) - strlen(names) - 1);
                strncat(names, " if it is missing)", sizeof(names) - strlen(names) - 1);
            }
            strncat(names, "\n", sizeof(names) - strlen(names) - 1);
        }
        snprintf(q, sizeof(q),
                 "Restore:\n\n%s\nThe latest of each comes from Nintendo's update server (checked against its TMD) "
                 "and is installed on the NAND; one that is already up to date is left alone. Based on "
                 "system-channel-restorer by thepikachugamer.%s",
                 names, BACKUP_TIP);
        if (!ui_confirm(g_title, C_YELLOW, q) || !risk_ensure_unlocked()) continue;
        if (!netted && !(netted = net_up())) return;

        char done[900] = "", msg[600];
        bool bad = false;
        for (int i = 0; i < n && !bad; i++) {
            if (!pick[i]) continue;
            const sc_t *c = list[i];
            if (c->pre && !g_is_vwii) {
                int r = sc_install_title(dev, c->pre, c->pre_ver, c->pre_name, false, msg, sizeof(msg));
                if (r < 0) {
                    char m[900];
                    snprintf(m, sizeof(m), "%s (needed by %s) was not installed:\n\n%s", c->pre_name, c->name, msg);
                    fail(m);
                    bad = true;
                    break;
                }
            }
            int r = sc_install_title(dev, sc_tid(c), c->ver, c->name, (c->flags & SCF_FORCEVWII) && g_is_vwii, msg,
                                     sizeof(msg));
            if (r < 0) {
                char m[1500];
                snprintf(m, sizeof(m), "%s was not installed:\n\n%s%s%s", c->name, msg,
                         done[0] ? "\n\nRestored so far:\n" : "", done);
                fail(m);
                bad = true;
                break;
            }
            strncat(done, c->name, sizeof(done) - strlen(done) - 1);
            strncat(done, r == 1 ? " (already up to date)\n" : "\n", sizeof(done) - strlen(done) - 1);
        }
        if (bad) continue;
        snprintf(q, sizeof(q), "Done:\n\n%s\nThe WADs stay in GodModeWii/restore/.", done);
        app_redraw();
        ui_message("SYSTEM CHANNELS RESTORED", C_GREEN, q);
    }
}
