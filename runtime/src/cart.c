/* The ROM file, read on demand (the game reads its data through the cartridge registers). */

#include <stdio.h>
#include <string.h>

#include "runtime.h"

static FILE *rom;
static u32 rom_size;

bool cart_open(const char *path) {
    rom = fopen(path, "rb");
    if (!rom) return false;
    fseek(rom, 0, SEEK_END);
    rom_size = (u32)ftell(rom);
    fseek(rom, 0, SEEK_SET);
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

void cart_read(u32 offset, void *dst, u32 size) {
    u8 *out = dst;
    if (offset >= rom_size) {
        memset(out, 0xFF, size);
        return;
    }
    u32 n = size;
    if (offset + n > rom_size) n = rom_size - offset;
    fseek(rom, (long)offset, SEEK_SET);
    if (fread(out, 1, n, rom) != n) fatal("lecture de la ROM impossible à %08X", offset);
    if (n < size) memset(out + n, 0xFF, size - n);
}
