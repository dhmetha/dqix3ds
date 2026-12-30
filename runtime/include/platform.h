/* Between the common runtime and each platform (PC: main_pc.c, 3DS: main_3ds.c). */
#pragma once

#include "runtime.h"
#include "sound.h"

typedef struct {
    const char *rom_path;     /* the user's own dump of the game */
    const char *save_path;    /* raw save memory (.sav), created if missing */
    int language;             /* DS firmware language: 0 ja, 1 en, 2 fr, 3 de, 4 it, 5 es */
    u16 user_name[10];        /* firmware user name (UTF-16), empty for a default one */
    s64 clock;                /* the console's clock at the start (seconds since 1970, local time):
                                 the DS clock then follows the game's own time (arm7.c) */
} BootOptions;

/* boot.c: loads the game like the DS cartridge loader and firmware do, then runs it. Does not
 * return: the platform gets control back through platform_vblank, once per frame. */
_Noreturn void runtime_run(const BootOptions *opt);

/* Buttons in NitroSDK order (bit 0 A, B, Select, Start, Right, Left, Up, Down, R, L, X, bit 11 Y),
 * the pen, as a pixel of the DS bottom screen (256x192), and the direction of the 3DS circle
 * pad, one of 256 (stick.c; -1 at rest). */
void input_set(u32 buttons, bool touching, int x, int y, int stick);
/* stick.c: the circle pad's direction for input_set, from where it points (right and down
 * positive), kept at `previous` near a boundary. */
int stick_direction(float right, float down, int previous);
void stick_set(int dir);

/* 3DS, link with the PC over Wi-Fi (net_3ds.c). net_init starts the network and listens for
 * the PC; live_frame, once per frame, keeps the live copy of the session going; live_flush
 * sends what is still waiting (up to max_frames frames) and says whether all of it went;
 * reports_send sends the session folders not sent yet in `diag_dir`, and `current`, while
 * `refresh` redraws the screens, and says whether the PC got them. */
void net_init(void);
void net_exit(void);
const char *net_status(int *color);   /* one line for the screen; color: 0 grey, 1 green, 2 red */
void live_frame(void);
bool live_flush(int max_frames);
bool reports_send(const char *diag_dir, const char *current, void (*refresh)(void));
/* Remote control by the PC over the live link (net_3ds.c): pilot_input adds the keys the PC
 * sent for this frame (true if it did); pilot_take_action gives what the PC asked for. */
enum { PILOT_NONE, PILOT_CAPTURE, PILOT_VIEW, PILOT_RESTART, PILOT_QUIT };
bool pilot_input(u32 *buttons, bool *touch, int *tx, int *ty, int *stick);
int pilot_take_action(void);
/* The 2D thread (gpu2d.c, New 3DS) draws a frame for the screens: platform_pictures_begin before
 * its first line, platform_lines as its lines are drawn (the pictures are enlarged as they come),
 * platform_pictures once it is drawn. Its pictures go to the screens' back buffers from that
 * thread or the scaler's; the VBlank then only adds the text. */
void platform_pictures_begin(int top_engine);
void platform_lines(int done);
void platform_pictures(int top_engine);
void platform_pictures_second(int top_engine);   /* 3DS: after a halfway picture, the frame's own */
/* 3DS: how evenly the pictures reached the screens over the session (the "1 % low"), for the
 * report. */
void platform_smoothness(char *out, size_t size);
/* 3DS: how long the game may still wait in this frame (ns) without delaying the next one; 0 when
 * it is late. */
long long platform_frame_slack_ns(void);

/* 3DS, the sound's output (audio_3ds.c): audio_start once the log is open, audio_stop before leaving. */
void audio_start(void);
void audio_stop(void);
void platform_sound_describe(char *out, size_t size);   /* for the report */

/* The interpreter self-test runs at frame 30 when this is set (selftest.c). */
extern bool g_selftest_interp;

/* ---- provided by each platform ---- */

/* Once per DS frame, at the start of VBlank, on the game's own stack: read the controls, keep
 * to real time, show the state. */
void platform_vblank(void);
/* The sound (sound.h), from the game's thread: a frame to play, as soon as it is known. platform_sound_sync
 * returns once those handed over are mixed and the channels of `stopped` silent: the game may then reuse the
 * memory of their samples. */
void platform_sound(const SoundFrame *f);
void platform_sound_sync(u16 stopped);
/* A log message of a level the user asked to see (log.c also writes every message to the log
 * file). */
void platform_log(int level, const char *cat, const char *msg);
/* Ends the program (after a fatal error when code != 0: shows it first). */
_Noreturn void platform_exit(int code);
