/* Sampling profiler of the PC build (sampler_win.c). */

#ifndef DQIX_SAMPLER_H
#define DQIX_SAMPLER_H

/* Samples the calling thread until the program exits, then writes them to path. */
void sampler_start(const char *path, const volatile unsigned long long *frame_counter);

#endif
