#ifndef USBDVD_H
#define USBDVD_H
#include <stdbool.h>

int  usbdvd_cios(void);             /* the cIOS tried first (Hermes 222-224, then d2x 245-251); 0: none */
bool usbdvd_find(char id[7]);       /* a Wii disc in a USB DVD drive: its game ID */
bool usbdvd_prepare(void);          /* on the way out: a cIOS whose DIP reads the USB DVD */
#endif
