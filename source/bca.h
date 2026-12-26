#ifndef BCA_H
#define BCA_H

/* The mastering record of a Nintendo disc's Burst Cutting Area: the last 16 bytes of a BCA dump (layout as
 * vgindex shows it, https://github.com/superg/vgindex). Plain binary and ASCII, nothing is encrypted.
 *   0-3   anti-piracy check value (0 or 1)
 *   4-7   plant (4 ASCII characters)
 *   8     batch serial
 *   9-10  date, days since 2000-01-01 (big-endian)
 *   11-12 hour, minute
 *   13-15 disc number within the batch (big-endian) */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* dump: 64 bytes (a GameCube / Wii .bca, or what the drive returns) or 188 / 192 bytes (a full BCA). Writes the
 * decoded fields as text into out; false for any other size. */
bool bca_format(const uint8_t *dump, size_t len, char *out, size_t cap);

#endif
