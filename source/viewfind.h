#ifndef VIEWFIND_H
#define VIEWFIND_H

#include <stdbool.h>
#include <gctypes.h>
#include "vfs.h"

/* Search for the hex and text viewers (#65). */

typedef struct {
    u8 pat[64];
    int len;
    bool any_case;       /* text: case aside; hex bytes: exact */
    bool hex;            /* the pattern was typed as hex bytes */
    char typed[80];      /* what was typed, for "Find next" */
} viewfind_t;

/* Asks what to look for. hex_ok offers hex bytes as well as text. False if cancelled; "next" set when the user
 * picked Find next (with a pattern already in q). */
bool viewfind_ask(viewfind_t *q, bool hex_ok, bool *next);

/* The first match in the file at or after from, wrapping round to the start; false (after saying so) if none. */
bool viewfind_file(vfs_file *f, u64 from, const viewfind_t *q, u64 *at);

/* The same in a buffer already in memory. */
bool viewfind_mem(const u8 *buf, u32 len, u32 from, const viewfind_t *q, u32 *at);

#endif
