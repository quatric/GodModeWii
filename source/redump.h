#ifndef REDUMP_H
#define REDUMP_H
#include <stdbool.h>
#include <gctypes.h>

/* Verify a finished dump against Redump's database (redump.info): asks first, downloads the datfile of the disc's
 * system (Wii, GameCube or DVD-Video) with the app's HTTPS code, keeps the zip in <root>GodModeWii/redump/ (the next
 * check needs no network), reads it as the Logiqx XML it is, and looks for a game whose disc image has this size and
 * SHA-1. Says what it found. Nothing happens for a kind of disc Redump has no datfile of here. */
void redump_verify_offer(const char *kind, u64 size, const char *sha1, const char *root);
#endif
