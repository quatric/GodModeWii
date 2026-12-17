/*
 * Classic HFS ("Mac OS Standard": Mac floppies, CD-ROMs and disk images from System 1 to Mac OS 9), read-only: the
 * master directory block, the catalog B-tree (folders and files), MacRoman names. A file shows its data fork, and
 * its resource fork as "name.rsrc" when it has one. Only the first three extents of a fork are read (the extents
 * overflow file is not), which covers a volume that isn't badly fragmented, such as a pressed CD. HFS+ volumes
 * wrapped in HFS are left to arc_hfs.c.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "archive.h"

#define MAX_ENTRIES 20000
#define MAX_CATALOG (16u * 1024 * 1024)
#define ROOT_ID     2

typedef struct {
    uint32_t parent, id;
    bool dir;
    char name[32];
    uint32_t len, rlen;
    uint32_t e[3], re[3]; /* extents: start << 16 | count */
} crec;

typedef struct {
    uint32_t blk;   /* allocation block size */
    uint64_t first; /* byte offset of allocation block 0 */
    crec *r;
    int n;
} hfsc;

static uint16_t rd16(const uint8_t *p)
{
    return be16(p);
}

static const char *const macroman[128] = {
    "Ä",
    "Å",
    "Ç",
    "É",
    "Ñ",
    "Ö",
    "Ü",
    "á",
    "à",
    "â",
    "ä",
    "ã",
    "å",
    "ç",
    "é",
    "è",
    "ê",
    "ë",
    "í",
    "ì",
    "î",
    "ï",
    "ñ",
    "ó",
    "ò",
    "ô",
    "ö",
    "õ",
    "ú",
    "ù",
    "û",
    "ü",
    "†",
    "°",
    "¢",
    "£",
    "§",
    "•",
    "¶",
    "ß",
    "®",
    "©",
    "™",
    "´",
    "¨",
    "≠",
    "Æ",
    "Ø",
    "∞",
    "±",
    "≤",
    "≥",
    "¥",
    "µ",
    "∂",
    "∑",
    "∏",
    "π",
    "∫",
    "ª",
    "º",
    "Ω",
    "æ",
    "ø",
    "¿",
    "¡",
    "¬",
    "√",
    "ƒ",
    "≈",
    "∆",
    "«",
    "»",
    "…",
    " ",
    "À",
    "Ã",
    "Õ",
    "Œ",
    "œ",
    "–",
    "—",
    "“",
    "”",
    "‘",
    "’",
    "÷",
    "◊",
    "ÿ",
    "Ÿ",
    "⁄",
    "€",
    "‹",
    "›",
    "ﬁ",
    "ﬂ",
    "‡",
    "·",
    "‚",
    "„",
    "‰",
    "Â",
    "Ê",
    "Á",
    "Ë",
    "È",
    "Í",
    "Î",
    "Ï",
    "Ì",
    "Ó",
    "Ô",
    "\xEF\xA3\xBF",
    "Ò",
    "Ú",
    "Û",
    "Ù",
    "ı",
    "ˆ",
    "˜",
    "¯",
    "˘",
    "˙",
    "˚",
    "¸",
    "˝",
    "˛",
    "ˇ",
};

static void mac_name(const uint8_t *s, uint32_t n, char *out, size_t outsz)
{
    size_t o = 0;
    for (uint32_t i = 0; i < n; i++) {
        const char *rep = s[i] >= 0x80 ? macroman[s[i] - 0x80] : NULL;
        size_t l = rep ? strlen(rep) : 1;
        if (o + l + 1 > outsz) break;
        if (rep) {
            memcpy(out + o, rep, l);
            o += l;
        } else
            out[o++] = s[i] < 32 ? '_' : (char)s[i];
    }
    out[o] = 0;
    tree_clean_name(out);
}

/* the bytes of a fork's three extents as one run of up to len bytes at off; false if they run out */
static bool fork_read(archive_t *a, const uint32_t ext[3], uint64_t size, uint64_t off, void *buf, uint32_t len)
{
    hfsc *h = a->priv;
    uint8_t *d = buf;
    uint64_t pos = 0;
    uint32_t done = 0;
    for (int i = 0; i < 3 && done < len; i++) {
        uint64_t xl = (uint64_t)(ext[i] & 0xFFFF) * h->blk;
        if (off + done < pos + xl) {
            uint64_t in = off + done - pos;
            uint32_t n = xl - in < len - done ? (uint32_t)(xl - in) : len - done;
            if (!src_read_full(&a->src, h->first + (uint64_t)(ext[i] >> 16) * h->blk + in, d + done, n)) return false;
            done += n;
        }
        pos += xl;
    }
    (void)size;
    return done == len;
}

static int32_t hfsc_read(archive_t *a, const tnode *n, uint64_t off, void *buf, uint32_t len)
{
    if (off >= n->size) return 0;
    if (len > n->size - off) len = (uint32_t)(n->size - off);
    uint32_t ext[3] = {(uint32_t)n->a, (uint32_t)(n->a >> 32), (uint32_t)n->b};
    return fork_read(a, ext, n->size, off, buf, len) ? (int32_t)len : -1;
}

static int cmp_parent(const void *x, const void *y)
{
    const crec *p = x, *q = y;
    return p->parent < q->parent ? -1 : p->parent > q->parent;
}

static bool build(archive_t *a, uint32_t parent_id, int parent, int depth, int *entries)
{
    hfsc *h = a->priv;
    if (depth > 24) return true;
    int lo = 0, hi = h->n; /* first record with this parent */
    while (lo < hi) {
        int m = (lo + hi) / 2;
        if (h->r[m].parent < parent_id)
            lo = m + 1;
        else
            hi = m;
    }
    for (int i = lo; i < h->n && h->r[i].parent == parent_id; i++) {
        crec *c = &h->r[i];
        if (!c->name[0]) continue;
        if ((*entries += c->dir ? 1 : 1 + (c->rlen != 0)) > MAX_ENTRIES) return false;
        if (c->dir) {
            int idx = tree_add(&a->tree, parent, c->name, true, 0, 0, 0, 0);
            if (idx < 0 || !build(a, c->id, idx, depth + 1, entries)) return false;
        } else {
            if (tree_add(&a->tree, parent, c->name, false, c->len, c->e[0] | (uint64_t)c->e[1] << 32, c->e[2], 0) < 0)
                return false;
            if (c->rlen) {
                char rn[48];
                snprintf(rn, sizeof(rn), "%s.rsrc", c->name);
                if (tree_add(&a->tree, parent, rn, false, c->rlen, c->re[0] | (uint64_t)c->re[1] << 32, c->re[2], 1) <
                    0)
                    return false;
            }
        }
    }
    return true;
}

static void hfsc_destroy(archive_t *a)
{
    hfsc *h = a->priv;
    if (h) {
        free(h->r);
        free(h);
    }
}

bool arc_hfsc_probe(const src_t *file, const char *name)
{
    (void)name;
    uint8_t m[256];
    return file->size > 1536 && src_read_full(file, 1024, m, sizeof(m)) && m[0] == 'B' && m[1] == 'D' &&
           rd16(m + 124) != 0x482B;
}

archive_t *arc_hfsc_open(const src_t *file, const char *name)
{
    (void)name;
    uint8_t m[256];
    if (!arc_hfsc_probe(file, name) || !src_read_full(file, 1024, m, sizeof(m))) return NULL;
    uint32_t blk = be32(m + 20), ct_size = be32(m + 146);
    uint32_t ct_ext[3];
    for (int i = 0; i < 3; i++)
        ct_ext[i] = (uint32_t)rd16(m + 150 + i * 4) << 16 | rd16(m + 152 + i * 4);
    if (blk < 512 || blk % 512 || ct_size < 512 || ct_size > MAX_CATALOG) return NULL;

    hfsc *h = calloc(1, sizeof(*h));
    archive_t *a = h ? archive_alloc("HFS") : NULL;
    if (!a) {
        free(h);
        return NULL;
    }
    h->blk = blk;
    h->first = (uint64_t)rd16(m + 28) * 512;
    a->priv = h;
    a->read = hfsc_read;
    a->destroy = hfsc_destroy;
    a->base = *file;
    a->src = a->base;

    uint8_t *cat = malloc(ct_size);
    bool ok = cat && fork_read(a, ct_ext, ct_size, 0, cat, ct_size);
    uint32_t ns = ok ? rd16(cat + 32) : 0; /* node size, from the header record */
    ok = ok && ns >= 512 && ns <= 32768 && !(ns & (ns - 1));
    int cap = 0;
    for (uint32_t nd = 1; ok && (uint64_t)(nd + 1) * ns <= ct_size; nd++) {
        const uint8_t *nb = cat + (size_t)nd * ns;
        if ((int8_t)nb[8] != -1) continue; /* leaf nodes only */
        uint32_t nrec = rd16(nb + 10);
        for (uint32_t i = 0; i < nrec && 14 + 2 * (i + 1) <= ns; i++) {
            uint32_t o = rd16(nb + ns - 2 * (i + 1));
            if (o < 14 || o + 8 > ns) continue;
            const uint8_t *k = nb + o;
            uint32_t kl = k[0], nl = k[6];
            uint32_t ro = (o + 1 + kl + 1) & ~1u;
            if (!kl || nl > 31 || 7 + nl > kl + 1 || ro + 2 > ns) continue;
            int type = nb[ro];
            if (type != 1 && type != 2) continue; /* thread records */
            if (type == 1 && ro + 10 > ns) continue;
            if (type == 2 && ro + 98 > ns) continue;
            if (h->n >= 2 * MAX_ENTRIES) break;
            if (h->n == cap) {
                cap = cap ? cap * 2 : 1024;
                crec *nr = realloc(h->r, (size_t)cap * sizeof(crec));
                if (!nr) {
                    ok = false;
                    break;
                }
                h->r = nr;
            }
            crec *c = &h->r[h->n++];
            memset(c, 0, sizeof(*c));
            c->parent = be32(k + 2);
            mac_name(k + 7, nl, c->name, sizeof(c->name));
            const uint8_t *r = nb + ro;
            if (type == 1) {
                c->dir = true;
                c->id = be32(r + 6);
            } else {
                c->len = be32(r + 26);
                c->rlen = be32(r + 36);
                for (int e = 0; e < 3; e++) {
                    c->e[e] = (uint32_t)rd16(r + 74 + e * 4) << 16 | rd16(r + 76 + e * 4);
                    c->re[e] = (uint32_t)rd16(r + 86 + e * 4) << 16 | rd16(r + 88 + e * 4);
                }
            }
        }
    }

    free(cat);
    int entries = 0;
    if (ok && h->n) qsort(h->r, (size_t)h->n, sizeof(crec), cmp_parent);
    ok = ok && h->n && build(a, ROOT_ID, 0, 0, &entries);
    if (!ok) {
        memset(&a->base, 0, sizeof(a->base));
        memset(&a->src, 0, sizeof(a->src));
        archive_close(a);
        return NULL;
    }
    return a;
}
