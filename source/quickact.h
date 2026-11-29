#ifndef QUICKACT_H
#define QUICKACT_H

/* Quick actions: dumps set up once the way the user wants them (from which drive, to which drive, 0x55 or stop on an
 * unreadable sector, CSS), then run from one menu with no questions. Kept in sd:/apps/GodModeWii/quick_actions.txt. */
void quick_actions_run(void);
#endif
