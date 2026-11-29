/*
 * UDF (ECMA-167 / OSTA) volumes, read-only: DVD-Video and DVD-ROM discs, UDF bridge discs, and their .iso images.
 * One plain partition with 2048 byte blocks (UDF 1.02 to 2.01); the metadata and virtual partitions of UDF 2.5 and
 * of rewritable media are not read. A file with more extents than fit in its File Entry shows only the first ones.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "archive.h"

#define SEC 2048u
#define MAX_ENTRIES 20000
#define MAX_DIR_BYTES (4u * 1024 * 1024)

typedef struct { uint32_t part_start; } udfpriv;

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

/* Reads len bytes of the file whose File Entry is at ICB sector icb, from off; returns bytes read or -1. */
static int32_t udf_file_read(archive_t *a, uint32_t icb, uint64_t off, void *buf, uint32_t len)
{
    udfpriv *p = a->priv;
    uint8_t e[SEC];
    if (!src_read_full(&a->src, (uint64_t)(p->part_start + icb) * SEC, e, SEC)) return -1;
    uint16_t tag = le16(e);
    if (tag != 261 && tag != 266) return -1;
    uint32_t ead = tag == 261 ? 168 : 208, ad_off = ead + 8 + le32(e + ead), ad_len = le32(e + ead + 4);
    uint64_t size = le64(e + 56);
    int type = le16(e + 34) & 7;
    if (off >= size) return 0;
    if (len > size - off) len = (uint32_t)(size - off);
    if (ad_off > SEC) return -1;
    if (ad_len > SEC - ad_off) ad_len = SEC - ad_off;
    if (type == 3) {                                                     /* the data is in the entry */
        if (off + len > ad_len) len = off < ad_len ? (uint32_t)(ad_len - off) : 0;
        memcpy(buf, e + ad_off + off, len);
        return (int32_t)len;
    }
    uint32_t step = type == 0 ? 8 : type == 1 ? 16 : 0;
    if (!step) return -1;
    uint8_t *d = buf;
    uint32_t done = 0;
    uint64_t pos = 0;                                                    /* file offset where the extent starts */
    for (uint32_t i = 0; i + step <= ad_len && done < len; i += step) {
        uint32_t xl = le32(e + ad_off + i), xt = xl >> 30, lba = le32(e + ad_off + i + 4);
        xl &= 0x3FFFFFFF;
        if (xt == 3) break;                                              /* continuation: not followed */
        if (pos + xl > off + done) {
            uint32_t in = (uint32_t)(off + done - pos), n = xl - in < len - done ? xl - in : len - done;
            if (xt == 0) {
                if (!src_read_full(&a->src, (uint64_t)(p->part_start + lba) * SEC + in, d + done, n))
                    return done ? (int32_t)done : -1;
            } else {
                memset(d + done, 0, n);                                  /* allocated but never written */
            }
            done += n;
        }
        pos += xl;
    }
    return (int32_t)done;
}

static int32_t udf_read(archive_t *a, const tnode *n, uint64_t off, void *buf, uint32_t len)
{
    return udf_file_read(a, (uint32_t)n->a, off, buf, len);
}

/* a dstring-like name (compression ID 8: bytes, 16: UTF-16BE) as UTF-8 */
static void fid_name(const uint8_t *s, uint32_t n, char *out, size_t outsz)
{
    uint32_t o = 0;
    if (n && s[0] == 16) {
        for (uint32_t i = 1; i + 1 < n && o + 4 < outsz; i += 2) {
            uint32_t c = s[i] << 8 | s[i + 1];
            if (c < 0x80) out[o++] = (char)c;
            else if (c < 0x800) { out[o++] = (char)(0xC0 | c >> 6); out[o++] = (char)(0x80 | (c & 0x3F)); }
            else { out[o++] = (char)(0xE0 | c >> 12); out[o++] = (char)(0x80 | (c >> 6 & 0x3F)); out[o++] = (char)(0x80 | (c & 0x3F)); }
        }
    } else {
        for (uint32_t i = 1; i < n && o + 2 < outsz; i++) {
            uint8_t c = s[i];
            if (c < 0x80) out[o++] = (char)c;
            else { out[o++] = (char)(0xC0 | c >> 6); out[o++] = (char)(0x80 | (c & 0x3F)); }     /* Latin-1 */
        }
    }
    out[o] = 0;
    tree_clean_name(out);
}

static bool walk(archive_t *a, uint32_t icb, int parent, int depth, int *entries)
{
    if (depth > 16) return true;
    uint8_t e[SEC];
    udfpriv *p = a->priv;
    if (!src_read_full(&a->src, (uint64_t)(p->part_start + icb) * SEC, e, SEC)) return true;
    uint64_t size = le16(e) == 261 || le16(e) == 266 ? le64(e + 56) : 0;
    if (!size || size > MAX_DIR_BYTES) return true;
    uint8_t *dir = malloc((size_t)size);
    if (!dir) return false;
    bool ok = true;
    if (udf_file_read(a, icb, 0, dir, (uint32_t)size) != (int32_t)size) { free(dir); return true; }
    for (uint32_t off = 0; ok && off + 38 <= size;) {
        const uint8_t *f = dir + off;
        uint32_t fi = f[19], iu = le16(f + 36), tot = (38 + iu + fi + 3) & ~3u;
        if (le16(f) != 257 || off + tot > size) break;
        off += tot;
        if (f[18] & (4 | 8)) continue;                                   /* deleted, parent */
        char name[300];
        fid_name(f + 38 + iu, fi, name, sizeof(name));
        if (!name[0]) continue;
        uint32_t lbn = le32(f + 24);
        bool isdir = f[18] & 2;
        uint64_t fsize = 0;
        if (!isdir) {
            uint8_t fe[SEC];
            if (src_read_full(&a->src, (uint64_t)(p->part_start + lbn) * SEC, fe, SEC) && (le16(fe) == 261 || le16(fe) == 266))
                fsize = le64(fe + 56);
        }
        if (++*entries > MAX_ENTRIES) { ok = false; break; }
        int idx = tree_add(&a->tree, parent, name, isdir, fsize, lbn, 0, 0);
        if (idx < 0) { ok = false; break; }
        if (isdir) ok = walk(a, lbn, idx, depth + 1, entries);
    }
    free(dir);
    return ok;
}

static void udf_destroy(archive_t *a) { free(a->priv); }

/* The partition and the root directory's ICB out of the volume descriptor sequence */
static bool find_root(const src_t *s, uint32_t *part_start, uint32_t *root_icb)
{
    uint8_t d[SEC];
    if (!src_read_full(s, 256ull * SEC, d, SEC) || le16(d) != 2) return false;
    uint32_t vlen = le32(d + 16), vloc = le32(d + 20), fsd_lbn = 0;
    bool have_part = false, have_lv = false;
    uint32_t pstart = 0;
    for (uint32_t i = 0; i < vlen / SEC && i < 64; i++) {
        if (!src_read_full(s, (uint64_t)(vloc + i) * SEC, d, SEC)) return false;
        uint16_t t = le16(d);
        if (t == 5 && !have_part) { pstart = le32(d + 188); have_part = true; }
        else if (t == 6 && !have_lv) {
            if (le32(d + 212) != SEC) return false;                      /* 2048 byte blocks only */
            fsd_lbn = le32(d + 252);
            have_lv = true;
        }
        else if (t == 8) break;
    }
    if (!have_part || !have_lv) return false;
    if (!src_read_full(s, (uint64_t)(pstart + fsd_lbn) * SEC, d, SEC) || le16(d) != 256) return false;
    *part_start = pstart;
    *root_icb = le32(d + 404);
    return true;
}

bool arc_udf_probe(const src_t *file, const char *name)
{
    (void)name;
    src_t s;
    uint8_t h[SEC];
    if (!arc_optical_src(file, &s)) return false;
    bool ok = src_read_full(&s, 256ull * SEC, h, SEC) && le16(h) == 2 && le32(h + 12) == 256;
    if (s.ctx != file->ctx && s.close) s.close(s.ctx);
    return ok;
}

archive_t *arc_udf_open(const src_t *file, const char *name)
{
    (void)name;
    src_t s;
    uint32_t pstart, root;
    if (!arc_optical_src(file, &s)) return NULL;
    udfpriv *p = calloc(1, sizeof(*p));
    archive_t *a = NULL;
    if (!p || !find_root(&s, &pstart, &root) || !(a = archive_alloc("UDF"))) {
        free(p);
        if (s.ctx != file->ctx && s.close) s.close(s.ctx);
        return NULL;
    }
    p->part_start = pstart;
    a->priv = p;
    a->read = udf_read;
    a->destroy = udf_destroy;
    a->base = *file;
    a->src = s;
    int entries = 0;
    if (!walk(a, root, 0, 0, &entries)) {
        memset(&a->base, 0, sizeof(a->base));
        if (s.ctx == file->ctx) memset(&a->src, 0, sizeof(a->src));     /* a raw sector view is closed with a */
        archive_close(a);
        return NULL;
    }
    return a;
}
