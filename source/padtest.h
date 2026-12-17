#ifndef PADTEST_H
#define PADTEST_H

/* Controller test: every controller libwiiinput sees (Wii Remotes with a Nunchuk or Classic Controller, GameCube pads
 * and the Wii U adapter, Wii U Pro Controllers, USB pads, DualShock 3) with its buttons lit while held, its sticks,
 * analog triggers, battery and pointer. The panel follows whichever controller was used last. Hold HOME for 2 seconds
 * to leave. */
void padtest_run(void);

#endif
