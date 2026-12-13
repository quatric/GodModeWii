/* WIIUPDATE_Get that tries again when the connection drops: a flaky link loses a transfer now and then.
 * Up to three tries, none after B was held. It starts the download over; it does not resume it. */
#ifndef NETGET_H
#define NETGET_H

#include "wiiupdate.h"
#include "ui.h"
#include "input.h"

static inline int net_get_retry(const char *url, const char *accept, char **data, size_t *len, size_t max,
                                int (*prog)(void *, long long, long long), void *ctx)
{
    int r = -1;
    for (int t = 0; t < 3 && r < 0; t++) {
        if (t) {
            ui_splash("The connection dropped. Trying again...");
            WIIUPDATE_Wait(2000);
        }
        if (data) *data = NULL;
        r = WIIUPDATE_Get(url, accept, NULL, data, len, max, prog, ctx);
        if (r < 0 && input_cancel_held()) break;
    }
    return r;
}

#endif
