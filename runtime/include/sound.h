/* The DS's sound, in three parts that only share what is below:
 * - sound.c, the ARM7's sound driver: it runs the game's commands and sequences, on the game's
 *   thread and in the game's own time, and gives the registers of the 16 channels;
 * - mixer.c, the 16 channels: it turns these registers into samples;
 * - each platform plays them (platform_sound, main_pc.c and audio_3ds.c). */
#pragma once

#include "recomp.h"

/* The driver runs once every 2728 x 64 cycles (5.2 ms), a sound frame. */
#define SOUND_FRAME_CYCLES (2728u * 64u)
/* The DS mixes its channels every 1024 cycles: 32,728 samples a second, 170.5 per sound frame. */
#define SOUND_SAMPLE_CYCLES 1024u
#define SOUND_CHANNELS 16

/* A channel's registers, as the driver writes them. */
typedef struct {
    u32 cnt;     /* SOUNDxCNT without its start bit: volume 0-6, divider 8-9, hold 15, pan 16-22,
                  * duty 24-26, repeat 27-28 (1 loop, 2 once), format 29-30 (PCM8, PCM16, ADPCM, PSG) */
    u32 src;     /* SOUNDxSAD: address of the samples */
    u16 timer;   /* SOUNDxTMR: 65536 minus the length of a sample, in units of 2 cycles */
    u16 loop;    /* SOUNDxPNT: words before the loop */
    u32 len;     /* SOUNDxLEN: words in the loop (or after it: a sound played once is loop + len long) */
} SoundChannel;

/* What the 16 channels play during one sound frame. Complete on its own: the mixer may run later, on
 * another core, as long as the samples are still in the game's memory (platform_sound_sync). */
typedef struct {
    SoundChannel ch[SOUND_CHANNELS];
    u16 on;        /* bit n: channel n was started and not stopped since (a sound played once may be over:
                    * the mixer sees its end by itself) */
    u16 started;   /* bit n: it starts from its first sample at the beginning of this frame */
    u16 streamed;  /* bit n: the game fills its buffer as it is played (SND_START_TIMER) */
} SoundFrame;

/* ---- sound.c ---- */
void sound_command(u32 id, const u32 arg[4]);   /* one SNDCommand of the game, run at once */
/* The driver's clock, in time_now()'s: when the next sound frame is due (~0 until the game starts the
 * driver), and the next alarm the game asked for (~0 for none). */
extern u64 g_sound_next, g_sound_alarm;
void sound_frame(SoundFrame *out);              /* one run of the driver's thread: the frame due at g_sound_next */
void sound_alarms(u64 now);                     /* sends the alarms due (arm7_sound_alarm) */

void arm7_sound_alarm(u32 no, u32 id);          /* (arm7.c) the game hears about an alarm */

/* ---- mixer.c ---- */
/* The n samples (left, right) of a sound frame. It lasts 170.5 of them, and the platform may ask for more or
 * fewer, to keep to its own clock or to a faster game: the notes keep their pitch and last longer or shorter.
 * A streamed channel cannot: it keeps to the game's time, within a millisecond, at another pitch if it must. */
void mixer_frame(const SoundFrame *f, s16 (*out)[2], u32 n);
/* n samples more of the last frame, the next one being late: the notes go on, the streamed channels stay still. */
void mixer_hold(s16 (*out)[2], u32 n);
/* These channels read the game's memory no more. */
void mixer_stop(u16 channels);
/* How many samples to ask for the next frame, when `ahead` wait to be played and the platform wants `lead`:
 * what the frame lasts at the speed asked for (g_speed), and a few more or fewer. MIXER_MAX at most. */
#define MIXER_MAX 184u
u32 mixer_pace(s32 ahead, s32 lead, u32 speed);
