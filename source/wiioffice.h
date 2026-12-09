#ifndef WIIOFFICE_H
#define WIIOFFICE_H

#include <stdbool.h>

/* Word, Excel and PowerPoint documents (and their templates and macro variants) are not something GodModeWii
 * opens: that is WiiOffice's job. */
bool wiioffice_is_name(const char *name);

/* Says that WiiOffice is needed to open the document, and offers to download it from its latest GitHub
 * release into sd:/apps/WiiOffice (where the Homebrew Channel finds it). */
void wiioffice_offer(const char *name);

#endif
