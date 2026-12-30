/* The two 2D engines of the DS, drawn in software one line at a time.
 *
 * Engine A (registers at 0x04000000) and engine B (0x04001000) each make a 256x192 picture
 * from up to four backgrounds and 128 sprites (OBJ), with windows, blending and a master
 * brightness. time.c reaches the HBlank of each visible line; io.c then calls gpu2d_line,
 * which takes the registers of the line, so registers the game changes during the frame
 * (HBlank DMA, VCount interrupts) show up on the right lines, as on the console.
 *
 * The line is drawn from them at once (PC, Old 3DS). On the New 3DS, a thread on the third core
 * draws the frame while the game computes the next one: at the VBlank (gpu2d_vblank), before the
 * game changes anything for the next frame, the graphics memory the 2D reads (the VRAM pages of
 * the backgrounds and sprites, the extended palettes, the palettes, the OAM) is copied, and the
 * thread draws the 192 lines from that copy and from the registers taken at each HBlank. The
 * screens then show a frame one VBlank later than the game made it; the game no longer waits
 * for the drawing (it used to, a third of its time).
 *
 * Each engine writes its lines to g_screen[engine], in the DS colour format (15 bits, red in
 * the low bits). POWCNT1 bit 15 says which engine goes to the top screen (gpu2d_top_engine).
 *
 * When the platform runs late, it skips drawing some frames (g_gpu2d_skip): g_screen then keeps
 * the last frame drawn.
 *
 * The 3D picture (BG0 of engine A when DISPCNT bit 3 is set) comes from render3d.c, with its
 * alpha: a translucent 3D pixel blends with the layer under it when that one is a second
 * target of the blending, as on the console. When the GPU puts the screens together (g_direct3d, New
 * 3DS), engine A's lines go to g_overlay instead, as what lies over the 3D and under it, and only
 * the lines that changed are drawn again (find_dirty).
 *
 * Not drawn yet: mosaic, display capture and main memory display. What the game uses of them is
 * counted for the session report (diag.c). */

#include <stdlib.h>
#include <string.h>

#include "gx.h"
#include "runtime.h"

#ifdef __3DS__
#include <3ds.h>

#include "platform.h"
#endif

u16 g_screen[2][192 * 256];
u8 g_pure3d[192 * 256], g_pure3d_line[192];
u32 g_side3d[192];
bool g_gpu2d_skip;
u32 g_speed_halves = 2;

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
    const u16 *r;             /* its registers (0x00-0x6F) for the line being drawn */
    u32 bg_vram, bg_mask;     /* BG area and its size - 1 */
    u32 obj_vram, obj_mask;
    const u8 *bg_pal, *obj_pal;
    const u8 *oam;
    s32 ref_x[2], ref_y[2];   /* BG2 and BG3 internal reference points (affine), for the line */
} Engine;

static Engine engines[2] = {
    {0, NULL, 0x06000000, 0x7FFFF, 0x06400000, 0x3FFFF, g_palette, g_palette + 0x200, g_oam, {0}, {0}},
    {1, NULL, 0x06200000, 0x1FFFF, 0x06600000, 0x1FFFF, g_palette + 0x400, g_palette + 0x600, g_oam + 0x400,
     {0}, {0}},
};

/* What the drawing reads the graphics memory through: the live memory, or the copy made at the
 * VBlank (snapshot). vtab: the pages of 0x06000000-0x068FFFFF. */
#define VPAGE_FIRST (0x06000000u >> PAGE_SHIFT)
#define VPAGES ((0x06900000u - 0x06000000u) >> PAGE_SHIFT)
#define VPAGE_SIZE (1u << PAGE_SHIFT)
static u8 *const *vtab = g_rpage + VPAGE_FIRST;
static const u8 *vcnt = g_vramcnt;
static const u8 *vbase = g_vram;
static bool copying;          /* the drawing reads the copy made at the VBlank (gpu2d_vblank) */
static bool async;            /* drawn by a thread of the third core (gpu2d_init) */
volatile u8 g_core2_2d;       /* what that thread does, for the sampler (runtime.h) */

/* What a line is drawn from, taken at its HBlank. */
typedef struct {
    u16 regs[2][0x38];        /* 0x04000000-0x0400006F and 0x04001000-0x0400106F */
    u16 powcnt;               /* POWCNT1 */
    u16 clear3d;              /* gpu3d_clear_color() */
    s32 ref_x[2][2], ref_y[2][2];
} LineRegs;

/* A frame: its lines, and whether it is drawn at all (g_gpu2d_skip). Two: the game takes the
 * lines of one while the thread draws the other. */
typedef struct {
    LineRegs lines[192];
    bool skip;
    u32 list_seq;   /* the newest 3D list handed over at its VBlank: the one it shows (3DS) */
} FrameRegs;
static bool new_3d;           /* the frame drawn last shows a 3D picture not shown before */
static FrameRegs frames[2];
static int taking;            /* the frame whose lines the game takes */
static u16 line_clear3d;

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

static inline u16 R16(const Engine *e, u32 off) { return e->r[off >> 1]; }
static inline u32 R32(const Engine *e, u32 off) { return e->r[off >> 1] | (u32)e->r[(off >> 1) + 1] << 16; }
static inline u16 rd16(const u8 *p) { return (u16)(p[0] | (p[1] << 8)); }
static inline u32 rd32(const u8 *p) {
    u32 v;
    memcpy(&v, p, 4);
    return v;
}

/* The VRAM at a DS address, valid up to the end of its 16 KiB page (a tile row or a row of a
 * map never crosses one), or NULL where nothing is mapped. */
static inline const u8 *vram_at(u32 addr) {
    const u8 *p = vtab[(addr >> PAGE_SHIFT) - VPAGE_FIRST];
    return p ? p + (addr & PAGE_MASK) : NULL;
}

static inline u8 vram8(u32 addr) {
    const u8 *p = vtab[(addr >> PAGE_SHIFT) - VPAGE_FIRST];
    return p ? p[addr & PAGE_MASK] : 0;
}
static inline u16 vram16(u32 addr) {
    const u8 *p = vtab[(addr >> PAGE_SHIFT) - VPAGE_FIRST];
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

static bool bank_mode(int bank, int mst) { return (vcnt[bank] & 0x87) == (0x80 | mst); }

/* One of the four 8 KiB slots of BG extended palettes (16 palettes of 256 colours). */
static const u8 *bg_ext_palette(const Engine *e, int slot) {
    if (e->id == 0) {
        if (bank_mode(4, 4)) return vbase + bank_offset[4] + 0x2000 * slot;
        for (int b = 5; b <= 6; b++) {
            int first = (vcnt[b] >> 3) & 1 ? 2 : 0;
            if (bank_mode(b, 4) && slot >= first && slot < first + 2)
                return vbase + bank_offset[b] + 0x2000 * (slot - first);
        }
    } else if (bank_mode(7, 2)) {
        return vbase + bank_offset[7] + 0x2000 * slot;
    }
    return zero_palette;
}

static const u8 *obj_ext_palette(const Engine *e) {
    if (e->id == 0) {
        if (bank_mode(5, 5)) return vbase + bank_offset[5];
        if (bank_mode(6, 5)) return vbase + bank_offset[6];
        if (bank_mode(4, 5)) return vbase + bank_offset[4];
    } else if (bank_mode(8, 3)) {
        return vbase + bank_offset[8];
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

/* The OBJs that cover each line of the frame, when the OAM does not change during it (drawn from
 * the copy made at the VBlank): decoded once per frame instead of 128 OBJs read at each line.
 * Bit i of obj_on_line[engine][line]: OBJ i is on the line. */
static u32 obj_on_line[2][192][4];
static bool obj_lines_ready[2];

/* How tall OBJ `o` is on the screen (0: not shown). */
static int obj_height(const u8 *o) {
    u16 a0 = rd16(o), a1 = rd16(o + 2);
    bool affine = a0 & 0x100;
    if (!affine && (a0 & 0x200)) return 0;   /* hidden */
    int shape = a0 >> 14, sz = a1 >> 14;
    if (shape == 3) return 0;
    int h = obj_h[shape][sz];
    return affine && (a0 & 0x200) ? h * 2 : h;
}

static void obj_lines_build(const Engine *e) {
    u32 (*on)[4] = obj_on_line[e->id];
    memset(on, 0, sizeof obj_on_line[0]);
    for (int i = 0; i < 128; i++) {
        const u8 *o = e->oam + 8 * i;
        int bh = obj_height(o);
        int y = rd16(o) & 0xFF;
        for (int dy = 0; dy < bh; dy++) {
            int line = (y + dy) & 0xFF;
            if (line < 192) on[line][i >> 5] |= 1u << (i & 31);
        }
    }
    obj_lines_ready[e->id] = true;
}

static void render_obj(const Engine *e, int i, int line, u32 dispcnt, const u8 *ext);

static void render_objs(const Engine *e, int line, u32 dispcnt) {
    memset(obj_color, 0, sizeof obj_color);
    memset(obj_flags, 0, sizeof obj_flags);
    memset(obj_window, 0, sizeof obj_window);
    obj_prios = 0;
    obj_blended = false;
    if (!(dispcnt & (1 << 12)) && !(dispcnt & (1 << 15))) return;
    const u8 *ext = (dispcnt & (1u << 31)) ? obj_ext_palette(e) : NULL;
    if (copying) {   /* only the OBJs on this line, in OAM order */
        if (!obj_lines_ready[e->id]) obj_lines_build(e);
        const u32 *on = obj_on_line[e->id][line];
        for (int w = 0; w < 4; w++)
            for (u32 bits = on[w]; bits; bits &= bits - 1) render_obj(e, w * 32 + __builtin_ctz(bits), line, dispcnt, ext);
        return;
    }
    for (int i = 0; i < 128; i++) render_obj(e, i, line, dispcnt, ext);
}

static void render_obj(const Engine *e, int i, int line, u32 dispcnt, const u8 *ext) {
    {
        const u8 *o = e->oam + 8 * i;
        u16 a0 = rd16(o), a1 = rd16(o + 2), a2 = rd16(o + 4);
        bool affine = a0 & 0x100;
        if (!affine && (a0 & 0x200)) return;            /* hidden */
        int mode = (a0 >> 10) & 3, shape = a0 >> 14, sz = a1 >> 14;
        if (shape == 3) return;
        int w = obj_w[shape][sz], h = obj_h[shape][sz];
        int bw = w, bh = h;
        if (affine && (a0 & 0x200)) { bw *= 2; bh *= 2; } /* double size */
        int dy = (line - (a0 & 0xFF)) & 0xFF;
        if (dy >= bh) return;
        int x0 = a1 & 0x1FF;
        if (x0 >= 256) x0 -= 512;
        u32 tile = a2 & 0x3FF;
        int prio = (a2 >> 10) & 3, pal = a2 >> 12;
        if (mode == 3 && pal == 0) return;               /* bitmap OBJ with alpha 0 */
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
            return;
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
    for (int x0 = 0; x0 < 256; x0 += 4) {
        u32 a, b;   /* four pixels with nothing drawn: skipped at once (sparse layers, sprites) */
        memcpy(&a, src + x0, 4);
        memcpy(&b, src + x0 + 2, 4);
        if (!((a | b) & 0x80008000u)) continue;
        for (int x = x0; x < x0 + 4; x++) {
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
}

/* Each case its own loop: the tests that do not change along the line are out of it. */
static void paint_layer(const u16 *src, const u8 *prios, int prio, int layer, bool windows, bool second) {
    switch ((prios ? 4 : 0) | (windows ? 2 : 0) | (second ? 1 : 0)) {
    case 0: paint(src, NULL, prio, layer, false, false); break;
    case 1: paint(src, NULL, prio, layer, false, true); break;
    case 2: paint(src, NULL, prio, layer, true, false); break;
    case 3: paint(src, NULL, prio, layer, true, true); break;
    case 4: paint(src, prios, prio, layer, false, false); break;
    case 5: paint(src, prios, prio, layer, false, true); break;
    case 6: paint(src, prios, prio, layer, true, false); break;
    default: paint(src, prios, prio, layer, true, true); break;
    }
}

#ifdef __3DS__
/* With g_direct3d the GPU puts engine A's picture together: a line gives what lies over the 3D
 * (g_overlay.over), and what lies under it. */
static u16 below[256];        /* what was drawn under the 3D layer */
static bool line_3d;          /* the 3D layer is on this line */

static inline u32 over_word(u32 c, u32 f, u32 alpha) {   /* a DS colour times f/16 */
    u32 r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    r = (r << 3 | r >> 2) * f >> 4;
    g = (g << 3 | g >> 2) * f >> 4;
    b = (b << 3 | b >> 2) * f >> 4;
    return r << 24 | g << 16 | b << 8 | alpha;
}

static inline u32 cover(u32 f) { return (255 * f) >> 4; }   /* f/16 as an alpha */

/* The 3D brighter (mode 1) or darker (2) by f/16: white or black over it, colour times alpha. */
static inline u32 veil(u32 mode, u32 f) {
    u32 a = cover(f);
    return mode == 1 ? a << 24 | a << 16 | a << 8 | a : a;
}

/* What a line of the overlay has, kept with it: a line that did not change is not drawn again. */
enum { OVER_ANY = 1, OVER_SEEN = 2, OVER_BLENDS = 4 };
static u8 over_has[192];

static void over_line(int line, u32 bldcnt, u32 effect, u32 eva, u32 evb, u32 evy, bool second) {
    u32 *o = &g_overlay.over[line * 256];
    u32 any = 0, seen = 0;
    Fade f;
    if (effect >= 2) fade_init(&f, (int)effect - 1, evy);
    const bool plain = !effect && !obj_blended;
    for (int x = 0; x < 256; x++) {
        const int l1 = top_l[x];
        const u16 c = top_c[x];
        u32 v;
        if (plain) {
            v = l1 == 0 ? 0 : over_word(c, 16, 255);
        } else {
            const u8 wm = win_mask[x];
            const bool effect_on = (wm & 0x20) && (bldcnt & (1u << l1));
            const bool mixes = second && (bldcnt & (0x100u << under_l[x]));
            u32 ea = 16, eb = 0;
            bool faded = false;
            if (l1 == LAYER_OBJ && (obj_flags[x] & (OBJF_SEMI | OBJF_BITMAP)) && mixes) {
                ea = (obj_flags[x] & OBJF_BITMAP) ? obj_alpha[x] : eva;
                eb = (obj_flags[x] & OBJF_BITMAP) ? 16u - obj_alpha[x] : evb;
            } else if (effect_on && effect == 1 && mixes) {
                ea = eva;
                eb = evb;
            } else if (effect_on && effect >= 2) {
                faded = true;
            }
            if (l1 == 0) {
                if (faded) v = veil(effect - 1, evy);
                else if (ea != 16 || eb) v = over_word(under_c[x], eb, cover(16 - ea));
                else v = 0;
            } else if (faded) {
                v = over_word(fade(&f, c), 16, 255);
            } else if (ea == 16 && !eb) {
                v = over_word(c, 16, 255);
            } else if (under_l[x] == 0) {
                v = over_word(c, ea, cover(16 - eb));
            } else {
                v = over_word(blend(c, under_c[x], ea, eb), 16, 255);
            }
        }
        o[x] = v;
        any |= v;
        seen |= (v & 0xFF) != 0xFF;
    }
    over_has[line] = (u8)((any ? OVER_ANY : 0) | (seen ? OVER_SEEN : 0));
    u32 *left = &g_overlay.over[192 * 256 + line], *right = left + 256;
    *left = top_l[0] == 0 ? o[0] : 0xFF;
    *right = top_l[255] == 0 ? o[255] : 0xFF;
    if (line_3d) {
        if (bldcnt & 0x3E00) over_has[line] |= OVER_BLENDS;
        u16 *u = &g_overlay.under[line * 256];
        for (int x = 0; x < 256; x++) {
            u32 c = below[x], g = (c >> 5) & 31;
            u[x] = (u16)((c & 31) << 11 | g << 6 | g >> 4 << 5 | ((c >> 10) & 31));
        }
    }
}

/* A line of engine A without the 3D (screen off, picture straight from the VRAM...). */
static void over_solid(int line, const u16 *c) {
    u32 *o = &g_overlay.over[line * 256];
    for (int x = 0; x < 256; x++) o[x] = over_word(c[x], 16, 255);
    o[192 * 256 - line * 256 + line] = o[193 * 256 - line * 256 + line] = 0xFF;
    over_has[line] = OVER_ANY;
}

/* The master brightness, on the whole line, the 3D included. */
static void over_brightness(int line, u32 mode, u32 f) {
    u32 *o = &g_overlay.over[line * 256], add = mode == 1 ? cover(f) : 0, inv = 16 - f;
    for (int x = 0; x < 258; x++) {
        u32 *p = x < 256 ? &o[x] : &g_overlay.over[(192 + x - 256) * 256 + line], v = *p, w = 0;
        for (int s = 8; s < 32; s += 8) w |= ((((v >> s) & 0xFF) * inv >> 4) + add) << s;
        *p = w | (((v & 0xFF) * inv >> 4) + cover(f));
    }
    over_has[line] |= OVER_ANY;
}
#endif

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
#ifndef __3DS__
    {   /* DQIX_2D_INFO=<frame>: what each engine draws at line 100 of that frame */
        static long info_frame = -2;
        if (info_frame == -2) info_frame = getenv("DQIX_2D_INFO") ? atol(getenv("DQIX_2D_INFO")) : -1;
        if (line == 100 && (long)g_frame == info_frame) {
            int on = 0;
            for (int i = 0; i < 128; i++) {
                const u8 *o = e->oam + 8 * i;
                int bh = obj_height(o), dy = (line - (rd16(o) & 0xFF)) & 0xFF;
                if (bh && dy < bh) on++;
            }
            LOGI("2d", "moteur %d : DISPCNT %08X BG0-3 %04X %04X %04X %04X BLDCNT %04X WIN %d, %d sprites sur la ligne",
                 e->id, dispcnt, R16(e, 8), R16(e, 10), R16(e, 12), R16(e, 14), R16(e, 0x50), (dispcnt >> 13) & 7, on);
        }
    }
#endif
    g_core2_2d = C2_2D_OBJS;
    render_objs(e, line, dispcnt);
    bool objs_on = dispcnt & (1 << 12);
    build_windows(e, line, dispcnt);
    g_core2_2d = C2_2D_BGS;
    bool windows = dispcnt & 0xE000;

    u16 bldcnt = R16(e, 0x50), bldalpha = R16(e, 0x52);
    u32 effect = (bldcnt >> 6) & 3;
    u32 eva = bldalpha & 31, evb = (bldalpha >> 8) & 31, evy = R16(e, 0x54) & 31;
    if (eva > 16) eva = 16;
    if (evb > 16) evb = 16;
    if (evy > 16) evy = 16;
    u16 backdrop = rd16(e->bg_pal) & 0x7FFF;
    const u8 *alpha3d = NULL;   /* the 3D layer's alpha, when it is on this line */
    /* The layers that can be under a blended pixel (second targets, the backdrop included):
     * without any on, nothing blends, and the layer under each pixel is not needed. */
    u32 shown = 0x20 | (objs_on ? 0x10 : 0);
    for (int n = 0; n < 4; n++)
        if (types[n] != BG_NONE) shown |= 1u << n;
    bool second = ((bldcnt >> 8) & shown) && (effect == 1 || (objs_on && obj_blended) || (types[0] == BG_3D));
    /* without windows nor blending, the text BGs go straight to the composition */
    bool direct = !windows && !second;

    bool drawn[4] = {false, false, false, false};
    for (int n = 0; n < 4; n++) {
        if (types[n] == BG_NONE || (direct && types[n] == BG_TEXT)) continue;
        if (types[n] == BG_3D) {
            u16 *d = bg_line(n);
#ifdef __3DS__
            if (g_direct3d) {   /* (its place; the GPU has the picture) */
                for (int x = 0; x < 256; x++) d[x] = 0x8000;
                drawn[n] = line_3d = true;
                continue;
            }
#endif
            const u16 *src = render3d_line(line, &alpha3d);
            if (src) {
                memcpy(d, src, 256 * sizeof *d);
                drawn[n] = true;
            } else {   /* no 3D frame yet: its clear colour */
                u16 clear = line_clear3d;
                for (int x = 0; x < 256; x++) d[x] = clear;
                drawn[n] = (clear & 0x8000) != 0;
            }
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

    g_core2_2d = C2_2D_COMPOSE;
    for (int x = 0; x < 256; x++) top_c[x] = backdrop;
    memset(top_l, LAYER_BACKDROP, 256);
    if (second) {
        memcpy(under_c, top_c, sizeof under_c);
        memset(under_l, LAYER_BACKDROP, sizeof under_l);
    }
    g_core2_2d = C2_2D_PAINT;
    /* back to front: for each priority, BG3..BG0 then the OBJs of it */
    for (int p = 3; p >= 0; p--) {
        for (int n = 3; n >= 0; n--) {
            if (types[n] == BG_NONE || prio[n] != p) continue;
#ifdef __3DS__
            if (g_direct3d && types[n] == BG_3D) memcpy(below, top_c, sizeof below);
#endif
            if (direct && types[n] == BG_TEXT) bg_text_direct(e, n, line, dispcnt, top_c, top_l);
            else if (drawn[n]) paint_layer(bg_line(n), NULL, 0, n, windows, second);
        }
        if (objs_on && (obj_prios & (1 << p))) paint_layer(obj_color, obj_prio, p, LAYER_OBJ, windows, second);
    }

    g_core2_2d = C2_2D_FINAL;
#ifdef __3DS__
    if (g_direct3d && e->id == 0) {
        over_line(line, bldcnt, effect, eva, evb, evy, second);
        return;
    }
#endif
    /* the pixels left as the 3D layer made them (g_pure3d), when the screens can show it at their size */
    u8 *pure = g_hires3d && e->id == 0 && types[0] == BG_3D ? &g_pure3d[line * 256] : NULL;
    const u8 *flat = pure ? render3d_flat_line(line) : NULL;   /* (shown enlarged: text, icons) */
    u32 *side = pure && g_wide3d ? &g_side3d[line] : NULL;   /* (the 3D at the edges, for a wide screen's sides) */
    if (!second && effect <= 1) {   /* (alpha blending needs a layer under) */
        memcpy(out, top_c, 256 * sizeof *out);
        if (side) *side = (top_l[0] == 0 ? 1u : 0u) | (top_l[255] == 0 ? 1u : 0u) << 2;
        if (pure) {
            int n = 0;
            if (flat)
                for (int x = 0; x < 256; x++) n += pure[x] = top_l[x] == 0 && !flat[x];
            else
                for (int x = 0; x < 256; x++) n += pure[x] = top_l[x] == 0;
            g_pure3d_line[line] = n == 256 ? 2 : n ? 1 : 0;
        }
        return;
    }
    Fade f;
    if (effect >= 2) fade_init(&f, (int)effect - 1, evy);
    /* the top layers that can change a pixel: first targets of the effect, the sprites when
     * some are semi-transparent, the 3D with its alpha; the others are copied as they are */
    u32 cand = (effect ? bldcnt & 0x3F : 0) | (obj_blended ? 1u << LAYER_OBJ : 0) | (alpha3d ? 1u : 0);
    int n_pure = 0;
    for (int x = 0; x < 256; x++) {
        u16 c1 = top_c[x], c = c1;
        int l1 = top_l[x];
        bool changed = false, faded = false;
        if (!((cand >> l1) & 1)) {
            out[x] = c1;
        } else {
            u8 wm = win_mask[x];
            bool over = second && (bldcnt & (0x100 << under_l[x]));
            changed = true;
            if (l1 == LAYER_OBJ && (obj_flags[x] & (OBJF_SEMI | OBJF_BITMAP)) && over) {
                if (obj_flags[x] & OBJF_BITMAP) c = blend(c1, under_c[x], obj_alpha[x], 16 - obj_alpha[x]);
                else c = blend(c1, under_c[x], eva, evb);
            } else if (l1 == 0 && alpha3d && alpha3d[x] < 31 && over) {   /* translucent 3D pixel */
                u32 a = (alpha3d[x] + 1u) >> 1;
                c = blend(c1, under_c[x], a, 16 - a);
            } else if ((wm & 0x20) && (bldcnt & (1 << l1))) {
                if (effect == 1 && over) c = blend(c1, under_c[x], eva, evb);
                else if (effect >= 2) c = fade(&f, c1), faded = true;
                else changed = false;
            } else {
                changed = false;
            }
            out[x] = c;
        }
        if (pure) n_pure += pure[x] = l1 == 0 && !changed && !(flat && flat[x]);
        if (side && (x == 0 || x == 255) && l1 == 0) {   /* as it is (1), or faded (2), else blended: not shown */
            u32 how = !changed ? 1 : faded ? 2 : 0;
            *side |= how << (x ? 2 : 0) | (how == 2 ? (effect - 1) << 8 | evy << 10 : 0);
        }
    }
    if (pure) g_pure3d_line[line] = n_pure == 256 ? 2 : n_pure ? 1 : 0;
}

static void master_brightness(const Engine *e, int line, u16 *out) {
    u16 mb = R16(e, 0x6C);
    u32 f = mb & 31, mode = mb >> 14;
    if (f > 16) f = 16;
    if (!f || (mode != 1 && mode != 2)) return;
#ifdef __3DS__
    if (g_direct3d && e->id == 0) {
        over_brightness(line, mode, f);
        return;
    }
#endif
    Fade t;
    fade_init(&t, (int)mode, f);
    for (int x = 0; x < 256; x++) out[x] = fade(&t, out[x]);
    if (e->id == 0) {
        g_pure3d_line[line] = 0;   /* (faded: not the 3D as it is) */
        g_side3d[line] |= mode << 16 | f << 18;
    }
}

/* ---------------------------------------------------------------------------------------------
 * Lines */

/* The internal reference points of BG2 and BG3, kept by the game's thread: latched from their
 * registers at line 0 and when the game writes them, moved on by PB/PD after each line. */
static s32 ref_x[2][2], ref_y[2][2];

static void latch_affine(int eng, int i, bool x, bool y) {
    u32 p = (eng ? 0x1000u : 0u) + 0x28 + 0x10 * i;
    if (x) ref_x[eng][i] = (s32)((io_reg16(p) | io_reg16(p + 2) << 16) << 4) >> 4;   /* 28 bits signed, 8 fraction bits */
    if (y) ref_y[eng][i] = (s32)((io_reg16(p + 4) | io_reg16(p + 6) << 16) << 4) >> 4;
}

void gpu2d_affine_written(u32 off) {
    int eng = (off >> 12) & 1;
    u32 r = off & 0xFFF;
    int i = r >= 0x38;
    u32 p = 0x28 + 0x10 * i;
    latch_affine(eng, i, r < p + 4, r >= p + 4);
}

static void engine_line(Engine *e, int line, u16 powcnt) {
    u16 *out = &g_screen[e->id][line * 256];
    if (e->id == 0) g_pure3d_line[line] = 0, g_side3d[line] = 0;   /* (render_graphics() says which pixels show the 3D as it is) */
    u32 dispcnt = R32(e, 0);
    int display = (dispcnt >> 16) & (e->id == 0 ? 3 : 1);
#ifdef __3DS__
    line_3d = false;
#endif
    if (!(powcnt & 1) || !(powcnt & (e->id == 0 ? 0x002 : 0x200))) {
        memset(out, 0, 256 * sizeof *out);
    } else if (display == 0 || (display == 1 && (dispcnt & 0x80))) {
        for (int x = 0; x < 256; x++) out[x] = 0x7FFF;           /* off, or forced blank: white */
    } else if (display == 2) {
        const u8 *src = vbase + 0x20000 * ((dispcnt >> 18) & 3) + line * 512;
        for (int x = 0; x < 256; x++) out[x] = rd16(src + 2 * x) & 0x7FFF;
#ifdef __3DS__
        if (g_direct3d && e->id == 0) over_solid(line, out);
#endif
        master_brightness(e, line, out);
    } else if (display == 3) {
        memset(out, 0, 256 * sizeof *out);                         /* main memory display: unused */
    } else {
        render_graphics(e, line, dispcnt, out);
        g_core2_2d = C2_2D_LINES;
        master_brightness(e, line, out);
        return;
    }
#ifdef __3DS__
    if (g_direct3d && e->id == 0 && display != 2) over_solid(line, out);
#endif
}

/* Which lines have to be drawn, when the drawing reads the copy made at the VBlank: most frames bring
 * a new 3D picture under the same 2D. A line changes with its registers, with a sprite on it, or with
 * its engine's graphics memory or palettes. */
static bool mem_changed[2] = {true, true};     /* snapshot(): the memory or palettes of an engine */
static u8 obj_changed[2][192];                 /* ... and the lines of the sprites that changed */
static u8 dirty[2][192];
static u64 lines_seen, lines_drawn;

static void find_dirty(const FrameRegs *fr) {
    static LineRegs last[192];
    static bool ready, was_direct;
    if (was_direct != g_direct3d) ready = false;   /* (engine A's lines go elsewhere) */
    was_direct = g_direct3d;
    for (int e = 0; e < 2; e++) {
        /* (engine A's lines hold the 3D picture itself when the GPU does not put the screens together) */
        const bool all = !ready || !copying || mem_changed[e] || (e == 0 && !g_direct3d);
        for (int line = 0; line < 192; line++) {
            const LineRegs *a = &fr->lines[line], *b = &last[line];
            dirty[e][line] = all || obj_changed[e][line] || a->powcnt != b->powcnt ||
                             memcmp(a->regs[e], b->regs[e], sizeof a->regs[e]) ||
                             memcmp(a->ref_x[e], b->ref_x[e], sizeof a->ref_x[e]) ||
                             memcmp(a->ref_y[e], b->ref_y[e], sizeof a->ref_y[e]);
            lines_seen++;
            lines_drawn += dirty[e][line];
        }
    }
    for (int line = 0; line < 192; line++)
        if (dirty[0][line] || dirty[1][line]) last[line] = fr->lines[line];
    ready = true;
}

/* Draws a line from what was taken at its HBlank. */
static void draw_line(const FrameRegs *fr, int line) {
    if (line == 0 && !fr->skip) {   /* (a frame not drawn takes no 3D picture) */
        if (async) {   /* the list handed over last, being drawn: this frame shows it */
            g_core2_2d = C2_IDLE;
            /* (fast forward: it may have been started only now, and nothing newer is worth showing) */
            render3d_wait_drawn(fr->list_seq, fast_forward() ? 40000000 : 10000000);
        }
        new_3d = render3d_begin_frame(fr->list_seq);
    }
    if (line == 0) obj_lines_ready[0] = obj_lines_ready[1] = false;
    if (line == 0 && !fr->skip) find_dirty(fr);
    if (fr->skip) return;   /* not drawn: g_screen keeps the last frame */
    const LineRegs *s = &fr->lines[line];
    line_clear3d = s->clear3d;
    for (int i = 0; i < 2; i++) {
        if (!dirty[i][line]) continue;
#ifdef __3DS__
        if (i == 0) g_overlay.over_new = true;
        else {
            if (line < g_overlay.other_first) g_overlay.other_first = line;
            if (line >= g_overlay.other_end) g_overlay.other_end = line + 1;
        }
#endif
        Engine *e = &engines[i];
        e->r = s->regs[i];
        for (int k = 0; k < 2; k++) {
            e->ref_x[k] = s->ref_x[i][k];
            e->ref_y[k] = s->ref_y[i][k];
        }
        engine_line(e, line, s->powcnt);
    }
}

/* ---------------------------------------------------------------------------------------------
 * The copy of the graphics memory a frame is drawn from (New 3DS; on PC with DQIX_2D_COPY=1, to
 * check it gives the same pictures). */

static const u32 bank_size[9] = {0x20000, 0x20000, 0x20000, 0x20000, 0x10000, 0x4000, 0x4000, 0x8000, 0x4000};
static u8 *snap_vram;                      /* the size of g_vram: a page sits at its offset there */
static u8 snap_pal[0x800], snap_oam[0x800], snap_cnt[9];
static u8 *snap_page[VPAGES];

static u64 copy_ticks, copy_bytes, copy_frames;

/* Brings the copy of a page up to date, and says whether it was not. */
static bool copy_page(u8 *copy, const u8 *live) {
    u32 *d = (u32 *)(void *)copy, changed = 0;
    const u32 *s = (const u32 *)(const void *)live;
    for (u32 i = 0; i < VPAGE_SIZE / 4; i += 8, d += 8, s += 8) {
        u32 a = s[0], b = s[1], c = s[2], e = s[3], f = s[4], g = s[5], h = s[6], k = s[7];
        if (!((a ^ d[0]) | (b ^ d[1]) | (c ^ d[2]) | (e ^ d[3]) | (f ^ d[4]) | (g ^ d[5]) | (h ^ d[6]) | (k ^ d[7]))) continue;
        d[0] = a, d[1] = b, d[2] = c, d[3] = e, d[4] = f, d[5] = g, d[6] = h, d[7] = k;
        changed = 1;
    }
    return changed;
}

/* The lines of the sprites that are not the same in the copy of the OAM and in the live one. */
static void find_objs(int e) {
    memset(obj_changed[e], 0, sizeof obj_changed[e]);
    for (int i = 0; i < 128; i++) {
        const u8 *was = snap_oam + 0x400 * e + 8 * i, *now = g_oam + 0x400 * e + 8 * i;
        if (!memcmp(was, now, 8)) continue;
        if (rd16(was + 6) != rd16(now + 6)) {   /* a rotation: any sprite may use it */
            memset(obj_changed[e], 1, sizeof obj_changed[e]);
            return;
        }
        for (int k = 0; k < 2; k++) {
            const u8 *o = k ? now : was;
            for (int h = obj_height(o), dy = 0; dy < h; dy++) {
                int line = ((rd16(o) & 0xFF) + dy) & 0xFF;
                if (line < 192) obj_changed[e][line] = 1;
            }
        }
    }
}

/* The DS address ranges the 2D reads VRAM at: BG and OBJ of both engines. */
static const u32 range2d[4][2] = {
    {0x06000000, 0x06080000}, {0x06200000, 0x06220000}, {0x06400000, 0x06440000}, {0x06600000, 0x06620000}};

static void need_bank(u8 *need, int b, int engine) {
    for (u32 o = bank_offset[b]; o < bank_offset[b] + bank_size[b]; o += VPAGE_SIZE) need[o >> PAGE_SHIFT] |= (u8)(1 << engine);
}

/* At the VBlank, before the game changes anything: what frame `fr` will be drawn from. */
static void snapshot(const FrameRegs *fr) {
    u64 t0 = host_ticks();
    u8 need[sizeof g_vram >> PAGE_SHIFT];   /* bit e: engine e reads it */
    memset(need, 0, sizeof need);
    static bool ready;
    mem_changed[0] = mem_changed[1] = !ready || memcmp(snap_cnt, g_vramcnt, sizeof snap_cnt) != 0;
    ready = true;
    for (int r = 0; r < 4; r++)
        for (u32 a = range2d[r][0]; a < range2d[r][1]; a += VPAGE_SIZE) {
            u32 k = (a >> PAGE_SHIFT) - VPAGE_FIRST;
            u8 *p = g_rpage[a >> PAGE_SHIFT];
            if (p >= g_vram && p < g_vram + sizeof g_vram) {
                u32 off = (u32)(p - g_vram);
                need[off >> PAGE_SHIFT] |= (u8)(1 << (r & 1));
                p = snap_vram + off;
            }   /* (else nothing mapped) */
            if (snap_page[k] != p) mem_changed[r & 1] = true;
            snap_page[k] = p;
        }
    /* extended palettes (bg_ext_palette, obj_ext_palette) */
    for (int b = 4; b <= 8; b++) {
        int mst = g_vramcnt[b] & 0x87;
        bool ext = (b <= 6 && (mst == 0x84 || mst == 0x85)) || (b == 7 && mst == 0x82) || (b == 8 && mst == 0x83);
        if (ext) need_bank(need, b, b >= 7);
    }
    /* the VRAM displayed directly (display mode 2 of engine A) */
    for (int line = 0; line < 192; line++) {
        u32 d = fr->lines[line].regs[0][0] | (u32)fr->lines[line].regs[0][1] << 16;
        if (((d >> 16) & 3) == 2) need_bank(need, (int)((d >> 18) & 3), 0);
    }
    u32 bytes = 0;
    for (u32 k = 0; k < sizeof need; k++)
        if (need[k]) {
            if (copy_page(snap_vram + (k << PAGE_SHIFT), g_vram + (k << PAGE_SHIFT)))
                for (int e = 0; e < 2; e++) mem_changed[e] |= (need[k] >> e) & 1;
            bytes += VPAGE_SIZE;
        }
    for (int e = 0; e < 2; e++) {
        if (memcmp(snap_pal + 0x400 * e, g_palette + 0x400 * e, 0x400)) mem_changed[e] = true;
        find_objs(e);
    }
    memcpy(snap_pal, g_palette, sizeof snap_pal);
    memcpy(snap_oam, g_oam, sizeof snap_oam);
    memcpy(snap_cnt, g_vramcnt, sizeof snap_cnt);
    copy_bytes += bytes;
    copy_frames++;
    copy_ticks += host_ticks() - t0;
}

/* From now on the drawing reads the copy. */
static bool use_copy(void) {
    snap_vram = malloc(sizeof g_vram);
    if (!snap_vram) return false;
    vtab = snap_page;
    vcnt = snap_cnt;
    vbase = snap_vram;
    engines[0].bg_pal = snap_pal;
    engines[0].obj_pal = snap_pal + 0x200;
    engines[0].oam = snap_oam;
    engines[1].bg_pal = snap_pal + 0x400;
    engines[1].obj_pal = snap_pal + 0x600;
    engines[1].oam = snap_oam + 0x400;
    copying = true;
    return true;
}

/* ---------------------------------------------------------------------------------------------
 * The drawing thread (New 3DS): it draws frame `handed` when frames_handed > frames_done. */

static volatile u32 frames_handed, frames_done;
#ifdef __3DS__
static int handed;                  /* the frame given to the thread */
static bool hand_pending;           /* taken at the VBlank, given after the screens were updated */
static bool finished_shown;         /* the screens got the frame the thread finished last */
static u32 lists_at_hand;           /* 3D lists handed over by the game when the thread got a frame */
static int since_hand;              /* VBlanks since then */
static u64 sync_skips;              /* frames not drawn: no new 3D picture in them */
static u64 last_wait;               /* how long the game waited for the thread at the last VBlank */
#endif
static bool shown_drawn;            /* the frame the screens get at this VBlank was drawn */
static bool shown_new_3d;           /* ... with a new 3D picture in it */
static u64 handed_at;               /* when the thread last got a frame */
static u64 busy_drops;              /* frames not drawn: the thread was still on the one before */
static volatile u64 lines_ticks;    /* the same without handing the pictures over */
static volatile u64 worker_ticks;   /* drawing time, for the profile */

static void draw_frame(const FrameRegs *fr) {
    for (int line = 0; line < 192; line++) draw_line(fr, line);
}

#ifdef __3DS__
static LightEvent taken_ev, done_ev;
static Thread worker;

static void worker_main(void *arg) {
    (void)arg;
#if defined(__3DS__) && defined(DQIX_DEBUG)
    platform_note_exceptions();
#endif
    for (;;) {
        u32 done = frames_done;
        if (done == __atomic_load_n(&frames_handed, __ATOMIC_ACQUIRE)) {
            g_core2_2d = C2_IDLE;
            LightEvent_Wait(&taken_ev);
            continue;
        }
        const FrameRegs *fr = &frames[handed];
        const int top = (fr->lines[191].powcnt & 0x8000) ? 0 : 1;   /* (the registers are all taken) */
        g_core2_2d = C2_2D_LINES;
        u64 t0 = svcGetSystemTick();
        if (!fr->skip) platform_pictures_begin(top);
        for (int line = 0; line < 192; line++) {
            draw_line(fr, line);
            if ((line & 7) == 7 && !fr->skip) platform_lines(line + 1);
        }
        if (g_direct3d && !fr->skip) {
            g_overlay.over_first = 192;
            g_overlay.over_end = 0;
            u8 has = 0;
            for (int line = 0; line < 192; line++) {
                has |= over_has[line];
                if (!(over_has[line] & OVER_ANY)) continue;
                if (line < g_overlay.over_first) g_overlay.over_first = line;
                g_overlay.over_end = line + 1;
            }
            g_overlay.sees_3d = has & OVER_SEEN;
            g_overlay.blends_3d = has & OVER_BLENDS;
        }
        const bool drawn = !fr->skip;
        lines_ticks += svcGetSystemTick() - t0;
        /* The lines drawn, nothing here reads the copy nor the registers any more: they are the game's
         * again. (Kept until the pictures were shown, at a refresh, they made the game wait, and drop a
         * picture when one of its frames was long.) */
        const bool early = g_direct3d;
        if (early) {
            worker_ticks += svcGetSystemTick() - t0;
            __atomic_store_n(&frames_done, done + 1, __ATOMIC_RELEASE);
            LightEvent_Signal(&done_ev);
        }
        if (drawn) {
            g_core2_2d = C2_2D_PICTURES;
            platform_pictures(top);
        }
        if (!early) {
            worker_ticks += svcGetSystemTick() - t0;
            __atomic_store_n(&frames_done, done + 1, __ATOMIC_RELEASE);
            LightEvent_Signal(&done_ev);
        }
        if (drawn) platform_pictures_second(top);
    }
}
#endif

void gpu2d_init(void) {
#ifdef __3DS__
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    if (!n3ds) return;
    if (!use_copy()) {
        LOGW("gpu2d", "pas de mémoire pour la copie de la VRAM : 2D dessinée par le cœur du jeu");
        return;
    }
    LightEvent_Init(&taken_ev, RESET_ONESHOT);
    LightEvent_Init(&done_ev, RESET_ONESHOT);
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    /* below the 3D's thread on the same core (render3d.c): a frame the 2D cannot draw in time
     * makes the game wait at the next VBlank, and the one after goes undrawn (gpu2d_may_skip) */
    /* (not on the second core: with the 40 % of its time the application gets, in slices, a frame
     * took more than 33 ms) */
    worker = threadCreate(worker_main, NULL, 0x4000, prio, 2, true);
    async = worker != NULL;
    LOGI("gpu2d", "%s", async ? "2D dessinée sur le troisième cœur, pendant que le jeu calcule l'image suivante"
                              : "2D dessinée par le cœur du jeu");
#else
    if (getenv("DQIX_2D_COPY") && use_copy()) LOGI("gpu2d", "2D dessinée à la VBlank depuis une copie de la VRAM (test)");
#endif
}

/* The game reaches the VBlank, before it changes the graphics for the next frame. */
void gpu2d_vblank(void) {
    FrameRegs *fr = &frames[taking];
    if (!async) {
        if (copying) {   /* (PC test: the whole frame now, from the copy) */
            if (!fr->skip) snapshot(fr);
            draw_frame(fr);
        }
        shown_drawn = !fr->skip;
        shown_new_3d = shown_drawn && new_3d;
        return;
    }
#ifdef __3DS__
    /* Which frames go to the thread. The game draws its 3D every other frame: then only the
     * frames that bring a new 3D picture (the thread is free for them, and the world moves at a
     * steady pace); without 3D, all of them; at least one in three. */
    u32 lists = render3d_lists();
    since_hand++;
    bool want = !fr->skip && (lists != lists_at_hand || g_frame - render3d_last_list_frame() > 3 || since_hand >= 3);

    /* The frame before must be drawn before the copy is replaced. The game waits for it only
     * while it has time left in this frame (it would wait for the console's VBlank anyway);
     * past that, this frame is not drawn and the thread finishes the one before in peace: the
     * game keeps its speed, the screens get fewer pictures. */
    last_wait = 0;
    if (__atomic_load_n(&frames_done, __ATOMIC_ACQUIRE) != frames_handed) {
        PROF_PHASE(PH_WAIT_2D);
        u64 t0 = svcGetSystemTick();
        long long left = platform_frame_slack_ns();
        while (__atomic_load_n(&frames_done, __ATOMIC_ACQUIRE) != frames_handed && left > 0) {
            LightEvent_WaitTimeout(&done_ev, left);
            left = platform_frame_slack_ns();
        }
        last_wait = svcGetSystemTick() - t0;
        g_total_ticks[HT_WAIT_2D] += last_wait;
        PROF_END();
    }
    bool done = __atomic_load_n(&frames_done, __ATOMIC_ACQUIRE) == frames_handed;
    /* what the thread finished, if the screens did not get it yet */
    shown_drawn = done && !finished_shown && frames_handed && !frames[handed].skip;
    shown_new_3d = shown_drawn && new_3d;
    if (done) finished_shown = true;
    if (!want) {
        if (!fr->skip) sync_skips++;
        return;   /* frames[taking] is taken again by the next frame */
    }
    if (!done) {
        busy_drops++;
        return;
    }
    /* this frame goes to the thread (after the screens are updated: gpu2d_after_present) */
    PROF_PHASE(PH_VBLANK);
    snapshot(fr);
    PROF_END();
    /* The 3D list handed over before this VBlank: the DS shows it in this frame (drawn from line
     * 215 of the frame before). The one this VBlank swapped in goes to the renderer at line 215
     * (gpu3d_frame), maybe while the thread starts: it would show it, or not, by chance. */
    fr->list_seq = lists;
    handed = taking;
    hand_pending = true;
    taking ^= 1;
    finished_shown = false;
    lists_at_hand = lists;
    since_hand = 0;
#endif
}

/* After the screens got the frame drawn before (platform): the thread may start the next one. */
void gpu2d_after_present(void) {
#ifdef __3DS__
    if (!async || !hand_pending) return;
    hand_pending = false;
    handed_at = host_ticks();
    render3d_draw_queued();   /* (its 3D list, if it was not started at line 0) */
    __atomic_store_n(&frames_handed, frames_handed + 1, __ATOMIC_RELEASE);
    LightEvent_Signal(&taken_ev);
#endif
}

/* The screens get, at this VBlank, a frame that was drawn (not skipped). */
bool gpu2d_shown_drawn(void) { return shown_drawn; }
bool gpu2d_shown_new_3d(void) { return shown_new_3d; }
bool gpu2d_drawing_new_3d(void) { return new_3d; }   /* (from the thread that draws) */

/* The frame just taken was drawn: the next one may be skipped (never two in a row), if the
 * drawing is what holds the game back. */
bool gpu2d_may_skip(void) { return !frames[taking ^ (async ? 1 : 0)].skip && gpu2d_skip_helps(); }

u64 gpu2d_busy_drops(void) { return busy_drops; }
u64 gpu2d_sync_skips(void) {
#ifdef __3DS__
    return sync_skips;
#else
    return 0;
#endif
}

void gpu2d_copy_stats(double *ms, double *kib) {
    *ms = copy_frames ? (double)copy_ticks * 1000.0 / (double)g_host_tick_hz / (double)copy_frames : 0;
    *kib = copy_frames ? (double)copy_bytes / 1024.0 / (double)copy_frames : 0;
}

u64 gpu2d_lines_ticks(void) {
    u64 t = lines_ticks;
    lines_ticks = 0;
    return t;
}

u64 gpu2d_take_worker_ticks(void) {
    u64 t = worker_ticks;
    worker_ticks = 0;
    return t;
}

bool gpu2d_async(void) { return async; }
u64 gpu2d_handed_at(void) { return handed_at; }

/* Not drawing the next frame helps only if the thread is what holds the game back. */
bool gpu2d_skip_helps(void) { return !async; }   /* (the thread never holds the game back) */

/* The HBlank of a visible line (game's thread): what the line is drawn from. */
void gpu2d_line(int line) {
    FrameRegs *fr = &frames[taking];
    if (line == 0) {
        fr->skip = g_gpu2d_skip;
        for (int i = 0; i < 2; i++) {
            latch_affine(i, 0, true, true);
            latch_affine(i, 1, true, true);
            u32 dispcnt = io_reg16(i * 0x1000u) | io_reg16(i * 0x1000u + 2) << 16;
            int display = (dispcnt >> 16) & (i == 0 ? 3 : 1);
            if (display == 3) diag_hit(DIAG_MAIN_MEM_DISPLAY);
            if (display == 1 && io_reg16(i * 0x1000u + 0x4C)) {   /* MOSAIC set, and a displayed layer asks for it */
                bool mosaic = false;
                for (int n = 0; n < 4; n++)
                    if ((dispcnt & (0x100u << n)) && (io_reg16(i * 0x1000u + 0x08 + 2 * n) & 0x40)) mosaic = true;
                if (mosaic) diag_hit(DIAG_MOSAIC);
            }
        }
    }
    if (async && fr->skip) return;   /* (the thread never gets it) */
#ifdef __3DS__
    /* the thread is free, it will get this frame: its 3D list may start */
    if (line == 0 && fast_forward() && __atomic_load_n(&frames_done, __ATOMIC_ACQUIRE) == frames_handed) render3d_draw_queued();
#endif
    LineRegs *s = &fr->lines[line];
    memcpy(s->regs[0], io_regs16(0x0000), sizeof s->regs[0]);
    memcpy(s->regs[1], io_regs16(0x1000), sizeof s->regs[1]);
    s->powcnt = (u16)io_reg16(0x304);
    s->clear3d = gpu3d_clear_color();
    memcpy(s->ref_x, ref_x, sizeof ref_x);
    memcpy(s->ref_y, ref_y, sizeof ref_y);
    for (int i = 0; i < 2; i++)
        for (int k = 0; k < 2; k++) {
            ref_x[i][k] += (s16)io_reg16(i * 0x1000u + 0x22 + 0x10 * k);
            ref_y[i][k] += (s16)io_reg16(i * 0x1000u + 0x26 + 0x10 * k);
        }
    if (!fr->skip) {   /* the 3D picture on this line, for the report */
        u32 d = s->regs[0][0] | (u32)s->regs[0][1] << 16;
        if ((s->powcnt & 3) == 3 && ((d >> 16) & 3) == 1 && !(d & 0x80) && (d & 0x100) && ((d & 8) || (d & 7) == 6))
            diag_hit(DIAG_3D_SHOWN);
    }
    if (!async && !copying) draw_line(fr, line);   /* (otherwise drawn from the copy) */
}

int gpu2d_top_engine(void) { return (io_reg16(0x304) & 0x8000) ? 0 : 1; }

/* State of both engines in the log (with the screenshots of test runs). */
void gpu2d_describe(void) {
    static const char *type_names[] = {"-", "texte", "affine", "étendu", "grand", "3D"};
    LOGI("gpu2d", "POWCNT1 %04X, VRAMCNT A-I %02X %02X %02X %02X %02X %02X %02X %02X %02X", io_reg16(0x304),
         g_vramcnt[0], g_vramcnt[1], g_vramcnt[2], g_vramcnt[3], g_vramcnt[4], g_vramcnt[5], g_vramcnt[6],
         g_vramcnt[7], g_vramcnt[8]);
    for (int i = 0; i < 2; i++) {
        Engine live = engines[i];
        live.r = io_regs16(i * 0x1000u);   /* the registers of now */
        const Engine *e = &live;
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
