#ifndef USBDVD_H
#define USBDVD_H
#include <stdbool.h>

int  usbdvd_cios(void);             /* 222 / 223 / 224, the first Hermes cIOS installed; 0: none */
bool usbdvd_find(char id[7]);       /* a Wii disc in a USB DVD drive: its game ID */
bool usbdvd_prepare(void);          /* on the way out: cIOS + ehcmodule + dip_plugin, DIP reading the USB DVD */
#endif
