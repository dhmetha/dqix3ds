/* The DS 3D renderer on the 3DS's GPU (PICA200, through citro3d): the polygons of a frame
 * (gx.h) are drawn by the GPU into a 256x192 picture, read back into the arrays render3d.c works
 * on; render3d.c then adds the outlines and the fog and hands the picture to the 2D compositor.
 *
 * The vertices come transformed and clipped (gpu3d.c): here they only get their place on the
 * screen, their depth (Z or W, as the DS's), their colour and texture coordinates. Textures are
 * decoded once (render3d.c) into the GPU's formats and kept until the game changes the texture
 * memory. The polygon ID and the fog bit of each pixel go to the stencil buffer, read back with
 * the depth for the outlines and the fog.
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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gx.h"
#include "gx_shbin.h"   /* the vertex shader (runtime/shaders/gx.v.pica), built by CMake */

#define W 256
#define H 192

typedef struct {
    float x, y, z, w;   /* clip coordinates for the GPU */
    u8 r, g, b, a;
    float u, v;
} Vtx;

#define MAX_INDICES (GX_MAX_POLYS * 8 * 3 + 16384)   /* a polygon has 10 vertices at most: 8 triangles; */
#define MAX_VERTS (GX_MAX_VERTS + 8192)              /* and room for the edge rings (render3d_inset) */

static enum { G_OFF, G_READY, G_BROKEN } gstate;
static DVLB_s *dvlb;
static shaderProgram_s prog;
static C3D_RenderTarget *target;
static u32 *rb_color, *rb_depth;   /* the picture and the depth-stencil, read back (linear memory) */
static Vtx *vbuf;
static u16 *ibuf;
static u32 nv, ni;
static bool in_frame;
/* found by the test */
static bool rows_flip;             /* the picture comes back bottom row first */
static bool tex_flip;              /* textures go to the GPU bottom row first */
static bool stencil_low;           /* depth-stencil words are depth << 8 | stencil */
static C3D_TexEnv env_color, env_tex, env_decal;

/* statistics, for the report */
static u64 frames, polys_drawn, batches, uploads, upload_bytes, evictions, wait_ticks, wait_max;
static u64 tex_no_slot, tex_init_failed, edge_splits;
static bool rgba8_broken;   /* found by the test: translucent textures then go as RGBA5551 */
static float cmdbuf_peak;

/* ---------------------------------------------------------------------------------------------
 * Textures */

typedef struct {
    u32 key, pal, stamp;
    u64 hash;         /* render3d_texture_changed() */
    u32 last;         /* frame it was last used in */
    bool used;
    bool opaque;      /* every texel fully opaque: no holes (no need to draw in two parts) */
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

static GTex *texture(const GxList *l, u32 tex, u32 pal, u32 w, u32 h) {
    u32 fmt = (tex >> 26) & 7;
    u32 key = tex & 0x3FF0FFFFu;   /* address, size, format, colour 0 */
    if (fmt == 7) pal = 0;
    u32 hash = (key * 2654435761u ^ pal * 40503u) % GTEX_N;
    GTex *slot = NULL;
    for (int probe = 0; probe < 8; probe++) {
        GTex *e = &gtex[(hash + probe) % GTEX_N];
        if (e->used && e->key == key && e->pal == pal) {
            slot = e;
            break;
        }
        if (!slot && (!e->used || e->last + 1 < frames)) slot = e;   /* free, or not used lately */
    }
    if (!slot) {   /* (drawn without its texture this time) */
        if (tex_no_slot++ < 3) LOGW("3d", "texture %08lX sans place dans le cache : dessinée sans", (unsigned long)tex);
        return NULL;
    }
    bool fresh = !(slot->used && slot->key == key && slot->pal == pal);
    if (fresh) {
        if (slot->used) tex_free(slot);
        bool rgba8 = (fmt == 1 || fmt == 6) && !rgba8_broken;
        if (!C3D_TexInit(&slot->tex, (u16)w, (u16)h, rgba8 ? GPU_RGBA8 : GPU_RGBA5551)) {
            if (tex_init_failed++ < 3)
                LOGW("3d", "texture %08lX (%lux%lu) refusée par citro3d, mémoire linéaire libre %lu Kio : dessinée sans",
                     (unsigned long)tex, (unsigned long)w, (unsigned long)h, (unsigned long)(linearSpaceFree() >> 10));
            return NULL;
        }
        C3D_TexSetFilter(&slot->tex, GPU_NEAREST, GPU_NEAREST);
        slot->used = true;
        slot->key = key;
        slot->pal = pal;
        gtex_bytes += slot->tex.size;
    }
    slot->last = (u32)frames;
    if (render3d_texture_changed(l, tex, pal, w, h, fresh, &slot->stamp, &slot->hash)) {
        if (scratch_size < w * h) {
            free(scratch);
            scratch = malloc((size_t)w * h * 4);
            scratch_size = scratch ? w * h : 0;
            if (!scratch) return NULL;
        }
        render3d_decode_texture(l, scratch, tex, pal, w, h);
        u32 all = 0xFFFFFFFFu;
        for (u32 i = 0; i < w * h; i++) all &= scratch[i];
        slot->opaque = (all >> 24) == 31;
        tex_store(&slot->tex, scratch, w, h, slot->tex.fmt == GPU_RGBA8);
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
} State;

static u32 alpha_ref8;   /* alpha test: kept above this */

/* What the GPU was last given: citro3d sends again whatever it is handed, even unchanged, so a
 * setting is only handed over when it changes (forgotten at each frame: sent_valid). */
static bool sent_valid;
static C3D_Tex *sent_tex;
static u32 sent_wrap, sent_depth, sent_alpha, sent_stencil;
static u8 sent_env;

static void apply(const State *s, int pass) {
    if (!sent_valid || s->tex != sent_tex || (s->tex && s->wrap != sent_wrap)) {
        if (s->tex) {
            s->tex->param = (s->tex->param & ~(GPU_TEXTURE_WRAP_S(3) | GPU_TEXTURE_WRAP_T(3))) | s->wrap;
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
    GPU_TESTFUNC func = s->equal ? GPU_EQUAL : GPU_LESS;
    bool trans = pass == PASS_TRANS;
    GPU_WRITEMASK write = !trans || s->depth_write ? GPU_WRITE_ALL : GPU_WRITE_COLOR;
    u32 depth = (u32)func | (u32)write << 8;
    u32 alpha = trans || pass != PASS_SOLID ? alpha_ref8 : 254;
    /* stencil: 1 = left alone (fog kept), 2 = fog bit cleared, else 0x100 | the reference */
    u32 stencil = !trans ? 0x100u | s->ref : (s->ref & 0x40) ? 1u : 2u;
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

static State batch;
static u32 batch_first;
static bool batch_open;
static u32 frame_batches, frame_splits;   /* this frame's, for GpuPicture */
static u64 frame_draw_ticks, frame_split_ticks;

static void draw(const State *s, int pass, u32 first, u32 count) {
    apply(s, pass);
    C3D_DrawElements(GPU_TRIANGLES, (int)count, C3D_UNSIGNED_SHORT, ibuf + first);
}

static void batch_flush(void) {
    if (!batch_open) return;
    batch_open = false;
    u32 count = ni - batch_first;
    if (!count) return;
    batches++;
    frame_batches++;
    u64 t0 = svcGetSystemTick();
    if (batch.pass == PASS_BOTH) {
        /* the opaque pixels of translucent polygons, as opaque ones, then the others */
        draw(&batch, PASS_SOLID, batch_first, count);
        draw(&batch, PASS_TRANS, batch_first, count);
    } else {
        draw(&batch, batch.pass, batch_first, count);
    }
    frame_draw_ticks += svcGetSystemTick() - t0;
}

/* The polygons that follow are drawn with state s. */
static void use_state(const State *s) {
    if (!batch_open || memcmp(s, &batch, sizeof *s) != 0) {
        batch_flush();
        batch = *s;
        batch_first = ni;
        batch_open = true;
    }
}

/* ---------------------------------------------------------------------------------------------
 * Polygons */

static bool wbuffer, highlight;

static inline float clamp01(float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; }

/* A convex polygon given on the screen (gx.h), as triangles: for the two parts of a polygon with
 * holes. */
static void emit_screen(const GxSV *v, int n, u8 va, float tw, float th) {
    u32 base = nv;
    for (int k = 0; k < n; k++) {
        Vtx *o = &vbuf[nv++];
        float wr = 1.0f / v[k].iw, wc = wr * (1.0f / 4096.0f);
        o->x = (v[k].x * (1.0f / 128.0f) - 1.0f) * wc;
        o->y = ((192.0f - v[k].y) * (1.0f / 96.0f) - 1.0f) * wc;
        o->w = wc;
        if (wbuffer) o->z = -clamp01(wr * (1.0f / 16777215.0f));
        else o->z = -clamp01(v[k].z * (1.0f / 16777215.0f)) * wc;
        float k8 = wr * (255.0f / 63.0f / 65536.0f);
        o->r = (u8)(clamp01(v[k].r * k8 * (1.0f / 255.0f)) * 255.0f + 0.5f);
        o->g = (u8)(clamp01(v[k].g * k8 * (1.0f / 255.0f)) * 255.0f + 0.5f);
        o->b = (u8)(clamp01(v[k].b * k8 * (1.0f / 255.0f)) * 255.0f + 0.5f);
        o->a = va;
        o->u = v[k].s * wr * (1.0f / 65536.0f) / tw;
        o->v = v[k].t * wr * (1.0f / 65536.0f) / th;
    }
    for (int k = 1; k + 1 < n; k++) {
        ibuf[ni++] = (u16)base;
        ibuf[ni++] = (u16)(base + k);
        ibuf[ni++] = (u16)(base + k + 1);
    }
}

static GPU_TEXTURE_WRAP_PARAM wrap_mode(u32 tex, int axis) {
    if (!((tex >> (16 + axis)) & 1)) return GPU_CLAMP_TO_EDGE;
    return ((tex >> (18 + axis)) & 1) ? GPU_MIRRORED_REPEAT : GPU_REPEAT;
}

static inline u8 to8(u32 v6) { return (u8)(v6 << 2 | v6 >> 4); }   /* 0-63 to 0-255 */

static void polygon(const GxList *l, const GxPolygon *p) {
    u32 attr = p->attr, alpha = (attr >> 16) & 31, mode = (attr >> 4) & 3;
    if (alpha == 0 || mode == 3 || p->count < 3) return;   /* wireframe, shadows: not drawn */
    State s;
    memset(&s, 0, sizeof s);
    u32 fmt = (p->tex >> 26) & 7, tw = 1, th = 1;
    bool opaque_tex = false;
    if ((l->disp3dcnt & 1) && fmt) {
        tw = 8u << ((p->tex >> 20) & 7);
        th = 8u << ((p->tex >> 23) & 7);
        GTex *t = texture(l, p->tex, p->pal, tw, th);
        if (t) {
            s.tex = &t->tex;
            s.wrap = GPU_TEXTURE_WRAP_S(wrap_mode(p->tex, 0)) | GPU_TEXTURE_WRAP_T(wrap_mode(p->tex, 1));
            opaque_tex = t->opaque;
        }
    }
    s.env = !s.tex ? ENV_COLOR : mode == 1 ? ENV_DECAL : ENV_TEX;
    s.ref = (u8)(0x80 | ((attr >> 15) & 1) << 6 | ((attr >> 24) & 0x3F));
    s.equal = (attr >> 14) & 1;
    if (p->translucent) {
        s.pass = alpha == 31 ? PASS_BOTH : PASS_TRANS;
        s.depth_write = (attr >> 11) & 1;
    } else {
        s.pass = PASS_OPAQUE;
    }
    /* a polygon with holes: the ring of its edge pixels, which may get an outline, then its inside
     * (stencil without 0x80), which may not (render3d_inset) */
    /* (a texture whose format allows holes but that has none is drawn whole: same outlines) */
    bool split = !opaque_tex && render3d_has_holes(l, p) && nv + 5u * p->count <= MAX_VERTS &&
                 ni + 9u * p->count <= MAX_INDICES;
    GxSV sv[10], in[10];
    if (!split) use_state(&s);

    u32 vp = p->viewport;
    float x1 = (float)(vp & 0xFF), y1 = (float)((vp >> 8) & 0xFF);
    float hw = 0.5f * (float)((int)((vp >> 16) & 0xFF) - (int)(vp & 0xFF) + 1);
    float hh = 0.5f * (float)((int)(vp >> 24) - (int)((vp >> 8) & 0xFF) + 1);
    float su = 1.0f / (16.0f * (float)tw), sv_ = 1.0f / (16.0f * (float)th);
    u8 va = (u8)a8(alpha);
    u32 base = nv;
    for (u32 k = 0; k < p->count; k++) {
        const GxVertex *v = &l->v[p->first + k];
        Vtx *o = &vbuf[nv++];
        float wr = (float)(v->w > 0 ? v->w : 1);
        float iw = 1.0f / wr;
        float sx = ((float)v->x * iw + 1.0f) * hw + x1;   /* DS pixels, from the left */
        float sy = ((float)v->y * iw + 1.0f) * hh + y1;   /* and from the bottom */
        float wc = wr * (1.0f / 4096.0f);
        o->x = (sx * (1.0f / 128.0f) - 1.0f) * wc;
        o->y = (sy * (1.0f / 96.0f) - 1.0f) * wc;
        o->w = wc;
        float d;
        if (wbuffer) {   /* the depth is w, interpolated by the GPU as it is (C3D_DepthMap) */
            d = wr * (1.0f / 16777215.0f);
            o->z = -(d > 1.0f ? 1.0f : d);
        } else {         /* ((z/w) * 0x4000 + 0x3FFF) * 0x200, as a fraction of 24 bits */
            d = ((float)v->z * iw * 16384.0f + 16383.0f) * (512.0f / 16777215.0f);
            o->z = -(d < 0.0f ? 0.0f : d > 1.0f ? 1.0f : d) * wc;
        }
        u32 r = v->r, g = v->g, b = v->b;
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
        o->r = to8(r);
        o->g = to8(g);
        o->b = to8(b);
        o->a = va;
        o->u = (float)v->s * su;
        o->v = (float)v->t * sv_;
        if (split) {   /* the same vertex on the screen, for render3d_inset */
            GxSV *q = &sv[k];
            q->x = sx;
            q->y = 192.0f - sy;
            q->z = ((float)v->z * iw * 16384.0f + 16383.0f) * 512.0f;
            q->iw = iw;
            q->r = (float)r * 65536.0f * iw;
            q->g = (float)g * 65536.0f * iw;
            q->b = (float)b * 65536.0f * iw;
            q->s = (float)v->s * 4096.0f * iw;
            q->t = (float)v->t * 4096.0f * iw;
        }
    }
    if (split) {
        u64 t_split = svcGetSystemTick();
        int n = (int)p->count;
        nv = base;   /* (drawn from sv[] instead) */
        if (render3d_inset(sv, n, in) == n) {
            edge_splits++;
            frame_splits++;
            State inside = s;
            inside.ref &= (u8)~0x80;
            /* every other polygon starts with its inside: consecutive ones share their batches */
            bool inside_first = (edge_splits & 1) != 0;
            for (int part = 0; part < 2; part++) {
                if ((part == 0) == inside_first) {
                    use_state(&inside);
                    emit_screen(in, n, va, (float)tw, (float)th);
                } else {
                    use_state(&s);
                    for (int k = 0; k < n; k++) {
                        GxSV ring[4] = {sv[k], sv[(k + 1) % n], in[(k + 1) % n], in[k]};
                        emit_screen(ring, 4, va, (float)tw, (float)th);
                    }
                }
            }
        } else {   /* all edge */
            use_state(&s);
            emit_screen(sv, n, va, (float)tw, (float)th);
        }
        polys_drawn++;
        frame_split_ticks += svcGetSystemTick() - t_split;   /* (with the batches it flushed) */
        return;
    }
    for (u32 k = 1; k + 1 < p->count; k++) {
        ibuf[ni++] = (u16)base;
        ibuf[ni++] = (u16)(base + k);
        ibuf[ni++] = (u16)(base + k + 1);
    }
    polys_drawn++;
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
    LOGI("3d", "test de la puce graphique %s : image %s, textures %s, profondeur %08lX (fond %08lX), couleurs %08lX %08lX",
         ok ? "réussi" : "raté", rows_flip ? "à l'envers" : "à l'endroit", tex_flip ? "à l'envers" : "à l'endroit",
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
    target = C3D_RenderTargetCreate(W, H, GPU_RB_RGBA8, GPU_RB_DEPTH24_STENCIL8);
    rb_color = linearAlloc(W * H * 4);
    rb_depth = linearAlloc(W * H * 4);
    vbuf = linearAlloc(MAX_VERTS * sizeof(Vtx));
    ibuf = linearAlloc(MAX_INDICES * sizeof(u16));
    if (!target || !rb_color || !rb_depth || !vbuf || !ibuf) {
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
    C3D_CullFace(GPU_CULL_NONE);

    if (!self_test()) {
        LOGW("3d", "la puce graphique n'a pas passé le test : 3D en logiciel");
        return false;
    }
    gstate = G_READY;
    return true;
}

static u32 clear_depth24(const GxList *l) {
    u32 d = l->clear_depth & 0x7FFF;
    return d * 0x200 + ((d + 1) / 0x8000) * 0x1FF;
}

bool pica3d_draw(const GxList *l, bool depth, GpuPicture *out) {
    if (gstate == G_OFF) init();
    if (gstate != G_READY) return false;
    if (!begin()) return false;
    u64 t0 = svcGetSystemTick();
    frames++;
    frame_batches = frame_splits = 0;
    frame_draw_ticks = frame_split_ticks = 0;
    sent_valid = false;
    tex_trim();

    /* the rear plane */
    u32 cc = l->clear_color;
    u32 clear = c8((cc & 31) * 2 + 1) << 24 | c8(((cc >> 5) & 31) * 2 + 1) << 16 | c8(((cc >> 10) & 31) * 2 + 1) << 8 |
                a8((cc >> 16) & 31);
    u32 cz = clear_depth24(l);
    u32 cs = ((cc >> 24) & 0x3F) | ((cc & 0x8000) ? 0x40 : 0);
    C3D_RenderTargetClear(target, C3D_CLEAR_ALL, clear, stencil_low ? cz << 8 | cs : cs << 24 | cz);
    C3D_FrameDrawOn(target);

    wbuffer = (l->swap >> 1) & 1;
    highlight = (l->disp3dcnt >> 1) & 1;
    C3D_DepthMap(!wbuffer, -1.0f, 0.0f);
    set_blend((l->disp3dcnt >> 3) & 1);
    alpha_ref8 = (l->disp3dcnt >> 2) & 1 ? a8(l->alpha_ref & 31) : 0;

    nv = ni = 0;
    batch_open = false;
    for (u32 k = 0; k < l->np; k++)
        if (!l->p[k].translucent) polygon(l, &l->p[k]);
    static const GxPolygon *order[GX_MAX_POLYS];
    u32 nt = render3d_translucent_order(l, order);
    for (u32 k = 0; k < nt; k++) polygon(l, order[k]);
    batch_flush();
    u64 wait = finish(depth);
    out->color = rb_color;
    out->depth = depth ? rb_depth : NULL;
    out->rows_flip = rows_flip;
    out->stencil_low = stencil_low;
    out->gpu_ticks = wait;
    out->prep_ticks = svcGetSystemTick() - t0 - wait;
    out->batches = frame_batches;
    out->splits = frame_splits;
    out->draw_ticks = frame_draw_ticks;
    out->split_ticks = frame_split_ticks;
    return true;
}

void pica3d_describe(char *out, size_t size) {
    if (gstate != G_READY) {
        snprintf(out, size, "%s", gstate == G_OFF ? "puce graphique pas encore utilisée" : "puce graphique hors service (3D en logiciel)");
        return;
    }
    double wait = frames ? (double)wait_ticks * 1000.0 / SYSCLOCK_ARM11 / (double)frames : 0;
    snprintf(out, size, "puce graphique : %llu images, %llu polygones, %llu lots ; attente du dessin %.2f ms par image "
             "(pire %.2f ms) ; textures : %llu envois (%llu Kio), %llu retirées, %lu Kio gardés, %llu sans place, "
             "%llu refusées ; commandes %.0f %% au plus ; %llu polygones à trous en deux parties (bord, intérieur)",
             (unsigned long long)frames, (unsigned long long)polys_drawn, (unsigned long long)batches, wait,
             (double)wait_max * 1000.0 / SYSCLOCK_ARM11, (unsigned long long)uploads,
             (unsigned long long)(upload_bytes >> 10), (unsigned long long)evictions, (unsigned long)(gtex_bytes >> 10),
             (unsigned long long)tex_no_slot, (unsigned long long)tex_init_failed, (double)cmdbuf_peak * 100.0,
             (unsigned long long)edge_splits);
}
