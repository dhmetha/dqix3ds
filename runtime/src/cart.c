/* The ROM file, read on demand (the game reads its data through the cartridge registers).
 *
 * The game asks for 512 bytes at a time. On the 3DS each read of the SD card costs a request to
 * the system, far more than the bytes themselves: the ROM is read in pieces of 16 KiB, the last
 * few kept, and the game's 512-byte blocks come out of them.
 *
 * On the 3DS the card gives about 8 MB/s: 64 KiB pieces cost 8 ms each, and the game often reads
 * a few KiB here and there (six places in one frame when it enters a new area). When it reads on
 * from one piece to the next, a thread reads the next two ahead, while the game works on the one
 * it has (a file is mostly read from start to end). */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "runtime.h"
#ifdef __3DS__
#include <3ds.h>
#endif

static FILE *rom;
static u32 rom_size;

#define PIECE (16u << 10)
#define PIECES 48
#define AHEAD 2   /* pieces read ahead of the one the game reads */

typedef struct {
    u32 base;   /* offset in the ROM; ~0 when empty */
    u32 used;   /* when it was last used (a counter) */
    u8 *data;
    bool ahead; /* read ahead, not used yet */
} Piece;

static Piece pieces[PIECES];
static u32 clock_;
static void ahead_start(const char *path);
static u64 file_reads, piece_hits;
u32 g_cart_misses;

bool cart_open(const char *path) {
    rom = fopen(path, "rb");
    if (!rom) return false;
    /* no stdio buffer: a piece is then one read from the card, instead of one read per KiB
     * (10 ms for 64 KiB on the console) */
    setvbuf(rom, NULL, _IONBF, 0);
    fseek(rom, 0, SEEK_END);
    rom_size = (u32)ftell(rom);
    fseek(rom, 0, SEEK_SET);
    for (int i = 0; i < PIECES; i++) {
        pieces[i].base = ~0u;
        pieces[i].data = NULL;
    }
    ahead_start(path);
    return true;
}

u32 cart_size(void) { return rom_size; }

/* The chip ID a retail cartridge of this size answers (command B8, and the copies the firmware
 * leaves at 0x027FF800 and 0x027FFC00): Macronix (C2) and the size, (n + 1) MiB up to 128 MiB,
 * (256 - n) x 256 MiB above. */
u32 cart_chip_id(void) {
    u32 size_code = rom_size <= (128u << 20) ? (rom_size >> 20) - 1 : 0x100 - (rom_size >> 28);
    return 0xC2 | (size_code & 0xFF) << 8;
}

/* ---------------------------------------------------------------------------------------------
 * Reading ahead (3DS). The thread fills one slot at a time, `ahead_slot`, that the game's thread
 * neither reads nor reuses until it is filled. */

#ifdef __3DS__
static FILE *rom_ahead;            /* its own handle of the ROM file */
static LightLock lock;
static LightEvent ask_ev, filled_ev;
static Piece *ahead_slot;          /* being filled (NULL: the thread is free) */
static u32 ahead_base;
static bool ahead_on;
static u64 ahead_reads, ahead_used, ahead_waits;
#define LOCK() LightLock_Lock(&lock)
#define UNLOCK() LightLock_Unlock(&lock)

static void ahead_main(void *arg) {
    (void)arg;
    for (;;) {
        LightEvent_Wait(&ask_ev);
        LOCK();
        Piece *slot = ahead_slot;
        u32 base = ahead_base;
        UNLOCK();
        if (!slot) continue;
        u32 n = rom_size - base < PIECE ? rom_size - base : PIECE;
        bool ok = fseek(rom_ahead, (long)base, SEEK_SET) == 0 && fread(slot->data, 1, n, rom_ahead) == n;
        LOCK();
        if (ok) {
            slot->base = base;
            slot->used = clock_;
            slot->ahead = true;
            ahead_reads++;
        }
        ahead_slot = NULL;
        UNLOCK();
        LightEvent_Signal(&filled_ev);
    }
}
#else
#define LOCK() ((void)0)
#define UNLOCK() ((void)0)
#endif

static void ahead_start(const char *path) {
#ifdef __3DS__
    rom_ahead = fopen(path, "rb");
    if (!rom_ahead) return;
    setvbuf(rom_ahead, NULL, _IONBF, 0);
    LightLock_Init(&lock);
    LightEvent_Init(&ask_ev, RESET_ONESHOT);
    LightEvent_Init(&filled_ev, RESET_ONESHOT);
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    /* above the game's thread on its core: it mostly waits for the card, and hands the piece over
     * as soon as it is read */
    ahead_on = threadCreate(ahead_main, NULL, 0x2000, prio > 0x19 ? prio - 1 : 0x18, -2, true) != NULL;
    if (!ahead_on) {
        fclose(rom_ahead);
        rom_ahead = NULL;
    }
#else
    (void)path;
#endif
}

/* The least recently used slot, other than `keep` and the one being filled (locked). */
static Piece *victim(const Piece *keep) {
    Piece *slot = NULL;
    for (int i = 0; i < PIECES; i++) {
        Piece *p = &pieces[i];
#ifdef __3DS__
        if (p == ahead_slot) continue;
#endif
        if (p == keep) continue;
        if (!slot || p->used < slot->used) slot = p;
    }
    if (!slot->data) {
        slot->data = malloc(PIECE);
        if (!slot->data) fatal("mémoire insuffisante pour lire la ROM");
    }
    return slot;
}

/* After the game took piece `got` (locked): if it reads on, the next pieces ahead. */
static void maybe_ahead(const Piece *got, u32 base) {
#ifdef __3DS__
    static u32 last_base = ~0u;
    static bool streaming;
    if (base != last_base) {   /* into another piece: reading on, or elsewhere */
        streaming = last_base + PIECE == base;
        last_base = base;
    }
    if (!ahead_on || ahead_slot || !streaming) return;
    for (u32 next = base + PIECE; next < rom_size && next <= base + AHEAD * PIECE; next += PIECE) {
        bool have = false;
        for (int i = 0; i < PIECES && !have; i++) have = pieces[i].base == next;
        if (have) continue;
        Piece *slot = victim(got);
        slot->base = ~0u;
        ahead_slot = slot;
        ahead_base = next;
        LightEvent_Signal(&ask_ev);
        return;
    }
#else
    (void)got;
    (void)base;
#endif
}

/* The piece of the ROM that starts at base (a multiple of PIECE, below rom_size). */
static const u8 *piece(u32 base) {
    LOCK();
    for (;;) {
        for (int i = 0; i < PIECES; i++) {
            Piece *p = &pieces[i];
            if (p->base != base) continue;
            p->used = ++clock_;
            piece_hits++;
#ifdef __3DS__
            if (p->ahead) {
                p->ahead = false;
                ahead_used++;
            }
#endif
            maybe_ahead(p, base);
            UNLOCK();
            return p->data;
        }
#ifdef __3DS__
        if (ahead_slot && ahead_base == base) {   /* on its way: wait for it */
            u64 t0 = host_ticks();
            ahead_waits++;
            while (ahead_slot) {
                UNLOCK();
                LightEvent_Wait(&filled_ev);
                LOCK();
            }
            g_total_ticks[HT_CART] += host_ticks() - t0;
            continue;   /* (in a slot now, or the read failed: read it here) */
        }
#endif
        break;
    }
    Piece *slot = victim(NULL);
    slot->base = ~0u;
    UNLOCK();
    u32 n = rom_size - base < PIECE ? rom_size - base : PIECE;
    u64 t0 = host_ticks();
    fseek(rom, (long)base, SEEK_SET);
    if (fread(slot->data, 1, n, rom) != n) fatal("lecture de la ROM impossible à %08X", base);
    g_total_ticks[HT_CART] += host_ticks() - t0;
    LOCK();
    g_cart_misses++;
    file_reads++;
    slot->base = base;
    slot->used = ++clock_;
    slot->ahead = false;
    maybe_ahead(slot, base);
    UNLOCK();
    return slot->data;
}

void cart_read(u32 offset, void *dst, u32 size) {
#ifndef __3DS__
    {   /* DQIX_CART_TRACE=1: each read, to study the game's order */
        static int trace = -1;
        if (trace < 0) trace = getenv("DQIX_CART_TRACE") != NULL;
        if (trace) LOGI("cart", "lecture %08X +%X", offset, size);
    }
#endif
    u8 *out = dst;
    while (size) {
        if (offset >= rom_size) {
            memset(out, 0xFF, size);
            return;
        }
        u32 base = offset & ~(PIECE - 1), at = offset - base;
        u32 n = PIECE - at;
        if (n > size) n = size;
        if (n > rom_size - offset) n = rom_size - offset;
        memcpy(out, piece(base) + at, n);
        out += n;
        offset += n;
        size -= n;
    }
}

void cart_describe(char *out, size_t size) {
    int n = snprintf(out, size, "ROM lue par morceaux de %u Kio : %llu lectures du fichier, %llu fois déjà en mémoire",
                     PIECE >> 10, (unsigned long long)file_reads, (unsigned long long)piece_hits);
#ifdef __3DS__
    if (ahead_on && n > 0 && (size_t)n < size)
        snprintf(out + n, size - n, " ; lus à l'avance : %llu, dont %llu servis (%llu attendus encore en lecture)",
                 (unsigned long long)ahead_reads, (unsigned long long)ahead_used, (unsigned long long)ahead_waits);
#else
    (void)n;
#endif
}
