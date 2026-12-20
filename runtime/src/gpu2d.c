/* The two 2D engines of the DS, drawn in software one line at a time.
 *
 * Engine A (registers at 0x04000000) and engine B (0x04001000) each make a 256x192 picture
 * from up to four backgrounds and 128 sprites (OBJ), with windows, blending and a master
 * brightness. time.c reaches the HBlank of each visible line; io.c then calls gpu2d_line,
 * so registers the game changes during the frame (HBlank DMA, VCount interrupts) show up on
 * the right lines, as on the console.
 *
 * Each engine writes its lines to g_screen[engine], in the DS colour format (15 bits, red in
 * the low bits). POWCNT1 bit 15 says which engine goes to the top screen (gpu2d_top_engine).
 *
 * When the platform runs late, it skips drawing some frames (g_gpu2d_skip): g_screen then keeps
 * the last frame drawn.
 *
 * Not drawn yet: the 3D picture (BG0 when DISPCNT bit 3 is set shows only the 3D clear colour
 * for now), mosaic, display capture and main memory display. What the game uses of them is
 * counted for the session report (diag.c). */

#include <string.h>

#include "runtime.h"

u16 g_screen[2][192 * 256];
bool g_gpu2d_skip;

enum { LAYER_OBJ = 4, LAYER_BACKDROP = 5 };
enum { BG_NONE, BG_TEXT, BG_AFFINE, BG_EXTENDED, BG_LARGE, BG_3D };

/* Background types for each BG mode (DISPCNT bits 0-2). */
static const u8 bg_types[8][4] = {
    {BG_TEXT, BG_TEXT, BG_TEXT, BG_TEXT},         {BG_TEXT, BG_TEXT, BG_TEXT, BG_AFFINE},
    {BG_TEXT, BG_TEXT, BG_AFFINE, BG_AFFINE},     {BG_TEXT, BG_TEXT, BG_TEXT, BG_EXTENDED},
    {BG_TEXT, BG_TEXT, BG_AFFINE, BG_EXTENDED},   {BG_TEXT, BG_TEXT, BG_EXTENDED, BG_EXTENDED},
    {BG_3D, BG_NONE, BG_LARGE, BG_NONE},          {BG_NONE, BG_NONE, BG_NONE, BG_NONE},
};

typedef struct {
    int id;
    u32 regs;                 /* register offset: 0x0000 (A) or 0x1000 (B) */
    u32 bg_vram, bg_mask;     /* BG area and its size - 1 */
    u32 obj_vram, obj_mask;
    const u8 *bg_pal, *obj_pal;
    const u8 *oam;
    s32 ref_x[2], ref_y[2];   /* BG2 and BG3 internal reference points (affine) */
} Engine;

static Engine engines[2] = {
    {0, 0x0000, 0x06000000, 0x7FFFF, 0x06400000, 0x3FFFF, g_palette, g_palette + 0x200, g_oam, {0}, {0}},
    {1, 0x1000, 0x06200000, 0x1FFFF, 0x06600000, 0x1FFFF, g_palette + 0x400, g_palette + 0x600, g_oam + 0x400,
     {0}, {0}},
};

/* Line buffers. Colours carry bit 15 when the pixel is opaque. The BG lines have 8 pixels of
 * margin on each side, so a tile that sticks out of the screen is drawn whole. */
static u16 bg_buf[4][8 + 256 + 8];
#define bg_line(n) (bg_buf[n] + 8)
static u16 obj_color[256];
static u8 obj_prio[256];
static u8 obj_flags[256];     /* OBJF_* */
static u8 obj_alpha[256];     /* bitmap OBJ: alpha 1-16 */
static u8 obj_window[256];
static u8 win_mask[256];      /* enabled layers (bits 0-4) and colour effect (bit 5) */
static u8 obj_prios;          /* priorities of the OBJ pixels of the line (bits 0-3) */
static bool obj_blended;      /* some OBJ pixel of the line is semi-transparent or a bitmap */

enum { OBJF_SEMI = 1, OBJF_BITMAP = 2 };

static const u8 zero_palette[0x2000] __attribute__((aligned(16)));

static inline u16 R16(const Engine *e, u32 off) { return (u16)io_reg16(e->regs + off); }
static inline u32 R32(const Engine *e, u32 off) { return io_reg16(e->regs + off) | (io_reg16(e->regs + off + 2) << 16); }
static inline u16 rd16(const u8 *p) { return (u16)(p[0] | (p[1] << 8)); }
static inline u32 rd32(const u8 *p) {
    u32 v;
    memcpy(&v, p, 4);
    return v;
}

/* The VRAM at a DS address, valid up to the end of its 16 KiB page (a tile row or a row of a
 * map never crosses one), or NULL where nothing is mapped. */
static inline const u8 *vram_at(u32 addr) {
    const u8 *p = g_rpage[addr >> PAGE_SHIFT];
    return p ? p + (addr & PAGE_MASK) : NULL;
}

static inline u8 vram8(u32 addr) {
    const u8 *p = g_rpage[addr >> PAGE_SHIFT];
    return p ? p[addr & PAGE_MASK] : 0;
}
static inline u16 vram16(u32 addr) {
    const u8 *p = g_rpage[addr >> PAGE_SHIFT];
    return p ? *(const u16 *)(p + (addr & PAGE_MASK & ~1u)) : 0;
}
static inline u8 bg8(const Engine *e, u32 off) { return vram8(e->bg_vram + (off & e->bg_mask)); }
static inline u16 bg16(const Engine *e, u32 off) { return vram16(e->bg_vram + (off & e->bg_mask)); }
static inline u8 obj8(const Engine *e, u32 off) { return vram8(e->obj_vram + (off & e->obj_mask)); }
static inline u16 obj16(const Engine *e, u32 off) { return vram16(e->obj_vram + (off & e->obj_mask)); }

/* ---------------------------------------------------------------------------------------------
 * Extended palettes: VRAM banks E-I set aside for them (VRAMCNT) */

static const u32 bank_offset[9] = {0x00000, 0x20000, 0x40000, 0x60000, 0x80000,
                                   0x90000, 0x94000, 0x98000, 0xA0000};

static bool bank_mode(int bank, int mst) { return (g_vramcnt[bank] & 0x87) == (0x80 | mst); }

/* One of the four 8 KiB slots of BG extended palettes (16 palettes of 256 colours). */
static const u8 *bg_ext_palette(const Engine *e, int slot) {
    if (e->id == 0) {
        if (bank_mode(4, 4)) return g_vram + bank_offset[4] + 0x2000 * slot;
        for (int b = 5; b <= 6; b++) {
            int first = (g_vramcnt[b] >> 3) & 1 ? 2 : 0;
            if (bank_mode(b, 4) && slot >= first && slot < first + 2)
                return g_vram + bank_offset[b] + 0x2000 * (slot - first);
        }
    } else if (bank_mode(7, 2)) {
        return g_vram + bank_offset[7] + 0x2000 * slot;
    }
    return zero_palette;
}

static const u8 *obj_ext_palette(const Engine *e) {
    if (e->id == 0) {
        if (bank_mode(5, 5)) return g_vram + bank_offset[5];
        if (bank_mode(6, 5)) return g_vram + bank_offset[6];
        if (bank_mode(4, 5)) return g_vram + bank_offset[4];
    } else if (bank_mode(8, 3)) {
        return g_vram + bank_offset[8];
    }
    return zero_palette;
}

/* ---------------------------------------------------------------------------------------------
 * Backgrounds */

/* Draws a text BG line, one tile at a time (its row of pixels comes in one read), into dst, which
 * has 8 pixels of margin on each side: with bit 15 on the opaque pixels (bg_line), or, `direct`,
 * as the top layer of the composition (colour without bit 15 in dst, layer number in lay). Says
 * whether any of its tiles had something to draw. */
static inline __attribute__((always_inline)) bool bg_text_to(const Engine *e, int n, int line, u32 dispcnt, u16 *dst,
                                                             u8 *lay, bool direct) {
    u16 cnt = R16(e, 0x08 + 2 * n);
    u32 hofs = R16(e, 0x10 + 4 * n) & 0x1FF, vofs = R16(e, 0x12 + 4 * n) & 0x1FF;
    u32 char_base = ((cnt >> 2) & 15) * 0x4000u, scr_base = ((cnt >> 8) & 31) * 0x800u;
    if (e->id == 0) {
        char_base += ((dispcnt >> 24) & 7) * 0x10000u;
        scr_base += ((dispcnt >> 27) & 7) * 0x10000u;
    }
    int size = cnt >> 14;
    u32 wmask = (size & 1) ? 511 : 255, hmask = (size & 2) ? 511 : 255;
    u32 y = (line + vofs) & hmask;
    u32 row = scr_base + ((y >= 256) ? (size == 3 ? 0x1000 : 0x800) : 0) + ((y & 255) >> 3) * 64;
    bool c256 = cnt & 0x80;
    const u8 *ext = NULL;
    if (c256 && (dispcnt & (1u << 30))) ext = bg_ext_palette(e, (n < 2 && (cnt & 0x2000)) ? n + 2 : n);
    const u16 *pal = (const u16 *)e->bg_pal;
    bool any = false;

    u32 sx = hofs & wmask;
    int x = -(int)(sx & 7);
    const u8 *map = NULL;   /* the row of the map, for the 256-pixel half `half` */
    u32 half = 2;
    for (sx &= ~7u; x < 256; x += 8, sx = (sx + 8) & wmask) {
        if (sx >> 8 != half) {
            half = sx >> 8;
            map = vram_at(e->bg_vram + ((row + (half ? 0x800 : 0)) & e->bg_mask));
        }
        u16 entry = map ? rd16(map + ((sx & 255) >> 3) * 2) : 0;
        u32 tile = entry & 0x3FF, py = (entry & 0x800) ? 7 - (y & 7) : (y & 7);
        u16 *d = dst + x;
        u8 *l = direct ? lay + x : NULL;
#define PUT(i, c)                         \
    do {                                  \
        if (direct) {                     \
            d[i] = (c) & 0x7FFF;          \
            l[i] = (u8)n;                 \
        } else {                          \
            d[i] = 0x8000 | (c);          \
        }                                 \
    } while (0)
        if (c256) {
            const u8 *t = vram_at(e->bg_vram + ((char_base + tile * 64 + py * 8) & e->bg_mask));
            if (!t || (rd32(t) | rd32(t + 4)) == 0) continue;
            any = true;
            const u16 *p = ext ? (const u16 *)ext + (entry >> 12) * 256 : pal;
            if (entry & 0x400) {
                for (int i = 0; i < 8; i++)
                    if (t[7 - i]) PUT(i, p[t[7 - i]]);
            } else {
                for (int i = 0; i < 8; i++)
                    if (t[i]) PUT(i, p[t[i]]);
            }
        } else {
            const u8 *t = vram_at(e->bg_vram + ((char_base + tile * 32 + py * 4) & e->bg_mask));
            u32 bits = t ? rd32(t) : 0;
            if (!bits) continue;
            any = true;
            const u16 *p = pal + (entry >> 12) * 16;
            if (entry & 0x400) {   /* flipped: the 8 pixels (nibbles) in reverse order */
                bits = __builtin_bswap32(bits);
                bits = (bits & 0x0F0F0F0Fu) << 4 | ((bits >> 4) & 0x0F0F0F0Fu);
            }
            if ((bits - 0x11111111u) & ~bits & 0x88888888u) {   /* some pixel is transparent */
                for (int i = 0; i < 8; i++, bits >>= 4)
                    if (bits & 15) PUT(i, p[bits & 15]);
            } else {
                for (int i = 0; i < 8; i++, bits >>= 4) PUT(i, p[bits & 15]);
            }
        }
#undef PUT
    }
    return any;
}

static bool bg_text(const Engine *e, int n, int line, u32 dispcnt, u16 *dst) {
    return bg_text_to(e, n, line, dispcnt, dst, NULL, false);
}

static void bg_text_direct(const Engine *e, int n, int line, u32 dispcnt, u16 *dst, u8 *lay) {
    bg_text_to(e, n, line, dispcnt, dst, lay, true);
}

static void bg_affine(const Engine *e, int n, int type, u32 dispcnt, u16 *dst) {
    u16 cnt = R16(e, 0x08 + 2 * n);
    u32 p = 0x20 + 0x10 * (n - 2);
    s32 pa = (s16)R16(e, p), pc = (s16)R16(e, p + 4);
    s32 rx = e->ref_x[n - 2], ry = e->ref_y[n - 2];
    bool wrap = cnt & 0x2000;
    u32 char_base = ((cnt >> 2) & 15) * 0x4000u, scr_base = ((cnt >> 8) & 31) * 0x800u;
    if (e->id == 0) {
        char_base += ((dispcnt >> 24) & 7) * 0x10000u;
        scr_base += ((dispcnt >> 27) & 7) * 0x10000u;
    }
    int size = cnt >> 14;
    u32 w, h;
    enum { TILES8, TILES16, BITMAP8, BITMAP16 } kind;
    u32 base = 0;
    const u8 *ext = NULL;
    if (type == BG_LARGE) {
        kind = BITMAP8;
        w = (size & 1) ? 1024 : 512;
        h = (size & 1) ? 512 : 1024;
    } else if (type == BG_EXTENDED && (cnt & 0x80)) {
        static const u16 bw[4] = {128, 256, 512, 512}, bh[4] = {128, 256, 256, 512};
        kind = (cnt & 4) ? BITMAP16 : BITMAP8;
        w = bw[size];
        h = bh[size];
        base = ((cnt >> 8) & 31) * 0x4000u;
    } else {
        kind = type == BG_EXTENDED ? TILES16 : TILES8;
        w = h = 128u << size;
        if (kind == TILES16 && (dispcnt & (1u << 30))) ext = bg_ext_palette(e, n);
    }

    for (int x = 0; x < 256; x++, rx += pa, ry += pc) {
        s32 tx = rx >> 8, ty = ry >> 8;
        if (wrap) {
            tx &= (s32)w - 1;
            ty &= (s32)h - 1;
        } else if (tx < 0 || ty < 0 || tx >= (s32)w || ty >= (s32)h) {
            continue;
        }
        switch (kind) {
        case TILES8: {
            u8 tile = bg8(e, scr_base + (ty >> 3) * (w >> 3) + (tx >> 3));
            u8 ci = bg8(e, char_base + tile * 64u + (ty & 7) * 8 + (tx & 7));
            if (ci) dst[x] = 0x8000 | rd16(e->bg_pal + ci * 2);
            break;
        }
        case TILES16: {
            u16 entry = bg16(e, scr_base + ((ty >> 3) * (w >> 3) + (tx >> 3)) * 2);
            u32 px = (entry & 0x400) ? 7 - (tx & 7) : (tx & 7), py = (entry & 0x800) ? 7 - (ty & 7) : (ty & 7);
            u8 ci = bg8(e, char_base + (entry & 0x3FF) * 64u + py * 8 + px);
            if (ci) dst[x] = 0x8000 | (ext ? rd16(ext + ((entry >> 12) * 256 + ci) * 2) : rd16(e->bg_pal + ci * 2));
            break;
        }
        case BITMAP8: {
            u8 ci = bg8(e, base + (u32)ty * w + (u32)tx);
            if (ci) dst[x] = 0x8000 | rd16(e->bg_pal + ci * 2);
            break;
        }
        case BITMAP16: {
            u16 c = bg16(e, base + ((u32)ty * w + (u32)tx) * 2);
            if (c & 0x8000) dst[x] = c;
            break;
        }
        }
    }
}

/* ---------------------------------------------------------------------------------------------
 * Sprites */

static const u8 obj_w[4][4] = {{8, 16, 32, 64}, {16, 32, 32, 64}, {8, 8, 16, 32}, {0}};
static const u8 obj_h[4][4] = {{8, 16, 32, 64}, {8, 8, 16, 32}, {16, 32, 32, 64}, {0}};

/* One pixel of an OBJ: the first OBJ in OAM order wins among those of the same priority. */
static inline void obj_pixel(int sx, u16 color, int mode, int prio, int pal) {
    if (mode == 2) {
        obj_window[sx] = 1;
        return;
    }
    if ((obj_color[sx] & 0x8000) && prio >= obj_prio[sx]) return;
    obj_color[sx] = color | 0x8000;
    obj_prio[sx] = (u8)prio;
    obj_flags[sx] = mode == 1 ? OBJF_SEMI : mode == 3 ? OBJF_BITMAP : 0;
    obj_alpha[sx] = (u8)(pal + 1);
    obj_prios |= (u8)(1 << prio);
    if (mode == 1 || mode == 3) obj_blended = true;
}

static void render_objs(const Engine *e, int line, u32 dispcnt) {
    memset(obj_color, 0, sizeof obj_color);
    memset(obj_flags, 0, sizeof obj_flags);
    memset(obj_window, 0, sizeof obj_window);
    obj_prios = 0;
    obj_blended = false;
    if (!(dispcnt & (1 << 12)) && !(dispcnt & (1 << 15))) return;
    const u8 *ext = (dispcnt & (1u << 31)) ? obj_ext_palette(e) : NULL;

    for (int i = 0; i < 128; i++) {
        const u8 *o = e->oam + 8 * i;
        u16 a0 = rd16(o), a1 = rd16(o + 2), a2 = rd16(o + 4);
        bool affine = a0 & 0x100;
        if (!affine && (a0 & 0x200)) continue;          /* hidden */
        int mode = (a0 >> 10) & 3, shape = a0 >> 14, sz = a1 >> 14;
        if (shape == 3) continue;
        int w = obj_w[shape][sz], h = obj_h[shape][sz];
        int bw = w, bh = h;
        if (affine && (a0 & 0x200)) { bw *= 2; bh *= 2; } /* double size */
        int dy = (line - (a0 & 0xFF)) & 0xFF;
        if (dy >= bh) continue;
        int x0 = a1 & 0x1FF;
        if (x0 >= 256) x0 -= 512;
        u32 tile = a2 & 0x3FF;
        int prio = (a2 >> 10) & 3, pal = a2 >> 12;
        if (mode == 3 && pal == 0) continue;             /* bitmap OBJ with alpha 0 */
        bool c256 = a0 & 0x2000;

        s32 pa = 0x100, pb = 0, pc = 0, pd = 0x100;
        if (affine) {
            const u8 *pr = e->oam + 32 * ((a1 >> 9) & 31);
            pa = (s16)rd16(pr + 6);
            pb = (s16)rd16(pr + 14);
            pc = (s16)rd16(pr + 22);
            pd = (s16)rd16(pr + 30);
        }
        /* where the tile data of the OBJ starts, and how far apart its rows are */
        u32 base, row_tiles;
        if (mode == 3) {
            if (dispcnt & (1 << 6)) {
                base = tile * (128u << ((dispcnt >> 22) & 1));
                row_tiles = (u32)w * 2;
            } else if (dispcnt & (1 << 5)) {
                base = (tile & 0x1F) * 0x10 + (tile & ~0x1Fu) * 0x80;
                row_tiles = 512;
            } else {
                base = (tile & 0x0F) * 0x10 + (tile & ~0x0Fu) * 0x80;
                row_tiles = 256;
            }
        } else if (dispcnt & (1 << 4)) {
            base = tile * (32u << ((dispcnt >> 20) & 3));
            row_tiles = (u32)w / 8;
        } else {
            base = (c256 ? tile & ~1u : tile) * 32;
            row_tiles = 0;   /* 2D: rows of 32 tiles of 32 bytes */
        }

        if (!affine && mode != 3) {
            /* the usual case, one tile at a time */
            int ty = (a1 & 0x2000) ? h - 1 - dy : dy;
            u32 t = (u32)(ty >> 3);
            bool hflip = a1 & 0x1000;
            const u16 *opal = !c256 ? (const u16 *)e->obj_pal + pal * 16
                              : ext ? (const u16 *)ext + pal * 256 : (const u16 *)e->obj_pal;
            for (int k = 0; k < w / 8; k++) {
                int sx = x0 + 8 * k;
                if (sx >= 256) break;
                if (sx <= -8) continue;
                u32 u = hflip ? (u32)(w / 8 - 1 - k) : (u32)k;
                u32 off = c256 ? (row_tiles ? base + (t * row_tiles + u) * 64 : base + t * 1024 + u * 64) + (ty & 7) * 8
                               : (row_tiles ? base + (t * row_tiles + u) * 32 : base + t * 1024 + u * 32) + (ty & 7) * 4;
                const u8 *row = vram_at(e->obj_vram + (off & e->obj_mask));
                if (!row) continue;
                int i0 = sx < 0 ? -sx : 0, i1 = sx > 248 ? 256 - sx : 8;
                if (c256) {
                    if ((rd32(row) | rd32(row + 4)) == 0) continue;
                    for (int i = i0; i < i1; i++) {
                        u8 ci = row[hflip ? 7 - i : i];
                        if (ci) obj_pixel(sx + i, opal[ci], mode, prio, pal);
                    }
                } else {
                    u32 bits = rd32(row);
                    if (!bits) continue;
                    if (hflip) {
                        bits = __builtin_bswap32(bits);
                        bits = (bits & 0x0F0F0F0Fu) << 4 | ((bits >> 4) & 0x0F0F0F0Fu);
                    }
                    bits >>= 4 * i0;
                    for (int i = i0; i < i1; i++, bits >>= 4)
                        if (bits & 15) obj_pixel(sx + i, opal[bits & 15], mode, prio, pal);
                }
            }
            continue;
        }

        for (int px = 0; px < bw; px++) {
            int sx = x0 + px;
            if (sx < 0) continue;
            if (sx >= 256) break;
            int tx, ty;
            if (affine) {
                int cx = px - bw / 2, cy = dy - bh / 2;
                tx = ((pa * cx + pb * cy) >> 8) + w / 2;
                ty = ((pc * cx + pd * cy) >> 8) + h / 2;
                if (tx < 0 || ty < 0 || tx >= w || ty >= h) continue;
            } else {
                tx = (a1 & 0x1000) ? w - 1 - px : px;
                ty = (a1 & 0x2000) ? h - 1 - dy : dy;
            }
            u16 color;
            if (mode == 3) {
                color = obj16(e, base + (u32)ty * row_tiles + (u32)tx * 2);
                if (!(color & 0x8000)) continue;
            } else {
                u32 t = (u32)(ty >> 3), u = (u32)(tx >> 3);
                if (c256) {
                    u32 off = row_tiles ? base + (t * row_tiles + u) * 64 : base + t * 1024 + u * 64;
                    u8 ci = obj8(e, off + (ty & 7) * 8 + (tx & 7));
                    if (!ci) continue;
                    color = ext ? rd16(ext + (pal * 256 + ci) * 2) : rd16(e->obj_pal + ci * 2);
                } else {
                    u32 off = row_tiles ? base + (t * row_tiles + u) * 32 : base + t * 1024 + u * 32;
                    u8 b = obj8(e, off + (ty & 7) * 4 + (tx & 7) / 2);
                    u8 ci = (tx & 1) ? b >> 4 : b & 15;
                    if (!ci) continue;
                    color = rd16(e->obj_pal + (pal * 16 + ci) * 2);
                }
            }
            obj_pixel(sx, color, mode, prio, pal);
        }
    }
}

/* ---------------------------------------------------------------------------------------------
 * Windows */

static bool in_range(u16 reg, int v) {
    int lo = reg >> 8, hi = reg & 0xFF;
    return lo <= hi ? (v >= lo && v < hi) : (v >= lo || v < hi);
}

static void build_windows(const Engine *e, int line, u32 dispcnt) {
    if (!(dispcnt & 0xE000)) {
        memset(win_mask, 0x3F, sizeof win_mask);
        return;
    }
    u16 winin = R16(e, 0x48), winout = R16(e, 0x4A);
    memset(win_mask, winout & 0x3F, sizeof win_mask);
    if (dispcnt & (1 << 15))
        for (int x = 0; x < 256; x++)
            if (obj_window[x]) win_mask[x] = (winout >> 8) & 0x3F;
    for (int w = 1; w >= 0; w--) {
        if (!(dispcnt & (1 << (13 + w))) || !in_range(R16(e, 0x44 + 2 * w), line)) continue;
        u16 hreg = R16(e, 0x40 + 2 * w);
        u8 mask = (winin >> (8 * w)) & 0x3F;
        for (int x = 0; x < 256; x++)
            if (in_range(hreg, x)) win_mask[x] = mask;
    }
}

/* ---------------------------------------------------------------------------------------------
 * Composition */

static inline u16 blend(u16 a, u16 b, u32 eva, u32 evb) {
    u32 r = ((a & 31) * eva + (b & 31) * evb) >> 4;
    u32 g = (((a >> 5) & 31) * eva + ((b >> 5) & 31) * evb) >> 4;
    u32 bl = (((a >> 10) & 31) * eva + ((b >> 10) & 31) * evb) >> 4;
    return (u16)((r > 31 ? 31 : r) | (g > 31 ? 31 : g) << 5 | (bl > 31 ? 31 : bl) << 10);
}

/* Brightness up (mode 1) or down (mode 2) by evy/16, through a table per colour channel. */
typedef struct { u16 r[32], g[32], b[32]; } Fade;

static void fade_init(Fade *f, int mode, u32 evy) {
    for (u32 v = 0; v < 32; v++) {
        u32 o = mode == 1 ? v + (((31 - v) * evy) >> 4) : v - ((v * evy) >> 4);
        f->r[v] = (u16)o;
        f->g[v] = (u16)(o << 5);
        f->b[v] = (u16)(o << 10);
    }
}

static inline u16 fade(const Fade *f, u16 c) { return f->r[c & 31] | f->g[(c >> 5) & 31] | f->b[(c >> 10) & 31]; }

/* Composition: the layers are painted back to front, keeping for each pixel the colour (without
 * bit 15) and layer of the top one, and of the one under it when blending needs it. */
static u16 top_cbuf[8 + 256 + 8], under_c[256];
static u8 top_lbuf[8 + 256 + 8], under_l[256];
#define top_c (top_cbuf + 8)
#define top_l (top_lbuf + 8)

static inline __attribute__((always_inline)) void paint(const u16 *src, const u8 *prios, int prio, int layer,
                                                        bool windows, bool second) {
    u8 bit = (u8)(1 << layer);
    for (int x = 0; x < 256; x++) {
        u16 c = src[x];
        if (!(c & 0x8000)) continue;
        if (prios && prios[x] != prio) continue;
        if (windows && !(win_mask[x] & bit)) continue;
        if (second) {
            under_c[x] = top_c[x];
            under_l[x] = top_l[x];
        }
        top_c[x] = c & 0x7FFF;
        top_l[x] = (u8)layer;
    }
}

static void paint_layer(const u16 *src, const u8 *prios, int prio, int layer, bool windows, bool second) {
    if (windows) {
        if (second) paint(src, prios, prio, layer, true, true);
        else paint(src, prios, prio, layer, true, false);
    } else {
        if (second) paint(src, prios, prio, layer, false, true);
        else paint(src, prios, prio, layer, false, false);
    }
}

static void render_graphics(Engine *e, int line, u32 dispcnt, u16 *out) {
    int mode = dispcnt & 7;
    int types[4];
    u8 prio[4];
    for (int n = 0; n < 4; n++) {
        types[n] = bg_types[mode][n];
        if (n == 0 && types[n] != BG_3D && (dispcnt & 8) && e->id == 0) types[n] = BG_3D;
        if (types[n] == BG_3D && e->id != 0) types[n] = BG_NONE;
        if (!(dispcnt & (0x100u << n))) types[n] = BG_NONE;
        prio[n] = R16(e, 0x08 + 2 * n) & 3;
    }
    render_objs(e, line, dispcnt);
    bool objs_on = dispcnt & (1 << 12);
    build_windows(e, line, dispcnt);
    bool windows = dispcnt & 0xE000;

    u16 bldcnt = R16(e, 0x50), bldalpha = R16(e, 0x52);
    u32 effect = (bldcnt >> 6) & 3;
    u32 eva = bldalpha & 31, evb = (bldalpha >> 8) & 31, evy = R16(e, 0x54) & 31;
    if (eva > 16) eva = 16;
    if (evb > 16) evb = 16;
    if (evy > 16) evy = 16;
    u16 backdrop = rd16(e->bg_pal) & 0x7FFF;
    bool second = effect == 1 || (objs_on && obj_blended);
    /* without windows nor blending, the text BGs go straight to the composition */
    bool direct = !windows && !second;

    bool drawn[4] = {false, false, false, false};
    for (int n = 0; n < 4; n++) {
        if (types[n] == BG_NONE || (direct && types[n] == BG_TEXT)) continue;
        if (types[n] == BG_3D) {
            /* The 3D picture is not drawn yet: only its clear colour, which covers the
             * backdrop as on the console when no polygon is there. */
            diag_hit(DIAG_3D_SHOWN);
            u16 clear = gpu3d_clear_color();
            u16 *d = bg_line(n);
            for (int x = 0; x < 256; x++) d[x] = clear;
            drawn[n] = (clear & 0x8000) != 0;
            continue;
        }
        memset(bg_buf[n], 0, sizeof bg_buf[n]);
        if (types[n] == BG_TEXT) {
            drawn[n] = bg_text(e, n, line, dispcnt, bg_line(n));
        } else {
            bg_affine(e, n, types[n], dispcnt, bg_line(n));
            drawn[n] = true;
        }
    }

    for (int x = 0; x < 256; x++) top_c[x] = backdrop;
    memset(top_l, LAYER_BACKDROP, 256);
    if (second) {
        memcpy(under_c, top_c, sizeof under_c);
        memset(under_l, LAYER_BACKDROP, sizeof under_l);
    }
    /* back to front: for each priority, BG3..BG0 then the OBJs of it */
    for (int p = 3; p >= 0; p--) {
        for (int n = 3; n >= 0; n--) {
            if (types[n] == BG_NONE || prio[n] != p) continue;
            if (direct && types[n] == BG_TEXT) bg_text_direct(e, n, line, dispcnt, top_c, top_l);
            else if (drawn[n]) paint_layer(bg_line(n), NULL, 0, n, windows, second);
        }
        if (objs_on && (obj_prios & (1 << p))) paint_layer(obj_color, obj_prio, p, LAYER_OBJ, windows, second);
    }

    if (!effect && !second) {
        memcpy(out, top_c, 256 * sizeof *out);
        return;
    }
    Fade f;
    if (effect >= 2) fade_init(&f, (int)effect - 1, evy);
    for (int x = 0; x < 256; x++) {
        u16 c1 = top_c[x], c = c1;
        int l1 = top_l[x];
        u8 wm = win_mask[x];
        bool over = second && (bldcnt & (0x100 << under_l[x]));
        if (l1 == LAYER_OBJ && (obj_flags[x] & (OBJF_SEMI | OBJF_BITMAP)) && over) {
            if (obj_flags[x] & OBJF_BITMAP) c = blend(c1, under_c[x], obj_alpha[x], 16 - obj_alpha[x]);
            else c = blend(c1, under_c[x], eva, evb);
        } else if ((wm & 0x20) && (bldcnt & (1 << l1))) {
            if (effect == 1 && over) c = blend(c1, under_c[x], eva, evb);
            else if (effect >= 2) c = fade(&f, c1);
        }
        out[x] = c;
    }
}

static void master_brightness(const Engine *e, u16 *out) {
    u16 mb = R16(e, 0x6C);
    u32 f = mb & 31, mode = mb >> 14;
    if (f > 16) f = 16;
    if (!f || (mode != 1 && mode != 2)) return;
    Fade t;
    fade_init(&t, (int)mode, f);
    for (int x = 0; x < 256; x++) out[x] = fade(&t, out[x]);
}

/* ---------------------------------------------------------------------------------------------
 * Lines */

static void latch_affine(Engine *e, int i, bool x, bool y) {
    u32 p = 0x28 + 0x10 * i;
    if (x) e->ref_x[i] = (s32)(R32(e, p) << 4) >> 4;          /* 28-bit signed, 8 fraction bits */
    if (y) e->ref_y[i] = (s32)(R32(e, p + 4) << 4) >> 4;
}

void gpu2d_affine_written(u32 off) {
    Engine *e = &engines[(off >> 12) & 1];
    u32 r = off & 0xFFF;
    int i = r >= 0x38;
    u32 p = 0x28 + 0x10 * i;
    latch_affine(e, i, r < p + 4, r >= p + 4);
}

static void engine_line(Engine *e, int line) {
    u16 *out = &g_screen[e->id][line * 256];
    if (line == 0) {
        latch_affine(e, 0, true, true);
        latch_affine(e, 1, true, true);
    }
    u32 dispcnt = R32(e, 0);
    u16 powcnt = (u16)io_reg16(0x304);
    int display = (dispcnt >> 16) & (e->id == 0 ? 3 : 1);
    if (line == 0) {
        if (display == 3) diag_hit(DIAG_MAIN_MEM_DISPLAY);
        if (display == 1 && R16(e, 0x4C)) {   /* MOSAIC set, and a displayed layer asks for it */
            bool mosaic = false;
            for (int n = 0; n < 4; n++)
                if ((dispcnt & (0x100u << n)) && (R16(e, 0x08 + 2 * n) & 0x40)) mosaic = true;
            if (mosaic) diag_hit(DIAG_MOSAIC);
        }
    }
    if (g_gpu2d_skip) {
        /* not drawn; the reference points still move on */
    } else if (!(powcnt & 1) || !(powcnt & (e->id == 0 ? 0x002 : 0x200))) {
        memset(out, 0, 256 * sizeof *out);
    } else if (display == 0 || (display == 1 && (dispcnt & 0x80))) {
        for (int x = 0; x < 256; x++) out[x] = 0x7FFF;           /* off, or forced blank: white */
    } else if (display == 2) {
        const u8 *src = g_vram + 0x20000 * ((dispcnt >> 18) & 3) + line * 512;
        for (int x = 0; x < 256; x++) out[x] = rd16(src + 2 * x) & 0x7FFF;
        master_brightness(e, out);
    } else if (display == 3) {
        memset(out, 0, 256 * sizeof *out);                         /* main memory display: unused */
    } else {
        render_graphics(e, line, dispcnt, out);
        master_brightness(e, out);
    }
    for (int i = 0; i < 2; i++) {
        e->ref_x[i] += (s16)R16(e, 0x22 + 0x10 * i);
        e->ref_y[i] += (s16)R16(e, 0x26 + 0x10 * i);
    }
}

void gpu2d_line(int line) {
    engine_line(&engines[0], line);
    engine_line(&engines[1], line);
}

int gpu2d_top_engine(void) { return (io_reg16(0x304) & 0x8000) ? 0 : 1; }

/* State of both engines in the log (with the screenshots of test runs). */
void gpu2d_describe(void) {
    static const char *type_names[] = {"-", "texte", "affine", "étendu", "grand", "3D"};
    LOGI("gpu2d", "POWCNT1 %04X, VRAMCNT A-I %02X %02X %02X %02X %02X %02X %02X %02X %02X", io_reg16(0x304),
         g_vramcnt[0], g_vramcnt[1], g_vramcnt[2], g_vramcnt[3], g_vramcnt[4], g_vramcnt[5], g_vramcnt[6],
         g_vramcnt[7], g_vramcnt[8]);
    for (int i = 0; i < 2; i++) {
        const Engine *e = &engines[i];
        u32 d = R32(e, 0);
        LOGI("gpu2d", "moteur %c : DISPCNT %08X (mode %u, affichage %u), BLDCNT %04X BLDALPHA %04X BLDY %04X, "
             "luminosité %04X, fenêtres %04X %04X", 'A' + i, d, d & 7, (d >> 16) & 3, R16(e, 0x50), R16(e, 0x52),
             R16(e, 0x54), R16(e, 0x6C), R16(e, 0x48), R16(e, 0x4A));
        for (int n = 0; n < 4; n++) {
            int t = bg_types[d & 7][n];
            if (n == 0 && (d & 8) && i == 0) t = BG_3D;
            LOGI("gpu2d", "  BG%d %s %s : CNT %04X, décalage %d,%d", n, type_names[t], (d >> (8 + n)) & 1 ? "affiché" : "caché",
                 R16(e, 8 + 2 * n), R16(e, 0x10 + 4 * n), R16(e, 0x12 + 4 * n));
        }
    }
}
