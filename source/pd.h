#ifndef PD_H
#define PD_H

#include <stdint.h>
#include <stddef.h>

/* pd.dat: the Japanese Wii's personal data (title/data/... in NAND), read like WiiLink24's
 * set-personal-data does. 0x4000 bytes of AES-256-CBC, keyed by the console's device ID. */
#define PD_FILE_LENGTH 0x4000

/* AES-256 CBC decrypt in place (len a multiple of 16). */
void pd_aes256_cbc_decrypt(const uint8_t key[32], const uint8_t iv[16], uint8_t *buf, size_t len);

/* Builds the key and IV for a device ID (the Wii's ES_GetDeviceID). */
void pd_keys(uint32_t device_id, uint8_t key[32], uint8_t iv[16]);

/* Decrypts a 0x4000 byte pd.dat in place with that device ID's key. 1 if it now starts with
 * "PDFF" 02 (the key was right), 0 if not (the buffer is then garbage). */
int pd_decrypt(uint8_t *buf, uint32_t device_id);

#endif
