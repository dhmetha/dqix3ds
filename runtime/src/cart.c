/* The ROM file, read on demand (the game reads its data through the cartridge registers).
 *
 * The game asks for 512 bytes at a time. On the 3DS each read of the SD card costs a request to
 * the system, far more than the bytes themselves: the ROM is read in pieces of 64 KiB, the last
 * few kept, and the game's 512-byte blocks come out of them. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "runtime.h"

static FILE *rom;
static u32 rom_size;

#define PIECE (64u << 10)
#define PIECES 8

typedef struct {
    u32 base;   /* offset in the ROM; ~0 when empty */
    u32 used;   /* when it was last used (a counter) */
    u8 *data;
} Piece;

static Piece pieces[PIECES];
static u32 clock_;
static u64 file_reads, piece_hits;
u32 g_cart_misses;

bool cart_open(const char *path) {
    rom = fopen(path, "rb");
    if (!rom) return false;
    /* no stdio buffer: a 64 KiB piece is then one read from the card, instead of 64 reads of
     * 1 KiB (10 ms a piece on the console) */
    setvbuf(rom, NULL, _IONBF, 0);
    fseek(rom, 0, SEEK_END);
    rom_size = (u32)ftell(rom);
    fseek(rom, 0, SEEK_SET);
    for (int i = 0; i < PIECES; i++) {
        pieces[i].base = ~0u;
        pieces[i].data = NULL;
    }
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

/* The piece of the ROM that starts at base (a multiple of PIECE, below rom_size). */
static const u8 *piece(u32 base) {
    Piece *slot = &pieces[0];
    for (int i = 0; i < PIECES; i++) {
        if (pieces[i].base == base) {
            pieces[i].used = ++clock_;
            piece_hits++;
            return pieces[i].data;
        }
        if (pieces[i].used < slot->used) slot = &pieces[i];
    }
    if (!slot->data) {
        slot->data = malloc(PIECE);
        if (!slot->data) fatal("mémoire insuffisante pour lire la ROM");
    }
    u32 n = rom_size - base < PIECE ? rom_size - base : PIECE;
    slot->base = ~0u;
    u64 t0 = host_ticks();
    fseek(rom, (long)base, SEEK_SET);
    if (fread(slot->data, 1, n, rom) != n) fatal("lecture de la ROM impossible à %08X", base);
    g_total_ticks[HT_CART] += host_ticks() - t0;
    g_cart_misses++;
    file_reads++;
    slot->base = base;
    slot->used = ++clock_;
    return slot->data;
}

void cart_read(u32 offset, void *dst, u32 size) {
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
    snprintf(out, size, "ROM lue par morceaux de %u Kio : %llu lectures du fichier, %llu fois déjà en mémoire",
             PIECE >> 10, (unsigned long long)file_reads, (unsigned long long)piece_hits);
}
