/* Sampling profilers: of the PC build (sampler_win.c) and of the console (sampler_3ds.c). */

#ifndef DQIX_SAMPLER_H
#define DQIX_SAMPLER_H

/* Samples the calling thread until the program exits, then writes them to path. */
void sampler_start(const char *path, const volatile unsigned long long *frame_counter);

/* The console's own (sampler_3ds.c, New 3DS): samples g_prof_fn; the report gets the result. */
#include <stdio.h>
void sampler_console_start(void);
void sampler_report(FILE *f);

#endif
