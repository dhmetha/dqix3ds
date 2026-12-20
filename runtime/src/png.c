/* Writes the two DS screens to a PNG file (uncompressed: stored deflate blocks), for
 * screenshots and test runs. No library needed, on PC or on the console. */

#include <stdio.h>
#include <string.h>

#include "runtime.h"

static u32 crc_table[256];

static u32 crc32_update(u32 crc, const u8 *p, size_t n) {
    if (!crc_table[1])
        for (u32 i = 0; i < 256; i++) {
            u32 c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            crc_table[i] = c;
        }
    crc = ~crc;
    while (n--) crc = crc_table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

static void put32(u8 *p, u32 v) {
    p[0] = (u8)(v >> 24);
    p[1] = (u8)(v >> 16);
    p[2] = (u8)(v >> 8);
    p[3] = (u8)v;
}

static void chunk(FILE *f, const char *type, const u8 *data, u32 len) {
    u8 hdr[8];
    put32(hdr, len);
    memcpy(hdr + 4, type, 4);
    fwrite(hdr, 1, 8, f);
    if (len) fwrite(data, 1, len, f);
    u32 crc = crc32_update(crc32_update(0, (const u8 *)type, 4), data, len);
    put32(hdr, crc);
    fwrite(hdr, 1, 4, f);
}

/* `rows` lines of 256 DS colours, top to bottom. */
bool png_write_ds(const char *path, const u16 *const *rows, int count) {
    enum { W = 256 };
    static u8 raw[384 * (1 + 3 * W)];
    static u8 z[sizeof raw + sizeof raw / 65535 * 5 + 64];
    if (count > 384) count = 384;
    u32 n = 0;
    for (int y = 0; y < count; y++) {
        raw[n++] = 0;   /* filter: none */
        for (int x = 0; x < W; x++) {
            u16 c = rows[y][x];
            u32 r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
            raw[n++] = (u8)(r << 3 | r >> 2);
            raw[n++] = (u8)(g << 3 | g >> 2);
            raw[n++] = (u8)(b << 3 | b >> 2);
        }
    }
    /* zlib stream of stored blocks */
    u32 zn = 0, a = 1, b = 0;
    z[zn++] = 0x78;
    z[zn++] = 0x01;
    for (u32 pos = 0; pos < n;) {
        u32 len = n - pos > 65535 ? 65535 : n - pos;
        z[zn++] = pos + len == n;
        z[zn++] = (u8)len;
        z[zn++] = (u8)(len >> 8);
        z[zn++] = (u8)~len;
        z[zn++] = (u8)(~len >> 8);
        memcpy(z + zn, raw + pos, len);
        zn += len;
        pos += len;
    }
    for (u32 i = 0; i < n; i++) {
        a = (a + raw[i]) % 65521;
        b = (b + a) % 65521;
    }
    put32(z + zn, b << 16 | a);
    zn += 4;

    FILE *f = fopen(path, "wb");
    if (!f) return false;
    static const u8 sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    fwrite(sig, 1, 8, f);
    u8 ihdr[13];
    put32(ihdr, W);
    put32(ihdr + 4, (u32)count);
    ihdr[8] = 8;    /* bits per channel */
    ihdr[9] = 2;    /* RGB */
    ihdr[10] = ihdr[11] = ihdr[12] = 0;
    chunk(f, "IHDR", ihdr, 13);
    chunk(f, "IDAT", z, zn);
    chunk(f, "IEND", NULL, 0);
    return fclose(f) == 0;
}

/* Both screens, top over bottom, as the player sees them. */
bool png_write_screens(const char *path) {
    const u16 *rows[384];
    int top = gpu2d_top_engine();
    for (int y = 0; y < 192; y++) {
        rows[y] = &g_screen[top][y * 256];
        rows[192 + y] = &g_screen[top ^ 1][y * 256];
    }
    return png_write_ds(path, rows, 384);
}
