#ifndef CIOS_H
#define CIOS_H
#include <stdbool.h>

/* One-click cIOS and patched IOS installers, over the network, on the usual WAD installer.
 *
 * cios_install(): the latest d2x cIOS (github.com/wiidev/d2x-cios, installer by xperia64 / davebaol), made on
 * the console the way the d2x cIOS installer makes it (its ciosmaps.xml: base IOS 38, 56, 57 and 58 from
 * Nintendo's update server, patched and given the modules) into slots 248 to 251, the set
 * https://wii.hacks.guide/cios installs. The vWii release is used inside the Wii U's vWii.
 *
 * ios_patched_install(): a SysCheck-like scan of the IOS this console needs, then the missing, stubbed or
 * unpatched ones as patched IOS (fakesign, ES_Identify, NAND permissions and version checks patched in the ES
 * module, what ModMii's Sharpii / libWiiSharp do), always the same console type's own and never an older one. */
void cios_install(void);
void ios_patched_install(void);
/* wiilink_install(): a menu of the WiiLink channels (not Wii Room Anywhere), each made like the WiiLink Patcher makes
 * it (Nintendo's channel plus the patcher's patches) and installed. Not affiliated with WiiLink in any way. */
void wiilink_install(void);
/* sysch_restore(): pick system channels (EULA, Region Select, Mii Channel, Wii Shop, Internet Channel, IOS58 ...) to put
 * back from Nintendo's update server, after system-channel-restorer by thepikachugamer. */
void sysch_restore(void);
#endif
