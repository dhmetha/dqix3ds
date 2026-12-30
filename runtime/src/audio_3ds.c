/* The sound on the console: two CSND channels, left and right, play a ring of samples in a loop, and a
 * thread fills it ahead of them (mixer.c) as the game's thread hands over the sound frames (sound.c).
 *
 * CSND rather than the DSP: the DSP wants a program that the homebrew libraries cannot provide (each user
 * would have to extract it from the console first). CSND's own rate is also the DS's: 2048 ticks of a
 * quarter of the system clock a sample, 32,728.5 a second. The same clock gives where the channels are.
 *
 * The frames come in bursts, one display frame's worth at a time, and late when a picture took long. LEAD
 * samples wait when a burst arrives; without the next one in time, the last frame goes on (its notes held
 * a little longer), and after HOLD_FRAMES of it the sound fades out until the game is back. */

#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "platform.h"

#define RING 8192u                 /* samples: a quarter of a second */
#define CSND_PERIOD 2048u
#define TICKS_PER_SAMPLE (4 * CSND_PERIOD)
#define LEAD 655                   /* 20 ms */
#define LEAD_LOW 164               /* 5 ms: time to mix one more frame */
#define HOLD_SAMPLES 170
#define HOLD_FRAMES 30             /* 150 ms */
#define FULL_GAIN 256              /* (a step per sample: 8 ms from silence to full) */

static Thread thread;
static int cores_of_thread;

/* Between the game's thread and this one: the frames, written by the first and read by the second, then
 * what the first asks for (`asked` counts the requests, `done` those carried out). */
#define QUEUE 32u
static SoundFrame queue[QUEUE];
static u32 queue_in, queue_out;
static u16 to_stop;
static bool to_play;
static u32 asked, done;
static LightEvent wake, answered;

/* This thread's own. */
static s16 *ring[2];
static int csnd_channel[2];
static bool playing;
static u64 play_start;             /* svcGetSystemTick at the ring's first sample */
static u64 written;                /* samples put in the ring since */
static int gain;
static u32 held;                   /* frames held since the last one of the game */
static u32 quiet;                  /* samples of silence put in the ring in a row */

/* For the report. */
static struct { u32 frames, holds, mutes, dropped; u64 ticks, worst; } stats;

static s32 ahead(void) { return (s32)(s64)(written - (svcGetSystemTick() - play_start) / TICKS_PER_SAMPLE); }

static void ring_store(u32 at, u32 n) {
    for (int side = 0; side < 2; side++) svcStoreProcessDataCache(CUR_PROCESS_HANDLE, (u32)(ring[side] + at), n * sizeof(s16));
}

/* csndExecCmds never waits here (false): its wait has no end when CSND does not answer, the lid closed. */
static void play(bool on) {
    if (on) {
        memset(ring[0], 0, 2 * RING * sizeof(s16));
        ring_store(0, RING);
        for (int side = 0; side < 2; side++) {
            const u32 samples = osConvertVirtToPhys(ring[side]), volume = CSND_VOL(1.0f, side ? 1.0f : -1.0f);
            CSND_SetChnRegs(SOUND_CHANNEL(csnd_channel[side]) | SOUND_ENABLE | SOUND_FORMAT_16BIT | SOUND_REPEAT | CSND_PERIOD << 16,
                            samples, samples, RING * sizeof(s16), volume, volume);
        }
        csndExecCmds(false);
        play_start = svcGetSystemTick();
        written = LEAD;
        gain = 0;
        held = HOLD_FRAMES;
        quiet = RING;
    } else {
        for (int side = 0; side < 2; side++) CSND_SetPlayState((u32)csnd_channel[side], 0);
        csndExecCmds(false);
    }
    playing = on;
}

#ifdef DQIX_DEBUG
/* The next seconds of sound for the PC ("son n", net_3ds.c): kept here, sent by the game's thread. */
volatile int g_sound_grab;
static s16 (*grabbed)[2];
static u32 grab_size, grab_have;

static void grab(s16 (*pcm)[2], u32 n) {
    if (!__atomic_load_n(&grab_size, __ATOMIC_ACQUIRE) || grab_have >= grab_size) return;
    if (n > grab_size - grab_have) n = grab_size - grab_have;
    memcpy(grabbed + grab_have, pcm, n * sizeof *pcm);
    __atomic_store_n(&grab_have, grab_have + n, __ATOMIC_RELEASE);
}

static void grab_check(void) {
    if (g_sound_grab && !grab_size && (grabbed = malloc((u32)g_sound_grab * 32728u * sizeof *grabbed))) {
        grab_have = 0;
        __atomic_store_n(&grab_size, (u32)g_sound_grab * 32728u, __ATOMIC_RELEASE);
    }
    g_sound_grab = 0;
    if (!grab_size || __atomic_load_n(&grab_have, __ATOMIC_ACQUIRE) < grab_size) return;
    char name[32];
    snprintf(name, sizeof name, "son_%06lu.raw", (unsigned long)g_frame);
    live_whole(name, grabbed, grab_size * sizeof *grabbed);
    __atomic_store_n(&grab_size, 0, __ATOMIC_RELEASE);
    free(grabbed);
}
#endif

/* Samples to the ring, the volume on its way to `want`. */
static void put(s16 (*pcm)[2], u32 n, int want) {
    if (gain == 0 && want == 0) quiet += n;
    else quiet = 0;
    for (u32 i = 0; i < n && (gain != FULL_GAIN || want != FULL_GAIN); i++) {
        gain += (want > gain) - (want < gain);
        pcm[i][0] = (s16)(pcm[i][0] * gain / FULL_GAIN);
        pcm[i][1] = (s16)(pcm[i][1] * gain / FULL_GAIN);
    }
    for (u32 i = 0; i < n; i++) {
        const u32 at = (u32)(written + i) & (RING - 1);
        ring[0][at] = pcm[i][0];
        ring[1][at] = pcm[i][1];
    }
#ifdef DQIX_DEBUG
    grab(pcm, n);
#endif
    const u32 at = (u32)written & (RING - 1), first = n < RING - at ? n : RING - at;
    ring_store(at, first);
    if (first < n) ring_store(0, n - first);
    written += n;
}

static void mix_queue(void) {
    static s16 pcm[MIXER_MAX][2];
    while (queue_out != __atomic_load_n(&queue_in, __ATOMIC_ACQUIRE)) {
        const u64 start = svcGetSystemTick();
        const SoundFrame *f = &queue[queue_out % QUEUE];
        if (playing && ahead() < 0) written = (start - play_start) / TICKS_PER_SAMPLE + LEAD_LOW;   /* (after a silence) */
        const u32 n = mixer_pace(playing ? ahead() : LEAD, LEAD, g_speed);
        mixer_frame(f, pcm, n);
        __atomic_store_n(&queue_out, queue_out + 1, __ATOMIC_RELEASE);
        if (playing && ahead() < (s32)(RING - 2 * MIXER_MAX)) put(pcm, n, FULL_GAIN);
        else stats.dropped++;
        held = 0;
        const u64 ticks = svcGetSystemTick() - start;
        stats.frames++;
        stats.ticks += ticks;
        if (ticks > stats.worst) stats.worst = ticks;
    }
}

/* The game is late: its last frame goes on, then fades out. */
static void hold(void) {
    static s16 pcm[HOLD_SAMPLES][2];
    if (held++ == HOLD_FRAMES) stats.mutes++;
    if (held <= HOLD_FRAMES) stats.holds++;
    if (gain) mixer_hold(pcm, HOLD_SAMPLES);
    else memset(pcm, 0, sizeof pcm);
    put(pcm, HOLD_SAMPLES, held <= HOLD_FRAMES ? FULL_GAIN : 0);
}

static void sound_main(void *arg) {
    (void)arg;
    for (;;) {
        const u32 request = __atomic_load_n(&asked, __ATOMIC_ACQUIRE);
        mix_queue();
        const u16 stop = __atomic_exchange_n(&to_stop, 0, __ATOMIC_ACQ_REL);
        if (stop) mixer_stop(stop);
        if (to_play != playing) play(to_play);
        if (request != done) {
            __atomic_store_n(&done, request, __ATOMIC_RELEASE);
            LightEvent_Signal(&answered);
        }
        if (!playing || quiet >= RING) {
            LightEvent_Wait(&wake);
            continue;
        }
        const s32 spare = ahead() - LEAD_LOW;
        if (spare <= 0) hold();
        else LightEvent_WaitTimeout(&wake, (s64)spare * 30555);   /* (ns a sample) */
    }
}

/* ---- the game's thread ---- */

void platform_sound(const SoundFrame *f) {
    if (!thread) return;
    if (queue_in - __atomic_load_n(&queue_out, __ATOMIC_ACQUIRE) == QUEUE) platform_sound_sync(0);
    queue[queue_in % QUEUE] = *f;
    __atomic_store_n(&queue_in, queue_in + 1, __ATOMIC_RELEASE);
    LightEvent_Signal(&wake);
#ifdef DQIX_DEBUG
    grab_check();
#endif
}

void platform_sound_sync(u16 stopped) {
    if (!thread) return;
    __atomic_fetch_or(&to_stop, stopped, __ATOMIC_ACQ_REL);
    const u32 mine = __atomic_add_fetch(&asked, 1, __ATOMIC_ACQ_REL);
    LightEvent_Signal(&wake);
    while ((s32)(__atomic_load_n(&done, __ATOMIC_ACQUIRE) - mine) < 0) LightEvent_WaitTimeout(&answered, 5000000);
}

static void set_playing(bool on) {
    to_play = on;
    LightEvent_Signal(&wake);
}

/* The HOME menu, the lid closed: the channels would go on with the same quarter of a second. Without
 * waiting for them: the console only goes to sleep once this has returned. */
static void apt_event(APT_HookType what, void *param) {
    (void)param;
    if (what == APTHOOK_ONSUSPEND || what == APTHOOK_ONSLEEP) set_playing(false);
    else if (what == APTHOOK_ONRESTORE || what == APTHOOK_ONWAKEUP) set_playing(true);
}

void audio_start(void) {
    Result rc = csndInit();
    if (R_FAILED(rc)) {
        LOGW("son", "pas de sortie sonore (CSND, code %08lX)", (unsigned long)rc);
        return;
    }
    const u32 free_channels = csndChannels;
    csnd_channel[0] = __builtin_ctz(free_channels | 1u << 31);
    csnd_channel[1] = __builtin_ctz((free_channels & (free_channels - 1)) | 1u << 31);
    ring[0] = linearAlloc(2 * RING * sizeof(s16));
    if (__builtin_popcount(free_channels) < 2 || !ring[0]) {
        LOGW("son", "pas de sortie sonore (canaux %08lX)", (unsigned long)free_channels);
        csndExit();
        return;
    }
    ring[1] = ring[0] + RING;
    LightEvent_Init(&wake, RESET_ONESHOT);
    LightEvent_Init(&answered, RESET_ONESHOT);
    /* Before the 2D and the 3D on the third core (New 3DS), before the game itself on the first: a frame
     * is mixed in a fraction of a millisecond, and has a deadline. */
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    cores_of_thread = 2;
    if (!(thread = threadCreate(sound_main, NULL, 0x2000, prio - 3, 2, true))) {
        cores_of_thread = 0;
        thread = threadCreate(sound_main, NULL, 0x2000, prio - 3, 0, true);
    }
    if (!thread) {
        LOGW("son", "pas de sortie sonore (pas de fil pour le mixage)");
        csndExit();
        return;
    }
    set_playing(true);
    static aptHookCookie cookie;
    aptHook(&cookie, apt_event, NULL);
    LOGI("son", "canaux %d et %d de la console, mixage sur le cœur %d", csnd_channel[0], csnd_channel[1], cores_of_thread);
}

void audio_stop(void) {
    if (!thread) return;
    set_playing(false);
    platform_sound_sync(0);
    csndExit();
}

void platform_sound_describe(char *out, size_t size) {
    const double ms = 1000.0 / SYSCLOCK_ARM11;
    if (!thread) snprintf(out, size, "pas de sortie sonore");
    else
        snprintf(out, size, "%lu trames mixées sur le cœur %d, %.3f ms en moyenne, pire %.2f ms ; %lu trames prolongées faute de "
                 "la suivante, %lu silences, %lu trames non jouées", (unsigned long)stats.frames, cores_of_thread,
                 stats.frames ? (double)stats.ticks * ms / stats.frames : 0.0, (double)stats.worst * ms, (unsigned long)stats.holds,
                 (unsigned long)stats.mutes, (unsigned long)stats.dropped);
}
