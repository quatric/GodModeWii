#ifndef READAHEAD_H
#define READAHEAD_H

#include <stdbool.h>
#include <stdint.h>

/* Read-ahead for small sequential reads of a USB drive. The file system reads the FAT 4 KiB at a time, so searching a
 * fairly full drive for free space stalls an upload for seconds; one large read in place of many small ones does not.
 * The method is Wii Turbo FTP 1.1.0's (soapdishbandit). Holds one window; the caller locks. */

#define RA_SECTORS     256 /* 128 KiB of 512-byte sectors, the only size it serves */
#define RA_MAX_REQUEST 8   /* larger reads are file data, already fast */
#define RA_MIN_RUN     4   /* back-to-back small reads before the window is filled */

typedef bool (*ra_fetch)(int drive, uint64_t sector, uint32_t count, void *buf);

typedef struct {
    uint8_t *buf; /* RA_SECTORS * 512 bytes; NULL turns read-ahead off */
    bool valid;
    int drive, next_drive;
    uint64_t first, next;
    unsigned run;
} readahead;

/* True when the whole request was served from the window; otherwise the caller reads it as usual. */
bool ra_read(readahead *ra, int drive, uint64_t sector, uint64_t count, uint64_t drive_sectors, void *buf,
             ra_fetch fetch);
/* Call for every write, before and after it. */
void ra_drop(readahead *ra, int drive, uint64_t sector, uint64_t count);
void ra_reset(readahead *ra);

#endif
