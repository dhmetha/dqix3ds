/* The DS 3D renderer: draws the polygon list of a frame (gx.h) into a 256x192 picture, which
 * the 2D compositor uses as BG0 (gpu2d.c). On the 3DS the GPU draws the polygons (pica3d.c) and
 * this file adds the outlines and the fog; on PC, or if the GPU fails its test, all of it is
 * done here, in software.
 *
 * As on the console: a rear plane (clear colour, depth, polygon ID), opaque polygons, then
 * translucent ones sorted by their rows (or in the order sent); Z or W depth buffer;
 * perspective-correct colours and texture coordinates; the seven texture formats, repeat and
 * flip; modulation, decal, toon and highlight shading; alpha test and alpha blending; shadow
 * polygons; edge marking (the outlines of the characters) and fog.
 * Not done: wireframe polygons, anti-aliasing, the rear-plane bitmap.
 *
 * Textures are decoded once into a cache, until the game changes the texture memory mapping
 * (VRAMCNT: the only way it can write new textures, gpu3d_vram_changed).
 *
 * On the New 3DS the drawing runs on the third core, while the game goes on: a frame is then
 * shown one frame later than on the console, which the eye does not see. Elsewhere (PC, Old
 * 3DS) it runs at the VBlank. */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gx.h"

#ifdef __3DS__
#include <3ds.h>
#include <malloc.h>
extern u32 __ctru_heap_size;
#endif

#define W 256
#define H 192

static inline u8 c6(u32 c5) { return c5 ? (u8)(c5 * 2 + 1) : 0; }

/* A colour of the renderer: red, green, blue 0-63 in bytes 0-2, alpha 0-31 in byte 3. */
static inline u32 rgb6(u32 c555, u32 a5) {
    return c6(c555 & 31) | (u32)c6((c555 >> 5) & 31) << 8 | (u32)c6((c555 >> 10) & 31) << 16 | a5 << 24;
}

/* ---------------------------------------------------------------------------------------------
 * Lists and pictures, shared with the game's thread */

enum { L_FREE, L_USED };
#define POOL 6             /* lists made when needed: 2 or 3 drawing at the VBlank, 4 on the third core */
static GxList *pool[POOL];

typedef struct {
    u16 color[W * H];   /* 15-bit colour, bit 15 where something is drawn */
    u8 alpha[W * H];
} Picture;
static Picture pics[3];
static int pic_shown = -1, pic_latest = -1;
static u32 pic_seq[3];         /* the list each picture was drawn from */
static int pic_target = -1;    /* the picture being drawn (3DS worker) */
static u64 late_pairs;         /* frames that showed a newer 3D picture: theirs was gone */
static volatile u32 drawn_seq; /* the newest list drawn (3DS: by the worker) */
static bool async;

static GxList *queued;   /* the next list for the worker (PC with DQIX_3D_LATE: drawn at the next VBlank) */
static GxList *drawing;  /* the list the worker is drawing */
static int late;         /* PC: DQIX_3D_LATE=1, drawn a frame late like on the New 3DS, to test it
                          * (=2: without render3d_vram_changing's copies, to see what they prevent) */
#ifdef __3DS__
static LightLock lock;
static LightEvent wake;
static Thread worker;
#define LOCK() LightLock_Lock(&lock)
#define UNLOCK() LightLock_Unlock(&lock)
#else
#define LOCK() ((void)0)
#define UNLOCK() ((void)0)
#endif

/* ---------------------------------------------------------------------------------------------
 * Textures */

/* The slots are read at each access: the game's thread may point them to a copy meanwhile
 * (render3d_vram_changing). */
static inline u8 tex_byte(const GxList *l, u32 addr) {
    addr &= 0x7FFFF;
    const u8 *s = __atomic_load_n(&l->tex_slot[addr >> 17], __ATOMIC_ACQUIRE);
    return s ? s[addr & 0x1FFFF] : 0;
}

static inline u16 tex_half(const GxList *l, u32 addr) { return (u16)(tex_byte(l, addr) | tex_byte(l, addr + 1) << 8); }

static inline u16 pal_color(const GxList *l, u32 addr) {
    addr &= 0x1FFFE;
    u32 slot = addr >> 14;
    const u8 *s = slot < 6 ? __atomic_load_n(&l->pal_slot[slot], __ATOMIC_ACQUIRE) : NULL;
    if (!s) return 0;
    const u8 *p = s + (addr & 0x3FFF);
    return (u16)(p[0] | p[1] << 8);
}

typedef struct {
    u32 key, pal, stamp;
    u64 hash;
    u32 w, h;
    u32 *texels;
} TexEntry;

#define TEX_ENTRIES 512
#ifdef __3DS__
static u32 TEX_BUDGET = 2u << 20;   /* texels kept, at most (4 bytes each); less on the Old 3DS */
#else
#define TEX_BUDGET (16u << 20)
#endif
static TexEntry tex_cache[TEX_ENTRIES];
static u32 tex_texels;
static u64 tex_decodes, tex_decoded_texels, tex_flushes, tex_checked, tex_same;

static void tex_flush(void) {
    tex_flushes++;
    for (int i = 0; i < TEX_ENTRIES; i++) {
        free(tex_cache[i].texels);
        tex_cache[i].texels = NULL;
        tex_cache[i].key = 0;
    }
    tex_texels = 0;
}

static void decode_4x4(const GxList *l, u32 *out, u32 addr, u32 pal, u32 w, u32 h) {
    u32 slot = (addr >> 17) & 3;
    u32 index_base = 0x20000 + ((addr & 0x1FFFF) >> 1) + (slot == 2 ? 0x10000 : 0);
    u32 bw = w / 4;
    for (u32 by = 0; by < h / 4; by++)
        for (u32 bx = 0; bx < bw; bx++) {
            u32 i = by * bw + bx;
            u32 word = tex_byte(l, addr + i * 4) | tex_byte(l, addr + i * 4 + 1) << 8 |
                       tex_byte(l, addr + i * 4 + 2) << 16 | (u32)tex_byte(l, addr + i * 4 + 3) << 24;
            u16 info = tex_half(l, index_base + i * 2);
            u32 pa = pal + (info & 0x3FFF) * 4;
            u32 mode = info >> 14;
            u16 c0 = pal_color(l, pa), c1 = pal_color(l, pa + 2);
            u32 cols[4];
            cols[0] = rgb6(c0, 31);
            cols[1] = rgb6(c1, 31);
            switch (mode) {
            case 0:
                cols[2] = rgb6(pal_color(l, pa + 4), 31);
                cols[3] = 0;
                break;
            case 1: {
                u32 m = 0;
                for (int c = 0; c < 3; c++) m |= ((((c0 >> (5 * c)) & 31) + ((c1 >> (5 * c)) & 31)) / 2) << (5 * c);
                cols[2] = rgb6(m, 31);
                cols[3] = 0;
                break;
            }
            case 2:
                cols[2] = rgb6(pal_color(l, pa + 4), 31);
                cols[3] = rgb6(pal_color(l, pa + 6), 31);
                break;
            default: {
                u32 m2 = 0, m3 = 0;
                for (int c = 0; c < 3; c++) {
                    u32 a = (c0 >> (5 * c)) & 31, b = (c1 >> (5 * c)) & 31;
                    m2 |= ((a * 5 + b * 3) / 8) << (5 * c);
                    m3 |= ((a * 3 + b * 5) / 8) << (5 * c);
                }
                cols[2] = rgb6(m2, 31);
                cols[3] = rgb6(m3, 31);
                break;
            }
            }
            for (u32 y = 0; y < 4; y++)
                for (u32 x = 0; x < 4; x++)
                    out[(by * 4 + y) * w + bx * 4 + x] = cols[(word >> (y * 8 + x * 2)) & 3];
        }
}

static void decode(const GxList *l, u32 *out, u32 tex, u32 palbase, u32 w, u32 h) {
    tex_decodes++;
    tex_decoded_texels += w * h;
    u32 fmt = (tex >> 26) & 7, addr = (tex & 0xFFFF) << 3;
    bool zero_clear = tex & (1u << 29);
    u32 pal = fmt == 2 ? palbase << 3 : palbase << 4;
    u32 n = w * h;
    switch (fmt) {
    case 1:   /* A3I5 */
        for (u32 i = 0; i < n; i++) {
            u8 b = tex_byte(l, addr + i);
            u32 a3 = b >> 5;
            out[i] = rgb6(pal_color(l, pal + (b & 31) * 2), (a3 << 2) | (a3 >> 1));
        }
        break;
    case 2:   /* 4 colours */
        for (u32 i = 0; i < n; i++) {
            u32 idx = (tex_byte(l, addr + i / 4) >> ((i & 3) * 2)) & 3;
            out[i] = (zero_clear && idx == 0) ? 0 : rgb6(pal_color(l, pal + idx * 2), 31);
        }
        break;
    case 3:   /* 16 colours */
        for (u32 i = 0; i < n; i++) {
            u32 idx = (tex_byte(l, addr + i / 2) >> ((i & 1) * 4)) & 15;
            out[i] = (zero_clear && idx == 0) ? 0 : rgb6(pal_color(l, pal + idx * 2), 31);
        }
        break;
    case 4:   /* 256 colours */
        for (u32 i = 0; i < n; i++) {
            u32 idx = tex_byte(l, addr + i);
            out[i] = (zero_clear && idx == 0) ? 0 : rgb6(pal_color(l, pal + idx * 2), 31);
        }
        break;
    case 5: decode_4x4(l, out, addr, pal, w, h); break;
    case 6:   /* A5I3 */
        for (u32 i = 0; i < n; i++) {
            u8 b = tex_byte(l, addr + i);
            out[i] = rgb6(pal_color(l, pal + (b & 7) * 2), b >> 3);
        }
        break;
    default:  /* direct colour */
        for (u32 i = 0; i < n; i++) {
            u16 c = tex_half(l, addr + i * 2);
            out[i] = (c & 0x8000) ? rgb6(c, 31) : 0;
        }
        break;
    }
}

void render3d_decode_texture(const GxList *l, u32 *out, u32 tex, u32 pal, u32 w, u32 h) {
    decode(l, out, tex, tex >> 26 == 7 ? 0 : pal, w, h);
}

/* The bytes a texture reads, hashed: words, two 32-bit hashes side by side. */
static inline u64 mix_words(u64 h, const u32 *p, u32 n) {
    u32 a = (u32)h, b = (u32)(h >> 32);
    for (u32 i = 0; i < n; i++) {
        a = (a ^ p[i]) * 0x01000193u;
        b = ((b << 5) | (b >> 27)) + p[i] * 0x9E3779B1u;
    }
    return (u64)b << 32 | a;
}

/* Texture memory: four slots of 128 KiB (addresses wrap at 512 KiB, as tex_byte()). The
 * addresses and sizes of textures are multiples of 4. */
static u64 hash_tex_mem(const GxList *l, u32 addr, u32 size, u64 h) {
    while (size) {
        addr &= 0x7FFFF;
        u32 in = 0x20000 - (addr & 0x1FFFF), n = size < in ? size : in;
        const u8 *s = __atomic_load_n(&l->tex_slot[addr >> 17], __ATOMIC_ACQUIRE);
        if (s) h = mix_words(h, (const u32 *)(const void *)(s + (addr & 0x1FFFF)), n / 4);
        else h = mix_words(h ^ 0x5A5A5A5Au, &n, 1);
        addr += n;
        size -= n;
    }
    return h;
}

/* Palette memory: six slots of 16 KiB (as pal_color()). */
static u64 hash_pal_mem(const GxList *l, u32 addr, u32 size, u64 h) {
    while (size) {
        addr &= 0x1FFFF;
        u32 slot = addr >> 14, in = 0x4000 - (addr & 0x3FFF), n = size < in ? size : in;
        const u8 *s = slot < 6 ? __atomic_load_n(&l->pal_slot[slot], __ATOMIC_ACQUIRE) : NULL;
        if (s) h = mix_words(h, (const u32 *)(const void *)(s + (addr & 0x3FFF)), n / 4);
        else h = mix_words(h ^ 0xA5A5A5A5u, &n, 1);
        addr += n;
        size -= n;
    }
    return h;
}

/* The newest generation among the slots of [addr, addr + size). */
static u32 newest_gen(const u32 *gens, u32 slots, u32 shift, u32 addr, u32 size) {
    u32 m = 0, span = 1u << shift;
    for (u32 off = 0; off < size;) {
        u32 a = addr + off, slot = (a >> shift) % slots;
        if (gens[slot] > m) m = gens[slot];
        off += span - (a & (span - 1));
    }
    return m;
}

bool render3d_texture_changed(const GxList *l, u32 tex, u32 palbase, u32 w, u32 h, bool fresh, u32 *stamp, u64 *hash) {
    static const u8 bits[8] = {0, 8, 2, 4, 8, 2, 8, 16};   /* per texel, by format */
    static const u16 pal_bytes[8] = {0, 64, 8, 32, 512, 0, 16, 0};
    u32 fmt = (tex >> 26) & 7, addr = (tex & 0xFFFF) << 3;
    u32 pal = fmt == 2 ? palbase << 3 : palbase << 4;
    u32 bytes = w * h * bits[fmt] / 8;
    u32 iaddr = 0, ibytes = 0;
    if (fmt == 5) {   /* the index words, in slot 1 */
        iaddr = 0x20000 + ((addr & 0x1FFFF) >> 1) + (((addr >> 17) & 3) == 2 ? 0x10000 : 0);
        ibytes = w * h / 8;
    }
    u32 m = newest_gen(l->tex_slot_gen, 4, 17, addr, bytes);
    if (ibytes) {
        u32 mi = newest_gen(l->tex_slot_gen, 4, 17, iaddr, ibytes);
        if (mi > m) m = mi;
    }
    if (fmt == 5)
        for (int i = 0; i < 6; i++) m = l->pal_slot_gen[i] > m ? l->pal_slot_gen[i] : m;
    else if (pal_bytes[fmt]) {
        u32 mp = newest_gen(l->pal_slot_gen, 6, 14, pal & 0x1FFFF, pal_bytes[fmt]);
        if (mp > m) m = mp;
    }
    if (!fresh && *stamp == m) return false;
    *stamp = m;
    u64 hs = hash_tex_mem(l, addr, bytes, 0x811C9DC5ull | (u64)fmt << 40);
    if (ibytes) {
        hs = hash_tex_mem(l, iaddr, ibytes, hs);
        u32 top = 0;   /* the 4x4 format reads up to 4 colours from palette words its indexes name */
        for (u32 i = 0; i < ibytes; i += 2) {
            u32 info = tex_half(l, iaddr + i) & 0x3FFF;
            if (info > top) top = info;
        }
        hs = hash_pal_mem(l, pal, top * 4 + 8, hs);
    } else if (pal_bytes[fmt]) {
        hs = hash_pal_mem(l, pal, pal_bytes[fmt], hs);
    }
    if (!fresh) {
        tex_checked++;
        if (hs == *hash) {
            tex_same++;
            return false;
        }
    }
    *hash = hs;
    return true;
}

/* The decoded texture of a polygon, from the cache. */
static const u32 *texture(const GxList *l, u32 tex, u32 pal, u32 w, u32 h) {
    u32 fmt = (tex >> 26) & 7;
    u32 key = (tex & 0x3FF0FFFFu) | 1u;   /* address, size, format, colour 0 (never 0) */
    if (fmt == 7) pal = 0;
    u32 hash = (key * 2654435761u ^ pal * 40503u) % TEX_ENTRIES;
    TexEntry *free_slot = NULL;
    for (int probe = 0; probe < 8; probe++) {
        TexEntry *e = &tex_cache[(hash + probe) % TEX_ENTRIES];
        if (e->key == key && e->pal == pal) {
            if (render3d_texture_changed(l, tex, pal, w, h, false, &e->stamp, &e->hash))
                decode(l, e->texels, tex, pal, w, h);
            return e->texels;
        }
        if (!e->key && !free_slot) free_slot = e;
    }
    if (!free_slot || tex_texels + w * h > TEX_BUDGET) {
        tex_flush();
        free_slot = &tex_cache[hash];
    }
    u32 *t = malloc((size_t)w * h * 4);
    if (!t) {
        tex_flush();
        t = malloc((size_t)w * h * 4);
        if (!t) return NULL;
    }
    render3d_texture_changed(l, tex, pal, w, h, true, &free_slot->stamp, &free_slot->hash);
    decode(l, t, tex, pal, w, h);
    free_slot->key = key;
    free_slot->pal = pal;
    free_slot->w = w;
    free_slot->h = h;
    free_slot->texels = t;
    tex_texels += w * h;
    return t;
}

/* ---------------------------------------------------------------------------------------------
 * Drawing
 *
 * Polygons are convex: each row crosses two of their edges. Along a row, colours and texture
 * coordinates are exact (divided by w) every SEG pixels and linear in between, in fixed point:
 * one division per SEG pixels instead of one per pixel, which matters on the 3DS's ARM11. */

#define SEG 16

static u32 cbuf[W * H];    /* colour, rgb6() */
static u32 zbuf[W * H];    /* depth, 24 bits */
static u32 abuf[W * H];    /* attributes (gx.h) */
#ifndef __3DS__
static u32 pre_color[W * H], pre_depth[W * H], pre_attr[W * H];   /* before edges() and fog(): check_finish_gpu() */
#endif
#define A_OPAQUE_ID GXA_OPAQUE_ID
#define A_TRANS_ID_SHIFT GXA_TRANS_ID_SHIFT
#define A_FOG GXA_FOG
#define A_EDGE GXA_EDGE
#define A_STENCIL GXA_STENCIL
#define A_TRANS GXA_TRANS

/* How a polygon's pixels get their colour: one drawing loop for each. */
enum { K_COLOR, K_TEX, K_DECAL, K_TOON, K_TOON_TEX, K_HIGH, K_HIGH_TEX, K_SHADOW_MASK, K_SHADOW };

typedef struct {
    const u32 *tex;
    u32 tw, th, smask, tmask, tshift;
    int swrap, twrap;     /* 0 clamp, 1 repeat, 3 repeat and flip */
    u32 alpha, id, kind;
    bool fog, depth_equal, trans_depth, blend, alpha_test, translucent, wbuffer;
    u32 alpha_ref;
    const u32 *toon;      /* toon table as rgb6() */
} Poly;

static u32 toon_rgb[32];

static inline u32 wrap(s32 u, u32 size, u32 mask, int mode) {
    if (mode == 0) return u < 0 ? 0 : (u32)u >= size ? size - 1 : (u32)u;
    if (mode == 3 && (u & (s32)size)) return mask - ((u32)u & mask);
    return (u32)u & mask;
}

/* s, t: texels in 16.16 */
static inline u32 texel(const Poly *P, s32 s, s32 t) {
    return P->tex[wrap(s >> 16, P->tw, P->smask, P->swrap) + (wrap(t >> 16, P->th, P->tmask, P->twrap) << P->tshift)];
}

static inline u32 modulate(u32 a, u32 b) {   /* two rgb6() colours, channel by channel */
    u32 r = ((a & 0xFF) + 1) * ((b & 0xFF) + 1) - 1;
    u32 g = (((a >> 8) & 0xFF) + 1) * (((b >> 8) & 0xFF) + 1) - 1;
    u32 bl = (((a >> 16) & 0xFF) + 1) * (((b >> 16) & 0xFF) + 1) - 1;
    u32 al = ((a >> 24) + 1) * ((b >> 24) + 1) - 1;
    return (r >> 6) | (g >> 6) << 8 | (bl >> 6) << 16 | (al >> 5) << 24;
}

static inline u32 add_sat(u32 a, u32 b) {
    u32 r = (a & 0xFF) + (b & 0xFF), g = ((a >> 8) & 0xFF) + ((b >> 8) & 0xFF), bl = ((a >> 16) & 0xFF) + ((b >> 16) & 0xFF);
    return (r > 63 ? 63 : r) | (g > 63 ? 63 : g) << 8 | (bl > 63 ? 63 : bl) << 16 | (a & 0xFF000000u);
}

static inline __attribute__((always_inline)) u32 shade(const Poly *P, u32 r, u32 g, u32 b, s32 s, s32 t, const int kind) {
    u32 vc = r | g << 8 | b << 16 | P->alpha << 24;
    switch (kind) {
    case K_COLOR: case K_SHADOW: return vc;
    case K_TEX: return modulate(texel(P, s, t), vc);
    case K_DECAL: {
        u32 tx = texel(P, s, t), at = tx >> 24;
        if (at == 0) return vc;
        if (at == 31) return (tx & 0xFFFFFF) | P->alpha << 24;
        u32 rr = ((tx & 0xFF) * at + r * (31 - at)) >> 5;
        u32 gg = (((tx >> 8) & 0xFF) * at + g * (31 - at)) >> 5;
        u32 bb = (((tx >> 16) & 0xFF) * at + b * (31 - at)) >> 5;
        return rr | gg << 8 | bb << 16 | P->alpha << 24;
    }
    case K_TOON: return (P->toon[r >> 1] & 0xFFFFFF) | P->alpha << 24;
    case K_TOON_TEX: return modulate(texel(P, s, t), (P->toon[r >> 1] & 0xFFFFFF) | P->alpha << 24);
    case K_HIGH: return add_sat(r | r << 8 | r << 16 | P->alpha << 24, P->toon[r >> 1]);
    default: return add_sat(modulate(texel(P, s, t), r | r << 8 | r << 16 | P->alpha << 24), P->toon[r >> 1]);
    }
}

static inline bool depth_pass(const Poly *P, u32 z, u32 old) {
    if (P->depth_equal) {
        u32 tol = P->wbuffer ? 0xFF : 0x200;
        return z + tol - old <= 2 * tol;   /* |z - old| <= tol */
    }
    return z < old;
}

static u32 plot_edge = A_EDGE;   /* A_EDGE: the pixels drawn now are on their polygon's edge */

static inline void plot(const Poly *P, int i, u32 z, u32 col) {
    u32 a = col >> 24;
    if (a == 0) return;
    if (P->alpha_test && a <= P->alpha_ref) return;
    u32 at = abuf[i];
    if (a == 31) {   /* opaque pixel, also of a translucent polygon */
        cbuf[i] = col;
        zbuf[i] = z;
        abuf[i] = (at & A_STENCIL) | P->id | plot_edge | (P->fog ? A_FOG : 0);
        return;
    }
    if ((at & A_TRANS) && ((at >> A_TRANS_ID_SHIFT) & 0x3F) == P->id) return;   /* same mesh: once */
    u32 dst = cbuf[i], da = dst >> 24;
    if (P->blend && da) {
        u32 r = ((col & 0xFF) * (a + 1) + (dst & 0xFF) * (31 - a)) >> 5;
        u32 g = (((col >> 8) & 0xFF) * (a + 1) + ((dst >> 8) & 0xFF) * (31 - a)) >> 5;
        u32 b = (((col >> 16) & 0xFF) * (a + 1) + ((dst >> 16) & 0xFF) * (31 - a)) >> 5;
        u32 na = a > da ? a : da;
        cbuf[i] = r | g << 8 | b << 16 | na << 24;
    } else {
        cbuf[i] = col;
    }
    if (P->trans_depth) zbuf[i] = z;
    abuf[i] = (at & (A_OPAQUE_ID | A_EDGE | A_STENCIL | ((at & A_FOG) && P->fog ? A_FOG : 0))) | A_TRANS |
              P->id << A_TRANS_ID_SHIFT;
}

/* Fixed-point values along a run of pixels: depth 24.7, colours 6.16, texels 16.16. */
typedef struct { s32 z, r, g, b, s, t; } Run;

static inline __attribute__((always_inline)) void run(const Poly *P, int i, int n, Run v, const Run d, const int kind) {
    for (; n > 0; n--, i++, v.z += d.z, v.r += d.r, v.g += d.g, v.b += d.b, v.s += d.s, v.t += d.t) {
        u32 depth = (u32)v.z >> 7;
        if (kind == K_SHADOW_MASK) {   /* where the shadow volume is behind what is drawn */
            if (!depth_pass(P, depth, zbuf[i])) abuf[i] |= A_STENCIL;
            continue;
        }
        if (kind == K_SHADOW) {
            if (!(abuf[i] & A_STENCIL)) continue;
            abuf[i] &= ~A_STENCIL;
            if ((abuf[i] & A_OPAQUE_ID) == P->id) continue;
        }
        if (!depth_pass(P, depth, zbuf[i])) continue;
        plot(P, i, depth, shade(P, (u32)v.r >> 16, (u32)v.g >> 16, (u32)v.b >> 16, v.s, v.t, kind));
    }
}

static void run_kind(const Poly *P, int i, int n, Run v, Run d) {
    switch (P->kind) {
    case K_COLOR: run(P, i, n, v, d, K_COLOR); break;
    case K_TEX: run(P, i, n, v, d, K_TEX); break;
    case K_DECAL: run(P, i, n, v, d, K_DECAL); break;
    case K_TOON: run(P, i, n, v, d, K_TOON); break;
    case K_TOON_TEX: run(P, i, n, v, d, K_TOON_TEX); break;
    case K_HIGH: run(P, i, n, v, d, K_HIGH); break;
    case K_HIGH_TEX: run(P, i, n, v, d, K_HIGH_TEX); break;
    case K_SHADOW_MASK: run(P, i, n, v, d, K_SHADOW_MASK); break;
    default: run(P, i, n, v, d, K_SHADOW); break;
    }
}

/* What is interpolated: screen x, depth (z, linear on screen), 1/w, and the colours and
 * texture coordinates divided by w. */
typedef struct { float x, z, iw, r, g, b, s, t; } Attr;

static inline Attr attr_at(const Attr *a, const Attr *d, float f) {
    Attr r = {a->x + d->x * f, a->z + d->z * f, a->iw + d->iw * f, a->r + d->r * f,
              a->g + d->g * f, a->b + d->b * f, a->s + d->s * f, a->t + d->t * f};
    return r;
}

static inline Attr attr_slope(const Attr *a, const Attr *b, float inv) {
    Attr r = {(b->x - a->x) * inv, (b->z - a->z) * inv, (b->iw - a->iw) * inv, (b->r - a->r) * inv,
              (b->g - a->g) * inv, (b->b - a->b) * inv, (b->s - a->s) * inv, (b->t - a->t) * inv};
    return r;
}

static inline s32 clampf(float v, float lo, float hi) { return (s32)(v < lo ? lo : v > hi ? hi : v); }

/* The exact values at a point of the row (1/w divided out). */
static inline Run exact(const Poly *P, const Attr *a) {
    float w = 1.0f / a->iw;
    Run v;
    v.z = P->wbuffer ? clampf(w * 128.0f, 0.0f, 16777215.0f * 128.0f) : clampf(a->z * 128.0f, 0.0f, 16777215.0f * 128.0f);
    v.r = clampf(a->r * w, 0.0f, 4194303.0f);   /* 63.99 in 6.16 */
    v.g = clampf(a->g * w, 0.0f, 4194303.0f);
    v.b = clampf(a->b * w, 0.0f, 4194303.0f);
    v.s = clampf(a->s * w, -2147483520.0f, 2147483520.0f);
    v.t = clampf(a->t * w, -2147483520.0f, 2147483520.0f);
    return v;
}

static const float inv_steps[SEG + 1] = {
    1.0f, 1.0f, 1.0f / 2, 1.0f / 3, 1.0f / 4, 1.0f / 5, 1.0f / 6, 1.0f / 7, 1.0f / 8, 1.0f / 9,
    1.0f / 10, 1.0f / 11, 1.0f / 12, 1.0f / 13, 1.0f / 14, 1.0f / 15, 1.0f / 16,
};

static void draw_span(const Poly *P, int y, const Attr *L, const Attr *R) {
    int xa = (int)(L->x + 0.5f), xb = (int)(R->x + 0.5f);   /* pixels whose centre is inside */
    if (L->x + 0.5f < 0) xa = 0;
    if (xa < 0) xa = 0;
    if (xb > W) xb = W;
    if (xb <= xa) return;
    float span = R->x - L->x;
    Attr d = attr_slope(L, R, span > 1e-6f ? 1.0f / span : 0.0f);
    Attr c = attr_at(L, &d, (float)xa + 0.5f - L->x);
    for (int x0 = xa; x0 < xb; x0 += SEG) {
        int n = xb - x0 < SEG ? xb - x0 : SEG;
        Run v = exact(P, &c), dv = {0, 0, 0, 0, 0, 0};
        if (n > 1) {
            Attr e = attr_at(&c, &d, (float)(n - 1));
            Run ve = exact(P, &e);
            float k = inv_steps[n - 1];
            dv.z = (s32)((float)(ve.z - v.z) * k);
            dv.r = (s32)((float)(ve.r - v.r) * k);
            dv.g = (s32)((float)(ve.g - v.g) * k);
            dv.b = (s32)((float)(ve.b - v.b) * k);
            dv.s = (s32)(((float)ve.s - (float)v.s) * k);
            dv.t = (s32)(((float)ve.t - (float)v.t) * k);
        }
        run_kind(P, y * W + x0, n, v, dv);
        c = attr_at(&c, &d, (float)n);
    }
}

static void setup_poly(const GxList *l, const GxPolygon *p, Poly *P) {
    P->alpha = (p->attr >> 16) & 31;
    P->id = (p->attr >> 24) & 0x3F;
    P->fog = (p->attr >> 15) & 1;
    P->depth_equal = (p->attr >> 14) & 1;
    P->trans_depth = (p->attr >> 11) & 1;
    P->wbuffer = (l->swap >> 1) & 1;
    P->blend = (l->disp3dcnt >> 3) & 1;
    P->alpha_test = (l->disp3dcnt >> 2) & 1;
    P->alpha_ref = l->alpha_ref;
    P->translucent = p->translucent;
    P->toon = toon_rgb;
    P->tex = NULL;
    P->tw = P->th = 1;
    P->smask = P->tmask = 0;
    P->tshift = 0;
    P->swrap = P->twrap = 0;
    u32 fmt = (p->tex >> 26) & 7, mode = (p->attr >> 4) & 3;
    if ((l->disp3dcnt & 1) && fmt && mode != 3) {
        P->tshift = 3 + ((p->tex >> 20) & 7);
        P->tw = 1u << P->tshift;
        P->th = 8u << ((p->tex >> 23) & 7);
        P->smask = P->tw - 1;
        P->tmask = P->th - 1;
        P->swrap = (int)(((p->tex >> 16) & 1) | ((p->tex >> 16) & 1 ? ((p->tex >> 18) & 1) << 1 : 0));
        P->twrap = (int)(((p->tex >> 17) & 1) | ((p->tex >> 17) & 1 ? ((p->tex >> 19) & 1) << 1 : 0));
        P->tex = texture(l, p->tex, p->pal, P->tw, P->th);
    }
    bool tex = P->tex != NULL, highlight = (l->disp3dcnt >> 1) & 1;
    switch (mode) {
    case 0: P->kind = tex ? K_TEX : K_COLOR; break;
    case 1: P->kind = tex ? K_DECAL : K_COLOR; break;
    case 2: P->kind = highlight ? (tex ? K_HIGH_TEX : K_HIGH) : (tex ? K_TOON_TEX : K_TOON); break;
    default: P->kind = P->id == 0 ? K_SHADOW_MASK : K_SHADOW; break;
    }
}

static u64 polys_drawn, edge_splits;

/* The polygon's vertices on the screen. */
static void screen_vertices(const GxList *l, const GxPolygon *p, GxSV *out) {
    u32 vp = p->viewport;
    float x1 = (float)(vp & 0xFF), y1 = (float)((vp >> 8) & 0xFF);
    float hw = 0.5f * (float)((int)((vp >> 16) & 0xFF) - (int)(vp & 0xFF) + 1);
    float hh = 0.5f * (float)((int)(vp >> 24) - (int)((vp >> 8) & 0xFF) + 1);
    for (int k = 0; k < p->count; k++) {
        const GxVertex *v = &l->v[p->first + k];
        float iw = 1.0f / (float)(v->w > 0 ? v->w : 1);
        GxSV *o = &out[k];
        o->x = ((float)v->x * iw + 1.0f) * hw + x1;
        o->y = 192.0f - (((float)v->y * iw + 1.0f) * hh + y1);
        o->z = (float)v->z * iw * 8388608.0f + 8388096.0f;   /* ((z/w) * 0x4000 + 0x3FFF) * 0x200 */
        o->iw = iw;
        o->r = (float)v->r * 65536.0f * iw;
        o->g = (float)v->g * 65536.0f * iw;
        o->b = (float)v->b * 65536.0f * iw;
        o->s = (float)v->s * 4096.0f * iw;   /* 1/16 texel -> 16.16 texels */
        o->t = (float)v->t * 4096.0f * iw;
    }
}

/* Can the polygon have transparent texels among its opaque pixels? (A decal polygon cannot: where
 * its texture is transparent, its own colour shows.) Inside the others, every neighbour of a pixel
 * is the polygon itself or something nearer: all their pixels may get an outline. */
bool render3d_has_holes(const GxList *l, const GxPolygon *p) {
    u32 fmt = (p->tex >> 26) & 7, mode = (p->attr >> 4) & 3;
    if (!(l->disp3dcnt & (1 << 5)) || !(l->disp3dcnt & 1) || fmt == 0 || mode == 1 || mode == 3 ||
        ((p->attr >> 16) & 31) != 31)
        return false;
    if (fmt >= 2 && fmt <= 4) return (p->tex >> 29) & 1;   /* palette colour 0 transparent */
    return true;                                           /* alpha formats, 4x4 blocks, direct colour */
}

/* The values at point (x, y) of polygon v, as the drawing interpolates them: along the edges,
 * then along the row. */
static bool sv_at(const GxSV *v, int n, float x, float y, GxSV *out) {
    GxSV L = {0}, R = {0};
    int found = 0;
    for (int k = 0; k < n; k++) {
        const GxSV *a = &v[k], *b = &v[(k + 1) % n];
        if (a->y > b->y) {
            const GxSV *t = a;
            a = b;
            b = t;
        }
        if (y < a->y || y > b->y || b->y - a->y < 1e-6f) continue;
        float f = (y - a->y) / (b->y - a->y);
        GxSV e = {a->x + (b->x - a->x) * f, y, a->z + (b->z - a->z) * f, a->iw + (b->iw - a->iw) * f,
                  a->r + (b->r - a->r) * f, a->g + (b->g - a->g) * f, a->b + (b->b - a->b) * f,
                  a->s + (b->s - a->s) * f, a->t + (b->t - a->t) * f};
        if (!found) L = R = e;
        else if (e.x < L.x) L = e;
        else if (e.x > R.x) R = e;
        found++;
    }
    if (found < 2) return false;
    float span = R.x - L.x, f = span > 1e-6f ? (x - L.x) / span : 0.0f;
    *out = (GxSV){x, y, L.z + (R.z - L.z) * f, L.iw + (R.iw - L.iw) * f, L.r + (R.r - L.r) * f,
                  L.g + (R.g - L.g) * f, L.b + (R.b - L.b) * f, L.s + (R.s - L.s) * f, L.t + (R.t - L.t) * f};
    return true;
}

/* The corners of the polygon's inside: each edge moved inwards by the width of its row of edge
 * pixels (one pixel across, or one along the axis it runs closest to: the pixels a neighbour of
 * which is outside). 0 when there is no inside (a thin polygon is all edge). */
int render3d_inset(const GxSV *v, int n, GxSV *in) {
    if (n < 3 || n > 10) return 0;
    float cx = 0, cy = 0, area2 = 0;
    for (int k = 0; k < n; k++) {
        cx += v[k].x;
        cy += v[k].y;
        area2 += v[k].x * v[(k + 1) % n].y - v[(k + 1) % n].x * v[k].y;
    }
    if (area2 > -8.0f && area2 < 8.0f) return 0;   /* (less than 4 pixels) */
    cx /= (float)n;
    cy /= (float)n;
    float nx[10], ny[10], c[10];
    for (int k = 0; k < n; k++) {
        const GxSV *a = &v[k], *b = &v[(k + 1) % n];
        float dx = b->x - a->x, dy = b->y - a->y, len = sqrtf(dx * dx + dy * dy);
        if (len < 1e-3f) return 0;
        float ux = -dy / len, uy = dx / len;
        if (ux * (cx - a->x) + uy * (cy - a->y) < 0) {   /* inwards */
            ux = -ux;
            uy = -uy;
        }
        float ax = ux < 0 ? -ux : ux, ay = uy < 0 ? -uy : uy;
        nx[k] = ux;
        ny[k] = uy;
        c[k] = ux * a->x + uy * a->y + (ax > ay ? ax : ay);
    }
    for (int k = 0; k < n; k++) {
        int a = (k + n - 1) % n;
        float det = nx[a] * ny[k] - ny[a] * nx[k];
        if (det > -1e-3f && det < 1e-3f) return 0;   /* (edges in a line) */
        float px = (c[a] * ny[k] - ny[a] * c[k]) / det, py = (nx[a] * c[k] - c[a] * nx[k]) / det;
        for (int j = 0; j < n; j++)
            if (nx[j] * px + ny[j] * py < c[j] - 1e-3f) return 0;   /* the inside folded over: none */
        if (!sv_at(v, n, px, py, &in[k])) return 0;
    }
    return n;
}

static void raster(const Poly *P, const GxSV *v, int n);

static void draw_polygon(const GxList *l, const GxPolygon *p) {
    if (((p->attr >> 16) & 31) == 0) return;   /* wireframe: not drawn yet */
    Poly P;
    setup_poly(l, p, &P);
    GxSV sv[10], in[10];
    int n = p->count;
    screen_vertices(l, p, sv);
    polys_drawn++;
    if (render3d_has_holes(l, p) && render3d_inset(sv, n, in) == n) {
        edge_splits++;
        plot_edge = A_EDGE;
        for (int k = 0; k < n; k++) {
            GxSV ring[4] = {sv[k], sv[(k + 1) % n], in[(k + 1) % n], in[k]};
            raster(&P, ring, 4);
        }
        plot_edge = 0;
        raster(&P, in, n);
        plot_edge = A_EDGE;
        return;
    }
    raster(&P, sv, n);
}

/* Draws the convex polygon v. */
static void raster(const Poly *P, const GxSV *v, int n) {
    Attr sv[10];
    float sy[10];
    float ymin = 1e9f, ymax = -1e9f;
    for (int k = 0; k < n; k++) {
        sv[k] = (Attr){v[k].x, v[k].z, v[k].iw, v[k].r, v[k].g, v[k].b, v[k].s, v[k].t};
        sy[k] = v[k].y;
        if (sy[k] < ymin) ymin = sy[k];
        if (sy[k] > ymax) ymax = sy[k];
    }
    int ya = (int)(ymin + 0.5f), yb = (int)(ymax + 0.5f);   /* rows whose centre is inside */
    if (ymin + 0.5f < 0) ya = 0;
    if (ya < 0) ya = 0;
    if (yb > H) yb = H;
    if (yb <= ya) return;

    /* the edges, top to bottom, with their slopes per row */
    struct { float y0, y1; Attr a, d; } edge[10];
    int ne = 0;
    for (int k = 0; k < n; k++) {
        int a = k, b = (k + 1) % n;
        if (sy[a] == sy[b]) continue;
        if (sy[a] > sy[b]) {
            int t = a;
            a = b;
            b = t;
        }
        edge[ne].y0 = sy[a];
        edge[ne].y1 = sy[b];
        edge[ne].a = sv[a];
        edge[ne].d = attr_slope(&sv[a], &sv[b], 1.0f / (sy[b] - sy[a]));
        ne++;
    }

    for (int y = ya; y < yb; y++) {
        float yc = (float)y + 0.5f;
        Attr L, R;
        int found = 0;
        for (int k = 0; k < ne; k++) {
            if (yc < edge[k].y0 || yc >= edge[k].y1) continue;
            Attr e = attr_at(&edge[k].a, &edge[k].d, yc - edge[k].y0);
            if (!found) L = R = e;
            else if (e.x < L.x) L = e;
            else if (e.x > R.x) R = e;
            found++;
        }
        if (found >= 2) draw_span(P, y, &L, &R);
    }
}

static u32 clear_depth24(const GxList *l) {
    u32 d = l->clear_depth & 0x7FFF;
    return d * 0x200 + ((d + 1) / 0x8000) * 0x1FF;
}

/* Outlines (DISP3DCNT bit 5): an opaque pixel on the edge of its polygon (A_EDGE, see
 * render3d_inset), in front of a neighbour of another polygon ID (or of the rear plane), takes the
 * edge colour of its ID. Each pair of neighbours is looked at once, from its left or upper pixel. */
static void edges(const GxList *l) {
    u32 clear_id = (l->clear_color >> 24) & 0x3F, clear_z = clear_depth24(l);
    static u8 marked[W * H];
    memset(marked, 0, sizeof marked);
#define ID_OF(a) ((a) & A_OPAQUE_ID)   /* (the rear plane's: the clear ID) */
#define PAIR(i, j)                                                       \
    do {                                                                 \
        u32 ai = abuf[i], aj = abuf[j];                                  \
        if ((ai | aj) & A_EDGE) {                                        \
            u32 idi = ID_OF(ai), idj = ID_OF(aj);                        \
            if (idi != idj) {                                            \
                if ((ai & A_EDGE) && zbuf[i] < zbuf[j]) marked[i] = 1;   \
                if ((aj & A_EDGE) && zbuf[j] < zbuf[i]) marked[j] = 1;   \
            }                                                            \
        }                                                                \
    } while (0)
    for (int y = 0; y < H; y++) {
        int row = y * W;
        for (int x = 0; x + 1 < W; x++) PAIR(row + x, row + x + 1);
        if (y + 1 < H)
            for (int x = 0; x < W; x++) PAIR(row + x, row + W + x);
    }
#undef PAIR
#undef ID_OF
    /* the screen's border counts as the rear plane */
    for (int x = 0; x < W; x++) {
        int t = x, b = (H - 1) * W + x;
        if ((abuf[t] & A_EDGE) && (abuf[t] & A_OPAQUE_ID) != clear_id && zbuf[t] < clear_z) marked[t] = 1;
        if ((abuf[b] & A_EDGE) && (abuf[b] & A_OPAQUE_ID) != clear_id && zbuf[b] < clear_z) marked[b] = 1;
    }
    for (int y = 0; y < H; y++) {
        int a = y * W, b = y * W + W - 1;
        if ((abuf[a] & A_EDGE) && (abuf[a] & A_OPAQUE_ID) != clear_id && zbuf[a] < clear_z) marked[a] = 1;
        if ((abuf[b] & A_EDGE) && (abuf[b] & A_OPAQUE_ID) != clear_id && zbuf[b] < clear_z) marked[b] = 1;
    }
    u32 colors[8];
    for (int k = 0; k < 8; k++) colors[k] = rgb6(l->edge_color[k], 0);
    for (int i = 0; i < W * H; i++)
        if (marked[i]) cbuf[i] = colors[(abuf[i] & A_OPAQUE_ID) >> 3] | (cbuf[i] & 0xFF000000u);
}

/* The fog's density (0-128) by depth (24 bits) >> 14, from the fog table. */
static void fog_densities(const GxList *l, u8 density_of[0x8000 >> 5]) {
    u32 shift = (l->disp3dcnt >> 8) & 15;
    u32 step = 0x400u >> shift;
    if (!step) step = 1;
    u32 offset = l->fog_offset;
    for (u32 z = 0; z < 0x8000; z += 32) {
        u32 density;
        if (z < offset) {
            density = l->fog_table[0];
        } else {
            u32 pos = ((z - offset) << 4) / step;   /* 1/16 of a table step */
            u32 k = pos >> 4, frac = pos & 15;
            density = k >= 31 ? l->fog_table[31] : (l->fog_table[k] * (16 - frac) + l->fog_table[k + 1] * frac) >> 4;
        }
        density_of[z >> 5] = (u8)(density >= 127 ? 128 : density);
    }
}

/* A colour (rgb6()) fogged by `density` (1-128) towards fc: (c * (128 - density) + fc * density)
 * >> 7 for each channel, two channels per multiplication (red and blue, then green and alpha:
 * 6 bits each, so a product, below 8064, never reaches the other half of the word). */
static inline u32 fogged(u32 c, u32 fc, u32 density, bool alpha_only) {
    u32 inv = 128 - density;
    u32 hi = ((((c >> 8) & 0x00FF00FFu) * inv + ((fc >> 8) & 0x00FF00FFu) * density) << 1) & 0xFF00FF00u;
    if (alpha_only) return (c & 0xFFFFFFu) | (hi & 0xFF000000u);
    u32 lo = (((c & 0x00FF00FFu) * inv + (fc & 0x00FF00FFu) * density) >> 7) & 0x00FF00FFu;
    return lo | hi;
}

/* Fog (DISP3DCNT bit 7): by depth, from the fog table, on the pixels whose polygon asks for it. */
static void fog(const GxList *l) {
    bool alpha_only = (l->disp3dcnt >> 6) & 1;
    u32 fc = rgb6(l->fog_color & 0x7FFF, (l->fog_color >> 16) & 31);
    u8 density_of[0x8000 >> 5];
    fog_densities(l, density_of);
    for (int i = 0; i < W * H; i++) {
        if (!(abuf[i] & A_FOG)) continue;
        u32 density = density_of[zbuf[i] >> 14];
        if (density) cbuf[i] = fogged(cbuf[i], fc, density, alpha_only);
    }
}

/* The compositor's form of a colour (rgb6()): 15 bits, bit 15 where something is drawn. */
static inline u16 color15(u32 c) {
    return (u16)(((c >> 24) ? 0x8000 : 0) | ((c & 0xFF) >> 1) | (((c >> 8) & 0xFF) >> 1) << 5 |
                 (((c >> 16) & 0xFF) >> 1) << 10);
}

#define Z_OF(px) (low ? (px) >> 8 : (px) & 0xFFFFFFu)
#define ST_OF(px) (low ? (px) & 0xFFu : (px) >> 24)
#define ID_OF(px) (ST_OF(px) & 0x3F)   /* a neighbour's, for the outlines (the rear plane's: the clear ID) */

/* The constants of a finish_rows() variant. */
typedef struct {
    u32 slow, clear_id, clear_z, fc;
    bool alpha_only;
    u32 colors[8];
    const u8 *density_of;
} FinishK;

/* One pixel of finish_rows(). `border`: on the picture's edge (first or last row or column), where
 * a missing neighbour stands for the rear plane; inside, the four neighbours are read at once and
 * a pixel whose neighbours all have its polygon ID needs nothing more for the outlines. */
static inline __attribute__((always_inline)) void finish_px(const FinishK *k, int x, const u32 *crow,
                                                            const u32 *drow, const u32 *up, const u32 *down,
                                                            u16 *oc, u8 *oa, const bool depth, const bool low,
                                                            const bool do_edges, const bool do_fog,
                                                            const bool border) {
    u32 px = crow[x];
    u32 d = depth ? drow[x] : 0, st = depth ? ST_OF(d) : 0;
    if (!(st & k->slow)) {
        u32 a5 = (px & 0xFF) >> 3;
        oa[x] = (u8)a5;
        oc[x] = (u16)((a5 ? 0x8000 : 0) | (px >> 27) | ((px >> 19) & 31) << 5 | ((px >> 11) & 31) << 10);
        return;
    }
    u32 c = (px >> 26) | ((px >> 18) & 0x3F) << 8 | ((px >> 10) & 0x3F) << 16 | ((px & 0xFF) >> 3) << 24;
    if (do_edges && (st & 0x80)) {
        u32 id = st & 0x3F, z = Z_OF(d);
        bool mark;
        if (!border) {
            u32 nl = drow[x - 1], nr = drow[x + 1], nu = up[x], nd = down[x];
            if (!(((nl ^ d) | (nr ^ d) | (nu ^ d) | (nd ^ d)) & (low ? 0x3Fu : 0x3F000000u)))
                mark = false;   /* same polygon all around */
            else
                mark = (ID_OF(nl) != id && z < Z_OF(nl)) || (ID_OF(nr) != id && z < Z_OF(nr)) ||
                       (ID_OF(nu) != id && z < Z_OF(nu)) || (ID_OF(nd) != id && z < Z_OF(nd));
        } else {
            bool rear = k->clear_id != id && z < k->clear_z;   /* the rear plane, beyond the border */
            mark = x == 0 ? rear : (ID_OF(drow[x - 1]) != id && z < Z_OF(drow[x - 1]));
            if (!mark) mark = x == W - 1 ? rear : (ID_OF(drow[x + 1]) != id && z < Z_OF(drow[x + 1]));
            if (!mark) mark = !up ? rear : (ID_OF(up[x]) != id && z < Z_OF(up[x]));
            if (!mark) mark = !down ? rear : (ID_OF(down[x]) != id && z < Z_OF(down[x]));
        }
        if (mark) c = k->colors[id >> 3] | (c & 0xFF000000u);
    }
    if (do_fog && (st & 0x40)) {
        u32 density = k->density_of[Z_OF(d) >> 14];
        if (density) c = fogged(c, k->fc, density, k->alpha_only);
    }
    oa[x] = (u8)(c >> 24);
    oc[x] = color15(c);
}

/* One variant of finish_gpu(): `low` (where the stencil sits in the depth word), with or without the
 * depth, outlines, fog; constants once inlined, so each variant has its own loop. A pixel that
 * neither outline nor fog touches goes straight from the GPU's word to the compositor's form. */
static inline __attribute__((always_inline)) void finish_rows(const GxList *l, const GpuPicture *g, Picture *out,
                                                              const bool depth, const bool low,
                                                              const bool do_edges, const bool do_fog,
                                                              const u8 *density_of) {
    FinishK k;
    k.clear_id = (l->clear_color >> 24) & 0x3F;
    k.clear_z = clear_depth24(l);
    for (int i = 0; i < 8; i++) k.colors[i] = rgb6(l->edge_color[i], 0);
    k.alpha_only = (l->disp3dcnt >> 6) & 1;
    k.fc = rgb6(l->fog_color & 0x7FFF, (l->fog_color >> 16) & 31);
    k.slow = (do_edges ? 0x80u : 0) | (do_fog ? 0x40u : 0);
    k.density_of = density_of;
#define ROW(y) ((g->rows_flip ? H - 1 - (y) : (y)) * W)
#define PX(x, border) finish_px(&k, (x), crow, drow, up, down, oc, oa, depth, low, do_edges, do_fog, (border))
    for (int y = 0; y < H; y++) {
        const u32 *crow = g->color + ROW(y);
        const u32 *drow = depth ? g->depth + ROW(y) : NULL;
        const u32 *up = depth && y > 0 ? g->depth + ROW(y - 1) : NULL;
        const u32 *down = depth && y + 1 < H ? g->depth + ROW(y + 1) : NULL;
        u16 *oc = out->color + y * W;
        u8 *oa = out->alpha + y * W;
        if (!do_edges || y == 0 || y == H - 1) {   /* (without outlines, nothing reads a neighbour) */
            for (int x0 = 0; x0 < W; x0 += 8) {
                /* the words come from memory the GPU wrote: asked for a few cache lines ahead */
                __builtin_prefetch(crow + x0 + 32);
                if (depth) __builtin_prefetch(drow + x0 + 32);
                for (int x = x0; x < x0 + 8; x++) PX(x, do_edges);
            }
            continue;
        }
        PX(0, true);
        for (int x0 = 0; x0 < W; x0 += 8) {
            __builtin_prefetch(crow + x0 + 32);
            __builtin_prefetch(drow + x0 + 32);
            __builtin_prefetch(down + x0 + 32);
            int from = x0 ? x0 : 1, to = x0 + 8 < W ? x0 + 8 : W - 1;
            for (int x = from; x < to; x++) PX(x, false);
        }
        PX(W - 1, true);
    }
#undef PX
#undef ROW
}
#undef Z_OF
#undef ST_OF
#undef ID_OF

/* A picture from the GPU to the compositor, with the outlines and the fog: what filling cbuf,
 * zbuf and abuf, then edges(), fog() and the conversion would give, in one pass over the GPU's
 * words (on the 3DS's third core, seven passes over 192 KiB arrays were most of the 3D's time). */
static void finish_gpu(const GxList *l, const GpuPicture *g, Picture *out) {
    const bool do_edges = (l->disp3dcnt & (1 << 5)) && g->depth, do_fog = (l->disp3dcnt & (1 << 7)) && g->depth;
    u8 density_of[0x8000 >> 5];
    if (do_fog) fog_densities(l, density_of);
    if (!g->depth) {
        finish_rows(l, g, out, false, false, false, false, density_of);
        return;
    }
    switch ((g->stencil_low ? 4 : 0) | (do_edges ? 2 : 0) | (do_fog ? 1 : 0)) {
    case 0: finish_rows(l, g, out, true, false, false, false, density_of); break;
    case 1: finish_rows(l, g, out, true, false, false, true, density_of); break;
    case 2: finish_rows(l, g, out, true, false, true, false, density_of); break;
    case 3: finish_rows(l, g, out, true, false, true, true, density_of); break;
    case 4: finish_rows(l, g, out, true, true, false, false, density_of); break;
    case 5: finish_rows(l, g, out, true, true, false, true, density_of); break;
    case 6: finish_rows(l, g, out, true, true, true, false, density_of); break;
    default: finish_rows(l, g, out, true, true, true, true, density_of); break;
    }
}

static int poly_order_cmp(const void *pa, const void *pb) {
    const GxPolygon *a = *(const GxPolygon *const *)pa, *b = *(const GxPolygon *const *)pb;
    if (a->ymax != b->ymax) return a->ymax - b->ymax;
    if (a->ymin != b->ymin) return a->ymin - b->ymin;
    return a < b ? -1 : a > b;
}

u32 render3d_translucent_order(const GxList *l, const GxPolygon **order) {
    u32 nt = 0;
    for (u32 k = 0; k < l->np; k++)
        if (l->p[k].translucent) order[nt++] = &l->p[k];
    if (!(l->swap & 1)) qsort(order, nt, sizeof order[0], poly_order_cmp);
    return nt;
}

/* Drawing time, for the reports: written by the thread that draws, read by the game's. */
static R3dStats stat;   /* (under the lock) */
static u64 frames_drawn, ticks_drawn, frames_gpu;
volatile u8 g_core2_3d;

/* Everything in software: rear plane and polygons. */
static void draw_software(const GxList *l) {
    u32 cc = l->clear_color;
    u32 clear = rgb6(cc & 0x7FFF, (cc >> 16) & 31);
    u32 cz = clear_depth24(l);
    u32 ca = ((cc >> 24) & 0x3F) | ((cc & 0x8000) ? A_FOG : 0);
    for (int i = 0; i < W * H; i++) {
        cbuf[i] = clear;
        zbuf[i] = cz;
        abuf[i] = ca;
    }
    for (int k = 0; k < 32; k++) toon_rgb[k] = rgb6(l->toon[k], 0);

    for (u32 k = 0; k < l->np; k++)
        if (!l->p[k].translucent) draw_polygon(l, &l->p[k]);
    static const GxPolygon *order[GX_MAX_POLYS];
    u32 nt = render3d_translucent_order(l, order);
    for (u32 k = 0; k < nt; k++) draw_polygon(l, order[k]);
}

#ifndef __3DS__
/* DQIX_CHECK_GPU_FINISH (PC): each software picture also goes through finish_gpu(), as the GPU's
 * words would hold it (both stencil layouts, both row orders), and must come out the same. */
static void check_finish_gpu(const GxList *l, const Picture *want) {
    static int on = -1;
    static u64 frames_checked, bad_frames;
    if (on < 0) on = getenv("DQIX_CHECK_GPU_FINISH") != NULL;
    if (!on) return;
    static u32 color[W * H], depth[W * H];
    static Picture got;
    for (int variant = 0; variant < 4; variant++) {
        bool flip = variant & 1, low = variant & 2;
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                int i = y * W + x, o = (flip ? H - 1 - y : y) * W + x;
                u32 c = pre_color[i], a = pre_attr[i];
                color[o] = (c & 0x3F) << 26 | ((c >> 8) & 0x3F) << 18 | ((c >> 16) & 0x3F) << 10 | (c >> 24) << 3;
                u32 st = (a & 0x3F) | ((a & A_FOG) ? 0x40 : 0) | ((a & A_EDGE) ? 0x80 : 0), z = pre_depth[i] & 0xFFFFFF;
                depth[o] = low ? z << 8 | st : st << 24 | z;
            }
        GpuPicture g = {.color = color, .depth = depth, .rows_flip = flip, .stencil_low = low};
        finish_gpu(l, &g, &got);
        if (memcmp(got.color, want->color, sizeof got.color) || memcmp(got.alpha, want->alpha, sizeof got.alpha)) {
            if (bad_frames++ < 10) LOGW("3d", "finish_gpu (variante %d) diffère du rendu logiciel", variant);
            break;
        }
    }
    if (++frames_checked % 600 == 0)
        LOGI("3d", "finish_gpu vérifiée sur %llu images, %llu différentes", (unsigned long long)frames_checked,
             (unsigned long long)bad_frames);
}
#endif

static void render(const GxList *l, Picture *out) {
    u64 t0 = host_ticks();
    bool gpu = false;
#ifdef __3DS__
    GpuPicture g;
    memset(&g, 0, sizeof g);
    gpu = pica3d_draw(l, (l->disp3dcnt & ((1 << 5) | (1 << 7))) != 0, &g);
    g_core2_3d = C2_3D_AFTER;
    u64 t_after = host_ticks();
    if (gpu) {
        frames_gpu++;
        finish_gpu(l, &g, out);
    }
#endif
    if (!gpu) {
        draw_software(l);
#ifndef __3DS__
        if (getenv("DQIX_CHECK_GPU_FINISH")) {
            memcpy(pre_color, cbuf, sizeof cbuf);
            memcpy(pre_depth, zbuf, sizeof zbuf);
            memcpy(pre_attr, abuf, sizeof abuf);
        }
#endif
        if (l->disp3dcnt & (1 << 5)) edges(l);
        if (l->disp3dcnt & (1 << 7)) fog(l);
        for (int i = 0; i < W * H; i++) {
            out->alpha[i] = (u8)(cbuf[i] >> 24);
            out->color[i] = color15(cbuf[i]);
        }
#ifndef __3DS__
        check_finish_gpu(l, out);
#endif
    }
    u64 t_end = host_ticks(), spent = t_end - t0;
    frames_drawn++;
    ticks_drawn += spent;
    LOCK();
    stat.ticks += spent;
    stat.frames++;
    if (spent > stat.max) stat.max = spent;
#ifdef __3DS__
    if (gpu) {
        stat.gpu_frames++;
        stat.prep += g.prep_ticks;
        stat.gpu += g.gpu_ticks;
        stat.after += t_end - t_after;
        stat.batches += g.batches;
        stat.splits += g.splits;
        stat.draw += g.draw_ticks;
        stat.split += g.split_ticks;
    }
#endif
    UNLOCK();
}

/* ---------------------------------------------------------------------------------------------
 * Frames */

/* A picture the renderer can draw into: neither the one on screen nor the newest. */
static int free_picture(void) {
    for (int i = 0; i < 3; i++)
        if (i != pic_shown && i != pic_latest) return i;
    return 0;
}

static void release(GxList *l) {
    LOCK();
    l->state = L_FREE;
    UNLOCK();
}

#ifdef __3DS__
static LightEvent drawn_ev;   /* a picture was finished */
static void worker_main(void *arg) {
    (void)arg;
    for (;;) {
        g_core2_3d = C2_IDLE;
        LightEvent_Wait(&wake);
        g_core2_3d = C2_3D_POLYGONS;
        LOCK();
        GxList *l = queued;
        queued = NULL;
        drawing = l;
        int target = free_picture();
        pic_target = l ? target : -1;
        UNLOCK();
        if (!l) continue;
        render(l, &pics[target]);
        LOCK();
        pic_latest = target;
        pic_seq[target] = l->seq;
        pic_target = -1;
        drawing = NULL;
        drawn_seq = l->seq;
        l->state = L_FREE;
        UNLOCK();
        LightEvent_Signal(&drawn_ev);
    }
}
#endif

/* The 2D's thread, before a frame (same core, lower priority): waits, `max_ns` at most, for the
 * list the game handed over to be drawn, so the frame shows it. */
void render3d_wait_drawn(u32 seq, long long max_ns) {
#ifdef __3DS__
    if (!async) return;
    u64 t0 = svcGetSystemTick();
    for (;;) {
        LOCK();
        /* (a list replaced before it was drawn: the newer one stands for it) */
        bool pending = (s32)(drawn_seq - seq) < 0 && (queued || drawing);
        UNLOCK();
        if (!pending) return;
        long long left = max_ns - (long long)((svcGetSystemTick() - t0) * 1000000000ull / SYSCLOCK_ARM11);
        if (left <= 0) return;
        LightEvent_WaitTimeout(&drawn_ev, left);
    }
#else
    (void)seq;
    (void)max_ns;
#endif
}

void render3d_init(void) {
#ifndef __3DS__
    late = getenv("DQIX_3D_LATE") ? atoi(getenv("DQIX_3D_LATE")) : 0;
#endif
#ifdef __3DS__
    LightLock_Init(&lock);
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    if (!n3ds) TEX_BUDGET = 1u << 20;
    if (n3ds) {
        LightEvent_Init(&wake, RESET_ONESHOT);
        LightEvent_Init(&drawn_ev, RESET_ONESHOT);
        s32 prio = 0x30;
        svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
        /* above the 2D's thread on the same core (gpu2d.c): the 2D can skip a frame, the 3D is
         * what the eye follows (with the 2D first, the world was redrawn 5 to 20 times a second) */
        worker = threadCreate(worker_main, NULL, 0x8000, prio - 1, 2, true);
        async = worker != NULL;
        LOGI("3d", "%s", async ? "3D dessinée sur le troisième cœur" : "pas de troisième cœur : 3D dessinée à la VBlank");
    }
    struct mallinfo mi = mallinfo();
    LOGI("mémoire", "tas %lu Kio, %lu Kio utilisés au démarrage de la 3D (puis %u Kio par liste de polygones) ; mémoire linéaire libre %lu Kio",
         (unsigned long)(__ctru_heap_size >> 10), (unsigned long)(mi.uordblks >> 10), (unsigned)(sizeof(GxList) >> 10),
         (unsigned long)(linearSpaceFree() >> 10));
#endif
}

GxList *render3d_new_list(void) {
    GxList *l = NULL;
    int empty = -1;
    LOCK();
    for (int i = 0; i < POOL && !l; i++) {
        if (!pool[i]) {
            if (empty < 0) empty = i;
        } else if (pool[i]->state == L_FREE) {
            l = pool[i];
            l->state = L_USED;
        }
    }
    UNLOCK();
    if (!l && empty >= 0) {   /* one thread makes lists (the game's, or the geometry's: gpu3d.c): no one else fills this slot */
        l = calloc(1, sizeof(GxList));
        if (!l) fatal("mémoire insuffisante pour la 3D");
        l->state = L_USED;
        LOCK();
        pool[empty] = l;
        UNLOCK();
    }
    if (!l) fatal("3D : plus de liste de polygones libre");
    l->nv = l->np = 0;
    return l;
}

void render3d_drop_list(GxList *l) { release(l); }

#ifndef __3DS__
/* DQIX_DUMP_POLYS=<frame> (PC): the polygons of the first 3D frame from that frame on, to stderr. */
static void dump_polys(const GxList *l) {
    static long at = -2;
    if (at == -2) {
        const char *e = getenv("DQIX_DUMP_POLYS");
        at = e ? atol(e) : -1;
    }
    if (at < 0 || g_frame < (u64)at) return;
    at = -1;
    fprintf(stderr, "== polygones de l'image %llu : %u polygones, %u sommets, disp3dcnt %08X\n",
            (unsigned long long)g_frame, l->np, l->nv, l->disp3dcnt);
    for (u32 k = 0; k < l->np; k++) {
        const GxPolygon *p = &l->p[k];
        s32 smin = 1 << 30, smax = -(1 << 30), tmin = smin, tmax = smax;
        for (u32 i = 0; i < p->count; i++) {
            const GxVertex *v = &l->v[p->first + i];
            if (v->s < smin) smin = v->s;
            if (v->s > smax) smax = v->s;
            if (v->t < tmin) tmin = v->t;
            if (v->t > tmax) tmax = v->t;
        }
        u32 fmt = (p->tex >> 26) & 7;
        fprintf(stderr, "%4u attr %08X tex %08X (format %u, %ux%u, adresse %05X) pal %04X : %u sommets%s, s %d..%d t %d..%d\n",
                k, p->attr, p->tex, fmt, 8u << ((p->tex >> 20) & 7), 8u << ((p->tex >> 23) & 7), (p->tex & 0xFFFF) << 3,
                p->pal, p->count, p->translucent ? ", translucide" : "", smin, smax, tmin, tmax);
        if (getenv("DQIX_DUMP_VERTS"))   /* screen position of each vertex (viewport applied, x and y in pixels) */
            for (u32 i = 0; i < p->count; i++) {
                const GxVertex *v = &l->v[p->first + i];
                u32 vp = p->viewport;
                double x1 = vp & 0xFF, y1 = (vp >> 8) & 0xFF, x2 = (vp >> 16) & 0xFF, y2 = (vp >> 24) & 0xFF;
                double w = v->w ? v->w : 1;
                double sx = (v->x / w + 1) * (x2 - x1 + 1) / 2 + x1, sy = 191 - ((v->y / w + 1) * (y2 - y1 + 1) / 2 + y1);
                fprintf(stderr, "       sommet x %.3f y %.3f w %d s %.2f t %.2f couleur %u %u %u\n", sx, sy, v->w, v->s / 16.0, v->t / 16.0, v->r, v->g, v->b);
            }
    }
}
#endif

static volatile u32 lists_in;     /* lists the game handed over (render3d_lists) */
static volatile u64 last_list_frame;

u32 render3d_lists(void) { return lists_in; }
u64 render3d_last_list_frame(void) { return last_list_frame; }

void render3d_submit(GxList *l) {
#ifndef __3DS__
    dump_polys(l);
#endif
    l->seq = ++lists_in;
    last_list_frame = g_frame;
    if (late) {   /* the previous list now, this one at the next VBlank */
        GxList *prev = queued;
        queued = l;
        if (!prev) return;
        l = prev;
    }
    if (!async) {
        int target = free_picture();
        u64 t0 = host_ticks();
        render(l, &pics[target]);
        g_prof_ticks[PROF_GPU3D] += host_ticks() - t0;
        pic_latest = target;
        release(l);
        return;
    }
#ifdef __3DS__
    LOCK();
    if (queued) queued->state = L_FREE;   /* not drawn yet: the newer one replaces it */
    queued = l;
    UNLOCK();
    LightEvent_Signal(&wake);
#endif
}

static u64 slots_saved;

/* Keeps, in the list's own copy, the slots of `l` that lie in [lo, hi). */
static void save_slots(GxList *l, const u8 *lo, const u8 *hi) {
    for (int i = 0; i < 4; i++) {
        u8 *p = l->tex_slot[i];
        if (!p || p < lo || p >= hi) continue;
        if (!l->saved_tex[i] && !(l->saved_tex[i] = malloc(0x20000))) fatal("mémoire insuffisante pour la 3D");
        memcpy(l->saved_tex[i], p, 0x20000);
        __atomic_store_n(&l->tex_slot[i], l->saved_tex[i], __ATOMIC_RELEASE);
        slots_saved++;
    }
    for (int i = 0; i < 6; i++) {
        u8 *p = l->pal_slot[i];
        if (!p || p < lo || p >= hi) continue;
        if (!l->saved_pal[i] && !(l->saved_pal[i] = malloc(0x4000))) fatal("mémoire insuffisante pour la 3D");
        memcpy(l->saved_pal[i], p, 0x4000);
        __atomic_store_n(&l->pal_slot[i], l->saved_pal[i], __ATOMIC_RELEASE);
        slots_saved++;
    }
}

/* The game is about to remap a VRAM bank, to write new textures in it (it can write them no
 * other way). The lists the third core has not drawn yet still read their textures from that
 * memory: they get a copy of what it holds now, the textures of their frame. On the console the
 * 3D is drawn a frame late; without this, a cutscene that loads textures every frame showed
 * them half written (big flat squares instead of clouds). */
void render3d_vram_changing(int bank) {
    if ((!async && !late) || late == 2) return;
    static const u32 bank_offset[7] = {0x00000, 0x20000, 0x40000, 0x60000, 0x80000, 0x90000, 0x94000};
    static const u32 bank_size[7] = {0x20000, 0x20000, 0x20000, 0x20000, 0x10000, 0x4000, 0x4000};
    if (bank < 0 || bank > 6) return;
    const u8 *lo = g_vram + bank_offset[bank], *hi = lo + bank_size[bank];
    /* A list the worker frees meanwhile may be reused at once (render3d_new_list, on the
     * geometry's thread in gpu3d.c): copying into it is harmless, as its slots are set again
     * when it is handed over (gpu3d_frame, on this thread). */
    LOCK();
    GxList *a = queued, *b = drawing;
    UNLOCK();
    if (a) save_slots(a, lo, hi);
    if (b && b != a) save_slots(b, lo, hi);
}

bool render3d_begin_frame(u32 seq) {
    LOCK();
    int pick = pic_latest;
    if (async && seq && pick >= 0 && (s32)(pic_seq[pick] - seq) > 0) {
        /* drawn already, the list after the one this frame shows: the picture of that one if
         * it is still there (else the newer one) */
        int best = -1;
        for (int i = 0; i < 3; i++)
            if (i != pic_target && pic_seq[i] && (s32)(pic_seq[i] - seq) <= 0 &&
                (best < 0 || (s32)(pic_seq[i] - pic_seq[best]) > 0))
                best = i;
        if (best >= 0) pick = best;
        else late_pairs++;
    }
    bool fresh = pick >= 0 && pick != pic_shown;
    if (pick >= 0) pic_shown = pick;
    UNLOCK();
    return fresh;
}

u64 render3d_frames_drawn(void) { return frames_drawn; }

const u16 *render3d_line(int line, const u8 **alpha) {
    if (pic_shown < 0) return NULL;
    *alpha = &pics[pic_shown].alpha[line * W];
    return &pics[pic_shown].color[line * W];
}

void render3d_take_stats(R3dStats *s) {
    LOCK();
    *s = stat;
    memset(&stat, 0, sizeof stat);
    UNLOCK();
}

void render3d_describe(char *out, size_t size) {
    double avg = frames_drawn ? (double)ticks_drawn * 1000.0 / (double)g_host_tick_hz / (double)frames_drawn : 0;
    int n = snprintf(out, size, "%llu images 3D dessinées%s, %.2f ms par image en moyenne (%llu par la puce graphique), "
                     "%llu polygones en logiciel ; textures : %llu décodages (%llu Ktexels), cache vidé %llu fois, "
                     "%llu emplacements copiés avant d'être réécrits ; banque remise : %llu textures relues, "
                     "%llu inchangées (pas décodées à nouveau) ; contours : %llu polygones à trous dessinés en deux parties "
                     "(bord et intérieur) ; %llu images avec une 3D plus récente que la leur",
                     (unsigned long long)frames_drawn, async ? " sur le troisième cœur" : "", avg,
                     (unsigned long long)frames_gpu, (unsigned long long)polys_drawn, (unsigned long long)tex_decodes,
                     (unsigned long long)(tex_decoded_texels >> 10), (unsigned long long)tex_flushes,
                     (unsigned long long)slots_saved, (unsigned long long)tex_checked, (unsigned long long)tex_same,
                     (unsigned long long)edge_splits, (unsigned long long)late_pairs);
#ifdef __3DS__
    if (n > 0 && (size_t)n + 4 < size) {
        out[n++] = ' ';
        out[n++] = ';';
        out[n++] = ' ';
        pica3d_describe(out + n, size - (size_t)n);
    }
#else
    (void)n;
#endif
}
