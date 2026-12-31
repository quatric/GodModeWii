/* Sound output to Bluetooth headphones and speakers (A2DP source), sharing the Wii's Bluetooth with WPAD. */
#ifndef GMW_BTAUDIO_H
#define GMW_BTAUDIO_H

#include <gctypes.h>

typedef struct {
    u8 addr[6];
    u8 psrm;
    u16 clock;
    u32 cls; /* class of device */
    char name[48];
} btaudio_dev_t;

typedef enum { BTA_IDLE, BTA_SCANNING, BTA_CONNECTING, BTA_PLAYING } btaudio_state_t;

/* All three start work in the background; poll btaudio_state() and btaudio_status(). */
bool btaudio_scan(void);
bool btaudio_connect(const btaudio_dev_t *dev);
void btaudio_disconnect(void);

btaudio_state_t btaudio_state(void);
const char *btaudio_status(void); /* what is happening, or why it stopped */
int btaudio_results(btaudio_dev_t *out, int max);
bool btaudio_saved(btaudio_dev_t *out); /* the last speaker that was paired */
void btaudio_forget(void);

bool btaudio_tv_muted(void);
void btaudio_mute_tv(bool mute);

void btaudio_menu(void); /* HOME > Settings > Bluetooth audio */

#endif
