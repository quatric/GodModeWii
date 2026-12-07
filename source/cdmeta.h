/*
 * Names for audio CDs: the album, artist and track titles from MusicBrainz (looked up by the disc ID, or by a fuzzy
 * TOC search when the exact ID isn't there), from the disc's CD-TEXT, and from a cache file per disc so a disc is
 * only looked up once. MusicBrainz names come first; CD-TEXT fills what they leave empty. Plain C: the app supplies
 * the HTTPS GET.
 */
#ifndef CDMETA_H
#define CDMETA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CDM_TRACKS 99
#define CDM_ID_LEN 29                                   /* 28 characters and the NUL */

typedef struct cdm_names {
    char album[128], artist[128];
    char title[CDM_TRACKS][128];                        /* by track number - 1, UTF-8 */
    char performer[CDM_TRACKS][96];                     /* only where it differs from the album's artist */
    char source[16];                                    /* "MusicBrainz", "CD-TEXT" or "" */
    char release[40];                                   /* the MusicBrainz release ID */
} cdm_names;

/* The audio session of a disc: tracks first..last, each starting at lba[i] (i = track - first), and the lead-out
 * (the end of the last audio track). data[i] marks a data track among them (a Mixed Mode CD's first). */
typedef struct {
    int first, last;
    uint32_t lba[CDM_TRACKS], leadout;
    uint8_t data[CDM_TRACKS];
} cdm_toc;

/* Parses a READ TOC (format 0) reply into the audio session. False if the disc has no audio track. */
bool cdm_toc_parse(const uint8_t *r, uint32_t len, cdm_toc *toc);

/* The MusicBrainz disc ID (https://musicbrainz.org/doc/Disc_ID_Calculation). */
void cdm_discid(const cdm_toc *toc, char out[CDM_ID_LEN]);

/* Adds the CD-TEXT in a READ TOC format 5 reply (album, artist, titles, performers; block 0) to what `n` is
 * missing. True if it had any. */
bool cdm_cdtext(const uint8_t *r, uint32_t len, cdm_names *n);

/* The cache file "<dir>/<discid>.txt". */
bool cdm_cache_load(const char *dir, const char *discid, cdm_names *n);
void cdm_cache_save(const char *dir, const char *discid, const cdm_names *n);

/* An HTTPS GET: 0 and a malloc'd, NUL-terminated body for a 200 reply, else nonzero. */
typedef int (*cdm_get_fn)(const char *url, char **body);

/* Asks MusicBrainz. 1 found (n is filled, source "MusicBrainz"), 0 not there, -1 no answer (network). Waits a
 * second between requests, as MusicBrainz asks. */
int cdm_lookup(cdm_get_fn get, const cdm_toc *toc, cdm_names *n);

/* Fills what `n` is missing from `more`. */
void cdm_merge(cdm_names *n, const cdm_names *more);

/* A file name for a track: "NN Title.wav", or "Track NN.wav" with no title. ASCII only, nothing a FAT volume
 * refuses, at most `cap` - 1 bytes. */
void cdm_track_file(char *out, size_t cap, int track, const char *title);

/* "Artist - Album", "Album" or "". */
void cdm_label(char *out, size_t cap, const cdm_names *n);

#endif
