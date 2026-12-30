/* Internal interfaces of the runtime (not seen by the generated code). */
#pragma once

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#include "recomp.h"

/* ---- log.c ---- */
enum { LOG_ERROR, LOG_WARN, LOG_INFO, LOG_DEBUG, LOG_TRACE };
extern int g_log_level;
void log_open(const char *path);
const char *log_level_name(int level);
void log_flush(void);        /* now (end of the run, captures) */
void log_flush_soon(void);   /* soon, without waiting for the card */
void log_msg(int level, const char *cat, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
_Noreturn void fatal(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define LOGE(cat, ...) log_msg(LOG_ERROR, cat, __VA_ARGS__)
#define LOGW(cat, ...) log_msg(LOG_WARN, cat, __VA_ARGS__)
#define LOGI(cat, ...) log_msg(LOG_INFO, cat, __VA_ARGS__)
#define LOGD(cat, ...) do { if (g_log_level >= LOG_DEBUG) log_msg(LOG_DEBUG, cat, __VA_ARGS__); } while (0)
#define LOGT(cat, ...) do { if (g_log_level >= LOG_TRACE) log_msg(LOG_TRACE, cat, __VA_ARGS__); } while (0)

/* ---- cpu.c ---- */
#define MODE_USR 0x10
#define MODE_FIQ 0x11
#define MODE_IRQ 0x12
#define MODE_SVC 0x13
#define MODE_ABT 0x17
#define MODE_UND 0x1B
#define MODE_SYS 0x1F
#define CPSR_I 0x80
#define CPSR_F 0x40
#define CPSR_T 0x20

void cpu_reset(void);
u32 cpu_get_cpsr(void);
void cpu_set_cpsr(u32 value);
/* Calls a guest function as the game would: registers set by the caller, lr = a return
 * address the runtime recognizes. */
void cpu_call(u32 addr, u32 r0, u32 r1, u32 r2, u32 r3);
/* Interrupts: enters the game's IRQ handler if one is pending and enabled. */
void cpu_check_irq(void);

/* ---- mem.c ---- */
#define MAIN_RAM_SIZE (4u << 20)
extern u8 *g_main_ram;
extern u8 g_itcm[0x8000];
#define DTCM_SIZE 0x4000u
extern u8 *g_dtcm;
void mem_window_init(void);   /* 3DS: before anything that touches the game's memory or CORE */
extern u8 g_shared_wram[0x8000];
extern u8 g_palette[0x4000];  /* 2 KiB used, the rest pads the page */
extern u8 g_oam[0x4000];
extern u8 g_vram[0xA4000];   /* banks A-I, 656 KiB */
extern u32 g_dtcm_base, g_dtcm_size, g_itcm_size;

void mem_init(void);
void mem_map_tcm(void);
void mem_map_vram(void);
void mem_map_wram(void);
/* Host pointer for a DS address in plain memory (RAM, TCM, VRAM...), or NULL. */
u8 *mem_ptr(u32 addr);
void mem_copy_in(u32 addr, const void *src, u32 size);
void mem_set_cp15_tcm(u32 control, u32 dtcm_reg, u32 itcm_reg);
extern u8 g_vramcnt[9];
extern u8 g_wramcnt;

/* ---- io.c ---- */
#define IRQ_VBLANK (1u << 0)
#define IRQ_HBLANK (1u << 1)
#define IRQ_VCOUNT (1u << 2)
#define IRQ_TIMER0 (1u << 3)
#define IRQ_DMA0 (1u << 8)
#define IRQ_KEYPAD (1u << 12)
#define IRQ_IPC_SYNC (1u << 16)
#define IRQ_IPC_SEND_EMPTY (1u << 17)
#define IRQ_IPC_RECV (1u << 18)
#define IRQ_CARD_DONE (1u << 19)
#define IRQ_CARD_IREQ (1u << 20)
#define IRQ_GXFIFO (1u << 21)

void io_init(void);
u32 io_read32(u32 addr);
u32 io_read16(u32 addr);
u32 io_read8(u32 addr);
void io_write32(u32 addr, u32 value);
void io_write16(u32 addr, u32 value);
void io_write8(u32 addr, u32 value);
void io_raise_irq(u32 bits);
void io_set_keys(u16 keyinput);
bool io_irq_pending(void);       /* IME && (IE & IF) */
bool io_irq_waiting(void);       /* IE & IF, whatever IME says: ends a halt */
u32 io_reg16(u32 off);           /* stored value of a register (offset from 0x04000000) */
const u16 *io_regs16(u32 off);   /* where the registers from that offset are stored */
void io_math_save(u32 params[6], u16 *divcnt_mode, u16 *sqrtcnt_mode);   /* divider, square root */
void io_math_restore(const u32 params[6], u16 divcnt, u16 sqrtcnt);

/* ---- gpu2d.c ---- */
/* Pictures of the two 2D engines (A, B), 256x192, DS colours (15 bits, red in the low bits). */
extern u16 g_screen[2][192 * 256];
/* Where engine A's picture is the 3D as it is (no 2D over it, no effect on it): 1. By line: 0 none
 * of the line, 1 some, 2 all of it. Kept with g_hires3d: there the screens get the 3D drawn at
 * their size (main_3ds.c). */
extern u8 g_pure3d[192 * 256], g_pure3d_line[192];
/* With g_wide3d, by line of engine A: how its first and last pixels show the 3D, for the sides of a
 * wide top screen. Bits 0-1 the first, 2-3 the last: 0 not the 3D, 1 as it is, 2 with the
 * brightness effect of bits 8-9 (1 up, 2 down) and 10-14 (factor /16). Bits 16-17 and 18-22: the
 * master brightness of the line, the same way. */
extern u32 g_side3d[192];
void gpu2d_init(void);                   /* the drawing thread, on the New 3DS */
void gpu2d_line(int line);               /* HBlank of a visible line: drawn now or by the thread */
void gpu2d_vblank(void);                 /* VBlank: copies what the frame is drawn from (New 3DS) */
void gpu2d_after_present(void);          /* the screens are updated: the thread draws the next frame */
bool gpu2d_shown_drawn(void);            /* the frame the screens get at this VBlank was drawn */
bool gpu2d_shown_new_3d(void);           /* ... and shows a 3D picture not shown before */
bool gpu2d_drawing_new_3d(void);
u64 gpu2d_busy_drops(void);              /* frames not drawn because the 2D thread was busy */
u64 gpu2d_sync_skips(void);              /* frames not drawn: no new 3D picture in them */
bool gpu2d_may_skip(void);               /* the next frame may go undrawn */
void gpu2d_copy_stats(double *ms, double *kib);   /* the copy at each VBlank: time, size */
bool gpu2d_async(void);                  /* lines drawn by the thread */
u64 gpu2d_handed_at(void);               /* when the thread last got a frame (host_ticks) */
bool gpu2d_skip_helps(void);             /* not drawing a frame would let the game catch up */
u64 gpu2d_lines_ticks(void);             /* spent on the lines only, since the last call */
u64 gpu2d_take_worker_ticks(void);       /* the thread's drawing time since the last call */
void platform_note_exceptions(void);   /* debug build, 3DS: for the calling thread */
extern volatile int g_sound_grab;      /* debug build: so many seconds of the sound go to the PC ("son n") */
extern volatile int g_burst;           /* debug build: so many of the next shown pictures go to the PC ("rafale n") */
extern int g_tune[8];                   /* debug build: settings changed live by the PC ("reglage n v") */
extern bool g_gpu2d_skip;                /* frame not drawn (frame skipping, set by the platform) */
extern u32 g_speed;                      /* DS frames per refresh of the screens (set by the platform; 1: x1) */
/* x2 or faster: the 3D lists come faster than the screens refresh, only those a picture shows are drawn (render3d.c) */
static inline bool fast_forward(void) { return g_speed >= 2; }
void gpu2d_affine_written(u32 off);      /* the game wrote a BG reference point */
int gpu2d_top_engine(void);              /* engine shown on the top screen (POWCNT1 bit 15) */
void gpu2d_describe(void);               /* state of both engines, in the log */

/* ---- gpu3d.c ---- */
/* The geometry engine receives the game's 3D commands. For now it only decodes and counts
 * them (nothing is drawn yet); the counts go to the session report. */
void gpu3d_init(void);
void gpu3d_fifo_write(u32 word);         /* GXFIFO (0x04000400): packed commands and their parameters */
void gpu3d_fifo_write_words(const u32 *words, u32 n);   /* n of them in a row */
void gpu3d_port_write(u32 off, u32 word); /* a command port (0x04000440-0x040005FF) */
void gpu3d_vblank(void);                 /* once per frame, at VBlank: takes the swapped frame */
void gpu3d_frame(void);                  /* at line 215: hands it to the renderer */
u32 gpu3d_read(u32 off);                 /* results the game reads back (0x04000620-0x040006A3) */
u32 gpu3d_gxstat(void);                  /* GXSTAT (0x04000600) */
void gpu3d_gxstat_write(u32 value);      /* bit 15: clears the matrix stack error */
u32 gpu3d_ram_count(void);               /* RAM_COUNT (0x04000604): polygons and vertices of the frame */
void gpu3d_vram_changed(void);           /* VRAMCNT changed: textures may have changed */
/* VRAMCNT of bank `bank` (0-6: A-G) is about to change: a 3D list not drawn yet keeps a copy of
 * the texture or palette slots it has in that bank, before the game writes new ones there. */
void render3d_vram_changing(int bank);
u16 gpu3d_clear_color(void);             /* colour of the empty 3D picture, bit 15 = opaque */
void gpu3d_describe(char *out, size_t size);   /* commands seen, by name, for the report */

/* ---- png.c ---- */
bool png_write_screens(const char *path);   /* both screens, top over bottom */

/* ---- diag.c ----
 * Diagnostics for the developers, the same on PC and on the console. Each run is a "session",
 * in its own folder (diag/<date>_<time>/ next to the save):
 *   rapport.txt  what the game used that is missing or partial, speed per scene, captures;
 *                rewritten every 10 seconds, so a crash leaves a recent one
 *   vitesse.csv  speed, second by second
 *   touches.txt  every change of the buttons and of the stylus, by frame (DQIX_KEYS format)
 *   session.txt  clock, language and name at the start, to replay the session on PC
 *   sauvegarde_debut.sav  the save as it was at the start
 *   capture_NN_<frame>.png/.bin  screens, and VRAM, palettes, OAM and registers
 * With the start save, the clock and touches.txt, the PC replays the session frame for frame
 * (the run only depends on them); fingerprints of main RAM in the report check that it does. */
enum {
    DIAG_3D_WORDS,        /* words sent to the geometry engine */
    DIAG_3D_DMA,          /* geometry FIFO DMA transfers */
    DIAG_3D_SWAP,         /* 3D frames finished by the game (SWAP_BUFFERS) */
    DIAG_3D_POLY,         /* polygons sent */
    DIAG_3D_TEST,         /* box, position or vector tests (results the game reads back) */
    DIAG_3D_READ,         /* reads of 3D results (matrices, tests) */
    DIAG_3D_SHOWN,        /* lines where the 3D layer (BG0) is on screen */
    DIAG_3D_WIREFRAME,    /* wireframe polygons (alpha 0), not drawn */
    DIAG_3D_CLEAR_BITMAP, /* rear plane from a bitmap (DISP3DCNT bit 14), not drawn */
    DIAG_3D_LIST_FULL,    /* polygons beyond the polygon memory, dropped */
    DIAG_3D_ANTIALIAS,    /* anti-aliasing asked (DISP3DCNT bit 4), not done */
    DIAG_CAPTURE,         /* display capture (DISPCAPCNT) */
    DIAG_MOSAIC,          /* mosaic on a displayed layer */
    DIAG_MAIN_MEM_DISPLAY,/* display from main memory */
    DIAG_SND_LIST,        /* lists of sound commands */
    DIAG_COUNT
};
/* Named things, counted by key: functions interpreted, unknown registers... */
extern u64 g_frame;
enum { DN_INTERP, DN_IO_READ, DN_IO_WRITE, DN_UNMAPPED, DN_ARM7, DN_SND_CMD, DN_CARD, DN_COUNT };

typedef struct {
    u64 count;
    u32 frames;              /* frames where it happened */
    u32 first, last;         /* first and last of them */
    u32 scene;               /* scene of the first one */
    u32 seen_frame;
} DiagCounter;
extern DiagCounter g_diag[DIAG_COUNT];
void diag_new_frame_slow(DiagCounter *c);
static inline void diag_add(int id, u32 n) {
    DiagCounter *c = &g_diag[id];
    c->count += n;
    if (UNLIKELY(c->seen_frame != (u32)g_frame + 1)) diag_new_frame_slow(c);
}
static inline void diag_hit(int id) { diag_add(id, 1); }
void diag_named(int kind, u32 key, u64 ticks);   /* ticks: host time spent, if it matters */
void diag_3d_frame(u32 polygons, u32 vertices);  /* a 3D frame was finished (SWAP_BUFFERS) */

typedef struct {
    const char *platform;    /* "PC", "New 3DS"... */
    const char *base_dir;    /* the session folder goes in <base_dir>/diag */
    const char *save_path;   /* copied at the start */
    s64 clock;               /* clock at the start: seconds since 1970, local time */
    int language;
    const u16 *user_name;    /* 10 UTF-16 characters */
} DiagStart;
/* Opens the session; returns its folder (for the log), or NULL if it could not. */
const char *diag_open(const DiagStart *start);
void diag_input(u32 buttons, bool touching, int x, int y, int stick);   /* from input_set */
void diag_frame(void);              /* at each VBlank, before the platform's own work */
void diag_prof_reset(void);         /* the profile counters were cleared (profile_report) */
void diag_wait(u64 ticks);          /* host time the platform spent waiting (not working) */
/* Screens and VRAM to files, noted in the report; returns the capture number (0: failed). */
int diag_capture(const char *why);
void diag_close(const char *why);   /* final report (end of the run, or fatal error) */
const char *diag_session_name(void); /* "2026-12-20_14h03m22", or NULL before diag_open */
const char *diag_session_dir(void);  /* its folder, or NULL */
void diag_flush(void);               /* writes out what the session files hold in memory */

/* Live copy of the session folder on the PC (3DS: net_3ds.c; nothing on PC): bytes added at
 * the end of a session file, or a file of the session written whole. */
void live_append(const char *name, const void *data, size_t size);
void live_file(const char *name);
void live_whole(const char *name, const void *data, size_t size);   /* a whole file, from memory */
/* Session files (diag.c, log.c): on the console, the game's thread never waits for the SD card;
 * what it writes is kept in memory and written by a thread of its own. At once on PC. */
void session_write(FILE *f, const void *data, size_t size);
void session_flush(FILE *f);   /* soon on the console, at once on PC */
void session_sync(void);       /* everything waiting, now */
void session_forget(FILE *f);  /* before fclose(f) */
/* The files the session appends to, with the size the game's thread wrote (in memory or on the
 * card): the live copy takes their sizes from here, without touching the card. */
void session_track(FILE *f, const char *name, size_t already);
int session_tracked(int i, const char **name, size_t *size);   /* 0 past the last one */
bool session_is_tracked(const char *name);
bool diag_is_session_name(const char *name);   /* the name of a session folder */

/* Local time <-> seconds since 1970 (no time zone: the DS clock has none). */
s64 diag_days_from_civil(int y, int m, int d);
void diag_civil(s64 seconds, int *y, int *mo, int *d, int *h, int *mi, int *s, int *wday);

/* ---- timing.c ---- */
/* Time counts cycles of the 33.51 MHz system clock. */
#define CYCLES_PER_LINE 2130
#define LINES_PER_FRAME 263
#define CYCLES_PER_FRAME (CYCLES_PER_LINE * LINES_PER_FRAME)
u64 time_now(void);
void time_advance_to(u64 when);
extern u32 g_irq_count;          /* interrupts taken (cpu.c) */
extern u32 g_thread_switches;    /* switches between the game's threads (threads.c) */
extern u32 g_slow_accesses;      /* reads and writes of the game outside its memory: registers (mem.c) */
void time_halt(void);            /* wait for an interrupt (BIOS Halt, CP15 wait) */
extern u64 g_frame;

/* ---- speed measures (cpu.c) ---- */
/* Host clock, from each platform: ticks and ticks per second. */
u64 host_ticks(void);
extern const u64 g_host_tick_hz;
/* Host time spent in parts of the runtime since the last report, and virtual time the game
 * spent halted (waiting for an interrupt). profile_report sums them up every 60 frames into
 * g_prof_summary, for the screen and the log. */
enum { PROF_GPU2D, PROF_GPU3D, PROF_INTERP, PROF_PRESENT, PROF_COUNT };

/* Phases of the runtime for the sampling profiler (g_prof_fn holds the number instead of a
 * function while in them; sampler_3ds.c names them). */
enum { PH_GPU3D = 1, PH_GPU2D, PH_WAIT_2D, PH_VBLANK, PH_WAIT_VBLANK, PH_INTERP, PH_EVENTS, PH_WAIT_GEO,
       PH_GEO_MATRIX, PH_GEO_VERTEX, PH_GEO_POLYGON, PH_GEO_LIGHT, PH_COUNT };
/* What the two threads of the New 3DS's third core are doing, for the sampler (sampler_3ds.c):
 * the 3D's (render3d.c, pica3d.c) goes first, the 2D's (gpu2d.c) runs when it waits. */
enum { C2_IDLE, C2_2D_LINES, C2_2D_PICTURES, C2_3D_POLYGONS, C2_3D_GPU, C2_3D_AFTER,
       C2_2D_OBJS, C2_2D_BGS, C2_2D_COMPOSE, C2_2D_PAINT, C2_2D_FINAL, C2_3D_GEOMETRY, C2_COUNT };
extern volatile u8 g_core2_2d, g_core2_3d;
extern volatile u8 g_core2_geo;   /* the 3D geometry's thread is running commands (gpu3d.c) */
#define PROF_PHASE(id) void (*const prof_saved_)(void) = g_prof_fn; g_prof_fn = (void (*)(void))(uintptr_t)(id)
#define PROF_END() (g_prof_fn = prof_saved_)
extern u64 g_prof_ticks[PROF_COUNT];
/* Host time since the start, never reset, for the jolts (main_3ds.c: a picture that came late
 * is explained by the parts that took long during it). */
enum { HT_CART, HT_WAIT_2D, HT_INTERP, HT_COUNT };
extern u64 g_total_ticks[HT_COUNT];
extern u32 g_cart_misses;   /* pieces of the ROM read from the card */
extern u64 g_halted_cycles;
extern char g_prof_summary[96];

/* ---- arm7.c ---- */
void arm7_redirect_save(const char *path);   /* save writes go there from now on */
void arm7_save_now(void);                    /* writes the save file if the game changed it (before stopping) */

/* ---- cart.c ---- */
bool cart_open(const char *rom_path);
void cart_read(u32 offset, void *dst, u32 size);
u32 cart_size(void);
void cart_describe(char *out, size_t size);   /* for the report */
u32 cart_chip_id(void);

/* ---- dispatch.c / threads.c / bios.c ---- */
void bios_swi(u32 number);

/* interp.c: runs the code at `entry` (bit 0: Thumb) until it returns to lr */
void interp_run(u32 entry);
void threads_init(void);
void threads_after_irq(void);
const char *guest_name(u32 addr);
