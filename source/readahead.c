#include <stddef.h>
#include <string.h>
#include "readahead.h"

bool ra_read(readahead *ra, int drive, uint64_t sector, uint64_t count, uint64_t drive_sectors, void *buf,
             ra_fetch fetch)
{
    if (!ra->buf || !count || count > RA_MAX_REQUEST) return false;
    ra->run = drive == ra->next_drive && sector == ra->next ? ra->run + 1 : 0;
    ra->next_drive = drive;
    ra->next = sector + count;

    bool inside = ra->valid && drive == ra->drive && sector >= ra->first && sector - ra->first <= RA_SECTORS &&
                  count <= RA_SECTORS - (sector - ra->first);
    if (!inside) {
        if (ra->run < RA_MIN_RUN || sector > drive_sectors || drive_sectors - sector < RA_SECTORS) return false;
        ra->valid = fetch(drive, sector, RA_SECTORS, ra->buf);
        if (!ra->valid) {
            ra->run = 0; /* a bad sector ahead: don't ask for it again on every read */
            return false;
        }
        ra->drive = drive;
        ra->first = sector;
    }
    memcpy(buf, ra->buf + (size_t)(sector - ra->first) * 512u, (size_t)count * 512u);
    return true;
}

void ra_drop(readahead *ra, int drive, uint64_t sector, uint64_t count)
{
    if (ra->valid && drive == ra->drive && sector < ra->first + RA_SECTORS && ra->first < sector + count)
        ra->valid = false;
}

void ra_reset(readahead *ra)
{
    ra->valid = false;
    ra->run = 0;
}
