#ifndef GPUTEST_H
#define GPUTEST_H

/* GPU stress test: nine patterns in turn (flat colours, fog, overdraw, gradients, textures from main memory, texture
 * feedback, depth fighting, a heavy mesh), for as long as it runs. For finding the "dots" (stray pixels) some old
 * consoles' graphics chip draws under load: they show on flat fields and under fog and blending. Looks at nothing; the
 * eyes do. */
void gputest_run(void);
/* Plain RAM test over the free memory (patterns written, flushed, read back): bad words and where. */
void memtest_run(void);
#endif
