/* Sampling profilers: of the PC build (sampler_win.c) and of the console (sampler_3ds.c). */

#ifndef DQIX_SAMPLER_H
#define DQIX_SAMPLER_H

/* Samples the calling thread until the program exits, then writes them to path. */
void sampler_start(const char *path, const volatile unsigned long long *frame_counter);

/* The console's own (sampler_3ds.c, New 3DS): samples g_prof_fn; the report gets the result. */
#include <stdio.h>
void sampler_console_start(void);
void sampler_report(FILE *f);
/* The share of the last window's samples in each phase (PH_*; 0: the game's code), in %, since the last call. */
void sampler_window(float *share);
/* The processor's own counters over the game core's work: around each frame's (start, then end), and what they
 * counted per frame since the last call. */
void sampler_counters(int end);
void sampler_counters_line(char *out, size_t size);
/* The three keys sampled most often in frame `seq` of g_frame_seq (main_3ds.c counts the
 * frames), with their share: "name 40 %, ...", empty without samples. */
#include <stdint.h>
extern volatile uint32_t g_frame_seq;
void sampler_frame_top(uint32_t seq, char *out, size_t size);

#endif
