/* The DS 3D renderer on the 3DS's GPU (PICA200, through citro3d): the polygons of a frame
 * (gx.h) are drawn by the GPU, in one of two ways.
 * - New 3DS, usually (g_direct3d): into a texture at the screens' size, with the outlines and the fog,
 *   then the GPU puts both screens together from it and the 2D ("The whole picture on the GPU"
 *   below). Nothing is read back.
 * - Otherwise: into a 256x192 picture, or 320x240 when the screens show the 3D at their own size
 *   (g_hires3d), 400x240 for the top screen (g_wide3d: the DS's view in the middle, the scene
 *   beyond its edges on the sides), read back into the arrays render3d.c works on; render3d.c
 *   then adds the outlines and the fog and hands the picture to the 2D compositor (and to the
 *   screens).
 *
 * The vertices come transformed and clipped (gpu3d.c): here they only get their place on the
 * screen, their depth (Z or W, as the DS's), their colour and texture coordinates. Textures are
 * decoded once (render3d.c) into the GPU's formats and kept until the game changes the texture
 * memory. The polygon ID of each pixel goes to the stencil buffer, for the outlines; when it is
 * read back, so does the fog bit.
 *
 * As on the DS: opaque polygons, then translucent ones in the DS's order; alpha test; alpha
 * blending, the alpha of a pixel being the largest drawn there; the pixels of a translucent
 * polygon that come out opaque write their depth and polygon ID like opaque ones.
 * What differs: the GPU's own rules for which pixels a triangle covers and for rounding (8 bits
 * per colour instead of 6), toon shading worked out per vertex, and three things the game does
 * not use, not done: shadow polygons, the "same translucent polygon ID" rule, and blending over
 * a rear plane of alpha 0.
 *
 * At its first use a test draws a textured square and reads it back: it tells which way up the
 * GPU's pictures and textures are and how depth and stencil come back. If it fails, render3d.c
 * draws in software. */

#include <3ds.h>
#include <citro3d.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gx.h"
#include "gx_shbin.h"   /* the vertex shader (runtime/shaders/gx.v.pica), built by CMake */

static int W = 256, H = 192;   /* the picture's size: the DS's, or HIRES_W (WIDE_W) x HIRES_H */
/* DS pixels (x, from the left) to the GPU's x over w: the picture spans the DS's 256 columns, or
 * 320 for a wide one (32 beyond each edge) */
static float x_scale = 1.0f / 128.0f, x_off = -1.0f;

typedef struct {
    float x, y, z, w;   /* clip coordinates for the GPU */
    u8 r, g, b, a;
    float u, v;
} Vtx;

#define MAX_INDICES (GX_LIST_POLYS * 8 * 3 + 16384)   /* a polygon has 10 vertices at most: 8 triangles; */
#define SCENES_MAX 2   /* in one go: the frame's own picture and the halfway one (render3d.c) */
#define MAX_VERTS (GX_MAX_VERTS + 8192)              /* and room for the edge rings (render3d_inset) */

static enum { G_OFF, G_READY, G_BROKEN } gstate;
static DVLB_s *dvlb;
static shaderProgram_s prog;
static C3D_RenderTarget *target;
static C3D_RenderTarget *target_n, *target_wide;   /* the pictures' targets: the screens' size, and wide (g_wide3d) */
static u32 *rb_color, *rb_depth;   /* the picture and the depth-stencil, read back (linear memory) */
static Vtx *vbuf;
static u16 *ibuf;
static u32 nv, ni;                  /* in use; the halfway picture's vertices are MAX_VERTS further, for the same indices */
/* The rectangles (the screens' pieces, the outlines' pass) have their own: the 3D's thread fills the
 * others while the 2D's thread has the GPU put the screens together. */
#define MAX_QUADS 64
static Vtx *qvbuf;
static u16 *qibuf;
static u32 nq;
static bool in_frame;
/* found by the test */
static bool rows_flip;             /* the picture comes back bottom row first */
static bool tex_flip;              /* textures go to the GPU bottom row first */
static bool stencil_low;           /* depth-stencil words are depth << 8 | stencil */
static C3D_TexEnv env_color, env_tex, env_decal, env_none, env_alpha;
static int u_near1, u_near2;       /* the shader's */
static bool direct_frame;          /* the scene being drawn stays in the video memory (pica3d_draw_scene) */

/* statistics, for the report */
static u64 frames, frames_wide, polys_drawn, batches, uploads, upload_bytes, evictions, wait_ticks, wait_max;
static u64 tex_no_slot, tex_init_failed, edge_splits;
static bool rgba8_broken;   /* found by the test: translucent textures then go as RGBA5551 */
static float cmdbuf_peak;

/* ---------------------------------------------------------------------------------------------
 * Textures */

#define HOLE_CELLS 16
typedef struct {
    u32 key, pal, stamp;
    u64 hash;         /* render3d_texture_changed() */
    u32 last;         /* frame it was last used in */
    bool used;
    bool opaque;      /* every texel fully opaque: no holes (no need to draw in two parts) */
    bool solid;       /* some texel is fully opaque */
    u16 holes[HOLE_CELLS];   /* where the others are, in 16 x 16 cells: a row each, bit x its columns */
    bool flat;        /* for flat polygons: twice as large, smoothed, colour times alpha */
    C3D_Tex tex;
} GTex;

#define GTEX_N 512
static GTex gtex[GTEX_N];
static u32 gtex_bytes, gtex_budget = 16u << 20;   /* less on the Old 3DS */
static u32 *scratch;
static u32 scratch_size;
static u8 morton[64];   /* place of texel (x, y) in its 8x8 tile, y * 8 + x */

static inline u32 c8(u32 v6) {   /* a channel of render3d.c (0-63) to 8 bits */
    u32 c5 = v6 >> 1;
    return c5 << 3 | c5 >> 2;
}

static inline u32 a8(u32 a5) { return a5 << 3 | a5 >> 2; }

/* A decoded texture (render3d.c's colours, rows from the top) into a GPU texture: 8x8 tiles,
 * Morton order inside them. */
static void tex_store(C3D_Tex *t, const u32 *src, u32 w, u32 h, bool rgba8) {
    for (u32 y = 0; y < h; y++) {
        u32 my = tex_flip ? h - 1 - y : y;   /* its row in the GPU's memory */
        const u32 *row = src + y * w;
        u32 base = (my >> 3) * (w >> 3) * 64;
        const u8 *mo = &morton[(my & 7) * 8];
        if (rgba8) {
            u32 *d = (u32 *)t->data + base;
            for (u32 x = 0; x < w; x++) {
                u32 c = row[x];
                d[(x >> 3) * 64 + mo[x & 7]] =
                    c8(c & 0xFF) << 24 | c8((c >> 8) & 0xFF) << 16 | c8((c >> 16) & 0xFF) << 8 | a8(c >> 24);
            }
        } else {
            u16 *d = (u16 *)t->data + base;
            for (u32 x = 0; x < w; x++) {
                u32 c = row[x];
                d[(x >> 3) * 64 + mo[x & 7]] = (u16)(((c & 0xFF) >> 1) << 11 | (((c >> 8) & 0xFF) >> 1) << 6 |
                                                     (((c >> 16) & 0xFF) >> 1) << 1 | (c >> 24 ? 1 : 0));
            }
        }
    }
    GSPGPU_FlushDataCache(t->data, t->size);
}

static void tex_free(GTex *e) {
    C3D_TexDelete(&e->tex);
    gtex_bytes -= e->tex.size;
    e->used = false;
    evictions++;
}

/* At the start of a frame, over the budget: the textures the last frame did not use go. */
static void tex_trim(void) {
    if (gtex_bytes <= gtex_budget) return;
    for (int i = 0; i < GTEX_N; i++)
        if (gtex[i].used && gtex[i].last + 1 < frames) tex_free(&gtex[i]);
}

/* A decoded texture (w x h) to twice its size in place, each texel four times, its colour times
 * its alpha: smoothed by the GPU it enlarges the game's text as the 2D is (crisp, even). */
static void double_texels(u32 *t, u32 w, u32 h) {
    for (u32 y = h; y-- > 0;)
        for (u32 x = w; x-- > 0;) {
            u32 c = t[y * w + x], a = c >> 24;
            if (a < 31) {
                u32 f = a + (a > 0);
                c = a << 24 | (((c >> 16) & 0xFF) * f >> 5) << 16 | (((c >> 8) & 0xFF) * f >> 5) << 8 | ((c & 0xFF) * f >> 5);
            }
            u32 *d = &t[2 * y * 2 * w + 2 * x];
            d[0] = d[1] = d[2 * w] = d[2 * w + 1] = c;
        }
}

static inline u32 log2_of(u32 v) { return 31u - (u32)__builtin_clz(v); }

/* Where a decoded texture is not fully opaque. */
static void find_holes(GTex *e, const u32 *t, u32 w, u32 h) {
    const u32 lw = log2_of(w), lh = log2_of(h);
    bool solid = false, any = false;
    memset(e->holes, 0, sizeof e->holes);
    for (u32 y = 0; y < h; y++) {
        u32 row = 0;
        for (u32 x = 0; x < w; x++) {
            if (*t++ >> 24 == 31) solid = true;
            else row |= 1u << ((x * HOLE_CELLS) >> lw);
        }
        e->holes[(y * HOLE_CELLS) >> lh] |= (u16)row;
        any |= row != 0;
    }
    e->opaque = !any;
    e->solid = solid || rgba8_broken;   /* (one bit of alpha: what is not clear comes out opaque) */
}

/* The cells that the texels from lo to hi (sixteenths of a texel) fall in along one axis of 1 << ln
 * texels; `mode`: bit 0 repeated, bit 1 every other one turned round. */
static u32 cells(s32 lo, s32 hi, u32 ln, u32 mode) {
    const s32 n = 1 << ln, mask = n - 1;
    s32 a = lo >> 4, b = ((hi + 15) >> 4) - 1;
    if (b < a) b = a;
    u32 wrapped = 0;
    if (!(mode & 1)) {
        a = a < 0 ? 0 : a > mask ? mask : a;
        b = b < 0 ? 0 : b > mask ? mask : b;
    } else {
        const s32 turns = (b >> ln) - (a >> ln);
        const bool odd = (a >> ln) & 1;
        if (turns > 1) return 0xFFFF;
        a &= mask;
        b &= mask;
        if (!(mode & 2)) {
            if (turns) {   /* from a to the end, and from the start to b */
                if (b >= a) return 0xFFFF;
                wrapped = (2u << ((b * HOLE_CELLS) >> ln)) - 1;
                b = mask;
            }
        } else if (!turns) {
            if (odd) {
                const s32 k = mask - a;
                a = mask - b;
                b = k;
            }
        } else if (odd) {   /* down to the start, then up again */
            a = mask - a;
            b = a > b ? a : b;
            a = 0;
        } else {            /* up to the end, then down again */
            b = mask - b;
            a = a < b ? a : b;
            b = mask;
        }
    }
    const u32 ca = (u32)(a * HOLE_CELLS) >> ln, cb = (u32)(b * HOLE_CELLS) >> ln;
    return (((2u << cb) - 1) & ~((1u << ca) - 1)) | wrapped;
}

/* May the polygon show a texel that is not fully opaque? (By the cells its texels are in: yes when in
 * doubt.) */
static bool shows_hole(const GTex *e, const GxVertex *v, u32 n, u32 tex) {
    s32 s0 = v[0].s, s1 = s0, t0 = v[0].t, t1 = t0;
    for (u32 k = 1; k < n; k++) {
        if (v[k].s < s0) s0 = v[k].s;
        if (v[k].s > s1) s1 = v[k].s;
        if (v[k].t < t0) t0 = v[k].t;
        if (v[k].t > t1) t1 = v[k].t;
    }
    const u32 across = cells(s0, s1, 3 + ((tex >> 20) & 7), ((tex >> 16) & 1) | ((tex >> 17) & 2));
    u32 down = cells(t0, t1, 3 + ((tex >> 23) & 7), ((tex >> 17) & 1) | ((tex >> 18) & 2));
    for (const u16 *row = e->holes; down; down >>= 1, row++)
        if ((down & 1) && (*row & across)) return true;
    return false;
}

static GTex *texture(const GxList *l, u32 tex, u32 pal, u32 w, u32 h, bool flat) {
    u32 fmt = (tex >> 26) & 7;
    u32 key = tex & 0x3FF0FFFFu;   /* address, size, format, colour 0 */
    if (fmt == 7) pal = 0;
    u32 hash = (key * 2654435761u ^ pal * 40503u ^ (flat ? 0x9E37u : 0)) % GTEX_N;
    GTex *slot = NULL;
    for (int probe = 0; probe < 8; probe++) {
        GTex *e = &gtex[(hash + probe) % GTEX_N];
        if (e->used && e->key == key && e->pal == pal && e->flat == flat) {
            slot = e;
            break;
        }
        if (!slot && (!e->used || e->last + 1 < frames)) slot = e;   /* free, or not used lately */
    }
    if (!slot) {   /* (drawn without its texture this time) */
        if (tex_no_slot++ < 3) LOGW("3d", "texture %08lX sans place dans le cache : dessinée sans", (unsigned long)tex);
        return NULL;
    }
    bool fresh = !(slot->used && slot->key == key && slot->pal == pal && slot->flat == flat);
    const u32 k = flat ? 2 : 1;
    if (fresh) {
        if (slot->used) tex_free(slot);
        bool rgba8 = (fmt == 1 || fmt == 6) && !rgba8_broken;
        if (!C3D_TexInit(&slot->tex, (u16)(w * k), (u16)(h * k), rgba8 ? GPU_RGBA8 : GPU_RGBA5551)) {
            if (tex_init_failed++ < 3)
                LOGW("3d", "texture %08lX (%lux%lu) refusée par citro3d, mémoire linéaire libre %lu Kio : dessinée sans",
                     (unsigned long)tex, (unsigned long)w, (unsigned long)h, (unsigned long)(linearSpaceFree() >> 10));
            return NULL;
        }
        C3D_TexSetFilter(&slot->tex, flat ? GPU_LINEAR : GPU_NEAREST, flat ? GPU_LINEAR : GPU_NEAREST);
        slot->used = true;
        slot->flat = flat;
        slot->key = key;
        slot->pal = pal;
        gtex_bytes += slot->tex.size;
    }
    slot->last = (u32)frames;
    if (render3d_texture_changed(l, tex, pal, w, h, fresh, &slot->stamp, &slot->hash)) {
        const u32 need = w * h * k * k;
        if (scratch_size < need) {
            free(scratch);
            scratch = malloc((size_t)need * 4);
            scratch_size = scratch ? need : 0;
            if (!scratch) return NULL;
        }
        render3d_decode_texture(l, scratch, tex, pal, w, h);
        find_holes(slot, scratch, w, h);
        if (flat) double_texels(scratch, w, h);
        tex_store(&slot->tex, scratch, w * k, h * k, slot->tex.fmt == GPU_RGBA8);
        uploads++;
        upload_bytes += slot->tex.size;
    }
    return slot;
}

/* ---------------------------------------------------------------------------------------------
 * Drawing state, applied in batches of polygons that share it */

enum { PASS_OPAQUE, PASS_BOTH, PASS_TRANS, PASS_SOLID };   /* BOTH: SOLID then TRANS */
enum { ENV_COLOR, ENV_TEX, ENV_DECAL };

typedef struct {
    C3D_Tex *tex;
    u32 wrap;          /* GPU_TEXTURE_WRAP_S | _T */
    u8 env, pass;
    u8 ref;            /* stencil: 0x80 (opaque pixel) | fog << 6 | polygon ID */
    u8 depth_write;    /* of the translucent pixels */
    u8 equal;          /* depth test "equal" */
    u8 flat;           /* smoothed texture, colour times alpha (texture()) */
    u8 fog;            /* fogged by the GPU (g_direct3d) */
} State;

static u32 alpha_ref8;   /* alpha test: kept above this */

/* What the GPU was last given: citro3d sends again whatever it is handed, even unchanged, so a
 * setting is only handed over when it changes (forgotten at each frame: sent_valid). */
static bool sent_valid;
static C3D_Tex *sent_tex;
static u32 sent_wrap, sent_depth, sent_alpha, sent_stencil;
static u8 sent_env, sent_flat, sent_fog;
static void set_blend(bool blend);
static bool blend_on;   /* this frame's (DISP3DCNT bit 3) */

static void apply(const State *s, int pass) {
    if (!sent_valid || s->tex != sent_tex || (s->tex && s->wrap != sent_wrap)) {
        if (s->tex) {
            s->tex->param = (s->tex->param & ~(GPU_TEXTURE_WRAP_S(3) | GPU_TEXTURE_WRAP_T(3))) | s->wrap;
            if (!s->flat) {   /* (g_tune[2]: smoothed textures, to compare on the console) */
                GPU_TEXTURE_FILTER_PARAM f = g_tune[2] ? GPU_LINEAR : GPU_NEAREST;
                C3D_TexSetFilter(s->tex, f, f);
            }
            C3D_TexBind(0, s->tex);
        } else {
            C3D_TexBind(0, NULL);
        }
        sent_tex = s->tex;
        sent_wrap = s->wrap;
    }
    if (!sent_valid || s->env != sent_env) {
        C3D_SetTexEnv(0, s->env == ENV_TEX ? &env_tex : s->env == ENV_DECAL ? &env_decal : &env_color);
        sent_env = s->env;
    }
    if (direct_frame && (!sent_valid || s->flat != sent_flat)) {
        C3D_SetTexEnv(1, s->flat ? &env_alpha : &env_none);
        if (s->flat) C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_MAX, GPU_ONE, GPU_ONE_MINUS_SRC_ALPHA, GPU_ONE, GPU_ONE);
        else set_blend(blend_on);
        sent_flat = s->flat;
    }
    if (direct_frame && (!sent_valid || s->fog != sent_fog)) {
        C3D_FogGasMode(s->fog ? GPU_FOG : GPU_NO_FOG, GPU_PLAIN_DENSITY, false);
        sent_fog = s->fog;
    }
    GPU_TESTFUNC func = s->equal ? GPU_EQUAL : GPU_LESS;
    bool trans = pass == PASS_TRANS;
    GPU_WRITEMASK write = !trans || s->depth_write ? GPU_WRITE_ALL : GPU_WRITE_COLOR;
    u32 depth = (u32)func | (u32)write << 8;
    u32 alpha = trans || pass != PASS_SOLID ? alpha_ref8 : 254;
    /* stencil: 1 = left alone (fog kept), 2 = fog bit cleared, else 0x100 | the reference */
    u32 stencil = !trans ? 0x100u | s->ref : direct_frame || (s->ref & 0x40) ? 1u : 2u;
    if (!sent_valid || depth != sent_depth) {
        C3D_DepthTest(true, func, write);
        sent_depth = depth;
    }
    if (!sent_valid || alpha != sent_alpha) {
        C3D_AlphaTest(true, GPU_GREATER, (int)alpha);
        sent_alpha = alpha;
    }
    if (!sent_valid || stencil != sent_stencil) {
        if (stencil == 1) {          /* fog kept as it is */
            C3D_StencilTest(false, GPU_ALWAYS, 0, 0, 0);
        } else if (stencil == 2) {   /* no fog where it is drawn */
            C3D_StencilTest(true, GPU_ALWAYS, 0, 0xFF, 0x40);
            C3D_StencilOp(GPU_STENCIL_KEEP, GPU_STENCIL_KEEP, GPU_STENCIL_ZERO);
        } else {
            C3D_StencilTest(true, GPU_ALWAYS, (int)(stencil & 0xFF), 0xFF, 0xFF);
            C3D_StencilOp(GPU_STENCIL_KEEP, GPU_STENCIL_KEEP, GPU_STENCIL_REPLACE);
        }
        sent_stencil = stencil;
    }
    sent_valid = true;
}

/* What the polygons give: worked out without the GPU, handed over afterwards (send_batches), once
 * for each picture made of them. */
typedef struct {
    State s;
    u32 first;         /* its first index; the next one's ends it */
} Batch;
static Batch rec[2 * GX_LIST_POLYS + 1];
static u32 nrec;
static u32 frame_batches, frame_splits;   /* this frame's, for GpuPicture */
static u64 frame_draw_ticks;

static void draw(const State *s, int pass, u32 first, u32 count) {
    apply(s, pass);
    C3D_DrawElements(GPU_TRIANGLES, (int)count, C3D_UNSIGNED_SHORT, ibuf + first);
}

/* The vertices the next drawing takes. */
static void use_vertices(const Vtx *v) {
    C3D_BufInfo bi;
    BufInfo_Init(&bi);
    BufInfo_Add(&bi, v, sizeof(Vtx), 3, 0x210);
    C3D_SetBufInfo(&bi);
}

static void send_batches(const Vtx *v) {
    u64 t0 = svcGetSystemTick();
    use_vertices(v);
    sent_valid = false;
    for (u32 i = 0; i < nrec; i++) {
        const Batch *b = &rec[i];
        const u32 count = (i + 1 < nrec ? b[1].first : ni) - b->first;
        if (!count) continue;
        batches++;
        frame_batches++;
        if (b->s.pass == PASS_BOTH) {
            /* the opaque pixels of translucent polygons, as opaque ones, then the others */
            draw(&b->s, PASS_SOLID, b->first, count);
            draw(&b->s, PASS_TRANS, b->first, count);
        } else {
            draw(&b->s, b->s.pass, b->first, count);
        }
    }
    frame_draw_ticks += svcGetSystemTick() - t0;
}

static void put_state(const State *s) {
    if (nrec) {
        Batch *b = &rec[nrec - 1];
        if (memcmp(s, &b->s, sizeof *s) == 0) return;
        if (b->first == ni) {
            memcpy(&b->s, s, sizeof *s);
            return;
        }
    }
    memcpy(&rec[nrec].s, s, sizeof *s);
    rec[nrec++].first = ni;
}

/* The insides of the opaque polygons with holes that follow each other in one state (polygon()), kept
 * until it changes: two batches for all of them, the depth test putting them in order. */
#define MAX_HELD 6144
static u16 held[MAX_HELD];
static u32 nheld;
static State held_state, held_inside;

static void put_held(void) {
    if (!nheld) return;
    put_state(&held_inside);
    memcpy(&ibuf[ni], held, nheld * sizeof *held);
    ni += nheld;
    nheld = 0;
}

/* The polygons that follow are drawn with state s. */
static void use_state(const State *s) {
    if (nheld && memcmp(s, &held_state, sizeof *s)) put_held();
    put_state(s);
}

/* ---------------------------------------------------------------------------------------------
 * Polygons */

static bool wbuffer, highlight, fog_on;

/* The stencil of a pixel that can get an outline (g_direct3d); 0 for one that cannot: a pixel is on
 * an outline when a neighbour's is another one, neither being 0 (outlines()). */
static inline u8 outline_ref(u32 id) { return (u8)(0x80 | id << 1); }

static inline float clamp01(float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; }

/* From the clip coordinates (20.12) to the GPU's: the same for all the polygons of a viewport. */
typedef struct {
    u32 vp;
    bool ready;
    float ax, bx, ay, by;     /* x and y: a * x + b * w */
    float hw, hh, x1, y1;     /* DS pixels, from the left and from the bottom */
} View;
static View view;

static void set_view(u32 vp) {
    if (view.ready && view.vp == vp) return;
    view.ready = true;
    view.vp = vp;
    view.x1 = (float)(vp & 0xFF);
    view.y1 = (float)((vp >> 8) & 0xFF);
    view.hw = 0.5f * (float)((int)((vp >> 16) & 0xFF) - (int)(vp & 0xFF) + 1);
    view.hh = 0.5f * (float)((int)(vp >> 24) - (int)((vp >> 8) & 0xFF) + 1);
    view.ax = view.hw * x_scale * (1.0f / 4096.0f);
    view.bx = ((view.hw + view.x1) * x_scale + x_off) * (1.0f / 4096.0f);
    view.ay = view.hh * (1.0f / 96.0f / 4096.0f);
    view.by = ((view.hh + view.y1) * (1.0f / 96.0f) - 1.0f) * (1.0f / 4096.0f);
}

static inline void place(Vtx *o, float x, float y, float z, float w) {
    if (w <= 0.0f) w = 1.0f;
    const float wc = w * (1.0f / 4096.0f);
    o->x = x * view.ax + w * view.bx;
    o->y = y * view.ay + w * view.by;
    o->w = wc;
    if (wbuffer) {   /* the depth is w, interpolated by the GPU as it is (C3D_DepthMap) */
        const float d = w * (1.0f / 16777215.0f);
        o->z = -(d > 1.0f ? 1.0f : d);
    } else {         /* ((z/w) * 0x4000 + 0x3FFF) * 0x200, as a fraction of 24 bits (times w) */
        const float d = (z * 16384.0f + w * 16383.0f) * (512.0f / 16777215.0f / 4096.0f);
        o->z = -(d < 0.0f ? 0.0f : d > wc ? wc : d);
    }
}

/* The corners of the inside of a polygon with holes (render3d_inset), each as a mix of the polygon's
 * vertex there and its two neighbours: the same mix places it in the halfway picture. An edge moves in
 * by the larger of its two extents over its length (the row of its edge pixels); seen from a corner,
 * that is this same extent, over the area the two edges there span, along the other edge: neither
 * length nor normal to work out. x, y: DS pixels; iw: 1 / w. False when there is no inside. */
typedef struct { float prev, own, next; } Corner;

static bool inset(const float *x, const float *y, const float *iw, int n, Corner *out) {
    float dx[10], dy[10], e[10], area2 = 0;
    for (int k = 0; k < n; k++) {
        const int j = k + 1 < n ? k + 1 : 0;
        dx[k] = x[j] - x[k];
        dy[k] = y[j] - y[k];
        const float ax = fabsf(dx[k]), ay = fabsf(dy[k]);
        e[k] = ax > ay ? ax : ay;
        if (e[k] < 1e-3f) return false;
        area2 += x[k] * y[j] - x[j] * y[k];
    }
    if (area2 > -8.0f && area2 < 8.0f) return false;   /* (less than 4 pixels) */
    const float way = area2 > 0 ? 1.0f : -1.0f;
    float shared = 0;
    if (n == 3) {   /* (the same area at the three corners) */
        if (e[0] + e[1] + e[2] > area2 * way) return false;   /* the inside folded over: none */
        shared = way / area2;
    }
    for (int k = 0; k < n; k++) {
        const int a = k ? k - 1 : n - 1, b = k + 1 < n ? k + 1 : 0;
        float f = shared;
        if (n > 3) {
            const float span = (dx[a] * dy[k] - dy[a] * dx[k]) * way;
            if (span < 1e-3f * e[a] * e[k]) return false;   /* (edges in a line) */
            f = 1.0f / span;
        }
        const float prev = e[k] * f, next = e[a] * f;
        if (n > 3) {
            const float px = x[k] - prev * dx[a] + next * dx[k], py = y[k] - prev * dy[a] + next * dy[k];
            for (int j = b; j != a; j = j + 1 < n ? j + 1 : 0)   /* (the other edges) */
                if ((dx[j] * (py - y[j]) - dy[j] * (px - x[j])) * way < e[j] * 0.999f) return false;   /* folded over */
        }
        /* (on the screen the mix is of values over w) */
        const float ma = prev * iw[a], mk = (1.0f - prev - next) * iw[k], mb = next * iw[b], sum = ma + mk + mb;
        if (sum <= 0) return false;
        const float s = 1.0f / sum;
        out[k] = (Corner){ma * s, mk * s, mb * s};
    }
    return true;
}

static inline void mix_position(Vtx *o, const Vtx *a, const Vtx *v, const Vtx *b, const Corner *m) {
    o->x = a->x * m->prev + v->x * m->own + b->x * m->next;
    o->y = a->y * m->prev + v->y * m->own + b->y * m->next;
    o->z = a->z * m->prev + v->z * m->own + b->z * m->next;
    o->w = a->w * m->prev + v->w * m->own + b->w * m->next;
}

static inline u8 mix_u8(u32 a, u32 v, u32 b, const Corner *m) {
    const s32 c = (s32)((float)a * m->prev + (float)v * m->own + (float)b * m->next + 0.5f);
    return (u8)(c < 0 ? 0 : c > 255 ? 255 : c);
}

static inline void mix_colour(Vtx *o, const Vtx *a, const Vtx *v, const Vtx *b, const Corner *m) {
    o->r = mix_u8(a->r, v->r, b->r, m);
    o->g = mix_u8(a->g, v->g, b->g, m);
    o->b = mix_u8(a->b, v->b, b->b, m);
    o->a = v->a;
    o->u = a->u * m->prev + v->u * m->own + b->u * m->next;
    o->v = a->v * m->prev + v->v * m->own + b->v * m->next;
}

static inline void same_colour(Vtx *o, const Vtx *from) {
    o->r = from->r;
    o->g = from->g;
    o->b = from->b;
    o->a = from->a;
    o->u = from->u;
    o->v = from->v;
}

static inline void triangle(u32 a, u32 b, u32 c) {
    u16 *i = &ibuf[ni];
    i[0] = (u16)a;
    i[1] = (u16)b;
    i[2] = (u16)c;
    ni += 3;
}

static GPU_TEXTURE_WRAP_PARAM wrap_mode(u32 tex, int axis) {
    if (!((tex >> (16 + axis)) & 1)) return GPU_CLAMP_TO_EDGE;
    return ((tex >> (18 + axis)) & 1) ? GPU_MIRRORED_REPEAT : GPU_REPEAT;
}

static inline u8 to8(u32 v6) { return (u8)(v6 << 2 | v6 >> 4); }   /* 0-63 to 0-255 */

/* How a polygon is drawn: mostly as the one before it. */
typedef struct {
    u32 tex, pal, attr;
    bool translucent;
    const GTex *holed;     /* its texture, when it may leave holes among opaque pixels; else NULL */
    bool again;            /* holds for the next polygon that has the same four */
    float su, sv;          /* texture coordinates to the GPU's */
    State s;
} Look;
static Look look;

static void look_of(const GxList *l, const GxPolygon *p) {
    const u32 attr = p->attr, alpha = (attr >> 16) & 31, mode = (attr >> 4) & 3;
    if (look.again && look.tex == p->tex && look.pal == p->pal && look.attr == attr && look.translucent == (p->translucent != 0)) return;
    memset(&look, 0, sizeof look);
    look.tex = p->tex;
    look.pal = p->pal;
    look.attr = attr;
    look.translucent = p->translucent != 0;
    look.again = true;
    State *s = &look.s;
    u32 fmt = (p->tex >> 26) & 7, tw = 1, th = 1;
    if ((l->disp3dcnt & 1) && fmt) {
        tw = 8u << ((p->tex >> 20) & 7);
        th = 8u << ((p->tex >> 23) & 7);
        if (direct_frame && !((attr >> 15) & 1) && tw <= 256 && th <= 256 && mode != 1) {
            s->flat = render3d_is_flat(l, p);
            look.again = false;   /* (it depends on the vertices) */
        }
        GTex *t = texture(l, p->tex, p->pal, tw, th, s->flat);
        if (t) {
            s->tex = &t->tex;
            s->wrap = GPU_TEXTURE_WRAP_S(wrap_mode(p->tex, 0)) | GPU_TEXTURE_WRAP_T(wrap_mode(p->tex, 1));
            const bool none = !t->solid && p->translucent && mode != 1;
            look.holed = t->opaque || none ? NULL : t;
            if (none) s->pass = PASS_TRANS;
        }
    }
    look.su = 1.0f / (16.0f * (float)tw);
    look.sv = 1.0f / (16.0f * (float)th);
    s->env = !s->tex ? ENV_COLOR : mode == 1 ? ENV_DECAL : ENV_TEX;
    s->ref = (u8)(0x80 | ((attr >> 15) & 1) << 6 | ((attr >> 24) & 0x3F));
    if (direct_frame) {
        s->ref = s->flat ? 0 : outline_ref((attr >> 24) & 0x3F);
        s->fog = fog_on && ((attr >> 15) & 1);
    }
    if (!s->tex) s->flat = 0;
    s->equal = (attr >> 14) & 1;
    if (p->translucent) {
        /* (a texture without one opaque texel, as the water's, has nothing to draw as opaque) */
        s->pass = alpha == 31 && !s->flat && s->pass != PASS_TRANS ? PASS_BOTH : PASS_TRANS;
        s->depth_write = (attr >> 11) & 1;
    } else {
        s->pass = PASS_OPAQUE;
    }
}

/* A polygon of the list; `mid`: where its vertices are in the halfway picture (NULL: none wanted). */
static void polygon(const GxList *l, const GxPolygon *p, const GxPoint *mid) {
    u32 attr = p->attr, alpha = (attr >> 16) & 31, mode = (attr >> 4) & 3;
    if (alpha == 0 || mode == 3 || p->count < 3) return;   /* wireframe, shadows: not drawn */
    look_of(l, p);
    const State s = look.s;
    /* a polygon with holes: the ring of its edge pixels, which may get an outline, then its inside
     * (stencil without 0x80), which may not (render3d_inset) */
    /* (a texture whose format allows holes but that has none is drawn whole: same outlines) */
    const u32 n = p->count, base = nv;
    /* (nor is one that only shows the whole part of its texture) */
    const bool split = look.holed && !s.flat && render3d_has_holes(l, p) && shows_hole(look.holed, &l->v[p->first], n, p->tex) &&
                       nv + 2u * n <= MAX_VERTS - 64 && ni + nheld + 9u * n <= MAX_INDICES - 64;
    set_view(p->viewport);
    const float su = look.su, sv = look.sv;
    const u8 va = (u8)a8(alpha);
    const GxVertex *v = &l->v[p->first];
    Vtx *o = &vbuf[base], *m = &vbuf[MAX_VERTS + base];
    for (u32 k = 0; k < n; k++) {
        place(&o[k], (float)v[k].x, (float)v[k].y, (float)v[k].z, (float)v[k].w);
        u32 r = v[k].r, g = v[k].g, b = v[k].b;
        if (mode == 2) {   /* toon or highlight shading, from the red of the vertex */
            u16 t = l->toon[r >> 1];
            u32 tr = (t & 31) * 2 + ((t & 31) ? 1 : 0), tg = ((t >> 5) & 31) * 2 + (((t >> 5) & 31) ? 1 : 0),
                tb = ((t >> 10) & 31) * 2 + (((t >> 10) & 31) ? 1 : 0);
            if (highlight) {
                g = r + tg;
                b = r + tb;
                r = r + tr;
                if (r > 63) r = 63;
                if (g > 63) g = 63;
                if (b > 63) b = 63;
            } else {
                r = tr;
                g = tg;
                b = tb;
            }
        }
        o[k].r = to8(r);
        o[k].g = to8(g);
        o[k].b = to8(b);
        o[k].a = va;
        o[k].u = (float)v[k].s * su;
        o[k].v = (float)v[k].t * sv;
    }
    if (mid) {
        mid += p->first;
        for (u32 k = 0; k < n; k++) {
            place(&m[k], mid[k].x, mid[k].y, mid[k].z, mid[k].w);
            same_colour(&m[k], &o[k]);
        }
    }
    nv += n;
    polys_drawn++;
    if (split) {
        float x[10], y[10], iw[10];
        Corner mix[10];
        for (u32 k = 0; k < n; k++) {
            iw[k] = 1.0f / (float)(v[k].w > 0 ? v[k].w : 1);
            x[k] = ((float)v[k].x * iw[k] + 1.0f) * view.hw + view.x1;
            y[k] = 192.0f - (((float)v[k].y * iw[k] + 1.0f) * view.hh + view.y1);
        }
        const bool has_inside = inset(x, y, iw, (int)n, mix);
        if (has_inside) {
            edge_splits++;
            frame_splits++;
            for (u32 k = 0; k < n; k++) {
                const u32 a = k ? k - 1 : n - 1, b = k + 1 < n ? k + 1 : 0;
                mix_position(&o[n + k], &o[a], &o[k], &o[b], &mix[k]);
                mix_colour(&o[n + k], &o[a], &o[k], &o[b], &mix[k]);
                if (!mid) continue;
                mix_position(&m[n + k], &m[a], &m[k], &m[b], &mix[k]);
                same_colour(&m[n + k], &o[n + k]);
            }
            nv += n;
            State inside = s;
            inside.ref = direct_frame ? 0 : inside.ref & (u8)~0x80;
            if (s.pass == PASS_OPAQUE) {
                if (nheld + 3 * (n - 2) > MAX_HELD) put_held();
                use_state(&s);
                for (u32 k = 0; k < n; k++) {
                    const u32 j = k + 1 < n ? k + 1 : 0;
                    triangle(base + k, base + j, base + n + j);
                    triangle(base + k, base + n + j, base + n + k);
                }
                held_state = s;
                held_inside = inside;
                for (u32 k = 1; k + 1 < n; k++) {
                    held[nheld++] = (u16)(base + n);
                    held[nheld++] = (u16)(base + n + k);
                    held[nheld++] = (u16)(base + n + k + 1);
                }
                return;
            }
            /* every other polygon starts with its inside: consecutive ones share their batches */
            bool inside_first = (edge_splits & 1) != 0;
            for (int part = 0; part < 2; part++) {
                if ((part == 0) == inside_first) {
                    use_state(&inside);
                    for (u32 k = 1; k + 1 < n; k++) triangle(base + n, base + n + k, base + n + k + 1);
                } else {
                    use_state(&s);
                    for (u32 k = 0; k < n; k++) {
                        const u32 j = k + 1 < n ? k + 1 : 0;
                        triangle(base + k, base + j, base + n + j);
                        triangle(base + k, base + n + j, base + n + k);
                    }
                }
            }
        }
        if (has_inside) return;
        /* (none: all edge) */
    }
    use_state(&s);
    for (u32 k = 1; k + 1 < n; k++) triangle(base, base + k, base + k + 1);
}

/* ---------------------------------------------------------------------------------------------
 * Frames */

#define READBACK_FLAGS                                                                                  \
    (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |                    \
     GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGBA8) |     \
     GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

static bool begin(void) {
    if (!in_frame) in_frame = C3D_FrameBegin(0);
    return in_frame;
}

/* Sends what was recorded, with the read-backs after it, and waits for the GPU to finish. */
static u64 finish(bool depth) {
    GSPGPU_FlushDataCache(vbuf, nv * sizeof(Vtx) + 32);
    GSPGPU_FlushDataCache(ibuf, ni * sizeof(u16) + 32);
    float usage = C3D_GetCmdBufUsage();
    if (usage > cmdbuf_peak) cmdbuf_peak = usage;
    C3D_FrameSplit(GX_CMDLIST_FLUSH);
    GX_DisplayTransfer((u32 *)target->frameBuf.colorBuf, GX_BUFFER_DIM(W, H), rb_color, GX_BUFFER_DIM(W, H), READBACK_FLAGS);
    if (depth)
        GX_DisplayTransfer((u32 *)target->frameBuf.depthBuf, GX_BUFFER_DIM(W, H), rb_depth, GX_BUFFER_DIM(W, H),
                           READBACK_FLAGS);
    C3D_FrameEnd(GX_CMDLIST_FLUSH);
    in_frame = false;
    g_core2_3d = C2_3D_GPU;
    u64 t0 = svcGetSystemTick();
    bool warned = false;
    /* the GPU is done when a new frame can begin (it is kept for the next 3D frame) */
    while (!(in_frame = C3D_FrameBegin(C3D_FRAME_NONBLOCK))) {
        if (!warned && svcGetSystemTick() - t0 > SYSCLOCK_ARM11 * 2) {
            LOGW("3d", "la puce graphique ne répond pas depuis 2 secondes");
            warned = true;
        }
        svcSleepThread(100000);   /* 0.1 ms */
    }
    u64 spent = svcGetSystemTick() - t0;
    wait_ticks += spent;
    if (spent > wait_max) wait_max = spent;
    GSPGPU_InvalidateDataCache(rb_color, W * H * 4);
    if (depth) GSPGPU_InvalidateDataCache(rb_depth, W * H * 4);
    return spent;
}

static void set_blend(bool blend) {
    if (blend)   /* colour: source over destination by the source's alpha; alpha: the larger */
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_MAX, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA, GPU_ONE, GPU_ONE);
    else
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
}

/* The test: an 8x8 texture, red rows on top and green ones below, on a square over the top-left
 * quarter of the DS picture, at depth 0.5, with stencil 0x85. */
/* The test's square: the texture t over the top-left quarter of the DS picture (rows 0-95,
 * columns 0-127), read back with its depth. */
static bool draw_test_quad(C3D_Tex *t) {
    if (!begin()) return false;
    C3D_RenderTargetClear(target, C3D_CLEAR_ALL, 0, 0xFFFFFFFFu);
    C3D_FrameDrawOn(target);
    C3D_DepthMap(true, -1.0f, 0.0f);
    set_blend(false);
    State s;
    memset(&s, 0, sizeof s);
    s.tex = t;
    s.wrap = GPU_TEXTURE_WRAP_S(GPU_CLAMP_TO_EDGE) | GPU_TEXTURE_WRAP_T(GPU_CLAMP_TO_EDGE);
    s.env = ENV_TEX;
    s.ref = 0x85;
    alpha_ref8 = 0;
    sent_valid = false;
    static const float corner[4][4] = {   /* DS x, y from the bottom, s and t in texels */
        {0, 192, 0, 0}, {128, 192, 8, 0}, {128, 96, 8, 8}, {0, 96, 0, 8}};
    nv = ni = 0;
    for (int k = 0; k < 4; k++) {
        Vtx *o = &vbuf[nv++];
        o->x = corner[k][0] / 128.0f - 1.0f;
        o->y = corner[k][1] / 96.0f - 1.0f;
        o->z = -0.5f;
        o->w = 1.0f;
        o->r = o->g = o->b = o->a = 255;
        o->u = corner[k][2] / 8.0f;
        o->v = corner[k][3] / 8.0f;
    }
    static const u16 quad[6] = {0, 1, 2, 0, 2, 3};
    memcpy(ibuf, quad, sizeof quad);
    ni = 6;
    draw(&s, PASS_OPAQUE, 0, 6);
    finish(true);
    return true;
}

static bool self_test(void) {
    static u32 img[64];
    for (int i = 0; i < 64; i++) img[i] = i < 32 ? 0x1F00003Fu : 0x1F003F00u;
    C3D_Tex t;
    if (!C3D_TexInit(&t, 8, 8, GPU_RGBA5551)) return false;
    C3D_TexSetFilter(&t, GPU_NEAREST, GPU_NEAREST);
    C3D_TexSetWrap(&t, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    tex_flip = false;
    tex_store(&t, img, 8, 8, false);
    bool drawn = draw_test_quad(&t);
    C3D_TexDelete(&t);
    if (!drawn) return false;

    /* where the square came out: top-left (DS rows 0-95) or bottom-left */
    u32 top = rb_color[10 * W + 10], bottom = rb_color[(H - 1 - 10) * W + 10];
    u32 right = rb_color[10 * W + (W - 1 - 10)], right_b = rb_color[(H - 1 - 10) * W + (W - 1 - 10)];
    bool drawn_top = (top & 0xFF) == 0xFF, drawn_bottom = (bottom & 0xFF) == 0xFF;
    bool ok = drawn_top != drawn_bottom && (right & 0xFF) == 0 && (right_b & 0xFF) == 0;
    rows_flip = drawn_bottom;
    u32 row10 = rows_flip ? H - 1 - 10 : 10, row80 = rows_flip ? H - 1 - 80 : 80;
    u32 near = rb_color[row10 * W + 10], far = rb_color[row80 * W + 10];
    bool red_near = (near >> 24) > 0xC0 && ((near >> 16) & 0xFF) < 0x40;
    bool green_near = (near >> 24) < 0x40 && ((near >> 16) & 0xFF) > 0xC0;
    bool green_far = (far >> 24) < 0x40 && ((far >> 16) & 0xFF) > 0xC0;
    bool red_far = (far >> 24) > 0xC0 && ((far >> 16) & 0xFF) < 0x40;
    ok = ok && ((red_near && green_far) || (green_near && red_far));
    tex_flip = green_near;
    u32 ds = rb_depth[row10 * W + 10], ds_clear = rb_depth[(rows_flip ? 0 : H - 1) * W + 200];
    if ((ds >> 24) == 0x85) stencil_low = false;
    else if ((ds & 0xFF) == 0x85) stencil_low = true;
    else ok = false;
    u32 depth = stencil_low ? ds >> 8 : ds & 0xFFFFFF;
    ok = ok && depth > 0x700000 && depth < 0x900000 && ds_clear == 0xFFFFFFFFu;
    LOGI("3d", "test de la puce graphique %s (image de %dx%d) : image %s, textures %s, profondeur %08lX (fond %08lX), couleurs %08lX %08lX",
         ok ? "réussi" : "raté", W, H, rows_flip ? "à l'envers" : "à l'endroit", tex_flip ? "à l'envers" : "à l'endroit",
         (unsigned long)ds, (unsigned long)ds_clear, (unsigned long)near, (unsigned long)far);
    if (ok) {
        /* the translucent formats (A3I5, A5I3) go as RGBA8: the same square with such a texture */
        C3D_Tex t8;
        bool good = false;
        u32 n8 = 0, f8 = 0;
        if (C3D_TexInit(&t8, 8, 8, GPU_RGBA8)) {
            C3D_TexSetFilter(&t8, GPU_NEAREST, GPU_NEAREST);
            tex_store(&t8, img, 8, 8, true);
            if (draw_test_quad(&t8)) {
                n8 = rb_color[row10 * W + 10];
                f8 = rb_color[row80 * W + 10];
                good = (n8 >> 24) > 0xC0 && ((n8 >> 16) & 0xFF) < 0x40 && (f8 >> 24) < 0x40 && ((f8 >> 16) & 0xFF) > 0xC0;
            }
            C3D_TexDelete(&t8);
        }
        rgba8_broken = !good;
        LOGI("3d", "textures RGBA8 %s (couleurs %08lX %08lX)", good ? "justes" : "fausses : envoyées en RGBA5551",
             (unsigned long)n8, (unsigned long)f8);
    }
    return ok;
}

static bool init(void) {
    gstate = G_BROKEN;   /* until the test says otherwise */
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    if (!n3ds) gtex_budget = 6u << 20;
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++)
            morton[y * 8 + x] = (u8)((x & 1) | (y & 1) << 1 | (x & 2) << 1 | (y & 2) << 2 | (x & 4) << 2 | (y & 4) << 3);
    if (!C3D_Init(0x80000)) {
        LOGW("3d", "citro3d ne démarre pas : 3D en logiciel");
        return false;
    }
    if (g_hires3d) {   /* (the vertices are in the DS's clip space: any size of picture takes them) */
        W = HIRES_W;
        H = HIRES_H;
        target = C3D_RenderTargetCreate(W, H, GPU_RB_RGBA8, GPU_RB_DEPTH24_STENCIL8);
        int rw = g_wide3d ? WIDE_W : W;   /* (the read-backs: as large as the widest picture) */
        rb_color = linearAlloc(rw * H * 4);
        rb_depth = linearAlloc(rw * H * 4);
        if (target && g_wide3d && !(target_wide = C3D_RenderTargetCreate(WIDE_W, H, GPU_RB_RGBA8, GPU_RB_DEPTH24_STENCIL8))) {
            LOGW("3d", "pas assez de mémoire pour la 3D en %dx%d : écran du haut en %dx%d", WIDE_W, H, W, H);
            g_wide3d = false;
        }
        if (!target || !rb_color || !rb_depth) {
            LOGW("3d", "pas assez de mémoire pour la 3D en %dx%d : dessinée en 256x192", W, H);
            if (target) C3D_RenderTargetDelete(target);
            if (rb_color) linearFree(rb_color);
            if (rb_depth) linearFree(rb_depth);
            if (target_wide) C3D_RenderTargetDelete(target_wide);
            target = target_wide = NULL;
            rb_color = rb_depth = NULL;
            g_wide3d = false;
        }
    }
    target_n = target;
    if (!target) {
        W = 256;
        H = 192;
        target = target_n = C3D_RenderTargetCreate(W, H, GPU_RB_RGBA8, GPU_RB_DEPTH24_STENCIL8);
        rb_color = linearAlloc(W * H * 4);
        rb_depth = linearAlloc(W * H * 4);
    }
    vbuf = linearAlloc(SCENES_MAX * MAX_VERTS * sizeof(Vtx));   /* (indices: 16 bits) */
    ibuf = linearAlloc(MAX_INDICES * sizeof(u16));
    qvbuf = linearAlloc(MAX_QUADS * 4 * sizeof(Vtx));
    qibuf = linearAlloc(MAX_QUADS * 6 * sizeof(u16));
    if (!target || !rb_color || !rb_depth || !vbuf || !ibuf || !qvbuf || !qibuf) {
        LOGW("3d", "pas assez de mémoire pour la puce graphique : 3D en logiciel");
        return false;
    }
    dvlb = DVLB_ParseFile((u32 *)gx_shbin, sizeof gx_shbin);
    if (!dvlb) return false;
    shaderProgramInit(&prog);
    shaderProgramSetVsh(&prog, &dvlb->DVLE[0]);
    C3D_BindProgram(&prog);

    C3D_AttrInfo *ai = C3D_GetAttrInfo();
    AttrInfo_Init(ai);
    AttrInfo_AddLoader(ai, 0, GPU_FLOAT, 4);           /* v0: position */
    AttrInfo_AddLoader(ai, 1, GPU_UNSIGNED_BYTE, 4);   /* v1: colour */
    AttrInfo_AddLoader(ai, 2, GPU_FLOAT, 2);           /* v2: texture coordinates */
    C3D_BufInfo *bi = C3D_GetBufInfo();
    BufInfo_Init(bi);
    BufInfo_Add(bi, vbuf, sizeof(Vtx), 3, 0x210);

    C3D_TexEnvInit(&env_color);
    C3D_TexEnvSrc(&env_color, C3D_Both, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
    C3D_TexEnvFunc(&env_color, C3D_Both, GPU_REPLACE);
    C3D_TexEnvInit(&env_tex);   /* modulation: texture times vertex colour, alpha too */
    C3D_TexEnvSrc(&env_tex, C3D_Both, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
    C3D_TexEnvFunc(&env_tex, C3D_Both, GPU_MODULATE);
    C3D_TexEnvInit(&env_decal);   /* decal: texture over vertex colour by the texture's alpha */
    C3D_TexEnvSrc(&env_decal, C3D_RGB, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_TEXTURE0);
    C3D_TexEnvOpRgb(&env_decal, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_ALPHA);
    C3D_TexEnvFunc(&env_decal, C3D_RGB, GPU_INTERPOLATE);
    C3D_TexEnvSrc(&env_decal, C3D_Alpha, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
    C3D_TexEnvFunc(&env_decal, C3D_Alpha, GPU_REPLACE);
    for (int i = 1; i < 6; i++) C3D_TexEnvInit(C3D_GetTexEnv(i));
    C3D_TexEnvInit(&env_none);
    C3D_TexEnvInit(&env_alpha);   /* colour times the polygon's alpha (flat polygons) */
    C3D_TexEnvSrc(&env_alpha, C3D_RGB, GPU_PREVIOUS, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
    C3D_TexEnvOpRgb(&env_alpha, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_ALPHA, GPU_TEVOP_RGB_SRC_COLOR);
    C3D_TexEnvFunc(&env_alpha, C3D_RGB, GPU_MODULATE);
    u_near1 = shaderInstanceGetUniformLocation(prog.vertexShader, "near1");
    u_near2 = shaderInstanceGetUniformLocation(prog.vertexShader, "near2");
    C3D_CullFace(GPU_CULL_NONE);

    if (!self_test()) {
        LOGW("3d", "la puce graphique n'a pas passé le test : 3D en logiciel");
        return false;
    }
    gstate = G_READY;
    return true;
}

static u32 clear_depth24(u32 clear_depth) {
    u32 d = clear_depth & 0x7FFF;
    return d * 0x200 + ((d + 1) / 0x8000) * 0x1FF;
}

/* The polygons of a list, in the DS's order, made ready: nothing is asked of the GPU. */
static void scene_polygons(const GxList *l, const GxPoint *mid) {
    wbuffer = (l->swap >> 1) & 1;
    highlight = (l->disp3dcnt >> 1) & 1;
    blend_on = (l->disp3dcnt >> 3) & 1;
    alpha_ref8 = (l->disp3dcnt >> 2) & 1 ? a8(l->alpha_ref & 31) : 0;
    view.ready = false;   /* (x_scale) */
    nv = ni = nrec = nheld = 0;
    look.again = false;   /* (the textures) */
    for (u32 k = 0; k < l->np; k++)
        if (!l->p[k].translucent) polygon(l, &l->p[k], mid);
    put_held();
    static const GxPolygon *order[GX_LIST_POLYS];
    u32 nt = render3d_translucent_order(l, order);
    for (u32 k = 0; k < nt; k++) polygon(l, order[k], mid);
}

static void scene_state(void) {
    C3D_DepthMap(!wbuffer, -1.0f, 0.0f);
    set_blend(blend_on);
}

bool pica3d_draw(const GxList *l, bool depth, GpuPicture *out) {
    if (gstate == G_OFF) init();
    if (gstate != G_READY) return false;
    if (!begin()) return false;
    u64 t0 = svcGetSystemTick();
    frames++;
    /* the picture: wide for a list built for one (the top screen), else the screens' size */
    const bool wide = l->wide && target_wide;
    target = wide ? target_wide : target_n;
    W = wide ? WIDE_W : target_n->frameBuf.width;
    x_scale = wide ? 2.0f / (float)(WIDE_W * 256 / HIRES_W) : 1.0f / 128.0f;
    x_off = wide ? (float)((WIDE_W - HIRES_W) * 256 / HIRES_W / 2) * x_scale - 1.0f : -1.0f;
    frames_wide += wide;
    frame_batches = frame_splits = 0;
    frame_draw_ticks = 0;
    tex_trim();
    scene_polygons(l, NULL);

    /* the rear plane */
    u32 cc = l->clear_color;
    u32 clear = c8((cc & 31) * 2 + 1) << 24 | c8(((cc >> 5) & 31) * 2 + 1) << 16 | c8(((cc >> 10) & 31) * 2 + 1) << 8 |
                a8((cc >> 16) & 31);
    u32 cz = clear_depth24(l->clear_depth);
    u32 cs = ((cc >> 24) & 0x3F) | ((cc & 0x8000) ? 0x40 : 0);
    C3D_RenderTargetClear(target, C3D_CLEAR_ALL, clear, stencil_low ? cz << 8 | cs : cs << 24 | cz);
    C3D_FrameDrawOn(target);
    scene_state();
    send_batches(vbuf);
    u64 wait = finish(depth);
    out->color = rb_color;
    out->depth = depth ? rb_depth : NULL;
    out->w = W;
    out->h = H;
    out->rows_flip = rows_flip;
    out->stencil_low = stencil_low;
    out->gpu_ticks = wait;
    out->prep_ticks = svcGetSystemTick() - t0 - wait;
    out->batches = frame_batches;
    out->splits = frame_splits;
    out->draw_ticks = frame_draw_ticks;
    return true;
}

/* ---------------------------------------------------------------------------------------------
 * The whole picture on the GPU (g_direct3d, New 3DS)
 *
 * Each 3D frame is drawn into a texture of the video memory (a scene): the fog by the GPU as the
 * polygons are drawn, then the outlines, by a pass that reads the stencil (the polygon IDs) as a
 * texture. pica3d_compose then draws both screens: the scene at its size, the 2D over it, enlarged
 * from 256x192 to 320x240 (each pixel doubled, then smoothed: crisp and even), and copies them
 * into the screens' framebuffers. The processor neither reads nor writes a pixel of the 3D.
 *
 * What differs from the read-back way (finish_gpu): an outline goes to the left or upper pixel of
 * a border between two polygon IDs, not to the nearer one (both polygons must be able to have one,
 * so none appears around the holes of a texture); the outlines take the fog in four steps.
 *
 * In memory, a texture's first row is its top one, at v = 1. */

int g_tune[8] = {[3] = 1};
Overlay g_overlay;

#define SCENES 5   /* render3d.c's three pictures, and the two from MID_SCENE */
#define TEX_W 512
#define TEX_H 256
static LightLock gpu_lock;          /* the GPU's state: the 3D's thread and the 2D's take turns */
static C3D_Tex blank_tex;           /* 8x8, for the texture units that are not used */
static C3D_Tex scene_tex[SCENES], ids_tex;   /* ids_tex: the depth-stencil buffer seen as a texture */
static C3D_FrameBuf scene_fb[SCENES];
static C3D_Tex over_tex, under_tex, other_tex, over2_tex, other2_tex;
static C3D_FrameBuf over2_fb, other2_fb, top_fbuf, bottom_fbuf;
static C3D_FogLut fog_lut;
static u8 fog_table_sent[32];
static u32 fog_sent = ~0u;
static u8 density[0x8000 >> 5];
static u64 direct_scenes, direct_wide, composed, compose_wait, compose_ticks, scene_wait;

static const char *volatile step = "rien";
void pica3d_state(char *out, size_t size) {
    snprintf(out, size, "etape %s, %llu scenes, %llu compositions, image ouverte %d, %lu sommets, %lu indices, %lu lots, commandes %.3f",
             step, (unsigned long long)direct_scenes, (unsigned long long)composed, in_frame, (unsigned long)nv,
             (unsigned long)ni, (unsigned long)frame_batches, (double)C3D_GetCmdBufUsage());
}

static bool target_tex(C3D_Tex *t, C3D_FrameBuf *fb, u16 w, u16 h, GPU_TEXCOLOR fmt, GPU_TEXTURE_FILTER_PARAM filter) {
    if (!C3D_TexInitVRAM(t, w, h, fmt)) return false;
    C3D_TexSetFilter(t, filter, filter);
    C3D_TexSetWrap(t, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    if (fb) {
        memset(fb, 0, sizeof *fb);
        C3D_FrameBufTex(fb, t, GPU_TEXFACE_2D, 0);
        C3D_FrameBufDepth(fb, NULL, GPU_RB_DEPTH24_STENCIL8);
    }
    return true;
}

static bool screen_buf(C3D_FrameBuf *fb, u16 h) {
    memset(fb, 0, sizeof *fb);
    void *c = vramAlloc(C3D_CalcColorBufSize(240, h, GPU_RB_RGBA8));
    if (!c) return false;
    C3D_FrameBufAttrib(fb, 240, h, false);
    C3D_FrameBufColor(fb, c, GPU_RB_RGBA8);
    C3D_FrameBufDepth(fb, NULL, GPU_RB_DEPTH24_STENCIL8);
    return true;
}

bool pica3d_direct_init(void) {
    step = "test";
    if (!init() || stencil_low || rows_flip || !tex_flip || rgba8_broken) return false;
    step = "liberation";
    /* the read-back way's targets give their place (the self-test leaves a frame open, and
     * citro3d stops the program when a target is deleted during one) */
    if (in_frame) C3D_FrameEnd(0);
    in_frame = false;
    C3D_RenderTargetDelete(target);
    if (target_wide) C3D_RenderTargetDelete(target_wide);
    target_wide = NULL;
    linearFree(rb_color);
    linearFree(rb_depth);
    target = target_n = NULL;
    rb_color = rb_depth = NULL;
    LightLock_Init(&gpu_lock);
    step = "allocation";
    void *depth = vramAlloc(TEX_W * TEX_H * 4);
    bool ok = depth && target_tex(&over2_tex, &over2_fb, 512, 512, GPU_RGBA8, GPU_LINEAR);
    for (int i = 0; ok && i < SCENES; i++) {
        ok = target_tex(&scene_tex[i], &scene_fb[i], TEX_W, TEX_H, GPU_RGBA8, GPU_NEAREST);
        if (ok) C3D_FrameBufDepth(&scene_fb[i], depth, GPU_RB_DEPTH24_STENCIL8);
    }
    ok = ok && target_tex(&other2_tex, &other2_fb, 512, 512, GPU_RGB565, GPU_LINEAR) &&
         target_tex(&over_tex, NULL, 256, 256, GPU_RGBA8, GPU_NEAREST) &&
         target_tex(&other_tex, NULL, 256, 256, GPU_RGB565, GPU_NEAREST) &&
         target_tex(&under_tex, NULL, 256, 256, GPU_RGB565, GPU_LINEAR) && screen_buf(&top_fbuf, 400) &&
         screen_buf(&bottom_fbuf, 320);
    Overlay *o = &g_overlay;
    ok = ok && C3D_TexInit(&blank_tex, 8, 8, GPU_RGBA8);
    ok = ok && (o->over = linearAlloc(256 * 256 * 4)) && (o->under = linearAlloc(256 * 192 * 2)) &&
         (o->other = linearAlloc(256 * 192 * 2));
    if (!ok) {
        LOGW("3d", "pas assez de mémoire pour composer les écrans par la puce graphique (vidéo libre : %lu Kio)",
             (unsigned long)(vramSpaceFree() >> 10));
        gstate = G_BROKEN;
        return false;
    }
    memset(blank_tex.data, 0, blank_tex.size);
    C3D_TexFlush(&blank_tex);
    ids_tex = scene_tex[0];
    ids_tex.data = depth;
    memset(o->over, 0, 256 * 256 * 4);
    memset(o->under, 0, 256 * 192 * 2);
    memset(o->other, 0, 256 * 192 * 2);
    o->other_changed = true;
    LOGI("3d", "écrans composés par la puce graphique (mémoire vidéo libre : %lu Kio)", (unsigned long)(vramSpaceFree() >> 10));
    step = "pret";
    return g_direct3d = true;
}

/* An axis-aligned rectangle; u0, v0 at its (x0, y0) corner, clip coordinates. */
static u32 quad_at(float x0, float y0, float x1, float y1, float z, const float uv[4][2], u32 rgba) {
    const float px[4] = {x0, x1, x1, x0}, py[4] = {y0, y0, y1, y1};
    if (nq == MAX_QUADS) nq = 0;   /* (never: some 20 between two waits for the GPU) */
    const u32 base = nq * 4, first = nq * 6;
    nq++;
    Vtx *o = &qvbuf[base];
    for (int k = 0; k < 4; k++)
        o[k] = (Vtx){px[k], py[k], z, 1.0f, (u8)(rgba >> 24), (u8)(rgba >> 16), (u8)(rgba >> 8), (u8)rgba, uv[k][0], uv[k][1]};
    static const u8 six[6] = {0, 1, 2, 0, 2, 3};
    for (int k = 0; k < 6; k++) qibuf[first + k] = (u16)(base + six[k]);
    return first;
}

/* (after use_vertices(qvbuf)) */
static void draw_quad(u32 first) { C3D_DrawElements(GPU_TRIANGLES, 6, C3D_UNSIGNED_SHORT, qibuf + first); }

static void send_quads(void) {
    GSPGPU_FlushDataCache(qvbuf, nq * 4 * sizeof(Vtx));
    GSPGPU_FlushDataCache(qibuf, nq * 6 * sizeof(u16));
}

static void plain_state(void) {
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_StencilTest(false, GPU_ALWAYS, 0, 0, 0);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    C3D_DepthMap(true, -1.0f, 0.0f);
    C3D_FogGasMode(GPU_NO_FOG, GPU_PLAIN_DENSITY, false);
    C3D_TexEnvBufUpdate(C3D_Both, 0);
    for (int i = 1; i < 6; i++) C3D_SetTexEnv(i, &env_none);
    C3D_TexBind(1, &blank_tex);   /* (these two cannot be let go: citro3d reads what it is given) */
    C3D_TexBind(2, &blank_tex);
    set_blend(false);
}

static u32 lerp_rgb(u32 a, u32 b, u32 f) {   /* DS colours (15 bits); f: 0-128; RGBA8 */
    u32 out = 0;
    for (int k = 0; k < 3; k++) {
        u32 x = (a >> (5 * k)) & 31, y = (b >> (5 * k)) & 31;
        x = x << 3 | x >> 2;
        y = y << 3 | y >> 2;
        out = out << 8 | (x * (128 - f) + y * f) >> 7;
    }
    return out << 8 | 0xFF;
}

/* What a scene takes from its list besides the polygons. */
typedef struct {
    u32 clear_color, clear_depth, disp3dcnt, fog_color, edge_color;
    bool wide;
} SceneInfo;

/* The outlines (DISP3DCNT bit 5): each pixel's stencil is compared with its right and lower
 * neighbours', read as the red of ids_tex. */
static void outlines(const SceneInfo *l, int w, bool fogged_too) {
    static C3D_TexEnv e[5];
    static bool ready;
    if (!ready) {
        for (int i = 0; i < 5; i++) C3D_TexEnvInit(&e[i]);
        for (int i = 0; i < 2; i++) {   /* neighbour - pixel, then pixel - neighbour (0 when negative): right in the colour, lower in the alpha */
            C3D_TexEnvSrc(&e[i], C3D_RGB, i ? GPU_TEXTURE0 : GPU_TEXTURE1, i ? GPU_TEXTURE1 : GPU_TEXTURE0, GPU_PRIMARY_COLOR);
            C3D_TexEnvSrc(&e[i], C3D_Alpha, i ? GPU_TEXTURE0 : GPU_TEXTURE2, i ? GPU_TEXTURE2 : GPU_TEXTURE0, GPU_PRIMARY_COLOR);
            C3D_TexEnvOpRgb(&e[i], GPU_TEVOP_RGB_SRC_R, GPU_TEVOP_RGB_SRC_R, GPU_TEVOP_RGB_SRC_COLOR);
            C3D_TexEnvOpAlpha(&e[i], GPU_TEVOP_A_SRC_R, GPU_TEVOP_A_SRC_R, GPU_TEVOP_A_SRC_ALPHA);
            C3D_TexEnvFunc(&e[i], C3D_Both, GPU_SUBTRACT);
            C3D_TexEnvScale(&e[i], C3D_Both, GPU_TEVSCALE_4);
        }
        C3D_TexEnvSrc(&e[2], C3D_Both, GPU_PREVIOUS, GPU_PREVIOUS_BUFFER, GPU_PRIMARY_COLOR);   /* the difference */
        C3D_TexEnvFunc(&e[2], C3D_Both, GPU_ADD);
        C3D_TexEnvSrc(&e[3], C3D_RGB, GPU_PREVIOUS, GPU_TEXTURE1, GPU_PRIMARY_COLOR);   /* times the neighbour's (0: cannot have one) */
        C3D_TexEnvSrc(&e[3], C3D_Alpha, GPU_PREVIOUS, GPU_TEXTURE2, GPU_PRIMARY_COLOR);
        C3D_TexEnvOpRgb(&e[3], GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_R, GPU_TEVOP_RGB_SRC_COLOR);
        C3D_TexEnvOpAlpha(&e[3], GPU_TEVOP_A_SRC_ALPHA, GPU_TEVOP_A_SRC_R, GPU_TEVOP_A_SRC_ALPHA);
        C3D_TexEnvFunc(&e[3], C3D_Both, GPU_MODULATE);
        C3D_TexEnvScale(&e[3], C3D_Both, GPU_TEVSCALE_4);
        C3D_TexEnvSrc(&e[4], C3D_RGB, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);   /* either of them */
        C3D_TexEnvSrc(&e[4], C3D_Alpha, GPU_PREVIOUS, GPU_PREVIOUS, GPU_PRIMARY_COLOR);
        C3D_TexEnvOpAlpha(&e[4], GPU_TEVOP_A_SRC_R, GPU_TEVOP_A_SRC_ALPHA, GPU_TEVOP_A_SRC_ALPHA);
        C3D_TexEnvFunc(&e[4], C3D_Alpha, GPU_ADD);
        ready = true;
    }
    plain_state();
    use_vertices(qvbuf);
    for (int i = 0; i < 5; i++) C3D_SetTexEnv(i, &e[i]);
    C3D_TexEnvBufUpdate(C3D_Both, 1);
    for (int i = 0; i < 3; i++) C3D_TexBind(i, &ids_tex);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, u_near1, 1.0f / TEX_W, 0, 0, 0);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, u_near2, 0, -1.0f / TEX_H, 0, 0);
    C3D_AlphaTest(true, GPU_GREATER, 0);
    C3D_StencilTest(true, GPU_EQUAL, 0x80, 0x80, 0);
    C3D_StencilOp(GPU_STENCIL_KEEP, GPU_STENCIL_KEEP, GPU_STENCIL_KEEP);
    /* (not the last column nor the bottom row: beyond them, nothing was drawn) */
    const float x1 = 1.0f - 2.0f / (float)w, y0 = -1.0f + 2.0f / 240.0f;
    const float u1 = (float)(w - 1) / TEX_W, v0 = 1.0f / TEX_H, v1 = 240.0f / TEX_H;
    const float uv[4][2] = {{0, v0}, {u1, v0}, {u1, v1}, {0, v1}};
    /* from the farthest polygons' colour to the nearest's: where the fog is thicker, over */
    u32 z = 0, done = 0;
    for (int step = 0; step < 4; step++) {
        static const u8 from[4] = {0, 20, 60, 100}, mid[4] = {0, 40, 80, 118};
        if (step) {
            if (!fogged_too) break;
            while (z < 0x400 && density[z] < from[step]) z++;
            if (z == 0x400) break;
        }
        const GPU_WRITEMASK rgb = (GPU_WRITEMASK)(GPU_WRITE_RED | GPU_WRITE_GREEN | GPU_WRITE_BLUE);
        C3D_DepthTest(step != 0, GPU_LEQUAL, rgb);
        draw_quad(quad_at(-1.0f, y0, x1, 1.0f, -(float)z / 1024.0f, uv, lerp_rgb(l->edge_color, l->fog_color, mid[step])));
        done++;
    }
    (void)done;
    C3D_FVUnifSet(GPU_VERTEX_SHADER, u_near1, 0, 0, 0, 0);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, u_near2, 0, 0, 0, 0);
    C3D_TexEnvBufUpdate(C3D_Both, 0);
}

/* Until the GPU has finished what it was given: a new frame can begin. */
static int gpu_kind = -1;                 /* what the GPU was last given: 0 scenes, 1 screens */
static volatile float gpu_ms[2];
void pica3d_take_times(float *scenes, float *screens) {
    *scenes = gpu_ms[0];
    *screens = gpu_ms[1];
    gpu_ms[0] = gpu_ms[1] = 0;
}
static volatile bool scenes_sent;   /* the GPU may still be at the last scenes: their vertices and textures are its own */
static u64 gpu_wait(void) {
    u64 t0 = svcGetSystemTick();
    if (!in_frame) in_frame = C3D_FrameBegin(0);   /* (asleep until the GPU is done) */
    while (!in_frame && !(in_frame = C3D_FrameBegin(C3D_FRAME_NONBLOCK))) svcSleepThread(100000);
    if (gpu_kind >= 0) gpu_ms[gpu_kind] += C3D_GetDrawingTime();
    gpu_kind = -1;
    scenes_sent = false;
    nq = 0;
    return svcGetSystemTick() - t0;
}

/* One picture of the list made ready, into a scene, as a GPU frame of its own (gpu_wait() before). */
static void send_scene(const SceneInfo *l, int scene, const Vtx *v) {
    frame_batches = 0;
    direct_scenes++;
    direct_wide += l->wide;
    u32 cc = l->clear_color, cz = clear_depth24(l->clear_depth);
    u32 clear = (lerp_rgb(cc & 0x7FFF, l->fog_color, fog_on && (cc & 0x8000) ? density[cz >> 14] : 0) & ~0xFFu) | a8((cc >> 16) & 31);
    C3D_FrameBufClear(&scene_fb[scene], C3D_CLEAR_ALL, clear, (u32)outline_ref((cc >> 24) & 0x3F) << 24 | cz);
    C3D_SetFrameBuf(&scene_fb[scene]);
    C3D_SetViewport(0, 0, (u32)W, HIRES_H);
    plain_state();
    if (fog_on) {
        u32 f = lerp_rgb(l->fog_color, 0, 0);
        C3D_FogColor(f >> 24 | ((f >> 16) & 0xFF) << 8 | ((f >> 8) & 0xFF) << 16);
        C3D_FogLutBind(&fog_lut);
    }
    scene_state();
    send_batches(v);
    if ((l->disp3dcnt & (1 << 5)) && !g_tune[0]) {
        C3D_SetFrameBuf(&scene_fb[scene]);   /* (what was drawn is written out: the pass reads it) */
        C3D_SetViewport(0, 0, (u32)W, HIRES_H);
        outlines(l, W, fog_on);
    }
    send_quads();
    const float usage = C3D_GetCmdBufUsage();
    if (usage > cmdbuf_peak) cmdbuf_peak = usage;
    C3D_FrameEnd(GX_CMDLIST_FLUSH);
    in_frame = false;
    gpu_kind = 0;
    scenes_sent = true;
}

/* A list's own picture when it has a halfway one, which goes on the screens first: it is sent once these
 * were put together (pica3d_compose). Sent with it, it held them back by its own drawing, and in a heavy
 * place the picture missed its refresh. (Under gpu_lock; `on` last when it ends: see vertices_free.) */
static struct {
    volatile bool on;
    int scene, mid_scene;
    SceneInfo info;
} later;

static void send_later(void) {
    send_scene(&later.info, later.scene, vbuf);
    later.on = false;
}

/* Until the GPU is done with the last list: its vertices and textures are its own. (Nearly always over:
 * the screens were put together from its pictures.) */
static void vertices_free(void) {
    if (!later.on && !scenes_sent) return;
    LightLock_Lock(&gpu_lock);
    g_core2_3d = C2_3D_GPU;
    gpu_wait();
    if (later.on) {   /* (its halfway picture was not shown) */
        send_later();
        gpu_wait();
    }
    LightLock_Unlock(&gpu_lock);
}

/* The pictures of one list: its own into `scene`, and with `mid` the halfway one into `mid_scene`, sent
 * first. The polygons are gone through once, for both, and the GPU is taken only to hand them over: meanwhile
 * the 2D's thread can put together the screens of the frame before (kept waiting, its second picture
 * missed its refresh when a list took long). */
bool pica3d_draw_scenes(const GxList *l, int scene, const GxPoint *mid, int mid_scene, GpuPicture *out) {
    vertices_free();
    g_core2_3d = C2_3D_POLYGONS;
    u64 t0 = svcGetSystemTick();
    frames++;
    W = l->wide ? WIDE_W : HIRES_W;
    H = HIRES_H;
    x_scale = l->wide ? 2.0f / (float)(WIDE_W * 256 / HIRES_W) : 1.0f / 128.0f;
    x_off = l->wide ? (float)((WIDE_W - HIRES_W) * 256 / HIRES_W / 2) * x_scale - 1.0f : -1.0f;
    frame_batches = frame_splits = 0;
    frame_draw_ticks = 0;
    tex_trim();

    /* the fog: the DS's table as the GPU's 128 steps by depth */
    fog_on = (l->disp3dcnt & (1 << 7)) && !(l->disp3dcnt & (1 << 6)) && !g_tune[1];
    if (fog_on) {
        u32 how = l->fog_offset | (l->disp3dcnt & 0xF00) << 8;
        if (how != fog_sent || memcmp(fog_table_sent, l->fog_table, 32)) {
            fog_sent = how;
            memcpy(fog_table_sent, l->fog_table, 32);
            render3d_fog_densities(l, density);
            float lut[256];
            for (int i = 0; i < 128; i++) {
                float a = 1.0f - density[i * 8] / 128.0f, b = 1.0f - density[i < 127 ? i * 8 + 8 : 1023] / 128.0f;
                lut[i] = a;
                lut[i + 128] = b - a;
            }
            FogLut_FromArray(&fog_lut, lut);
        }
        bool any = false;
        for (int i = 0; i < 32; i++) any |= l->fog_table[i] != 0;
        fog_on = any;
    }

    direct_frame = true;
    scene_polygons(l, mid);
    GSPGPU_FlushDataCache(vbuf, nv * sizeof(Vtx) + 32);
    if (mid) GSPGPU_FlushDataCache(vbuf + MAX_VERTS, nv * sizeof(Vtx) + 32);
    GSPGPU_FlushDataCache(ibuf, ni * sizeof(u16) + 32);
    const u64 t1 = svcGetSystemTick();

    LightLock_Lock(&gpu_lock);
    step = "scene : attente";
    g_core2_3d = C2_3D_GPU;
    gpu_wait();
    const u64 t2 = svcGetSystemTick(), wait = t2 - t1;
    step = "scene : envoi";
    g_core2_3d = C2_3D_POLYGONS;
    const SceneInfo info = {l->clear_color, l->clear_depth, l->disp3dcnt, l->fog_color & 0x7FFF, l->edge_color[0], l->wide};
    if (mid) {
        send_scene(&info, mid_scene, vbuf + MAX_VERTS);
        later.scene = scene;
        later.mid_scene = mid_scene;
        later.info = info;
        later.on = true;
    } else {
        send_scene(&info, scene, vbuf);
    }
    step = "scene : fin";
    LightLock_Unlock(&gpu_lock);
    wait_ticks += wait;
    scene_wait += wait;
    out->w = W;
    out->h = H;
    out->gpu_ticks = wait;
    out->prep_ticks = svcGetSystemTick() - t0 - wait;
    out->batches = frame_batches;
    out->splits = frame_splits;
    out->draw_ticks = frame_draw_ticks;
    return true;
}

/* A rectangle of a screen (pixels from its top left corner; the framebuffers are turned: a row of
 * memory is a column of the screen), showing the texture from (u0, v0) to (u1, v1); `turn`: u goes
 * down the screen. */
static void screen_quad(int screen_w, float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, bool turn) {
    const float cx0 = 1.0f - y1 / 120.0f, cx1 = 1.0f - y0 / 120.0f;
    const float cy0 = 1.0f - 2.0f * x0 / (float)screen_w, cy1 = 1.0f - 2.0f * x1 / (float)screen_w;
    /* corners: bottom left, top left, top right, bottom right of the rectangle on the screen */
    const float uv[4][2] = {{u0, v1}, {u0, v0}, {u1, v0}, {u1, v1}};
    const float uvt[4][2] = {{u1, v0}, {u0, v0}, {u0, v1}, {u1, v1}};
    draw_quad(quad_at(cx0, cy0, cx1, cy1, -0.5f, turn ? uvt : uv, 0xFFFFFFFFu));
}

static void bind_plain(C3D_Tex *t) {
    static C3D_TexEnv env;
    static bool ready;
    if (!ready) {
        C3D_TexEnvInit(&env);
        C3D_TexEnvSrc(&env, C3D_Both, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
        ready = true;
    }
    C3D_SetTexEnv(0, &env);
    C3D_TexBind(0, t);
}

#define UPLOAD(in, out)                                                                        \
    (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(1) | GX_TRANSFER_RAW_COPY(0) |          \
     GX_TRANSFER_IN_FORMAT(in) | GX_TRANSFER_OUT_FORMAT(out) | GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

/* A 256-pixel wide texture (its rows y0 to y1), each pixel four times, into one twice as large. */
static void doubled(C3D_Tex *t, C3D_FrameBuf *fb, float y0, float y1) {
    C3D_SetFrameBuf(fb);
    C3D_SetViewport(0, 0, 512, 512);
    bind_plain(t);
    const float a = 1.0f - y1 / 256.0f, b = 1.0f - y0 / 256.0f;
    const float uv[4][2] = {{0, a}, {1, a}, {1, b}, {0, b}};
    draw_quad(quad_at(-1.0f, 2.0f * a - 1.0f, 1.0f, 2.0f * b - 1.0f, -0.5f, uv, 0xFFFFFFFFu));
}

void pica3d_compose(int scene, bool see_under, bool wide, int top_engine, unsigned screens, u16 *top_out, u16 *bottom_out) {
    Overlay *o = &g_overlay;
    LightLock_Lock(&gpu_lock);
    step = "composition : attente";
    u64 waited = gpu_wait(), t0 = svcGetSystemTick();
    step = "composition : textures";
    if (scene >= MID_SCENE && render3d_mid_scene() != scene) scene = render3d_scene(&see_under, &wide);   /* (drawn over) */
    if (scene < 0 || !o->sees_3d) scene = -1;
    const int shown = scene;
    if (later.on && shown == later.scene) {   /* (without its halfway picture) */
        send_later();
        waited += gpu_wait();
    }
    see_under = see_under && scene >= 0;
    const bool over = o->over_first < o->over_end;
    const int first = o->over_first, end = o->over_end;
    wide = wide && scene >= 0 && top_engine == 0;
    static bool over_sent, under_sent;   /* the textures hold the 2D as it is */
    if (!o->again) over_sent = under_sent = false;
    const bool send_over = over && !over_sent;
    if (send_over) {
        over_sent = true;
        GSPGPU_FlushDataCache(o->over, 256 * OVER_ROWS * 4);
        C3D_SyncDisplayTransfer(o->over, GX_BUFFER_DIM(256, OVER_ROWS), over_tex.data, GX_BUFFER_DIM(256, OVER_ROWS),
                                UPLOAD(GX_TRANSFER_FMT_RGBA8, GX_TRANSFER_FMT_RGBA8));
    }
    if (see_under && !under_sent) {
        under_sent = true;
        GSPGPU_FlushDataCache(o->under, 256 * 192 * 2);
        C3D_SyncDisplayTransfer((u32 *)(void *)o->under, GX_BUFFER_DIM(256, 192), under_tex.data, GX_BUFFER_DIM(256, 192),
                                UPLOAD(GX_TRANSFER_FMT_RGB565, GX_TRANSFER_FMT_RGB565));
    }
    if (o->other_changed) {
        GSPGPU_FlushDataCache(o->other, 256 * 192 * 2);
        C3D_SyncDisplayTransfer((u32 *)(void *)o->other, GX_BUFFER_DIM(256, 192), other_tex.data, GX_BUFFER_DIM(256, 192),
                                UPLOAD(GX_TRANSFER_FMT_RGB565, GX_TRANSFER_FMT_RGB565));
    }
    step = "composition : dessin";
    plain_state();
    use_vertices(qvbuf);
    if (o->other_changed) doubled(&other_tex, &other2_fb, 0, 192);
    if (send_over) doubled(&over_tex, &over2_fb, (float)first, (float)end);
    for (int s = 0; s < 2; s++) {
        const int sw = s ? 320 : 400, x0 = s ? 0 : 40;
        const bool is_a = (s == 0) == (top_engine == 0);
        C3D_FrameBuf *fb = s ? &bottom_fbuf : &top_fbuf;
        if (!((screens >> s) & 1)) continue;
        if (!s || is_a) C3D_FrameBufClear(fb, C3D_CLEAR_COLOR, 0x000000FF, 0);
        C3D_SetFrameBuf(fb);
        C3D_SetViewport(0, 0, 240, (u32)sw);
        set_blend(false);
        if (!is_a) {
            bind_plain(&other2_tex);
            screen_quad(sw, (float)x0, 0, (float)(x0 + 320), 240, 0, 1, 1, 1 - 384.0f / 512, false);
            continue;
        }
        if (scene >= 0) {
            if (see_under) {
                bind_plain(&under_tex);
                screen_quad(sw, (float)x0, 0, (float)(x0 + 320), 240, 0, 1, 1, 1 - 192.0f / 256, false);
                if (o->blends_3d) C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA, GPU_ONE, GPU_ONE);
                else C3D_AlphaTest(true, GPU_GREATER, 0);
            }
            bind_plain(&scene_tex[scene]);
            const int w = wide ? WIDE_W : HIRES_W;
            screen_quad(sw, wide ? 0 : (float)x0, 0, wide ? (float)sw : (float)(x0 + 320), 240, 0, 240.0f / TEX_H,
                        (float)w / TEX_W, 0, false);
            C3D_AlphaTest(false, GPU_ALWAYS, 0);
        }
        if (over) {
            C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ONE_MINUS_SRC_ALPHA, GPU_ONE, GPU_ONE);
            bind_plain(&over2_tex);
            screen_quad(sw, (float)x0, (float)first * 1.25f, (float)(x0 + 320), (float)end * 1.25f, 0,
                        1 - (float)first / 256, 1, 1 - (float)end / 256, false);
            if (wide) {
                bind_plain(&over_tex);
                for (int k = 0; k < 2; k++) {
                    const float v = 1 - ((float)(192 + k) + 0.5f) / 256;
                    screen_quad(sw, k ? 360 : 0, 0, k ? 400 : 40, 240, 0, v, 192.0f / 256, v, true);
                }
            }
        }
    }
    step = "composition : envoi";
    send_quads();
    C3D_FrameSplit(GX_CMDLIST_FLUSH);
    for (int s = 0; s < 2; s++)
        if ((screens >> s) & 1) GX_DisplayTransfer((s ? &bottom_fbuf : &top_fbuf)->colorBuf, GX_BUFFER_DIM(240, s ? 320 : 400),
                           (u32 *)(void *)(s ? bottom_out : top_out), GX_BUFFER_DIM(240, s ? 320 : 400),
                           GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
                               GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565) |
                               GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
    C3D_FrameEnd(GX_CMDLIST_FLUSH);
    in_frame = false;
    gpu_kind = 1;
    compose_ticks += svcGetSystemTick() - t0;
    step = "composition : fin";
    waited += gpu_wait();
    compose_wait += waited;
    composed++;
    if (later.on && shown == later.mid_scene) send_later();
    if (screens & 1) GSPGPU_InvalidateDataCache(top_out, 400 * 240 * 2);
    if (screens & 2) GSPGPU_InvalidateDataCache(bottom_out, 320 * 240 * 2);
    LightLock_Unlock(&gpu_lock);
}

static void direct_describe(char *out, size_t size) {
    const double ms = 1000.0 / SYSCLOCK_ARM11;
    snprintf(out, size, "écrans composés par la puce graphique : %llu images 3D (%llu larges), attente avant chacune %.2f ms ; "
             "%llu compositions, %.2f ms de préparation et %.2f ms d'attente ; %llu polygones, %llu lots, %llu à trous ; "
             "textures : %llu envois (%llu Kio), %llu retirées, %lu Kio gardés, %llu sans place, %llu refusées ; "
             "commandes %.0f %% au plus",
             (unsigned long long)direct_scenes, (unsigned long long)direct_wide,
             direct_scenes ? (double)scene_wait * ms / (double)direct_scenes : 0, (unsigned long long)composed,
             composed ? (double)compose_ticks * ms / (double)composed : 0, composed ? (double)compose_wait * ms / (double)composed : 0,
             (unsigned long long)polys_drawn, (unsigned long long)batches, (unsigned long long)edge_splits,
             (unsigned long long)uploads, (unsigned long long)(upload_bytes >> 10), (unsigned long long)evictions,
             (unsigned long)(gtex_bytes >> 10), (unsigned long long)tex_no_slot, (unsigned long long)tex_init_failed,
             (double)cmdbuf_peak * 100.0);
}

u32 pica3d_refreshes(void) { return C3D_FrameCounter(0); }

void pica3d_describe(char *out, size_t size) {
    if (gstate != G_READY) {
        snprintf(out, size, "%s", gstate == G_OFF ? "puce graphique pas encore utilisée" : "puce graphique hors service (3D en logiciel)");
        return;
    }
    if (g_direct3d) {
        direct_describe(out, size);
        return;
    }
    double wait = frames ? (double)wait_ticks * 1000.0 / SYSCLOCK_ARM11 / (double)frames : 0;
    snprintf(out, size, "puce graphique : %llu images de %dx%d (%llu de %dx%d, larges, pour l'écran du haut), %llu polygones, "
             "%llu lots ; attente du dessin %.2f ms par image "
             "(pire %.2f ms) ; textures : %llu envois (%llu Kio), %llu retirées, %lu Kio gardés, %llu sans place, "
             "%llu refusées ; commandes %.0f %% au plus ; %llu polygones à trous en deux parties (bord, intérieur)",
             (unsigned long long)frames, target_n ? target_n->frameBuf.width : W, H, (unsigned long long)frames_wide,
             WIDE_W, H, (unsigned long long)polys_drawn, (unsigned long long)batches, wait,
             (double)wait_max * 1000.0 / SYSCLOCK_ARM11, (unsigned long long)uploads,
             (unsigned long long)(upload_bytes >> 10), (unsigned long long)evictions, (unsigned long)(gtex_bytes >> 10),
             (unsigned long long)tex_no_slot, (unsigned long long)tex_init_failed, (double)cmdbuf_peak * 100.0,
             (unsigned long long)edge_splits);
}
