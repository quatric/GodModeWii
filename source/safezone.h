#ifndef SAFEZONE_H
#define SAFEZONE_H

/* Safe zone test: full-screen patterns that show where the corners and edges of the picture land on the TV (overscan),
 * and how much of it is inside the usual action-safe (90%) and title-safe (80%) areas. */
void safezone_run(void);

#endif
