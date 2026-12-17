/*
 * ISO 9660 data discs and images, read-only: .iso files and the disc itself. The Joliet extension (a supplementary
 * volume descriptor with UCS-2 names) is used when the disc has one, else the plain ISO 9660 names (";1" version
 * numbers dropped). Rock Ridge is not read. Files in several extents show only their first one.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "archive.h"

#define SEC           2048u
#define MAX_ENTRIES   20000
#define MAX_DIR_BYTES (4u * 1024 * 1024)

/* The user data of a disc image kept as raw sectors (.bin / .img of a CD: 2352 bytes with a sync, header and ECC
 * around each 2048; 2336 without the sync) is made to look like plain 2048 byte sectors. */
typedef struct {
    src_t base;
    uint32_t stride, hdr;
} rawsec_t;

static int32_t rawsec_read(void *ctx, uint64_t off, void *buf, uint32_t len)
{
    rawsec_t *r = ctx;
    uint8_t *d = buf;
    uint32_t done = 0;
    while (done < len) {
        uint64_t o = off + done, s = o / SEC;
        uint32_t in = (uint32_t)(o % SEC), n = SEC - in < len - done ? SEC - in : len - done;
        if (!src_read_full(&r->base, s * r->stride + r->hdr + in, d + done, n)) return done ? (int32_t)done : -1;
        done += n;
    }
    return (int32_t)done;
}

static void rawsec_close(void *ctx)
{
    free(ctx);
}

/* Which layout holds a volume descriptor ("CD001" for ISO 9660, "BEA01" for UDF only discs) at sector 16 */
static bool optical_layout(const src_t *f, uint32_t *stride, uint32_t *hdr)
{
    static const uint32_t lay[][2] = {{SEC, 0}, {2352, 16}, {2352, 24}, {2336, 8}};
    uint8_t h[5];
    for (int i = 0; i < 4; i++) {
        if (f->size <= 18ull * lay[i][0]) continue;
        if (!src_read_full(f, 16ull * lay[i][0] + lay[i][1] + 1, h, 5)) continue;
        if (!memcmp(h, "CD001", 5) || !memcmp(h, "BEA01", 5)) {
            *stride = lay[i][0];
            *hdr = lay[i][1];
            return true;
        }
    }
    return false;
}

/* out: f itself, or a 2048 byte sector view of it (closed with the archive: archive.c closes a->src when it differs) */
bool arc_optical_src(const src_t *f, src_t *out)
{
    uint32_t st, hd;
    if (!optical_layout(f, &st, &hd)) return false;
    *out = *f;
    if (st == SEC) return true;
    rawsec_t *r = calloc(1, sizeof(*r));
    if (!r) return false;
    r->base = *f;
    r->stride = st;
    r->hdr = hd;
    out->read = rawsec_read;
    out->close = rawsec_close;
    out->ctx = r;
    out->size = f->size / st * SEC;
    return true;
}

/* The volume descriptor to use: Joliet's if there is one, else the primary. Returns the sector's 190 bytes needed
 * (root directory record at 156) in rec, and whether it is Joliet. */
static bool find_root(const src_t *f, uint8_t rec[34], bool *joliet)
{
    uint8_t d[SEC];
    bool have = false;
    *joliet = false;
    for (uint32_t s = 16; s < 16 + 32; s++) {
        if (!src_read_full(f, (uint64_t)s * SEC, d, SEC) || memcmp(d + 1, "CD001", 5)) break;
        if (d[0] == 255) break;
        if (d[0] == 1 && !have) {
            memcpy(rec, d + 156, 34);
            have = true;
        }
        if (d[0] == 2 && d[88] == '%' && d[89] == '/' && (d[90] == '@' || d[90] == 'C' || d[90] == 'E')) {
            memcpy(rec, d + 156, 34);
            *joliet = have = true;
            break;
        }
    }
    return have;
}

/* One record's name as UTF-8, ";1" and a trailing "." dropped */
static void rec_name(const uint8_t *r, bool joliet, char *out, size_t outsz)
{
    const uint8_t *id = r + 33;
    uint32_t n = r[32], o = 0;
    if (joliet) {
        for (uint32_t i = 0; i + 1 < n && o + 4 < outsz; i += 2) {
            uint32_t c = id[i] << 8 | id[i + 1];
            if (c < 0x80)
                out[o++] = (char)c;
            else if (c < 0x800) {
                out[o++] = (char)(0xC0 | c >> 6);
                out[o++] = (char)(0x80 | (c & 0x3F));
            } else {
                out[o++] = (char)(0xE0 | c >> 12);
                out[o++] = (char)(0x80 | (c >> 6 & 0x3F));
                out[o++] = (char)(0x80 | (c & 0x3F));
            }
        }
    } else {
        for (uint32_t i = 0; i < n && o + 1 < outsz; i++)
            out[o++] = (char)id[i];
    }
    out[o] = 0;
    char *semi = strrchr(out, ';');
    if (semi) *semi = 0;
    size_t l = strlen(out);
    if (l > 1 && out[l - 1] == '.') out[l - 1] = 0;
    tree_clean_name(out);
}

static bool walk(archive_t *a, bool joliet, uint32_t lba, uint32_t size, int parent, int depth, int *entries)
{
    if (depth > 16 || size > MAX_DIR_BYTES) return true;
    uint8_t *dir = malloc(size ? size : 1);
    if (!dir) return false;
    if (!size || !src_read_full(&a->src, (uint64_t)lba * SEC, dir, size)) {
        free(dir);
        return true;
    }
    bool ok = true;
    for (uint32_t off = 0; ok && off + 34 <= size;) {
        const uint8_t *r = dir + off;
        if (!r[0]) {
            off = (off / SEC + 1) * SEC;
            continue;
        } /* records don't cross sectors */
        if (r[0] < 34 || off + r[0] > size || 33u + r[32] > r[0]) break;
        off += r[0];
        if (r[32] == 1 && r[33] <= 1) continue; /* . and .. */
        char name[260];
        rec_name(r, joliet, name, sizeof(name));
        if (!name[0]) continue;
        uint32_t elba = le32(r + 2), esize = le32(r + 10);
        bool isdir = r[25] & 2;
        if (++*entries > MAX_ENTRIES) {
            ok = false;
            break;
        }
        int idx = tree_add(&a->tree, parent, name, isdir, isdir ? 0 : esize, elba, 0, 0);
        if (idx < 0) {
            ok = false;
            break;
        }
        if (isdir) ok = walk(a, joliet, elba, esize, idx, depth + 1, entries);
    }
    free(dir);
    return ok;
}

static int32_t iso_read(archive_t *a, const tnode *n, uint64_t off, void *buf, uint32_t len)
{
    if (off >= n->size) return 0;
    if (len > n->size - off) len = (uint32_t)(n->size - off);
    return src_read_full(&a->src, n->a * SEC + off, buf, len) ? (int32_t)len : -1;
}

static void iso_destroy(archive_t *a)
{
    free(a->priv);
}

bool arc_iso9660_probe(const src_t *file, const char *name)
{
    (void)name;
    src_t s;
    uint8_t h[6];
    if (!arc_optical_src(file, &s)) return false;
    bool ok = src_read_full(&s, 16ull * SEC, h, 6) && h[0] == 1 && !memcmp(h + 1, "CD001", 5);
    if (s.ctx != file->ctx) rawsec_close(s.ctx);
    return ok;
}

archive_t *arc_iso9660_open(const src_t *file, const char *name)
{
    (void)name;
    uint8_t rec[34];
    bool joliet;
    src_t s;
    if (!arc_optical_src(file, &s)) return NULL;
    archive_t *a = NULL;
    if (!find_root(&s, rec, &joliet) || !(a = archive_alloc(joliet ? "ISO 9660 (Joliet)" : "ISO 9660"))) {
        if (s.ctx != file->ctx) rawsec_close(s.ctx);
        return NULL;
    }
    a->read = iso_read;
    a->destroy = iso_destroy;
    a->base = *file;
    a->src = s;
    int entries = 0;
    if (!walk(a, joliet, le32(rec + 2), le32(rec + 10), 0, 0, &entries)) {
        memset(&a->base, 0, sizeof(a->base));
        if (s.ctx == file->ctx) memset(&a->src, 0, sizeof(a->src)); /* a raw sector view is closed with a */
        archive_close(a);
        return NULL;
    }
    return a;
}
