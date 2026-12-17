/*
 * Audio CD names: MusicBrainz, CD-TEXT and a cache file per disc. See cdmeta.h.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "cdmeta.h"
#include "cdmeta_json.h"

#define MB "https://musicbrainz.org/ws/2"

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

static void copy(char *dst, size_t cap, const char *s)
{
    snprintf(dst, cap, "%s", s ? s : "");
}

/* ---------------------------------------------------------------- TOC and disc ID */

bool cdm_toc_parse(const uint8_t *r, uint32_t len, cdm_toc *toc)
{
    memset(toc, 0, sizeof(*toc));
    if (len < 12) return false;
    uint32_t n = ((uint32_t)r[0] << 8 | r[1]) + 2;
    if (n > len) n = len;
    int last_audio = -1, count = 0;
    uint32_t start[CDM_TRACKS + 1];
    uint8_t num[CDM_TRACKS + 1], ctl[CDM_TRACKS + 1];
    for (uint32_t o = 4; o + 8 <= n && count <= CDM_TRACKS; o += 8) {
        const uint8_t *t = r + o;
        num[count] = t[2];
        ctl[count] = t[1] & 0x0F;
        start[count] = be32(t + 4);
        count++;
        if (t[2] == 0xAA) break;
    }
    /* the audio session: from the first track up to the last audio one, which ends where the next entry starts
     * (the lead-out, or a data track: then less the 11400-sector gap of the second session) */
    for (int i = 0; i + 1 < count; i++)
        if (num[i] >= 1 && num[i] <= CDM_TRACKS && !(ctl[i] & 4)) last_audio = i;
    if (last_audio < 0 || num[0] < 1) return false;
    toc->first = num[0];
    toc->last = num[last_audio];
    if (toc->last - toc->first + 1 > CDM_TRACKS || toc->last < toc->first) return false;
    for (int i = 0; i <= last_audio; i++) {
        toc->lba[i] = start[i];
        toc->data[i] = (ctl[i] & 4) != 0;
    }
    toc->leadout = start[last_audio + 1];
    if (num[last_audio + 1] != 0xAA && toc->leadout > 11400) toc->leadout -= 11400; /* an Enhanced CD */
    return true;
}

static void sha1(const void *data, uint32_t len, uint8_t out[20])
{
#define ROL(v, n) (((v) << (n)) | ((v) >> (32 - (n))))
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    const uint8_t *p = data;
    uint8_t tail[128];
    uint32_t rem = len % 64, total = len - rem + (rem < 56 ? 64 : 128);
    uint64_t bits = (uint64_t)len * 8;
    memset(tail, 0, sizeof(tail));
    memcpy(tail, p + len - rem, rem);
    tail[rem] = 0x80;
    for (int i = 0; i < 8; i++)
        tail[(rem < 56 ? 64 : 128) - 1 - i] = (uint8_t)(bits >> (i * 8));
    for (uint32_t off = 0; off < total; off += 64) {
        const uint8_t *b = off + 64 <= len - rem ? p + off : tail + (off - (len - rem));
        uint32_t w[80], a = h[0], bb = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 16; i++)
            w[i] = be32(b + i * 4);
        for (int i = 16; i < 80; i++)
            w[i] = ROL(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20) {
                f = (bb & c) | (~bb & d);
                k = 0x5A827999;
            } else if (i < 40) {
                f = bb ^ c ^ d;
                k = 0x6ED9EBA1;
            } else if (i < 60) {
                f = (bb & c) | (bb & d) | (c & d);
                k = 0x8F1BBCDC;
            } else {
                f = bb ^ c ^ d;
                k = 0xCA62C1D6;
            }
            uint32_t t = ROL(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = ROL(bb, 30);
            bb = a;
            a = t;
        }
        h[0] += a;
        h[1] += bb;
        h[2] += c;
        h[3] += d;
        h[4] += e;
    }
    for (int i = 0; i < 5; i++) {
        out[i * 4] = (uint8_t)(h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)h[i];
    }
#undef ROL
}

void cdm_discid(const cdm_toc *toc, char out[CDM_ID_LEN])
{
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._";
    char buf[4 + 8 + 99 * 8 + 1];
    int n = snprintf(buf, sizeof(buf), "%02X%02X%08X", toc->first, toc->last, (unsigned)(toc->leadout + 150));
    for (int i = 1; i < 100; i++)
        n += snprintf(buf + n, sizeof(buf) - n, "%08X",
                      (unsigned)(i >= toc->first && i <= toc->last ? toc->lba[i - toc->first] + 150 : 0));
    uint8_t h[21];
    sha1(buf, (uint32_t)n, h);
    h[20] = 0;
    int o = 0;
    for (int i = 0; i < 21; i += 3) {
        uint32_t v = (uint32_t)h[i] << 16 | h[i + 1] << 8 | h[i + 2];
        out[o++] = b64[v >> 18 & 63];
        out[o++] = b64[v >> 12 & 63];
        out[o++] = b64[v >> 6 & 63];
        out[o++] = i < 18 ? b64[v & 63] : '-'; /* 20 bytes: the last group has two, and '-' pads it */
    }
    out[28] = 0;
}

/* ---------------------------------------------------------------- CD-TEXT */

static void latin1_to_utf8(char *dst, size_t cap, const char *s)
{
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p && o + 3 < cap; p++) {
        if (*p < 0x80)
            dst[o++] = (char)*p;
        else {
            dst[o++] = (char)(0xC0 | *p >> 6);
            dst[o++] = (char)(0x80 | (*p & 0x3F));
        }
    }
    dst[o] = 0;
}

static void cdtext_store(cdm_names *n, int type, int track, const char *s)
{
    char *dst = NULL;
    size_t cap = 0;
    if (track == 0) {
        if (type == 0x80) {
            dst = n->album;
            cap = sizeof(n->album);
        } else {
            dst = n->artist;
            cap = sizeof(n->artist);
        }
    } else if (track >= 1 && track <= CDM_TRACKS) {
        if (type == 0x80) {
            dst = n->title[track - 1];
            cap = sizeof(n->title[0]);
        } else {
            dst = n->performer[track - 1];
            cap = sizeof(n->performer[0]);
        }
    }
    if (dst && !dst[0] && s[0]) latin1_to_utf8(dst, cap, s);
}

bool cdm_cdtext(const uint8_t *r, uint32_t len, cdm_names *n)
{
    if (len < 4 + 18) return false;
    uint32_t total = ((uint32_t)r[0] << 8 | r[1]) + 2;
    if (total > len) total = len;
    uint32_t packs = (total - 4) / 18;
    cdm_names t;
    memset(&t, 0, sizeof(t));
    bool any = false;
    for (int type = 0x80; type <= 0x81; type++) {
        char acc[160] = "", prev[160] = "";
        int alen = 0, track = -1;
        for (uint32_t p = 0; p < packs; p++) {
            const uint8_t *pk = r + 4 + p * 18;
            if (pk[0] != type || (pk[3] >> 4 & 7) != 0 || (pk[3] & 0x80)) continue; /* block 0, single-byte text */
            if (track < 0) {
                track = pk[1] & 0x7F;
                alen = 0;
            }
            for (int k = 0; k < 12; k++) {
                uint8_t ch = pk[4 + k];
                if (ch == 0) {
                    acc[alen] = 0;
                    if (!strcmp(acc, "\t")) strcpy(acc, prev); /* a lone TAB: the same as the last one */
                    cdtext_store(&t, type, track, acc);
                    if (acc[0]) any = true;
                    strcpy(prev, acc);
                    track++;
                    alen = 0;
                } else if (alen < (int)sizeof(acc) - 1) {
                    acc[alen++] = (char)(ch >= 0x20 || ch == '\t' ? ch : '?');
                }
            }
        }
    }
    if (!any) return false;
    for (int i = 0; i < CDM_TRACKS; i++)
        if (!strcmp(t.performer[i], t.artist)) t.performer[i][0] = 0;
    copy(t.source, sizeof(t.source), "CD-TEXT");
    cdm_merge(n, &t);
    return true;
}

/* ---------------------------------------------------------------- merging, names */

void cdm_merge(cdm_names *n, const cdm_names *more)
{
    if (!n->album[0]) copy(n->album, sizeof(n->album), more->album);
    if (!n->artist[0]) copy(n->artist, sizeof(n->artist), more->artist);
    for (int i = 0; i < CDM_TRACKS; i++) {
        if (!n->title[i][0]) copy(n->title[i], sizeof(n->title[i]), more->title[i]);
        if (!n->performer[i][0] && strcmp(more->performer[i], n->artist))
            copy(n->performer[i], sizeof(n->performer[i]), more->performer[i]);
    }
    if (!n->source[0]) copy(n->source, sizeof(n->source), more->source);
    if (!n->release[0]) copy(n->release, sizeof(n->release), more->release);
}

/* UTF-8 to plain ASCII, for file names: Latin letters lose their accents, quotes and dashes become ASCII ones. */
static void to_ascii(const char *in, char *out, size_t cap)
{
    static const char latin1[] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYPsaaaaaaaceeeeiiiidnooooo/ouuuuypy";
    const unsigned char *p = (const unsigned char *)in;
    size_t o = 0;
    while (*p && o + 1 < cap) {
        uint32_t cp;
        int len;
        if (*p < 0x80) {
            cp = *p;
            len = 1;
        } else if ((*p & 0xE0) == 0xC0 && p[1]) {
            cp = (uint32_t)(p[0] & 0x1F) << 6 | (p[1] & 0x3F);
            len = 2;
        } else if ((*p & 0xF0) == 0xE0 && p[1] && p[2]) {
            cp = (uint32_t)(p[0] & 0x0F) << 12 | (uint32_t)(p[1] & 0x3F) << 6 | (p[2] & 0x3F);
            len = 3;
        } else if ((*p & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) {
            cp = 0x10000;
            len = 4;
        } else {
            cp = '?';
            len = 1;
        }
        p += len;
        if (cp >= 0x20 && cp < 0x7F)
            out[o++] = (char)cp;
        else if (cp >= 0xC0 && cp <= 0xFF)
            out[o++] = latin1[cp - 0xC0];
        else if (cp == 0xA0 || cp == '\t')
            out[o++] = ' ';
        else if (cp == 0x2018 || cp == 0x2019 || cp == 0x201A || cp == 0x2032 || cp == 0xB4)
            out[o++] = '\'';
        else if (cp == 0x201C || cp == 0x201D || cp == 0x201E || cp == 0x2033)
            out[o++] = '"';
        else if (cp >= 0x2010 && cp <= 0x2015)
            out[o++] = '-';
        else if (cp == 0x2026 && o + 3 < cap) {
            out[o++] = '.';
            out[o++] = '.';
            out[o++] = '.';
        } else if (cp >= 0x20)
            out[o++] = '_';
    }
    out[o] = 0;
}

void cdm_track_file(char *out, size_t cap, int track, const char *title)
{
    char t[96];
    to_ascii(title ? title : "", t, sizeof(t));
    char *w = t; /* what FAT refuses: dashes, quotes, or gone */
    for (const char *c = t; *c; c++) {
        if (*c == '?' || *c == '*') continue;
        *w++ = *c == '"' ? '\'' : strchr("\\/:|", *c) ? '-' : strchr("<>", *c) ? '_' : *c;
    }
    *w = 0;
    size_t l = strlen(t);
    while (l && (t[l - 1] == ' ' || t[l - 1] == '.'))
        t[--l] = 0; /* FAT drops trailing dots and spaces */
    char *s = t;
    while (*s == ' ' || *s == '.')
        s++;
    if (*s)
        snprintf(out, cap, "%02d %s.wav", track, s);
    else
        snprintf(out, cap, "Track %02d.wav", track);
}

void cdm_label(char *out, size_t cap, const cdm_names *n)
{
    if (n->artist[0] && n->album[0])
        snprintf(out, cap, "%s - %s", n->artist, n->album);
    else
        snprintf(out, cap, "%s", n->album[0] ? n->album : n->artist);
}

/* ---------------------------------------------------------------- cache */

static void cache_path(char *out, size_t cap, const char *dir, const char *discid)
{
    snprintf(out, cap, "%s/%s.txt", dir, discid);
}

bool cdm_cache_load(const char *dir, const char *discid, cdm_names *n)
{
    char path[256], line[512];
    cache_path(path, sizeof(path), dir, discid);
    FILE *f = fopen(path, "r");
    if (!f) return false;
    memset(n, 0, sizeof(*n));
    while (fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '='), *nl = strpbrk(line, "\r\n");
        int t;
        if (nl) *nl = 0;
        if (!eq) continue;
        *eq++ = 0;
        if (!strcmp(line, "album"))
            copy(n->album, sizeof(n->album), eq);
        else if (!strcmp(line, "artist"))
            copy(n->artist, sizeof(n->artist), eq);
        else if (!strcmp(line, "source"))
            copy(n->source, sizeof(n->source), eq);
        else if (!strcmp(line, "release"))
            copy(n->release, sizeof(n->release), eq);
        else if (sscanf(line, "title.%d", &t) == 1 && t >= 1 && t <= CDM_TRACKS)
            copy(n->title[t - 1], sizeof(n->title[0]), eq);
        else if (sscanf(line, "performer.%d", &t) == 1 && t >= 1 && t <= CDM_TRACKS)
            copy(n->performer[t - 1], sizeof(n->performer[0]), eq);
    }
    fclose(f);
    return n->source[0] != 0;
}

void cdm_cache_save(const char *dir, const char *discid, const cdm_names *n)
{
    char path[256];
    cache_path(path, sizeof(path), dir, discid);
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "source=%s\nrelease=%s\nalbum=%s\nartist=%s\n", n->source, n->release, n->album, n->artist);
    for (int t = 0; t < CDM_TRACKS; t++) {
        if (n->title[t][0]) fprintf(f, "title.%d=%s\n", t + 1, n->title[t]);
        if (n->performer[t][0]) fprintf(f, "performer.%d=%s\n", t + 1, n->performer[t]);
    }
    fclose(f);
}

/* ---------------------------------------------------------------- MusicBrainz */

static void credit(const jnode *ac, char *out, size_t cap)
{
    size_t n = 0;
    out[0] = 0;
    if (!ac || ac->type != J_ARR) return;
    for (const jnode *c = ac->child; c && n + 1 < cap; c = c->next) {
        int w = snprintf(out + n, cap - n, "%s%s", json_str(c, "name"), json_str(c, "joinphrase"));
        if (w < 0) break;
        n += (size_t)w;
    }
}

static void fill(const jnode *release, const jnode *medium, int first, cdm_names *n)
{
    memset(n, 0, sizeof(*n));
    copy(n->album, sizeof(n->album), json_str(release, "title"));
    credit(json_get(release, "artist-credit"), n->artist, sizeof(n->artist));
    copy(n->release, sizeof(n->release), json_str(release, "id"));
    const jnode *tracks = json_get(medium, "tracks");
    int i = 0;
    for (const jnode *t = tracks ? tracks->child : NULL; t; t = t->next, i++) {
        int num = first + (int)json_num(t, "position", i + 1) - 1;
        const char *title = json_str(t, "title");
        if (!title[0]) title = json_str(json_get(t, "recording"), "title");
        if (num < 1 || num > CDM_TRACKS) continue;
        copy(n->title[num - 1], sizeof(n->title[0]), title);
        credit(json_get(t, "artist-credit"), n->performer[num - 1], sizeof(n->performer[0]));
        if (!strcmp(n->performer[num - 1], n->artist)) n->performer[num - 1][0] = 0;
    }
    copy(n->source, sizeof(n->source), "MusicBrainz");
}

/* How far a MusicBrainz disc's TOC is from ours (the sum of the sector differences), or -1 when the track counts
 * differ. */
static long long toc_distance(const jnode *disc, const cdm_toc *toc)
{
    const jnode *offs = json_get(disc, "offsets");
    int ntracks = toc->last - toc->first + 1;
    if (json_len(offs) != ntracks) return -1;
    long long d = (long long)json_num(disc, "sectors", 0) - (toc->leadout + 150);
    if (d < 0) d = -d;
    int i = 0;
    for (const jnode *o = offs->child; o; o = o->next, i++) {
        long long x = (long long)o->num - (toc->lba[i] + 150);
        d += x < 0 ? -x : x;
    }
    return d;
}

/* The medium with our disc ID; failing that (a fuzzy TOC match) the one with the closest TOC; then one with the
 * right track count; then the first. The discs of a set often have the same number of tracks, so the TOC matters. */
static const jnode *pick_medium(const jnode *releases, const char *discid, const cdm_toc *toc, const jnode **rel_out)
{
    const jnode *best = NULL, *best_rel = NULL;
    long long best_dist = -1;
    int ntracks = toc->last - toc->first + 1;
    for (int pass = 0; pass < 4 && !best; pass++) {
        for (const jnode *r = releases ? releases->child : NULL; r && (pass == 1 || !best); r = r->next) {
            const jnode *media = json_get(r, "media");
            for (const jnode *m = media ? media->child : NULL; m && (pass == 1 || !best); m = m->next) {
                const jnode *discs = json_get(m, "discs"), *d;
                if (pass == 0) {
                    for (d = discs ? discs->child : NULL; d; d = d->next)
                        if (!strcmp(json_str(d, "id"), discid)) break;
                    if (!d) continue;
                } else if (pass == 1) {
                    for (d = discs ? discs->child : NULL; d; d = d->next) {
                        long long dist = toc_distance(d, toc);
                        if (dist >= 0 && (best_dist < 0 || dist < best_dist)) {
                            best_dist = dist;
                            best = m;
                            best_rel = r;
                        }
                    }
                    continue;
                } else if (pass == 2 && (int)json_num(m, "track-count", -1) != ntracks) {
                    continue;
                }
                best = m;
                best_rel = r;
            }
        }
    }
    *rel_out = best_rel;
    return best;
}

static time_t last_request;

static int mb_get(cdm_get_fn get, const char *url, char **body)
{
    *body = NULL;
    for (int attempt = 0; attempt < 3; attempt++) {
        if (last_request && time(NULL) - last_request < 2) usleep(1100 * 1000); /* one request a second at most */
        int r = get(url, body);
        last_request = time(NULL);
        if (r == 0 && *body) return 0;
        free(*body);
        *body = NULL;
        if (attempt < 2) usleep(1500 * 1000); /* 503 when it is busy: wait */
    }
    return -1;
}

int cdm_lookup(cdm_get_fn get, const cdm_toc *toc, cdm_names *n)
{
    char discid[CDM_ID_LEN], url[1200];
    cdm_discid(toc, discid);
    int len = snprintf(url, sizeof(url), MB "/discid/%s?fmt=json&inc=artist-credits+recordings&toc=%d+%d+%u", discid,
                       toc->first, toc->last, (unsigned)(toc->leadout + 150));
    for (int i = 0; i <= toc->last - toc->first && i < CDM_TRACKS && len < (int)sizeof(url); i++)
        len += snprintf(url + len, sizeof(url) - len, "+%u", (unsigned)(toc->lba[i] + 150));
    if (len >= (int)sizeof(url)) return -1;

    char *body = NULL, *body2 = NULL;
    jnode *root = NULL, *root2 = NULL;
    int result = -1;
    /* with the TOC in the request, a disc MusicBrainz doesn't know still gets a 200 (no releases, or the fuzzy
     * matches), so a failure here is the network or the service */
    if (mb_get(get, url, &body) != 0) return -1;
    if (!(root = json_parse(body))) goto out;
    const jnode *release = NULL, *medium = pick_medium(json_get(root, "releases"), discid, toc, &release);
    if (!medium || !release) {
        result = 0;
        goto out;
    }
    if (!json_get(medium, "tracks")) { /* fuzzy TOC matches come without track lists */
        int pos = (int)json_num(medium, "position", 1);
        snprintf(url, sizeof(url), MB "/release/%s?fmt=json&inc=artist-credits+recordings", json_str(release, "id"));
        if (mb_get(get, url, &body2) != 0 || !(root2 = json_parse(body2))) goto out;
        const jnode *media = json_get(root2, "media"), *m;
        for (m = media ? media->child : NULL; m; m = m->next)
            if ((int)json_num(m, "position", 0) == pos) break;
        release = root2;
        medium = m ? m : json_at(media, 0);
        if (!medium) goto out;
    }
    fill(release, medium, toc->first, n);
    result = 1;
out:
    json_free(root2);
    json_free(root);
    free(body2);
    free(body);
    return result;
}
