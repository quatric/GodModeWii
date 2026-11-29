#ifndef GPUTEST_H
#define GPUTEST_H

/* GPU stress test: full-screen flat colours, a fogged and blended stack of rotating quads, heavy overdraw and smooth
 * gradients, in turn, for as long as it runs. For finding the "dots" (stray pixels) some old consoles' graphics chip
 * draws under load: they show on flat fields and under fog and blending. Looks at nothing; the eyes do. */
void gputest_run(void);
#endif
