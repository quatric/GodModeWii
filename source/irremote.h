#ifndef IRREMOTE_H
#define IRREMOTE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t bit;
    const char *name;
} pad_btn;

/* A controller's own button names and bits (kind: input_device_kind; ext: a Wii Remote extension, by its name),
 * matching input_device.raw or .raw_ext; NULL when there is no table for it. */
const pad_btn *pad_buttons_of(int kind, bool ext, const char *ext_name, size_t *n);

/* The IR remote: TV / AV codes sent with any controller's buttons, through
 * presets kept on the SD card. quick: straight to the last preset in use. */
void irremote_run(bool quick);

/* True while 1 (Y on the GamePad, Classic and GameCube pads) is held: the
 * start-up shortcut to the remote. */
bool irremote_shortcut_held(void);

#endif
