/* The ROM file, read on demand (the game reads its data through the cartridge registers).
 *
 * The game asks for 512 bytes at a time. On the 3DS each read of the SD card costs a request to
 * the system, far more than the bytes themselves: the ROM is read in pieces of 16 KiB, the last
 * 8 MiB of them kept (the game reads the same files again at each battle and each door), and the
 * game's 512-byte blocks come out of them.
 *
 * On the 3DS the card gives about 8 MB/s: 64 KiB pieces cost 8 ms each, and the game often reads
 * a few KiB here and there (six places in one frame when it enters a new area). When it reads on
 * from one piece to the next, a thread reads the next ones ahead, while the game works on the one
 * it has (a file is mostly read from start to end): 64 KiB at once, half the time of four pieces. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "runtime.h"
#ifdef __3DS__
#include <3ds.h>
#endif

#ifdef __3DS__
extern u32 __ctru_heap_size;
#endif
static FILE *rom;
static u32 rom_size;

#define PIECE (16u << 10)
#define PIECES 512
#define PIECES_MIN 48   /* without them, no game; the others only if the memory is there */
#define AHEAD 4         /* pieces read ahead in one go */
#define RUN 3           /* ... once the game went on this many times: most files are shorter, and the card
                         * would be busy with what follows them when the game asks for the next file */
#define ROM_PIECES ((512u << 20) / PIECE)   /* the largest DS cartridge */

typedef struct {
    u32 base;   /* offset in the ROM; ~0 when empty */
    u32 used;   /* when it was last used (a counter) */
    u8 *data;
    bool ahead; /* read ahead, not used yet */
} Piece;

static Piece pieces[PIECES];
static int pieces_max = PIECES;           /* fewer once the memory ran out */
static u16 slot_of[ROM_PIECES];           /* the piece of the ROM -> its slot + 1 (0: not in memory) */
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
#ifdef __3DS__
    if (__ctru_heap_size < (40u << 20)) pieces_max = PIECES_MIN;   /* (Old 3DS) */
#endif
    ahead_start(path);
    return true;
}

u32 cart_size(void) { return rom_size; }

static void slot_set(Piece *slot, u32 base) {   /* (locked) what the slot holds from now on (~0: nothing) */
    if (slot->base != ~0u) slot_of[slot->base / PIECE] = 0;
    slot->base = base;
    if (base != ~0u) slot_of[base / PIECE] = (u16)(slot - pieces + 1);
}
static bool held(u32 base) { return slot_of[base / PIECE] != 0; }

/* The chip ID a retail cartridge of this size answers (command B8, and the copies the firmware
 * leaves at 0x027FF800 and 0x027FFC00): Macronix (C2) and the size, (n + 1) MiB up to 128 MiB,
 * (256 - n) x 256 MiB above. */
u32 cart_chip_id(void) {
    u32 size_code = rom_size <= (128u << 20) ? (rom_size >> 20) - 1 : 0x100 - (rom_size >> 28);
    return 0xC2 | (size_code & 0xFF) << 8;
}

/* ---------------------------------------------------------------------------------------------
 * Reading ahead (3DS). The thread fills its own buffer with the run of pieces asked for, then puts
 * them in slots. */

#ifdef __3DS__
static FILE *rom_ahead;            /* its own handle of the ROM file */
static LightLock lock;
static LightEvent ask_ev, filled_ev;
static u32 ahead_base, ahead_size; /* the run being read (size 0: the thread is free) */
static u8 *ahead_buf;
static bool ahead_on;
static u64 ahead_reads, ahead_used, ahead_waits;
#define LOCK() LightLock_Lock(&lock)
#define UNLOCK() LightLock_Unlock(&lock)

static Piece *victim(void);

static void ahead_main(void *arg) {
    (void)arg;
    for (;;) {
        LightEvent_Wait(&ask_ev);
        LOCK();
        u32 base = ahead_base, n = ahead_size;
        UNLOCK();
        if (!n) continue;
        bool ok = fseek(rom_ahead, (long)base, SEEK_SET) == 0 && fread(ahead_buf, 1, n, rom_ahead) == n;
        LOCK();
        for (u32 at = 0; ok && at < n; at += PIECE) {
            if (held(base + at)) continue;
            Piece *slot = victim();
            memcpy(slot->data, ahead_buf + at, n - at < PIECE ? n - at : PIECE);
            slot_set(slot, base + at);
            slot->used = ++clock_;
            slot->ahead = true;
            ahead_reads++;
        }
        ahead_size = 0;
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
    ahead_buf = malloc(AHEAD * PIECE);
    rom_ahead = ahead_buf ? fopen(path, "rb") : NULL;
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

/* The slot whose piece was used the longest ago, emptied (locked). The piece the game reads is the
 * last one used: never this one. */
static Piece *victim(void) {
    for (;;) {
        Piece *slot = &pieces[0];
        for (int i = 1; i < pieces_max && slot->data; i++) {
            Piece *p = &pieces[i];
            if (!p->data || p->used < slot->used) slot = p;
        }
        if (!slot->data && !(slot->data = malloc(PIECE))) {
            if (slot - pieces < PIECES_MIN) fatal("mémoire insuffisante pour lire la ROM");
            pieces_max = (int)(slot - pieces);
            continue;
        }
        slot_set(slot, ~0u);
        return slot;
    }
}

/* After the game took the piece at base (locked): if it reads on, the next pieces ahead. */
static void maybe_ahead(u32 base) {
#ifdef __3DS__
    static u32 last_base = ~0u;
    static u32 run;   /* pieces read one after the other */
    if (base != last_base) {   /* into another piece: reading on, or elsewhere */
        run = last_base + PIECE == base ? run + 1 : 0;
        last_base = base;
    }
    if (!ahead_on || ahead_size || run < RUN) return;
    u32 next = base + PIECE;
    if (next < rom_size && held(next)) next += PIECE;
    if (next >= rom_size || held(next)) return;
    u32 n = PIECE;
    while (n < AHEAD * PIECE && next + n < rom_size && !held(next + n)) n += PIECE;
    ahead_base = next;
    ahead_size = rom_size - next < n ? rom_size - next : n;
    LightEvent_Signal(&ask_ev);
#else
    (void)base;
#endif
}

/* The piece of the ROM that starts at base (a multiple of PIECE, below rom_size). */
static const u8 *piece(u32 base) {
    LOCK();
#ifdef __3DS__
    if (!held(base) && base - ahead_base < ahead_size) {   /* on its way: wait for it */
        u64 t0 = host_ticks();
        ahead_waits++;
        while (ahead_size) {
            UNLOCK();
            LightEvent_Wait(&filled_ev);
            LOCK();
        }
        g_total_ticks[HT_CART] += host_ticks() - t0;
    }
#endif
    if (held(base)) {
        Piece *p = &pieces[slot_of[base / PIECE] - 1];
        p->used = ++clock_;
        piece_hits++;
#ifdef __3DS__
        if (p->ahead) {
            p->ahead = false;
            ahead_used++;
        }
#endif
        maybe_ahead(base);
        UNLOCK();
        return p->data;
    }
    Piece *slot = victim();
    slot->used = ++clock_;   /* (not given to the pieces read ahead meanwhile) */
    UNLOCK();
    u32 n = rom_size - base < PIECE ? rom_size - base : PIECE;
    u64 t0 = host_ticks();
    fseek(rom, (long)base, SEEK_SET);
    if (fread(slot->data, 1, n, rom) != n) fatal("lecture de la ROM impossible à %08X", base);
    g_total_ticks[HT_CART] += host_ticks() - t0;
    LOCK();
    g_cart_misses++;
    file_reads++;
    if (!held(base)) slot_set(slot, base);
    slot->used = ++clock_;
    slot->ahead = false;
    maybe_ahead(base);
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

/* ---------------------------------------------------------------------------------------------
 * Files by name
 *
 * NitroSDK finds a file by its path, or the path of a file by its number, reading the names of the
 * directories one after the other, a command and two or three reads for each. When the names are in
 * memory, those that cannot be the one sought are passed over here; the game reads the others, and
 * decides, as it always does. */

/* NitroVM (NitroSDK's FSFile), NitroHandle (FSArchive) */
enum { VM_ARCHIVE = 0x08, VM_FLAGS = 0x0C, VM_FILE = 0x20, VM_NEXT_ID = 0x26, VM_NAME_POS = 0x28, VM_NO_NAMES = 0x34, VM_PATH = 0x3C };
enum { VM_IS_DIRECTORY = 0x20 };
enum { ARCHIVE_DATA = 0x28, ARCHIVE_READ_NAMES = 0x50 };

void O_FindPath(void);
void O_GetPath(void);
void O_NextName(void);

static u32 finding;             /* the NitroVM whose path is being looked for */
static u32 seeking, sought;     /* the one that goes through the directories for the path of a file, and its number */

static inline u32 lower(u32 c) { return c - 'A' < 26 ? c + 32 : c; }

/* The name of n letters at `name` is one of the path's. */
static bool in_path(u32 path, u32 name, u32 n) {
    for (;;) {
        u32 len = 0, c, same = 0;
        for (; (c = RD8(path + len)) != 0 && c != '/' && c != '\\'; len++)
            if (same == len && len < n && lower(c) == lower(RD8(name + len))) same++;
        if (len == n && same == n) return true;
        if (!c) return false;
        path += len + 1;
    }
}

/* The archive's names are in memory: position 0 is then at *base. Told by the first instructions of the
 * function that reads them, NitroSDK's own: from the archive's address (an archive in memory), or from the
 * position itself (the cartridge's, its tables loaded). */
static bool names_in_memory(u32 archive, u32 *base) {
    const u32 read = RD32A(archive + ARCHIVE_READ_NAMES);
    if (!read || RD32A(read) != 0xE92D4008) return false;       /* push {r3, lr} */
    if (RD32A(read + 4) == 0xE5900028 && RD32A(read + 8) == 0xE0800002 && RD32A(read + 12) == 0xE1A02003) {
        *base = RD32A(archive + ARCHIVE_DATA);                   /* ldr r0, [r0, #0x28]; add r0, r0, r2; mov r2, r3 */
        return true;
    }
    *base = 0;
    return RD32A(read + 4) == 0xE1A00002 && RD32A(read + 8) == 0xE1A02003;   /* mov r0, r2; mov r2, r3 */
}

void hook_FindPath(void) {
    finding = cpu.r[0];
    O_FindPath();
    finding = 0;
}

void hook_GetPath(void) {
    const u32 vm = cpu.r[0];
    seeking = cpu.r[13] - 40 - 0xE0 + 4;   /* (its own, on its stack: ten registers, then its variables) */
    sought = RD32A(vm + VM_FLAGS) & VM_IS_DIRECTORY ? ~0u : RD32A(vm + VM_FILE);
    O_GetPath();
    seeking = 0;
}

void hook_NextName(void) {
    const u32 vm = cpu.r[0];
    const bool by_id = vm == seeking;
    u32 base;
    if ((by_id || (vm == finding && !RD32A(vm + VM_NO_NAMES))) && names_in_memory(RD32A(vm + VM_ARCHIVE), &base)) {
        const u32 path = RD32A(vm + VM_PATH);
        u32 pos = RD32A(vm + VM_NAME_POS), id = RD16(vm + VM_NEXT_ID);
        for (;;) {   /* its length (0: the end), 0x80 for a directory; the letters; a directory's number */
            const u32 b = RD8(base + pos), n = b & 0x7F, directory = b >> 7;
            if (!n || (by_id ? directory || id == sought : in_path(path, base + pos + 1, n))) break;
            pos += 1 + n + directory * 2;
            if (!directory) id++;
        }
        WR32A(vm + VM_NAME_POS, pos);
        WR16(vm + VM_NEXT_ID, id);
    }
    O_NextName();
}

static inline u32 rd32(u32 a) { return RD16(a) | (u32)RD16(a + 2) << 16; }

/* The number of the file with this path in an archive in memory (NARC), from `start` on; the number of files
 * if it has none, `start` if the archive is not as expected. */
static u32 file_in_narc(u32 narc, u32 path, u32 start) {
    const u32 files = narc + 0x10, names = files + rd32(files + 4), tables = names + 8;
    if (rd32(narc) != 0x4352414E || rd32(files) != 0x46415442 || rd32(names) != 0x464E5442) return start;
    const u32 count = RD16(files + 8), directories = RD16(tables + 6);
    u32 len = 0;
    while (RD8(path + len)) len++;
    if (len + 6 > 0x50) return start;   /* (the game's buffer, "arc:/" before the path) */
    for (u32 directory = 0;;) {
        u32 n = 0, pos = tables + rd32(tables + directory * 8), id = RD16(tables + directory * 8 + 4), next = 0;
        while (n < len && RD8(path + n) != '/') n++;
        const bool last = n == len;
        for (u32 b; (b = RD8(pos)) != 0;) {
            const u32 l = b & 0x7F, is_directory = b >> 7;
            u32 same = 0;
            if (l == n && is_directory == !last && (is_directory || id >= start))
                while (same < n && RD8(pos + 1 + same) == RD8(path + same)) same++;
            if (n && same == n) {
                if (last) return id;
                next = (RD8(pos + 1 + l) | RD8(pos + 2 + l) << 8) & 0xFFF;
                break;
            }
            pos += 1 + l + is_directory * 2;
            if (!is_directory) id++;
        }
        if (!next || next >= directories) return count > start ? count : start;
        directory = next;
        path += n + 1;
        len -= n + 1;
    }
}

/* The game looks for a file in an archive by trying them all from a number on (its fifth argument): each is
 * opened, its path worked out and compared, a tenth of a second for the thousand entering a battle. It is
 * given the number of the one it wants, and checks that one. */
void O_FileInNarc(void);
void hook_FileInNarc(void) {
    const u32 args = cpu.r[13], start = RD32A(args);
    WR32A(args, file_in_narc(cpu.r[0], cpu.r[1], start));
    O_FileInNarc();
    WR32A(args, start);
}
