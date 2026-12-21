/* The ARM9's view of memory.
 *
 * Plain memory (main RAM, TCMs, shared WRAM, palettes, VRAM, OAM) is reached through a page
 * table of 16 KiB pages, rebuilt when the game changes the mapping (CP15 for the TCMs,
 * VRAMCNT for VRAM, WRAMCNT for the shared WRAM). Everything else (I/O registers, empty
 * areas) goes to the slow path. */

#include <stdlib.h>
#include <string.h>

#include "runtime.h"

u8 *g_rpage[1u << (32 - PAGE_SHIFT)];
u8 *g_wpage[1u << (32 - PAGE_SHIFT)];

u8 *g_main_ram;
u8 g_itcm[0x8000];
u8 g_dtcm[0x4000];
u8 g_shared_wram[0x8000];
/* Palettes and OAM are 2 KiB, mirrored; a page is 16 KiB, so they get a whole page each and
 * only the first 2 KiB are meaningful. */
u8 g_palette[0x4000] __attribute__((aligned(16)));   /* the 2D renderer reads them by halfwords and words */
u8 g_oam[0x4000] __attribute__((aligned(16)));
u8 g_vram[0xA4000] __attribute__((aligned(16)));

u32 g_dtcm_base = 0x027E0000, g_dtcm_size = 0x4000, g_itcm_size = 0x8000;
static bool dtcm_on, itcm_on;
u8 g_vramcnt[9];
u8 g_wramcnt = 3;

#define PAGE(a) ((a) >> PAGE_SHIFT)

static void map(u32 addr, u32 size, u8 *host, u32 host_size, bool writable) {
    for (u32 off = 0; off < size; off += 1u << PAGE_SHIFT) {
        u8 *p = host ? host + (off % host_size) : NULL;
        g_rpage[PAGE(addr + off)] = p;
        g_wpage[PAGE(addr + off)] = writable ? p : NULL;
    }
}

/* Main RAM, its mirrors and the TCMs over them. */
void mem_map_tcm(void) {
    map(0x00000000, 0x02000000, NULL, 0, false);
    map(0x02000000, 0x01000000, g_main_ram, MAIN_RAM_SIZE, true);
    if (dtcm_on && g_dtcm_size) map(g_dtcm_base, g_dtcm_size, g_dtcm, sizeof g_dtcm, true);
    if (itcm_on && g_itcm_size) map(0x00000000, g_itcm_size > 0x02000000 ? 0x02000000 : g_itcm_size, g_itcm,
                                    sizeof g_itcm, true);
}

void mem_map_wram(void) {
    switch (g_wramcnt & 3) {
    case 0: map(0x03000000, 0x01000000, g_shared_wram, 0x8000, true); break;
    case 1: map(0x03000000, 0x01000000, g_shared_wram + 0x4000, 0x4000, true); break;
    case 2: map(0x03000000, 0x01000000, g_shared_wram, 0x4000, true); break;
    default: map(0x03000000, 0x01000000, NULL, 0, false); break;
    }
}

static const struct { u32 offset, size; } banks[9] = {
    {0x00000, 0x20000}, {0x20000, 0x20000}, {0x40000, 0x20000}, {0x60000, 0x20000},
    {0x80000, 0x10000}, {0x90000, 0x4000}, {0x94000, 0x4000}, {0x98000, 0x8000}, {0xA0000, 0x4000},
};
static const u32 lcdc_addr[9] = {0x06800000, 0x06820000, 0x06840000, 0x06860000, 0x06880000,
                                 0x06890000, 0x06894000, 0x06898000, 0x068A0000};

/* Maps a bank at `addr` inside an area that repeats every `mirror` bytes. */
static void map_bank(int bank, u32 area, u32 area_size, u32 mirror, u32 addr) {
    u8 *host = g_vram + banks[bank].offset;
    for (u32 m = 0; m < area_size; m += mirror) map(area + m + (addr - area) % mirror, banks[bank].size, host,
                                                    banks[bank].size, true);
}

void mem_map_vram(void) {
    map(0x06000000, 0x01000000, NULL, 0, false);
    for (int b = 0; b < 9; b++) {
        u8 cnt = g_vramcnt[b];
        if (!(cnt & 0x80)) continue;
        int mst = cnt & 7, ofs = (cnt >> 3) & 3;
        switch (b) {
        case 0: case 1: case 2: case 3:
            mst &= (b < 2) ? 3 : 7;
            if (mst == 0) map_bank(b, lcdc_addr[b], banks[b].size, banks[b].size, lcdc_addr[b]);
            else if (mst == 1) map_bank(b, 0x06000000, 0x200000, 0x80000, 0x06000000 + 0x20000 * ofs);
            else if (mst == 2 && b < 2) map_bank(b, 0x06400000, 0x200000, 0x40000, 0x06400000 + 0x20000 * (ofs & 1));
            else if (mst == 4 && b == 2) map_bank(b, 0x06200000, 0x200000, 0x20000, 0x06200000);
            else if (mst == 4 && b == 3) map_bank(b, 0x06600000, 0x200000, 0x20000, 0x06600000);
            break; /* 3: textures, 2 for C/D: ARM7 memory; not seen by the ARM9 */
        case 4:
            if (mst == 0) map_bank(b, lcdc_addr[b], banks[b].size, banks[b].size, lcdc_addr[b]);
            else if (mst == 1) map_bank(b, 0x06000000, 0x200000, 0x80000, 0x06000000);
            else if (mst == 2) map_bank(b, 0x06400000, 0x200000, 0x40000, 0x06400000);
            break;
        case 5: case 6: {
            u32 off = 0x4000 * (ofs & 1) + 0x10000 * (ofs >> 1);
            if (mst == 0) map_bank(b, lcdc_addr[b], banks[b].size, banks[b].size, lcdc_addr[b]);
            else if (mst == 1) map_bank(b, 0x06000000, 0x200000, 0x80000, 0x06000000 + off);
            else if (mst == 2) map_bank(b, 0x06400000, 0x200000, 0x40000, 0x06400000 + off);
            break;
        }
        case 7:
            if (mst == 0) map_bank(b, lcdc_addr[b], banks[b].size, banks[b].size, lcdc_addr[b]);
            else if (mst == 1) map_bank(b, 0x06200000, 0x200000, 0x20000, 0x06200000);
            break;
        case 8:
            if (mst == 0) map_bank(b, lcdc_addr[b], banks[b].size, banks[b].size, lcdc_addr[b]);
            else if (mst == 1) map_bank(b, 0x06200000, 0x200000, 0x20000, 0x06208000);
            else if (mst == 2) map_bank(b, 0x06600000, 0x200000, 0x20000, 0x06600000);
            break;
        }
    }
}

void mem_set_cp15_tcm(u32 control, u32 dtcm_reg, u32 itcm_reg) {
    dtcm_on = (control >> 16) & 1;
    itcm_on = (control >> 18) & 1;
    g_dtcm_base = dtcm_reg & 0xFFFFF000u;
    g_dtcm_size = 512u << ((dtcm_reg >> 1) & 0x1F);
    if (g_dtcm_size < 0x4000) g_dtcm_size = 0x4000;
    g_itcm_size = 512u << ((itcm_reg >> 1) & 0x1F);
    mem_map_tcm();
}

void mem_init(void) {
    g_main_ram = calloc(1, MAIN_RAM_SIZE);
    if (!g_main_ram) fatal("mémoire insuffisante");
    memset(g_rpage, 0, sizeof g_rpage);
    memset(g_wpage, 0, sizeof g_wpage);
    dtcm_on = itcm_on = true;
    mem_map_tcm();
    mem_map_wram();
    map(0x05000000, 0x01000000, g_palette, 0x800, true);
    map(0x07000000, 0x01000000, g_oam, 0x800, true);
    mem_map_vram();
}

u8 *mem_ptr(u32 addr) {
    u8 *p = g_rpage[PAGE(addr)];
    return p ? p + (addr & PAGE_MASK) : NULL;
}

void mem_copy_in(u32 addr, const void *src, u32 size) {
    const u8 *s = src;
    for (u32 i = 0; i < size; i++) {
        u8 *p = g_wpage[PAGE(addr + i)];
        if (!p) fatal("copie vers une adresse non mappée %08X", addr + i);
        p[(addr + i) & PAGE_MASK] = s[i];
    }
}

/* ---------------------------------------------------------------------------------------------
 * Slow path */

static void unmapped(const char *what, u32 addr, u32 value) {
    static int count;
    diag_named(DN_UNMAPPED, addr & ~0xFFFu, 0);
    if (count++ < 50) LOGW("mem", "%s non mappé %08X (%08X)", what, addr, value);
}

static bool is_io(u32 addr) { return (addr >> 24) == 0x04; }
static bool is_gba_slot(u32 addr) { return addr >= 0x08000000 && addr < 0x0B000000; }

u32 g_slow_accesses;

u32 mem_slow_read32(u32 addr) {
    g_slow_accesses++;
    if (is_io(addr)) return io_read32(addr);
    if (is_gba_slot(addr)) return 0xFFFFFFFFu;
    unmapped("lecture 32 bits", addr, 0);
    return 0;
}
u32 mem_slow_read16(u32 addr) {
    g_slow_accesses++;
    if (is_io(addr)) return io_read16(addr);
    if (is_gba_slot(addr)) return 0xFFFF;
    unmapped("lecture 16 bits", addr, 0);
    return 0;
}
u32 mem_slow_read8(u32 addr) {
    g_slow_accesses++;
    if (is_io(addr)) return io_read8(addr);
    if (is_gba_slot(addr)) return 0xFF;
    unmapped("lecture 8 bits", addr, 0);
    return 0;
}
void mem_slow_write32(u32 addr, u32 value) {
    g_slow_accesses++;
    if (is_io(addr)) io_write32(addr, value);
    else unmapped("écriture 32 bits", addr, value);
}
void mem_slow_write16(u32 addr, u32 value) {
    g_slow_accesses++;
    if (is_io(addr)) io_write16(addr, value);
    else unmapped("écriture 16 bits", addr, value);
}
void mem_read_words(u32 addr, u32 *out, u32 n) {
    for (u32 k = 0; k < n; k++) out[k] = RD32A(addr + 4 * k);
}
void mem_write_words(u32 addr, const u32 *in, u32 n) {
    for (u32 k = 0; k < n; k++) WR32A(addr + 4 * k, in[k]);
}

void mem_slow_write8(u32 addr, u32 value) {
    g_slow_accesses++;
    if (is_io(addr)) io_write8(addr, value);
    else unmapped("écriture 8 bits", addr, value);
}
