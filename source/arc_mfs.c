/*
 * TiVo MFS (the Media File System of TiVo Series 1 / 2 / 3 / Premiere / Roamio drives), read-only, from a TiVo
 * drive or an image of one. Follows mfstools / mfs-utils: the TiVo partition map (byte-swapped on a Series 1,
 * big or little endian), the MFS volume set (the "MFS" partitions strung together in the order the volume header
 * lists them), the zone maps (only the inode zones are needed), the inode table (fsid * 0x106d9 hashing, chained
 * inodes) and the directory objects. Folders are read when opened. A file is an MFS object: a recording
 * (tyStream, in the media region) or a plain file, read as its raw bytes, or a database object (tyDb) shown as its
 * dump, like mfs-utils' dump object by ID (the raw bytes of one only point into the database). Only the first
 * drive of a two-drive TiVo can be read (a partition on hdb is missing, so what lives there fails). Not tested
 * against a real TiVo drive.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#include "archive.h"
#include "mfsdbschema.h"

#define MAX_PARTS 256
#define MAX_VOLS 16
#define MAX_ZONES 64
#define VOL_ROUND 1024u
#define INODE_CHAINED 0x80000000u
#define INODE_DATA 0x40000000u
#define INODE_DATA2 0x2u
#define SIG32 0x91231EBCu
#define SIG64 0xD1231EBCu
#define MAX_DIR (4u * 1024 * 1024)
#define MAX_KIDS 50000

enum { tyFile = 1, tyStream = 2, tyDir = 4, tyDb = 8 };

typedef struct { uint64_t start, sectors; char type[33]; } part_t;
typedef struct { uint64_t start, sectors; int part; } vol_t;

typedef struct {
    bool swab, mlsb, plsb, is64;
    part_t parts[MAX_PARTS];
    int nparts;
    vol_t vols[MAX_VOLS];
    int nvols;
    uint64_t zfirst[MAX_ZONES], zsize[MAX_ZONES];
    int nz;
    uint64_t icount;
    uint8_t cache[512];                 /* the last inode read, by fsid */
    uint32_t cache_fsid;
    bool cache_ok;
    char *dump;                         /* the last object dumped, by fsid */
    size_t dump_n;
    uint32_t dump_fsid;
} mfs_t;

static uint32_t crc_tab[256];

static void crc_init(void)
{
    if (crc_tab[1]) return;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_tab[i] = c;
    }
}

static uint32_t le32x(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64x(const uint8_t *p) { return le32x(p) | (uint64_t)le32x(p + 4) << 32; }
static uint64_t be64x(const uint8_t *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }

static uint16_t m16(const mfs_t *m, const uint8_t *p) { return m->mlsb ? (uint16_t)(p[0] | p[1] << 8) : be16(p); }
static uint32_t m32(const mfs_t *m, const uint8_t *p) { return m->mlsb ? le32x(p) : be32(p); }
static uint64_t m64(const mfs_t *m, const uint8_t *p) { return m->mlsb ? le64x(p) : be64x(p); }
/* the sector numbers of a 64-bit inode's data runs: a little-endian drive has the two halves the other way round */
static uint64_t m64s(const mfs_t *m, const uint8_t *p)
{
    uint64_t v = m64(m, p);
    return m->mlsb ? v >> 32 | v << 32 : v;
}

static void swab16(uint8_t *d, uint32_t n)
{
    for (uint32_t i = 0; i + 1 < n; i += 2) {
        uint8_t t = d[i];
        d[i] = d[i + 1];
        d[i + 1] = t;
    }
}

/* sectors of the drive (a Series 1 drive's bytes are swapped in pairs) */
static bool dread(const archive_t *a, const mfs_t *m, uint64_t sec, uint32_t n, uint8_t *buf)
{
    if (!src_read_full(&a->src, sec * 512, buf, n * 512)) return false;
    if (m->swab) swab16(buf, n * 512);
    return true;
}

/* sectors of the MFS volume set; never across a volume boundary in one piece */
static bool vread(const archive_t *a, const mfs_t *m, uint64_t sec, uint32_t n, uint8_t *buf)
{
    while (n) {
        int v = -1;
        for (int i = 0; i < m->nvols; i++)
            if (m->vols[i].start <= sec && sec < m->vols[i].start + m->vols[i].sectors) v = i;
        if (v < 0 || m->vols[v].part < 0) return false;
        uint64_t rel = sec - m->vols[v].start, left = m->vols[v].sectors - rel;
        uint32_t c = left < n ? (uint32_t)left : n;
        if (!dread(a, m, m->parts[m->vols[v].part].start + rel, c, buf)) return false;
        sec += c;
        n -= c;
        buf += (size_t)c * 512;
    }
    return true;
}

/* ---------------------------------------------------------------- partition map */

static bool read_map(const archive_t *a, mfs_t *m)
{
    uint8_t b[512], c[512];
    if (!src_read_full(&a->src, 0, b, 512)) return false;
    uint32_t mg = be16(b);
    if (mg == 0x9214) {                                  /* swapped: Series 1, or a little endian drive */
        memcpy(c, b, 512);
        swab16(c, 512);
        bool hda = false;                                /* a Series 1 boot block names its /dev/hda */
        for (int i = 4; i + 4 <= 512; i++) hda |= !memcmp(c + i, "/hda", 4);
        if (hda) m->swab = true;
        else m->mlsb = true;
    } else if (mg != 0x1492) return false;
    if (!dread(a, m, 1, 1, c)) return false;
    if (m->mlsb) {
        if ((c[0] == 'M' || c[0] == 'N') && c[1] == 'P') m->plsb = true;
        else if (!(c[0] == 'P' && (c[1] == 'M' || c[1] == 'N'))) return false;
    }

    uint32_t maxsec = 1;
    for (uint32_t s = 1; s <= maxsec && m->nparts < MAX_PARTS; s++) {
        if (!dread(a, m, s, 1, c)) return false;
        bool big, lsb = m->plsb;
        uint16_t sig = lsb ? (uint16_t)(c[0] | c[1] << 8) : be16(c);
        if (sig == 0x504d) big = false;
        else if (sig == 0x504e) big = true;
        else break;
        uint32_t (*r32)(const uint8_t *) = lsb ? le32x : be32;
        uint64_t (*r64)(const uint8_t *) = lsb ? le64x : be64x;
        if (s == 1) maxsec = r32(c + 4);
        part_t *p = &m->parts[m->nparts++];
        memset(p, 0, sizeof(*p));
        if (big) {
            p->start = r64(c + 8);
            p->sectors = r64(c + 16);
            memcpy(p->type, c + 56, 32);
        } else {
            p->start = r32(c + 8);
            p->sectors = r32(c + 12);
            memcpy(p->type, c + 48, 32);
        }
        p->type[32] = 0;
        if (maxsec > MAX_PARTS) maxsec = MAX_PARTS;
    }
    return m->nparts > 0;
}

/* ---------------------------------------------------------------- volume set and zone maps */

static bool magic_ok(uint32_t mg)
{
    mg &= ~0x40000000u;
    return mg == 0xABBAFEEDu || mg == 0x37353033u || mg == 0x37353134u || mg == 0x37353135u || mg == 0x37353136u;
}

static bool load_volumes(const archive_t *a, mfs_t *m)
{
    uint8_t h[512];
    int first = -1;
    for (int i = 0; i < m->nparts && first < 0; i++) {
        if (strncmp(m->parts[i].type, "MFS", 3) || m->parts[i].sectors < VOL_ROUND) continue;
        if (!dread(a, m, m->parts[i].start, 1, h)) continue;
        uint32_t s0 = be32(h), s1 = be32(h + 4);
        if (s0 == 0 && s1) {
            m->mlsb = false;
            if (magic_ok(s1)) {
                m->is64 = s1 & 0x40000000u;
                first = i;
            }
        } else if (s1 == 0 && s0) {
            m->mlsb = true;
            if (magic_ok(le32x(h))) {
                m->is64 = le32x(h) & 0x40000000u;
                first = i;
            }
        }
    }

    if (first < 0) return false;
    m->nvols = 1;
    m->vols[0] = (vol_t){ 0, m->parts[first].sectors & ~(uint64_t)(VOL_ROUND - 1), first };
    const char *l = (const char *)h + 36;
    size_t ll = m->is64 ? 132 : 128;
    char list[140];
    memcpy(list, l, ll);
    list[ll] = 0;

    char *t = list + strcspn(list, " \t\r\n");                     /* the first one is the volume read already */
    for (;;) {
        t += strspn(t, " \t\r\n");
        if (!*t || m->nvols >= MAX_VOLS) break;
        size_t tl = strcspn(t, " \t\r\n");
        int num = 0;
        char drv = tl > 7 && !strncmp(t, "/dev/", 5) ? t[7] : 0;
        for (size_t i = 8; i < tl && t[i] >= '0' && t[i] <= '9'; i++) num = num * 10 + t[i] - '0';
        vol_t *v = &m->vols[m->nvols];
        v->start = m->vols[m->nvols - 1].start + m->vols[m->nvols - 1].sectors;
        /* hdb and on: another drive, not here */
        v->part = drv == 'a' && num > 0 && num <= m->nparts ? num - 1 : -1;
        v->sectors = v->part >= 0 ? m->parts[v->part].sectors & ~(uint64_t)(VOL_ROUND - 1) : 0;
        m->nvols++;
        t += tl;
    }

    /* zone maps: a chain from the volume header; the inode zones, in order, hold the inodes */
    uint64_t ptr, back, len;
    if (m->is64) {
        ptr = m64(m, h + 208);
        back = m64(m, h + 216);
        len = m64(m, h + 224);
    } else {
        ptr = m32(m, h + 196);
        back = m32(m, h + 200);
        len = m32(m, h + 204);
    }
    uint8_t z[512];
    for (int guard = 0; ptr && back != 0xdeadbeef && len && guard < 4096; guard++) {
        if (!vread(a, m, ptr, 1, z)) return false;
        uint32_t type;
        uint64_t first, size;
        if (m->is64) {
            type = m32(m, z + 92);
            first = m64(m, z + 40);
            size = m64(m, z + 56);
            ptr = m64(m, z + 16);
            back = m64(m, z + 24);
            len = m32(m, z + 72);
        } else {
            type = m32(m, z + 32);
            first = m32(m, z + 44);
            size = m32(m, z + 52);
            ptr = m32(m, z + 12);
            back = m32(m, z + 16);
            len = m32(m, z + 20);
        }
        if (type == 0) {
            if (m->nz >= MAX_ZONES) return false;
            m->zfirst[m->nz] = first;
            m->zsize[m->nz++] = size;
            m->icount += size / 2;
        }
    }

    return m->nz > 0 && m->icount > 0;
}

/* ---------------------------------------------------------------- inodes */

static uint32_t inode_crc(const mfs_t *m, const uint8_t *d)
{
    static const uint8_t be_w[4] = { 0xde, 0xad, 0xf0, 0x0d }, le_w[4] = { 0x0d, 0xf0, 0xad, 0xde };
    uint32_t c = 0;
    for (int i = 0; i < 512; i++) {
        uint8_t b = i >= 48 && i < 52 ? (m->mlsb ? le_w : be_w)[i - 48] : d[i];
        c = crc_tab[(c ^ b) & 0xff] ^ (c >> 8);
    }
    return c;
}

static bool inode_good(const mfs_t *m, const uint8_t *d) { return m32(m, d + 48) == inode_crc(m, d); }
static bool inode_sig(const mfs_t *m, const uint8_t *d)
{
    uint32_t s = m32(m, d + 44);
    return s == SIG32 || s == SIG64;
}

/* inode number to its sector (and the backup is the next one) */
static bool inode_sector(const mfs_t *m, uint64_t inode, uint64_t *sec)
{
    if (inode >= m->icount) return false;
    uint64_t s = inode * 2;
    for (int i = 0; i < m->nz; i++) {
        if (s < m->zsize[i]) {
            *sec = s + m->zfirst[i];
            return true;
        }
        s -= m->zsize[i];
    }
    return false;
}

static bool read_inode(const archive_t *a, const mfs_t *m, uint64_t inode, uint8_t *out)
{
    uint64_t s;
    uint8_t alt[512];
    if (!inode_sector(m, inode, &s) || !vread(a, m, s, 1, out)) return false;
    if (inode_good(m, out)) return true;
    if (vread(a, m, s + 1, 1, alt) && inode_good(m, alt)) {
        memcpy(out, alt, 512);
        return true;
    }
    /* neither copy's checksum holds: take it if it looks like one */
    return inode_sig(m, out);
}

/* the inode of a fsid: hashed to a slot, then on through the chained ones */
static bool find_inode(const archive_t *a, mfs_t *m, uint32_t fsid, uint8_t *out)
{
    if (m->cache_ok && m->cache_fsid == fsid) {
        memcpy(out, m->cache, 512);
        return true;
    }
    uint64_t base = ((uint64_t)fsid * 0x106d9u) & (m->icount - 1), ino = base;
    for (uint32_t guard = 0; guard < 65536; guard++) {
        if (!read_inode(a, m, ino, out)) return false;
        if (m32(m, out) == fsid) {
            if (!m32(m, out + 4)) return false;         /* refcount 0: deleted */
            memcpy(m->cache, out, 512);
            m->cache_fsid = fsid;
            m->cache_ok = true;
            return true;
        }
        if (!(m32(m, out + 52) & INODE_CHAINED)) return false;
        ino = (ino + 1) % m->icount;
        if (ino == base) return false;
    }
    return false;
}

static bool inline_data(const mfs_t *m, const uint8_t *in)
{
    uint32_t f = m32(m, in + 52);
    return (f & INODE_DATA) || ((m->is64 || m->mlsb) && (f & INODE_DATA2));
}

/* a stream's size is counted in blocks of "blocksize" bytes, anything else's in bytes */
static uint64_t inode_bytes(const mfs_t *m, const uint8_t *in)
{
    uint64_t sz = m32(m, in + 24);
    return in[40] == tyStream ? sz * m32(m, in + 28) : sz;
}

/* bytes of the object's data, from off */
static int32_t inode_read(const archive_t *a, const mfs_t *m, const uint8_t *in, uint64_t size, uint64_t off,
                          uint8_t *buf, uint32_t len)
{
    if (off >= size) return 0;
    if (len > size - off) len = (uint32_t)(size - off);
    if (inline_data(m, in)) {
        uint32_t isz = 512 - 0x3c;
        if (size < isz) isz = (uint32_t)size;
        if (off >= isz) return 0;
        if (len > isz - off) len = isz - (uint32_t)off;
        memcpy(buf, in + 0x3c + off, len);
        return (int32_t)len;
    }

    static uint8_t tmp[64 * 512];
    uint32_t nb = m32(m, in + 56), stride = m->is64 ? 12 : 8, cap = (512 - 0x3c) / stride, done = 0;
    if (nb > cap) nb = cap;
    while (done < len) {
        uint64_t pos = off + done, si = pos / 512, cum = 0;
        uint32_t in_s = (uint32_t)(pos % 512);
        uint64_t bs = 0, cnt = 0;
        bool found = false;
        for (uint32_t i = 0; i < nb; i++) {
            const uint8_t *e = in + 0x3c + i * stride;
            bs = m->is64 ? m64s(m, e) : m32(m, e);
            cnt = m->is64 ? m32(m, e + 8) : m32(m, e + 4);
            if (si < cum + cnt) {
                found = true;
                break;
            }
            cum += cnt;
        }
        if (!found) break;
        uint64_t avail = cnt - (si - cum);
        uint64_t want = ((uint64_t)in_s + (len - done) + 511) / 512;
        uint32_t n = (uint32_t)(avail < want ? avail : want);
        if (n > 64) n = 64;
        if (!vread(a, m, bs + (si - cum), n, tmp)) return done ? (int32_t)done : -1;
        uint32_t c = n * 512 - in_s;
        if (c > len - done) c = len - done;
        memcpy(buf + done, tmp + in_s, c);
        done += c;
    }
    return (int32_t)done;
}

/* ---------------------------------------------------------------- objects, dumped by ID */

/* An MFS database object (tyDb) as text, the way mfs-utils' object dump shows it: each sub-object by its schema name
 * with its attributes (integers, strings, object references fsid/sub-object, file fsids). The raw bytes are only
 * pointers into the database; this is what the object says. */
#define DUMP_MAX (48 * 1024)

typedef struct { char *p; size_t n, cap; } sb_t;

static void sb_add(sb_t *s, const char *f, ...) __attribute__((format(printf, 2, 3)));
static void sb_add(sb_t *s, const char *f, ...)
{
    if (s->n + 1 >= s->cap) return;
    va_list ap;
    va_start(ap, f);
    int w = vsnprintf(s->p + s->n, s->cap - s->n, f, ap);
    va_end(ap);
    if (w > 0) s->n = s->n + (size_t)w < s->cap ? s->n + (size_t)w : s->cap - 1;
}

static void dump_object(const mfs_t *m, uint32_t fsid, const uint8_t *buf, uint32_t n, sb_t *o)
{
    sb_add(o, "fsid %u, tyDb, %u bytes\n", (unsigned)fsid, (unsigned)n);
    if (n < 8) {
        sb_add(o, "(no object data)\n");
        return;
    }
    uint32_t size = m32(m, buf + 4);
    if (size > n) size = n;
    int idx = 0;
    for (uint32_t ofs = 8; ofs + 16 <= size; idx++) {
        uint32_t sl = m16(m, buf + ofs), ot = m16(m, buf + ofs + 4), id = m32(m, buf + ofs + 12);
        if (sl < 16 || ofs + sl > size) break;
        const struct mfs_db_object_schema_s *os =
            ot < (uint32_t)mfs_db_schema_nobjects && mfs_db_schema[ot].name ? &mfs_db_schema[ot] : NULL;
        if (os)
            sb_add(o, "\n%s  (sub-object %d, id %u, flags 0x%x)\n", os->name, idx, (unsigned)id,
                   (unsigned)m16(m, buf + ofs + 6));
        else
            sb_add(o, "\ntype %u  (sub-object %d, id %u, flags 0x%x)\n", (unsigned)ot, idx, (unsigned)id,
                   (unsigned)m16(m, buf + ofs + 6));
        for (uint32_t a = ofs + 16; a + 4 <= ofs + sl;) {
            uint32_t at = m16(m, buf + a), al = m16(m, buf + a + 2), ty = at >> 14, aid = at & 0x3fff;
            if (al < 4 || a + al > ofs + sl) break;
            const uint8_t *d = buf + a + 4;
            uint32_t dl = al - 4;
            if (os && aid < os->nattributes && os->attributes[aid].name) sb_add(o, "  %s = ", os->attributes[aid].name);
            else sb_add(o, "  attr %u = ", (unsigned)aid);
            if (ty == 1) {                                   /* strings, one after another */
                for (uint32_t i = 0, first = 1; i < dl && d[i];) {
                    sb_add(o, first ? "\"" : ", \"");
                    first = 0;
                    for (; i < dl && d[i]; i++) sb_add(o, "%c", d[i] >= 32 && d[i] < 127 ? d[i] : '?');
                    sb_add(o, "\"");
                    i++;
                }
            } else if (ty == 2) {                            /* object references: fsid / sub-object */
                for (uint32_t i = 0; i + 8 <= dl; i += 8)
                    sb_add(o, "%s%u/%d", i ? ", " : "", (unsigned)m32(m, d + i), (int)m32(m, d + i + 4));
            } else {                                         /* integers, and file fsids */
                for (uint32_t i = 0; i + 4 <= dl; i += 4) sb_add(o, "%s%d", i ? ", " : "", (int)m32(m, d + i));
                if (ty == 3) sb_add(o, "   (file fsid)");
            }
            sb_add(o, "\n");
            a += (al + 3) & ~3u;
        }
        ofs += sl;
    }
}

/* the dump text of a fsid, kept for the reads that follow */
static char *dump_text(archive_t *a, mfs_t *m, uint32_t fsid, size_t *len)
{
    if (m->dump && m->dump_fsid == fsid) {
        *len = m->dump_n;
        return m->dump;
    }
    uint8_t in[512];
    if (!find_inode(a, m, fsid, in)) return NULL;
    uint64_t size = inode_bytes(m, in);
    if (size > DUMP_MAX) size = DUMP_MAX;
    uint8_t *d = malloc((size_t)size + 8);
    if (!d) return NULL;
    memset(d, 0, (size_t)size + 8);
    if (size && inode_read(a, m, in, size, 0, d, (uint32_t)size) < 0) {
        free(d);
        return NULL;
    }
    if (!m->dump) m->dump = malloc(DUMP_MAX + 4096);
    if (!m->dump) {
        free(d);
        return NULL;
    }
    sb_t o = { m->dump, 0, DUMP_MAX + 4096 };
    dump_object(m, fsid, d, (uint32_t)size, &o);
    free(d);
    m->dump_n = o.n;
    m->dump_fsid = fsid;
    *len = o.n;
    return m->dump;
}

/* ---------------------------------------------------------------- the tree */

static int32_t mfs_read(archive_t *a, const tnode *n, uint64_t off, void *buf, uint32_t len)
{
    mfs_t *m = a->priv;
    uint8_t in[512];
    if (n->c == tyDb) {                                  /* a database object reads as its dump */
        size_t tl;
        char *t = dump_text(a, m, (uint32_t)n->a, &tl);
        if (!t) return -1;
        if (off >= tl) return 0;
        if (len > tl - off) len = (uint32_t)(tl - off);
        memcpy(buf, t + off, len);
        return (int32_t)len;
    }
    if (!find_inode(a, m, (uint32_t)n->a, in)) return -1;
    return inode_read(a, m, in, n->size, off, buf, len);
}

static bool add_kids(archive_t *a, mfs_t *m, uint32_t fsid, int parent, int depth, int *count)
{
    uint8_t in[512];
    if (depth > 4 || !find_inode(a, m, fsid, in) || in[40] != tyDir) return true;
    uint64_t size = inode_bytes(m, in);
    if (size < 8 || size > MAX_DIR) return true;
    uint8_t *d = malloc((size_t)size + 512);
    if (!d) return false;
    if (inode_read(a, m, in, size, 0, d, (uint32_t)size) != (int32_t)size) {
        free(d);
        return true;
    }
    uint32_t dsize = m16(m, d), flags = m16(m, d + 2);
    if (dsize > size) dsize = (uint32_t)size;
    bool ok = true;

    for (uint32_t o = 4; ok && o + 8 <= dsize;) {
        const uint8_t *e = d + o, *s = e + 4;
        uint32_t el = s[0], kid = m32(m, e), ty = s[1];
        if (el < 8 || o + el > dsize) break;
        o += el;
        if (flags == 0x200) {                            /* a directory of directories: show what is in them */
            if (ty == tyDir) ok = add_kids(a, m, kid, parent, depth + 1, count);
            continue;
        }
        char name[64];
        size_t nl = 0;
        while (4 + 2 + nl < el && s[2 + nl] && nl < sizeof(name) - 1) {
            name[nl] = (char)s[2 + nl];
            nl++;
        }
        name[nl] = 0;
        tree_clean_name(name);
        if (!name[0] || ++*count > MAX_KIDS) continue;
        uint64_t fsz = 0;
        if (ty == tyDb) {                                /* shown as the object's dump: its size is the text's */
            size_t tl;
            if (dump_text(a, m, kid, &tl)) fsz = tl;
            size_t ln = strlen(name);
            if (ln + 5 < sizeof(name)) memcpy(name + ln, ".txt", 5);
        } else if (ty != tyDir) {
            uint8_t ki[512];
            if (find_inode(a, m, kid, ki)) fsz = inode_bytes(m, ki);
        }
        if (tree_add(&a->tree, parent, name, ty == tyDir, fsz, kid, 0, ty) < 0) ok = false;
    }

    free(d);
    return ok;
}

static bool mfs_expand(archive_t *a, int node)
{
    int count = 0;
    return add_kids(a, a->priv, (uint32_t)a->tree.n[node].a, node, 0, &count);
}

static void mfs_destroy(archive_t *a)
{
    mfs_t *m = a->priv;
    if (m) free(m->dump);
    free(m);
}

bool arc_mfs_probe(const src_t *file, const char *name)
{
    (void)name;
    uint8_t b[512];
    if (file->size < 512 * 64 || !src_read_full(file, 0, b, 512)) return false;
    uint32_t mg = be16(b);
    return mg == 0x1492 || mg == 0x9214;
}

archive_t *arc_mfs_open(const src_t *file, const char *name)
{
    (void)name;
    if (!arc_mfs_probe(file, name)) return NULL;
    crc_init();
    mfs_t *m = calloc(1, sizeof(*m));
    archive_t *a = m ? archive_alloc("TiVo MFS") : NULL;
    if (!a) {
        free(m);
        return NULL;
    }

    a->priv = m;
    a->read = mfs_read;
    a->expand = mfs_expand;
    a->destroy = mfs_destroy;
    a->base = *file;
    a->src = a->base;
    a->tree.n[0].a = 1;                                  /* the root directory is fsid 1 */
    if (!read_map(a, m) || !load_volumes(a, m)) {
        memset(&a->base, 0, sizeof(a->base));
        memset(&a->src, 0, sizeof(a->src));
        archive_close(a);
        return NULL;
    }
    return a;
}
