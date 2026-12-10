#ifndef MII3DS_H
#define MII3DS_H

#include <stdint.h>

#include "miikit/mii.h"

#define MII3DS_SIZE    0x60    /* Ver3StoreData, as the 3DS and Wii U keep a Mii */
#define MII3DS_QR_SIZE 0x70    /* nonce (8) + encrypted Mii (0x58) + tag (16) */

/* A 3DS / Wii U Mii file (.cfsd / .ffsd: 0x60 bytes, CRC at the end) as the nearest Wii Mii. The 3DS has more
 * parts than the Wii: ones the Wii lacks fall back to the first, so the result is similar, not identical.
 * 0, or -1 if the CRC is wrong. */
int mii_from_ver3(const uint8_t in[MII3DS_SIZE], mii *m);
/* Is this a file name for one? */
int mii3ds_is_name(const char *name);

void mii_to_ver3(const mii *m, uint8_t out[MII3DS_SIZE]);
/* What a 3DS / Wii U Mii QR code holds. */
void mii_qr_payload(const mii *m, uint8_t out[MII3DS_QR_SIZE]);

#endif
