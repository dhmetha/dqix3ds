/* Address -> C function tables, written by the recompiler (build/gen/table.c), and the version
 * of the game they were made from (build/gen/version.c). */
#pragma once

#include "recomp.h"

/* The version of the game this program was built from: [versions] and [addresses] of
 * config/game.toml. */
typedef struct GameVersion {
    const char *code;        /* game code in the ROM header: YDQP, YDQE, YDQJ */
    const char *name;        /* "européenne", "américaine", "japonaise" (UTF-8) */
    const char *sd_folder;   /* the game's folder on the SD card: /3ds/<sd_folder>/ */
    u32 thread_state;        /* NitroSDK's thread state (threads.c) */
    u32 irq_wait_queue;      /* threads waiting for an interrupt */
    u32 cp_save_context;     /* save / reload a thread's divider and square root registers */
    u32 cp_restore_context;
    u32 loader_thread;       /* BackgroundLoaderThreadFunction */
    u32 touch_input;         /* the circle pad (stick.c): the game's stylus state */
    u32 camera_holder;       /* +0x3B0: the camera */
    u32 field_manager;       /* +4: the field manager (ov017) */
    u32 hero_walk, hero_set_state, hero_set_heading;   /* the hero's movement */
} GameVersion;

extern const GameVersion g_version;

typedef void (*GuestFn)(void);

typedef struct GuestFunc {
    u32 addr;
    GuestFn fn;
    u8 thumb;
    u8 unproven;             /* it may not give back r4-r11 and sp as it found them (recomp.py, _Kept) */
    const char *name;
} GuestFunc;

/* A word of an overlay's code: if memory holds it, that overlay is the one loaded. */
typedef struct FingerprintWord {
    u32 addr;
    u32 value;
} FingerprintWord;

typedef struct GuestModule {
    const char *name;        /* main, itcm, dtcm, ov000 ... */
    int overlay_id;          /* -1 for the static modules */
    u32 start, end;          /* address range of the module's code and data */
    const GuestFunc *funcs;  /* sorted by address */
    int func_count;
    const FingerprintWord *fingerprint;
    int fingerprint_count;
    int interpreted;         /* code that cannot be recompiled ahead of time (decrypted at run time) */
} GuestModule;

extern const GuestModule g_modules[];
extern const int g_module_count;

/* The function starting at `addr` in the code currently in memory, or NULL. */
const GuestFunc *dispatch_lookup(u32 addr, const GuestModule **module);
/* The function containing `addr` (for logs), or NULL. */
const GuestFunc *dispatch_containing(u32 addr, const GuestModule **module);
/* "name+0x12 (ov016)" for logs. */
const char *dispatch_describe(u32 addr);
