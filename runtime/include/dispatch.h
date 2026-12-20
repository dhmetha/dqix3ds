/* Address -> C function tables, written by the recompiler (build/gen/table.c). */
#pragma once

#include "recomp.h"

typedef void (*GuestFn)(void);

typedef struct GuestFunc {
    u32 addr;
    GuestFn fn;
    u8 thumb;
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
