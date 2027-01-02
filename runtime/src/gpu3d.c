/* The DS geometry engine: the game's 3D commands, run as the console runs them.
 *
 * The game sends its 3D scene as commands, either packed through GXFIFO (0x04000400: one word
 * holds up to four command numbers, their parameters follow) or one by one through the command
 * ports (0x04000440-0x040005FF, one port per command, one word per parameter).
 *
 * This file keeps the matrices (projection, position, vector and texture, with their stacks),
 * lights the vertices, transforms them, builds the polygons (triangles, quads and their strips),
 * culls their back or front faces and clips them to the view volume, into the polygon list of
 * the frame (gx.h). It also answers what the game reads back: box, position and vector tests,
 * the clip and vector matrices, the stack levels in GXSTAT. Everything here is in the console's
 * fixed point: the game's own decisions depend on these results, and they must be the same on
 * the console and on PC (deterministic replay).
 *
 * SWAP_BUFFERS closes the list; at the next VBlank it goes to the renderer (render3d.c), which
 * draws it while the next frame is built, as the console does. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __3DS__
#include <3ds.h>
#elif defined(_WIN32)
#include <windows.h>
#endif

#include "gx.h"
#include "runtime.h"

/* The engine runs on the game's thread, or on a thread of the third core (New 3DS, see "The
 * engine on another thread" below): there, its counters for the report wait for the game's
 * thread (gx_sync), which alone touches the report's. */
static bool async;
static u32 worker_hits[DIAG_COUNT];
static inline void gx_hit(int id) {
    if (async) worker_hits[id]++;
    else diag_hit(id);
}

static inline void gx_add(int id, u32 n) {
    if (async) worker_hits[id] += n;
    else diag_add(id, n);
}

/* The part of the engine running, for the console's profiler (debug build). */
#if defined(__3DS__) && defined(DQIX_DEBUG)
#define GEO_PART(id) do { if (!async) g_prof_fn = (void (*)(void))(uintptr_t)(id); } while (0)
#else
#define GEO_PART(id) ((void)0)
#endif

/* Parameters of each command (0 for the numbers that are not commands). */
static const u8 param_count[256] = {
    [0x10] = 1, [0x12] = 1, [0x13] = 1, [0x14] = 1, [0x16] = 16, [0x17] = 12, [0x18] = 16, [0x19] = 12,
    [0x1A] = 9, [0x1B] = 3,  [0x1C] = 3,  [0x20] = 1, [0x21] = 1,  [0x22] = 1,  [0x23] = 2, [0x24] = 1,
    [0x25] = 1, [0x26] = 1, [0x27] = 1, [0x28] = 1, [0x29] = 1, [0x2A] = 1, [0x2B] = 1, [0x30] = 1,
    [0x31] = 1, [0x32] = 1, [0x33] = 1, [0x34] = 32, [0x40] = 1, [0x50] = 1, [0x60] = 1, [0x70] = 3,
    [0x71] = 2, [0x72] = 1,
};

/* Commands executed since the start, by number (for the report), and those of the frame being built. */
static u64 cmd_counts[256];
static u32 cmd_now[256];

/* ---------------------------------------------------------------------------------------------
 * Matrices: 4x4, row major, 20.12. A vertex is a row vector: v' = v x M. */

typedef s32 Mtx[16];

/* The matrix mode, the stack pointers and the error flag: what GXSTAT shows of the matrices. */
typedef struct {
    u32 mode;
    u32 proj_sp, tex_sp, pos_sp;   /* pos_sp: 0-31, bit 5 = out of range */
    bool error;
} StackState;

/* The matrices and their stacks, and the test results. The engine has its own (E); with the
 * engine on another thread, the game's thread keeps a copy (G) by running the matrix commands
 * and the tests too: the game reads the clip and vector matrices and the test results some 25
 * times a frame, and it gets them at once. */
typedef struct {
    Mtx proj, pos, vec, tex, clip;
    Mtx proj_stack, tex_stack, pos_stack[32], vec_stack[32];
    bool clip_dirty, clip_new;   /* clip_new: worked out again since the last vertex */
    StackState st;
    s32 pos_result[4];
    s16 vec_result[3];
    bool box_result;
} Matrices;
static Matrices E, G;

/* What MTX_MODE, PUSH, POP, STORE and RESTORE do to that state. Returns the entry of the
 * position and vector stacks they use (PUSH: the one written, POP: the one read back,
 * STORE/RESTORE: theirs), -1 for the projection and texture stacks. */
static int stack_step(StackState *s, u32 cmd, const u32 *p) {
    switch (cmd) {
    case 0x10:
        s->mode = p[0] & 3;
        return -1;
    case 0x11:   /* MTX_PUSH */
        if (s->mode == 0) {
            if (s->proj_sp) s->error = true;
            s->proj_sp = 1;
            return -1;
        }
        if (s->mode == 3) {
            if (s->tex_sp) s->error = true;
            s->tex_sp = 1;
            return -1;
        } else {
            if (s->pos_sp >= 31) s->error = true;
            int slot = (int)(s->pos_sp & 31);
            s->pos_sp = (s->pos_sp + 1) & 63;
            return slot;
        }
    case 0x12:   /* MTX_POP */
        if (s->mode == 0) {
            if (!s->proj_sp) s->error = true;
            s->proj_sp = 0;
            return -1;
        }
        if (s->mode == 3) {
            if (!s->tex_sp) s->error = true;
            s->tex_sp = 0;
            return -1;
        } else {
            s32 n = (s32)(p[0] << 26) >> 26;
            s->pos_sp = (u32)((s32)s->pos_sp - n) & 63;
            if (s->pos_sp >= 31) s->error = true;
            return (int)(s->pos_sp & 31);
        }
    case 0x13:   /* MTX_STORE */
    case 0x14:   /* MTX_RESTORE */
        if (s->mode == 0 || s->mode == 3) return -1;
        if ((p[0] & 31) == 31) s->error = true;
        return (int)(p[0] & 31);
    }
    return -1;
}

static const Mtx identity = {4096, 0, 0, 0, 0, 4096, 0, 0, 0, 0, 4096, 0, 0, 0, 0, 4096};

/* m = n x m (the new matrix applies first, as the console's MTX_MULT) */
static void mtx_mult(s32 *m, const s32 *n) {
    Mtx r;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            s64 sum = (s64)n[i * 4] * m[j] + (s64)n[i * 4 + 1] * m[4 + j] + (s64)n[i * 4 + 2] * m[8 + j] +
                      (s64)n[i * 4 + 3] * m[12 + j];
            r[i * 4 + j] = (s32)(sum >> 12);
        }
    memcpy(m, r, sizeof r);
}

static inline bool affine(const s32 *m) { return !(m[3] | m[7] | m[11]) && m[15] == 4096; }

/* The same for n of 4 or 3 rows of 3 (MTX_MULT 4x3, 3x3), the rest as in the identity: what these
 * cells multiply is known. */
static void mtx_mult3(s32 *m, const s32 *n, int rows) {
    Mtx r;
    const int cols = affine(m) ? 3 : 4;
    for (int i = 0; i < rows; i++, n += 3) {
        const s32 a = n[0], b = n[1], c = n[2];
        for (int j = 0; j < cols; j++) {
            const s64 sum = (s64)a * m[j] + (s64)b * m[4 + j] + (s64)c * m[8 + j];
            r[i * 4 + j] = (s32)(sum >> 12) + (i == 3 ? m[12 + j] : 0);
        }
    }
    for (int i = 0; i < rows; i++)
        for (int j = 0; j < cols; j++) m[i * 4 + j] = r[i * 4 + j];
}

static void update_clip(Matrices *m) {   /* clip = pos x proj */
    if (affine(m->pos)) {   /* (nearly always: 3 products a cell) */
        const s32 *q = m->proj;
        for (int i = 0; i < 4; i++) {
            const s32 a = m->pos[i * 4], b = m->pos[i * 4 + 1], c = m->pos[i * 4 + 2];
            for (int j = 0; j < 4; j++) {
                const s64 sum = (s64)a * q[j] + (s64)b * q[4 + j] + (s64)c * q[8 + j];
                m->clip[i * 4 + j] = (s32)(sum >> 12) + (i == 3 ? q[12 + j] : 0);
            }
        }
        m->clip_dirty = false;
        m->clip_new = true;
        return;
    }
    Mtx r;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            s64 sum = (s64)m->pos[i * 4] * m->proj[j] + (s64)m->pos[i * 4 + 1] * m->proj[4 + j] +
                      (s64)m->pos[i * 4 + 2] * m->proj[8 + j] + (s64)m->pos[i * 4 + 3] * m->proj[12 + j];
            r[i * 4 + j] = (s32)(sum >> 12);
        }
    memcpy(m->clip, r, sizeof r);
    m->clip_dirty = false;
    m->clip_new = true;
}

static inline const s32 *clip_of(Matrices *m) {
    if (m->clip_dirty) update_clip(m);
    return m->clip;
}

/* The parameters of MTX_LOAD/MULT 4x3 and 3x3 as a 4x4 matrix. */
static void expand(Mtx out, const u32 *p, int rows, int cols) {
    memcpy(out, identity, sizeof(Mtx));
    for (int r = 0; r < rows; r++)
        for (int c = 0; c < cols; c++) out[r * 4 + c] = (s32)p[r * cols + c];
}

static void mtx_load(Matrices *m, const Mtx n) {
    switch (m->st.mode) {
    case 0: memcpy(m->proj, n, sizeof(Mtx)); m->clip_dirty = true; break;
    case 1: memcpy(m->pos, n, sizeof(Mtx)); m->clip_dirty = true; break;
    case 2: memcpy(m->pos, n, sizeof(Mtx)); memcpy(m->vec, n, sizeof(Mtx)); m->clip_dirty = true; break;
    default: memcpy(m->tex, n, sizeof(Mtx)); break;
    }
}

static void mtx_apply(Matrices *m, const Mtx n) {
    switch (m->st.mode) {
    case 0: mtx_mult(m->proj, n); m->clip_dirty = true; break;
    case 1: mtx_mult(m->pos, n); m->clip_dirty = true; break;
    case 2: mtx_mult(m->pos, n); mtx_mult(m->vec, n); m->clip_dirty = true; break;
    default: mtx_mult(m->tex, n); break;
    }
}

static void mtx_apply3(Matrices *m, const u32 *p, int rows) {
    const s32 *n = (const s32 *)p;
    switch (m->st.mode) {
    case 0: mtx_mult3(m->proj, n, rows); m->clip_dirty = true; break;
    case 1: mtx_mult3(m->pos, n, rows); m->clip_dirty = true; break;
    case 2: mtx_mult3(m->pos, n, rows); mtx_mult3(m->vec, n, rows); m->clip_dirty = true; break;
    default: mtx_mult3(m->tex, n, rows); break;
    }
}

static void mtx_scale(s32 *m, const u32 *p) {
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 4; c++) m[r * 4 + c] = (s32)(((s64)(s32)p[r] * m[r * 4 + c]) >> 12);
}

static void mtx_trans(s32 *m, const u32 *p) {
    for (int c = 0; c < 4; c++)
        m[12 + c] += (s32)(((s64)(s32)p[0] * m[c] + (s64)(s32)p[1] * m[4 + c] + (s64)(s32)p[2] * m[8 + c]) >> 12);
}

/* The matrix commands (0x10-0x1C). */
static void matrix_cmd(Matrices *m, u32 cmd, const u32 *p) {
    u32 mode = m->st.mode;
    int slot = stack_step(&m->st, cmd, p);
    Mtx n;
    switch (cmd) {
    case 0x11:   /* MTX_PUSH */
    case 0x13:   /* MTX_STORE */
        if (mode == 0) memcpy(m->proj_stack, m->proj, sizeof(Mtx));
        else if (mode == 3) memcpy(m->tex_stack, m->tex, sizeof(Mtx));
        else {
            memcpy(m->pos_stack[slot], m->pos, sizeof(Mtx));
            memcpy(m->vec_stack[slot], m->vec, sizeof(Mtx));
        }
        break;
    case 0x12:   /* MTX_POP */
    case 0x14:   /* MTX_RESTORE */
        if (mode == 0) {
            memcpy(m->proj, m->proj_stack, sizeof(Mtx));
            m->clip_dirty = true;
        } else if (mode == 3) {
            memcpy(m->tex, m->tex_stack, sizeof(Mtx));
        } else {
            memcpy(m->pos, m->pos_stack[slot], sizeof(Mtx));
            memcpy(m->vec, m->vec_stack[slot], sizeof(Mtx));
            m->clip_dirty = true;
        }
        break;
    case 0x15: mtx_load(m, identity); break;
    case 0x16: expand(n, p, 4, 4); mtx_load(m, n); break;
    case 0x17: expand(n, p, 4, 3); mtx_load(m, n); break;
    case 0x18: expand(n, p, 4, 4); mtx_apply(m, n); break;
    case 0x19: mtx_apply3(m, p, 4); break;
    case 0x1A: mtx_apply3(m, p, 3); break;
    case 0x1B:   /* MTX_SCALE: the vector matrix is not scaled */
        if (mode == 0) { mtx_scale(m->proj, p); m->clip_dirty = true; }
        else if (mode == 3) mtx_scale(m->tex, p);
        else { mtx_scale(m->pos, p); m->clip_dirty = true; }
        break;
    case 0x1C:   /* MTX_TRANS */
        if (mode == 0) { mtx_trans(m->proj, p); m->clip_dirty = true; }
        else if (mode == 3) mtx_trans(m->tex, p);
        else {
            mtx_trans(m->pos, p);
            if (mode == 2) mtx_trans(m->vec, p);
            m->clip_dirty = true;
        }
        break;
    }
}

/* ---------------------------------------------------------------------------------------------
 * Vertex state */

static GxList *list;                 /* the frame being built */
static GxList *pending;              /* finished by SWAP_BUFFERS, shown from the next VBlank */
static GxList *latched;              /* taken at that VBlank, drawn from line 215 */
static bool list_full;

static s32 vtx_last[3];              /* last vertex given, before transformation (VTX_XY...) */
static u8 cur_r, cur_g, cur_b;       /* 0-63 */
static s32 raw_s, raw_t, cur_s, cur_t;
static u32 attr_next, attr_cur, tex_param, pal_base, viewport = 0xBFFF0000u;

static u32 dif_amb, spe_emi;
static s32 light_dir[4][3];          /* transformed by the vector matrix, 20.12 */
static u16 light_color[4];
static u8 shininess[128];


static u32 frame_polygons, frame_vertices;   /* sent by the game, for the report */

static inline s32 sext10(u32 v) { return (s32)(v << 22) >> 22; }
static inline u8 c6(u32 c5) { return c5 ? (u8)(c5 * 2 + 1) : 0; }

static void set_color(u32 rgb) {
    cur_r = c6(rgb & 31);
    cur_g = c6((rgb >> 5) & 31);
    cur_b = c6((rgb >> 10) & 31);
}

static void transform3(s32 out[3], const s32 in[3], const s32 *m) {
    for (int c = 0; c < 3; c++)
        out[c] = (s32)(((s64)in[0] * m[c] + (s64)in[1] * m[4 + c] + (s64)in[2] * m[8 + c]) >> 12);
}

/* What the lighting of a vertex takes from the material and the lights, worked out when one of them
 * changes: the colours multiplied (31 x 31 at most: the sums below fit in 32 bits), and what does not
 * depend on the normal (the emission, the ambient light). */
static u32 light_lit = ~0u;          /* the lights of the polygons it was done for; ~0: to do again */
static s32 light_half[4][3];         /* half vector between the light and the line of sight (0, 0, -1) */
static s32 light_spe[4][3], light_dif[4][3], light_base[3];

static void light_terms(void) {
    light_lit = attr_cur & 15;
    const u32 dif = dif_amb & 0x7FFF, amb = (dif_amb >> 16) & 0x7FFF, spe = spe_emi & 0x7FFF, emi = (spe_emi >> 16) & 0x7FFF;
    for (int c = 0; c < 3; c++) light_base[c] = (s32)(((emi >> (5 * c)) & 31) << 17);
    for (int i = 0; i < 4; i++) {
        if (!(light_lit & (1u << i))) continue;
        const s32 *l = light_dir[i];
        light_half[i][0] = l[0] / 2;
        light_half[i][1] = l[1] / 2;
        light_half[i][2] = (l[2] - 4096) / 2;
        for (int c = 0; c < 3; c++) {
            const s32 lc = (light_color[i] >> (5 * c)) & 31;
            light_spe[i][c] = lc * (s32)((spe >> (5 * c)) & 31);
            light_dif[i][c] = lc * (s32)((dif >> (5 * c)) & 31);
            light_base[c] += (lc * (s32)((amb >> (5 * c)) & 31)) << 12;
        }
    }
}

/* NORMAL: texture coordinates from the normal (mode 2), and the lighting of the vertex. */
static void normal_cmd(u32 p) {
    s32 n[3] = {sext10(p) << 3, sext10(p >> 10) << 3, sext10(p >> 20) << 3};   /* 1.0 = 4096 */
    if ((tex_param >> 30) == 2) {
        s64 nx = (s64)(sext10(p) << 6), ny = (s64)(sext10(p >> 10) << 6), nz = (s64)(sext10(p >> 20) << 6);
        cur_s = raw_s + (s32)((nx * E.tex[0] + ny * E.tex[4] + nz * E.tex[8]) >> 21);
        cur_t = raw_t + (s32)((nx * E.tex[1] + ny * E.tex[5] + nz * E.tex[9]) >> 21);
    }
    s32 nt[3];
    transform3(nt, n, E.vec);
    if (light_lit != (attr_cur & 15)) light_terms();
    s32 acc[3] = {light_base[0], light_base[1], light_base[2]};
    for (u32 lit = light_lit, i = 0; lit; lit >>= 1, i++) {
        if (!(lit & 1)) continue;
        const s32 *l = light_dir[i], *h = light_half[i];
        s32 diff = -(s32)(((s64)l[0] * nt[0] + (s64)l[1] * nt[1] + (s64)l[2] * nt[2]) >> 12);
        if (diff < 0) diff = 0;
        if (diff > 4096) diff = 4096;
        s32 spec = -(s32)(((s64)h[0] * nt[0] + (s64)h[1] * nt[1] + (s64)h[2] * nt[2]) >> 12);
        if (spec < 0) spec = 0;
        if (spec > 4096) spec = 4096;
        spec = (spec * spec) >> 12;
        if (spe_emi & 0x8000) spec = shininess[spec >> 5] << 4;
        for (int c = 0; c < 3; c++) acc[c] += light_spe[i][c] * spec + light_dif[i][c] * diff;
    }
    u32 rgb = 0;
    for (int c = 0; c < 3; c++) {
        s32 v = acc[c] >> 17;
        rgb |= (u32)(v > 31 ? 31 : v) << (5 * c);
    }
    set_color(rgb);
}

/* ---------------------------------------------------------------------------------------------
 * Polygons */

/* A vertex of the polygon being built, with what each polygon it belongs to asks of it (two or three
 * in a strip): worked out once. */
typedef struct {
    GxVertex v;
    u32 codes;            /* outcode(), and outcode_wide() from bit 8 */
    double x, y, w;       /* for the facing */
} PrimVertex;

static u32 prim_type;
static PrimVertex prim_store[4];
static PrimVertex *prim[4] = {&prim_store[0], &prim_store[1], &prim_store[2], &prim_store[3]};
static int prim_n;
static bool strip_odd;

static inline __attribute__((always_inline)) int outcode(const GxVertex *v) {
    int c = 0;
    if (v->x < -v->w) c |= 1;
    if (v->x > v->w) c |= 2;
    if (v->y < -v->w) c |= 4;
    if (v->y > v->w) c |= 8;
    if (v->z < -v->w) c |= 16;
    if (v->z > v->w) c |= 32;
    return c;
}

/* How far the polygons of the scene are kept beyond the DS's edges, in quarters of w: a wide picture
 * goes on to x = 1.25 w; with g_direct3d a margin on all sides, for the pictures halfway between
 * two frames (what comes in by an edge is already there), the GPU clipping to the picture. */
static int keep_x = 5, keep_y = 4;

/* (`c`: its outcode()) */
static inline int outcode_wide(const GxVertex *v, int c) {
    const u32 most = (u32)(v->x ^ (v->x >> 31)) | (u32)(v->y ^ (v->y >> 31)) | (u32)(v->w ^ (v->w >> 31));
    if (most < 1u << 28) {   /* (nearly always: the products fit in 32 bits) */
        const s32 x4 = v->x * 4, y4 = v->y * 4, wx = v->w * keep_x, wy = v->w * keep_y;
        c &= ~15;
        if (x4 < -wx) c |= 1;
        if (x4 > wx) c |= 2;
        if (y4 < -wy) c |= 4;
        if (y4 > wy) c |= 8;
        return c;
    }
    s64 x4 = (s64)v->x * 4, y4 = (s64)v->y * 4, wx = (s64)v->w * keep_x, wy = (s64)v->w * keep_y;
    return (c & ~15) | (x4 < -wx ? 1 : 0) | (x4 > wx ? 2 : 0) | (y4 < -wy ? 4 : 0) | (y4 > wy ? 8 : 0);
}

/* Distance of a vertex to a plane of the view volume (>= 0 inside); planes 6 to 9: the
 * first four of outcode_wide() (in 1/4: only the ratio of two distances counts). */
static s64 plane_dist(const GxVertex *v, int plane) {
    switch (plane) {
    case 6: return (s64)v->w * keep_x + (s64)v->x * 4;
    case 7: return (s64)v->w * keep_x - (s64)v->x * 4;
    case 8: return (s64)v->w * keep_y + (s64)v->y * 4;
    case 9: return (s64)v->w * keep_y - (s64)v->y * 4;
    case 0: return (s64)v->w + v->x;
    case 1: return (s64)v->w - v->x;
    case 2: return (s64)v->w + v->y;
    case 3: return (s64)v->w - v->y;
    case 4: return (s64)v->w + v->z;
    default: return (s64)v->w - v->z;
    }
}

/* a + (b - a) * f, f in 0.30 fixed point. */
static inline s32 lerp(s32 a, s32 b, s64 f) { return a + (s32)(((s64)(b - a) * f) >> 30); }

/* The point where the edge a-b crosses the plane (da >= 0 > db: their distances to it). One
 * division per new vertex: the 3DS's ARM11 divides 64-bit numbers in software. Only the picture
 * depends on these values, never what the game reads back. */
static GxVertex vlerp(const GxVertex *a, const GxVertex *b, s64 da, s64 db) {
    s64 f = (da << 30) / (da - db);
    GxVertex r;
    r.x = lerp(a->x, b->x, f);
    r.y = lerp(a->y, b->y, f);
    r.z = lerp(a->z, b->z, f);
    r.w = lerp(a->w, b->w, f);
    r.s = lerp(a->s, b->s, f);
    r.t = lerp(a->t, b->t, f);
    r.r = (u8)lerp(a->r, b->r, f);
    r.g = (u8)lerp(a->g, b->g, f);
    r.b = (u8)lerp(a->b, b->b, f);
    r.pad = 0;
    r.group = a->group;
    return r;
}

/* A convex polygon has up to 10 vertices once clipped. A quad whose edges cross one another (a strip turned
 * over) can have more: room for them, and no further; the picture takes the first 10 (GX_KEPT). */
#define CLIP_ROOM 20
#define GX_KEPT 10

/* Clips a convex polygon to one plane; returns the new vertex count. */
static int clip_plane(GxVertex *out, const GxVertex *in, int n, int plane) {
    int m = 0;
    for (int i = 0; i < n && m + 2 <= CLIP_ROOM; i++) {
        const GxVertex *a = &in[i], *b = &in[(i + 1) % n];
        s64 da = plane_dist(a, plane), db = plane_dist(b, plane);
        if (da >= 0) out[m++] = *a;
        if ((da >= 0) != (db >= 0)) out[m++] = da >= 0 ? vlerp(a, b, da, db) : vlerp(b, a, db, da);
    }
    return m;
}

/* Clips the polygon in[n] (into a or b) to the planes of `codes` (outcode() bits), the left and
 * right ones those of a wide picture when `wide`; returns the result, *n its vertex count. */
static GxVertex *clip_polygon(GxVertex *in, int *n, int codes, bool wide, GxVertex *a, GxVertex *b) {
    GxVertex *cur = in, *other = a;
    for (int plane = 0; plane < 6 && *n >= 3; plane++) {
        if (!(codes & (1 << plane))) continue;
        *n = clip_plane(other, cur, *n, wide && plane < 4 ? plane + 6 : plane);
        GxVertex *t = cur;
        cur = other;
        other = t == in ? b : t;
    }
    return cur;
}

/* The same for the DS's own clipping when another one is kept: where its vertices are is all that is
 * asked of it (their count, which the game reads, and their rows). */
typedef struct { s32 x, y, z, w; } ClipPos;

static inline s64 pos_dist(const ClipPos *v, int plane) {
    const s32 c = plane < 2 ? v->x : plane < 4 ? v->y : v->z;
    return plane & 1 ? (s64)v->w - c : (s64)v->w + c;
}

static ClipPos pos_lerp(const ClipPos *a, const ClipPos *b, s64 da, s64 db) {
    const s64 f = (da << 30) / (da - db);
    return (ClipPos){lerp(a->x, b->x, f), lerp(a->y, b->y, f), lerp(a->z, b->z, f), lerp(a->w, b->w, f)};
}

static ClipPos *clip_positions(ClipPos *in, int *n, int codes, ClipPos *a, ClipPos *b) {
    ClipPos *cur = in, *other = a;
    for (int plane = 0; plane < 6 && *n >= 3; plane++) {
        if (!(codes & (1 << plane))) continue;
        int m = 0;
        s64 d0 = pos_dist(&cur[0], plane), da = d0;
        for (int i = 0; i < *n && m + 2 <= CLIP_ROOM; i++) {
            const bool last = i + 1 == *n;
            const ClipPos *p = &cur[i], *q = last ? &cur[0] : p + 1;
            const s64 db = last ? d0 : pos_dist(q, plane);
            if (da >= 0) other[m++] = *p;
            if ((da >= 0) != (db >= 0)) other[m++] = da >= 0 ? pos_lerp(p, q, da, db) : pos_lerp(q, p, db, da);
            da = db;
        }
        *n = m;
        ClipPos *t = cur;
        cur = other;
        other = t == in ? b : t;
    }
    return cur;
}

/* The screen row of a vertex, for the order of the translucent polygons. */
static int screen_row(s32 y, s32 w) {
    if (w <= 0) return 0;
    int y1 = (viewport >> 8) & 0xFF, y2 = viewport >> 24;
    float h = (float)(y2 - y1 + 1);
    return 191 - (int)(((float)y + (float)w) * h / (2.0f * (float)w)) - y1;
}

/* An orthographic polygon across the DS's whole width, in a wide picture (a backdrop, something
 * over the whole screen): its vertices on the left and right edges go out to the wide picture's,
 * its colour, texture coordinates and depth carried on as they vary across it (one w for all its
 * vertices: they vary linearly with x and y). */
static void widen_across(GxVertex *v, int n) {
    int left = 0, right = 0;
    for (int i = 0; i < n; i++) {
        s32 tol = (v[i].w >> 10) + 2;   /* (1/8 pixel: clipped vertices) */
        left += v[i].x <= -v[i].w + tol;
        right += v[i].x >= v[i].w - tol;
    }
    if (!left || !right) return;
    /* the slopes along x, from the vertices spanning the largest triangle with the first */
    double best = 0, det = 0;
    int i1 = 0, i2 = 0;
    for (int a = 1; a < n; a++)
        for (int b = a + 1; b < n; b++) {
            double d = (double)(v[a].x - v[0].x) * (v[b].y - v[0].y) - (double)(v[b].x - v[0].x) * (v[a].y - v[0].y);
            if (d * d > best) best = d * d, det = d, i1 = a, i2 = b;
        }
    if (best < 1.0) return;
    double dy1 = v[i1].y - v[0].y, dy2 = v[i2].y - v[0].y;
#define SLOPE(f) (((double)(v[i1].f - v[0].f) * dy2 - (double)(v[i2].f - v[0].f) * dy1) / det)
    double kz = SLOPE(z), ks = SLOPE(s), kt = SLOPE(t), kr = SLOPE(r), kg = SLOPE(g), kb = SLOPE(b);
#undef SLOPE
    for (int i = 0; i < n; i++) {
        s32 tol = (v[i].w >> 10) + 2, to;
        if (v[i].x <= -v[i].w + tol) to = -(s32)(((s64)v[i].w * 5) >> 2);
        else if (v[i].x >= v[i].w - tol) to = (s32)(((s64)v[i].w * 5) >> 2);
        else continue;
        double d = (double)to - v[i].x;
        v[i].x = to;
        v[i].z += (s32)(kz * d);
        v[i].s += (s32)(ks * d);
        v[i].t += (s32)(kt * d);
        double r = v[i].r + kr * d, g = v[i].g + kg * d, b = v[i].b + kb * d;
        v[i].r = (u8)(r < 0 ? 0 : r > 63 ? 63 : r + 0.5);
        v[i].g = (u8)(g < 0 ? 0 : g > 63 ? 63 : g + 0.5);
        v[i].b = (u8)(b < 0 ? 0 : b > 63 ? 63 : b + 0.5);
    }
}

/* A list to build the next frame into: for a wide picture when the 3D shows on the top screen
 * (POWCNT1 bit 15; read as it is, also from the geometry's thread: only the picture depends on it). */
static GxList *new_list(void) {
    GxList *l = render3d_new_list();
    l->wide = g_wide3d && (*io_regs16(0x304) & 0x8000);
    return l;
}

/* A polygon into the list: its n vertices, from `cut` or as they are in vs; ds[n_ds]: the DS's when they
 * are others; `across`: see widen_across(). */
static inline __attribute__((always_inline)) void keep_polygon(const PrimVertex *const *vs, const GxVertex *cut, int n, const ClipPos *ds, int n_ds, bool across) {
    GxList *const l = list;
    const u32 attr = attr_cur, tex = tex_param;
    GxPolygon *p = &l->p[l->np++];
    GxVertex *cur = &l->v[l->nv];
    p->attr = attr;
    p->tex = tex;
    p->pal = pal_base;
    p->viewport = viewport;
    p->first = l->nv;
    p->count = (u8)n;
    l->nv += (u32)n;
    const u32 alpha = (attr >> 16) & 31, fmt = (tex >> 26) & 7, mode = (attr >> 4) & 3;
    const bool translucent = (alpha != 0 && alpha != 31) || fmt == 1 || fmt == 6 || mode == 3;
    p->translucent = translucent;
    for (int i = 0; i < n; i++) cur[i] = cut ? cut[i] : vs[i]->v;
    if (across) widen_across(cur, n);
    p->ymin = p->ymax = 0;
    if (translucent) {   /* (the rows of the DS's polygon, for the DS's order) */
        const bool own = ds && n_ds >= 3;
        int ymin = 1 << 30, ymax = -(1 << 30);
        for (int i = 0; i < (own ? n_ds : n); i++) {
            int y = own ? screen_row(ds[i].y, ds[i].w) : screen_row(cur[i].y, cur[i].w);
            if (y < ymin) ymin = y;
            if (y > ymax) ymax = y;
        }
        p->ymin = (s16)ymin;
        p->ymax = (s16)ymax;
    }
}

/* The DS's polygon memory: is there room for one more, of n vertices? */
static inline bool ds_room(int n) {
    if (list->ds_np >= GX_MAX_POLYS || list->ds_nv + (u32)n > GX_MAX_VERTS) {
        list_full = true;
        return false;
    }
    list->ds_np++;
    list->ds_nv += (u32)n;
    return true;
}

/* A polygon that crosses an edge of the view: the DS's one (its vertices are counted), and the one kept for
 * the picture: the same, unless the picture goes on beyond the DS's edges there (`apart`). */
static __attribute__((noinline)) void cut_polygon(const PrimVertex *const *vs, int n, int code_or, int wide_or, bool ds_in, bool apart, bool across) {
    GxVertex in[CLIP_ROOM], a[CLIP_ROOM], b[CLIP_ROOM], *cut = NULL;   /* (cut: NULL, the vertices as they are) */
    ClipPos pin[CLIP_ROOM], pa[CLIP_ROOM], pb[CLIP_ROOM], *ds = NULL;
    int n_ds = ds_in ? n : 0, n_keep = apart ? n : n_ds;
    const int keep_codes = apart ? wide_or : code_or;
    if (keep_codes) {
        for (int i = 0; i < n; i++) in[i] = vs[i]->v;
        cut = clip_polygon(in, &n_keep, keep_codes, apart, a, b);
    }
    if (ds_in && apart && code_or) {
        for (int i = 0; i < n; i++) pin[i] = (ClipPos){vs[i]->v.x, vs[i]->v.y, vs[i]->v.z, vs[i]->v.w};
        ds = clip_positions(pin, &n_ds, code_or, pa, pb);
    } else if (ds_in) {
        n_ds = n_keep;
    }
    if (n_ds >= 3 && !ds_room(n_ds)) return;
    if (n_keep > GX_KEPT) n_keep = GX_KEPT;
    if (n_keep < 3 || list->np >= GX_LIST_POLYS || list->nv + (u32)n_keep > GX_MAX_VERTS) return;
    keep_polygon(vs, cut, n_keep, ds, n_ds, across);
}

static __attribute__((noinline)) void polygon(const PrimVertex *const *vs, int n) {
    const u32 attr = attr_cur;
    frame_polygons++;
    if (list_full) {
        gx_hit(DIAG_3D_LIST_FULL);
        return;
    }
    if (!(attr & (31u << 16))) gx_hit(DIAG_3D_WIREFRAME);
    if (!(attr & 0xC0u)) return;   /* (neither face shows) */

    u32 some = 0, all = ~0u;
    for (int i = 0; i < n; i++) {
        some |= vs[i]->codes;
        all &= vs[i]->codes;
    }
    /* a wide picture: the scene's polygons (perspective, the whole width) are kept as far as its
     * own edges, the DS's clipping only counted (what the game reads) */
    bool whole = false, wide = false, ds_in = true;
    if ((some || list->wide) && (list->wide || g_direct3d) && (viewport & 0x00FF00FFu) == 0x00FF0000u) {
        const s32 *cm = clip_of(&E);
        whole = true;
        wide = (cm[3] | cm[7] | cm[11]) != 0;
    }
    if (some) {
        if ((some & 32) && !(attr & (1u << 12))) return;   /* crosses the far plane: not drawn */
        ds_in = !(all & 0xFF);                             /* (or wholly outside) */
        if (!ds_in && !(wide && !(all >> 8))) return;
    }

    /* Facing, from the sign of the polygon's area as seen on screen (x, y over w). */
    if ((attr & 0xC0u) != 0xC0u) {
        double det = 0;
        for (int i = 1; i + 1 < n; i++) {
            const PrimVertex *a = vs[0], *b = vs[i], *c = vs[i + 1];
            det += a->x * (b->y * c->w - c->y * b->w) - a->y * (b->x * c->w - c->x * b->w) +
                   a->w * (b->x * c->y - c->x * b->y);
        }
        if (!(attr & (det >= 0 ? 0x80u : 0x40u))) return;
    }

    const bool across = whole && !wide && list->wide;   /* (orthographic: only what spans the DS's whole width goes on; its rows stay) */
    if (some) {
        cut_polygon(vs, n, (int)(some & 0xFF), (int)(some >> 8), ds_in, wide && (!ds_in || (some & (keep_y > 4 ? 15 : 3))), across);
        return;
    }
    if (!ds_room(n) || list->np >= GX_LIST_POLYS || list->nv + (u32)n > GX_MAX_VERTS) return;
    keep_polygon(vs, NULL, n, NULL, n, across);
}

static GxGroup *group;   /* the last one of `list` */

static void vertex(s32 x, s32 y, s32 z) {
    vtx_last[0] = x;
    vtx_last[1] = y;
    vtx_last[2] = z;
    frame_vertices++;
    GEO_PART(PH_GEO_VERTEX);
    const s32 *clip = clip_of(&E);
    PrimVertex *pv = prim[prim_n];
    GxVertex *v = &pv->v;
    v->x = (s32)(((s64)x * clip[0] + (s64)y * clip[4] + (s64)z * clip[8]) >> 12) + clip[12];
    v->y = (s32)(((s64)x * clip[1] + (s64)y * clip[5] + (s64)z * clip[9]) >> 12) + clip[13];
    v->z = (s32)(((s64)x * clip[2] + (s64)y * clip[6] + (s64)z * clip[10]) >> 12) + clip[14];
    v->w = (s32)(((s64)x * clip[3] + (s64)y * clip[7] + (s64)z * clip[11]) >> 12) + clip[15];
    u32 codes = (u32)outcode(v);
    if (codes && (list->wide || g_direct3d)) {   /* (inside the DS's view: inside the wider one) */
        if (g_direct3d) {
            keep_x = list->wide ? 6 : 5;
            keep_y = 5;
        }
        codes |= (u32)outcode_wide(v, (int)codes) << 8;
    }
    pv->codes = codes;
    pv->x = v->x;
    pv->y = v->y;
    pv->w = v->w;
    if ((tex_param >> 30) == 3) {
        cur_s = raw_s + (s32)(((s64)x * E.tex[0] + (s64)y * E.tex[4] + (s64)z * E.tex[8]) >> 24);
        cur_t = raw_t + (s32)(((s64)x * E.tex[1] + (s64)y * E.tex[5] + (s64)z * E.tex[9]) >> 24);
    }
    v->s = cur_s;
    v->t = cur_t;
    v->r = cur_r;
    v->g = cur_g;
    v->b = cur_b;
    v->pad = 0;
    v->group = 0;
    if (g_direct3d) {
        if (E.clip_new || !list->ng) {
            E.clip_new = false;
            if (list->ng < GX_GROUPS) {
                GxGroup *g = group = &list->g[list->ng++];
                memcpy(g->m, clip, sizeof g->m);
                g->key = 0x811C9DC5u;
                g->verts = 0;
            } else {
                group->key = 0;   /* (mixed: not matched) */
            }
        }
        GxGroup *g = group;
        g->key = (g->key ^ ((u32)x + (u32)y * 0x9E3779B1u + (u32)z * 0x85EBCA6Bu)) * 16777619u;
        g->verts++;
        v->group = list->ng - 1;
    }

    prim_n++;
    const PrimVertex *vs[4];
    PrimVertex *first = prim[0], *second = prim[1];
    GEO_PART(PH_GEO_POLYGON);
    switch (prim_type) {
    case 0:   /* separate triangles */
        if (prim_n == 3) {
            vs[0] = first, vs[1] = second, vs[2] = prim[2];
            polygon(vs, 3);
            prim_n = 0;
        }
        break;
    case 1:   /* separate quads */
        if (prim_n == 4) {
            vs[0] = first, vs[1] = second, vs[2] = prim[2], vs[3] = prim[3];
            polygon(vs, 4);
            prim_n = 0;
        }
        break;
    case 2:   /* triangle strip: every other one turned round, so that all face the same way */
        if (prim_n == 3) {
            if (strip_odd) vs[0] = second, vs[1] = first;
            else vs[0] = first, vs[1] = second;
            vs[2] = prim[2];
            polygon(vs, 3);
            strip_odd = !strip_odd;
            prim[0] = second;   /* (the next one begins with the last two) */
            prim[1] = prim[2];
            prim[2] = first;
            prim_n = 2;
        }
        break;
    default:  /* quad strip: 0 1 3 2, then 2 3 5 4... */
        if (prim_n == 4) {
            vs[0] = first, vs[1] = second, vs[2] = prim[3], vs[3] = prim[2];
            polygon(vs, 4);
            prim[0] = prim[2];
            prim[1] = prim[3];
            prim[2] = first;
            prim[3] = second;
            prim_n = 2;
        }
        break;
    }
    GEO_PART(PH_GPU3D);
}

/* ---------------------------------------------------------------------------------------------
 * Tests */

static void box_test(Matrices *m, const u32 *p) {
    s32 x = (s16)p[0], y = (s16)(p[0] >> 16), z = (s16)p[1];
    s32 w = (s16)(p[1] >> 16), h = (s16)p[2], d = (s16)(p[2] >> 16);
    const s32 *clip = clip_of(m);
    int code_and = 0x3F;
    for (int i = 0; i < 8; i++) {
        s32 cx = x + ((i & 1) ? w : 0), cy = y + ((i & 2) ? h : 0), cz = z + ((i & 4) ? d : 0);
        GxVertex v;
        v.x = (s32)(((s64)cx * clip[0] + (s64)cy * clip[4] + (s64)cz * clip[8]) >> 12) + clip[12];
        v.y = (s32)(((s64)cx * clip[1] + (s64)cy * clip[5] + (s64)cz * clip[9]) >> 12) + clip[13];
        v.z = (s32)(((s64)cx * clip[2] + (s64)cy * clip[6] + (s64)cz * clip[10]) >> 12) + clip[14];
        v.w = (s32)(((s64)cx * clip[3] + (s64)cy * clip[7] + (s64)cz * clip[11]) >> 12) + clip[15];
        code_and &= outcode(&v);
    }
    /* outside if all the corners are beyond the same plane; otherwise (conservatively) inside */
    m->box_result = code_and == 0;
}

static void pos_test(Matrices *m, const u32 *p) {
    s32 x = (s16)p[0], y = (s16)(p[0] >> 16), z = (s16)p[1];
    const s32 *clip = clip_of(m);
    for (int c = 0; c < 4; c++)
        m->pos_result[c] = (s32)(((s64)x * clip[c] + (s64)y * clip[4 + c] + (s64)z * clip[8 + c]) >> 12) + clip[12 + c];
}

static void vec_test(Matrices *m, u32 p) {
    s32 n[3] = {sext10(p) << 3, sext10(p >> 10) << 3, sext10(p >> 20) << 3}, r[3];
    transform3(r, n, m->vec);
    for (int c = 0; c < 3; c++) {
        /* 1 sign bit, 3 integer bits, 12 fraction bits; the sign fills the integer bits */
        s32 v = r[c];
        m->vec_result[c] = (s16)((v & 0x0FFF) | (v < 0 ? 0xF000 : 0));
    }
}

/* What the game's thread runs of the commands with the engine elsewhere: all it can read back. */
static void matrix_or_test(Matrices *m, u32 cmd, const u32 *p) {
    if (cmd < 0x70) matrix_cmd(m, cmd, p);
    else if (cmd == 0x70) box_test(m, p);
    else if (cmd == 0x71) pos_test(m, p);
    else vec_test(m, p[0]);
}

/* ---------------------------------------------------------------------------------------------
 * Commands */

static inline void texcoord(u32 p) {
    raw_s = (s16)p;
    raw_t = (s16)(p >> 16);
    if ((tex_param >> 30) == 1) {
        cur_s = (s32)(((s64)raw_s * E.tex[0] + (s64)raw_t * E.tex[4] + E.tex[8] + E.tex[12]) >> 12);
        cur_t = (s32)(((s64)raw_s * E.tex[1] + (s64)raw_t * E.tex[5] + E.tex[9] + E.tex[13]) >> 12);
    } else {
        cur_s = raw_s;
        cur_t = raw_t;
    }
}

static u32 swaps_waiting, swap_polys[4], swap_verts[4];   /* SWAP_BUFFERS on the worker, for the report */

static void execute(u32 cmd, const u32 *p) {
    cmd_now[cmd]++;
    switch (cmd) {
    case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15: case 0x16: case 0x17:
    case 0x18: case 0x19: case 0x1A: case 0x1B: case 0x1C:
        GEO_PART(PH_GEO_MATRIX);
        matrix_cmd(&E, cmd, p);
        GEO_PART(PH_GPU3D);
        break;
    case 0x20: set_color(p[0]); break;
    case 0x21: GEO_PART(PH_GEO_LIGHT); normal_cmd(p[0]); GEO_PART(PH_GPU3D); break;
    case 0x22: texcoord(p[0]); break;
    case 0x23: vertex((s16)p[0], (s16)(p[0] >> 16), (s16)p[1]); break;
    case 0x24: vertex(sext10(p[0]) << 6, sext10(p[0] >> 10) << 6, sext10(p[0] >> 20) << 6); break;
    case 0x25: vertex((s16)p[0], (s16)(p[0] >> 16), vtx_last[2]); break;
    case 0x26: vertex((s16)p[0], vtx_last[1], (s16)(p[0] >> 16)); break;
    case 0x27: vertex(vtx_last[0], (s16)p[0], (s16)(p[0] >> 16)); break;
    case 0x28:   /* VTX_DIFF: 0.9 differences */
        vertex(vtx_last[0] + (sext10(p[0]) << 3), vtx_last[1] + (sext10(p[0] >> 10) << 3),
               vtx_last[2] + (sext10(p[0] >> 20) << 3));
        break;
    case 0x29: attr_next = p[0]; break;
    case 0x2A: tex_param = p[0]; break;
    case 0x2B: pal_base = p[0] & 0x1FFF; break;
    case 0x30:   /* DIF_AMB */
        dif_amb = p[0];
        light_lit = ~0u;
        if (p[0] & 0x8000) set_color(p[0] & 0x7FFF);
        break;
    case 0x31: spe_emi = p[0]; light_lit = ~0u; break;
    case 0x32: {   /* LIGHT_VECTOR: kept transformed by the vector matrix of the moment */
        s32 l[3] = {sext10(p[0]) << 3, sext10(p[0] >> 10) << 3, sext10(p[0] >> 20) << 3};
        transform3(light_dir[p[0] >> 30], l, E.vec);
        light_lit = ~0u;
        break;
    }
    case 0x33: light_color[p[0] >> 30] = (u16)(p[0] & 0x7FFF); light_lit = ~0u; break;
    case 0x34:
        for (int i = 0; i < 32; i++)
            for (int b = 0; b < 4; b++) shininess[i * 4 + b] = (u8)(p[i] >> (8 * b));
        break;
    case 0x40:   /* BEGIN_VTXS */
        prim_type = p[0] & 3;
        prim_n = 0;
        strip_odd = false;
        attr_cur = attr_next;
        break;
    case 0x41: break;
    case 0x50:   /* SWAP_BUFFERS: the frame is complete; shown from the next VBlank */
        gx_hit(DIAG_3D_SWAP);
        for (int i = 0; i < 256; i++) {
            cmd_counts[i] += cmd_now[i];
            cmd_now[i] = 0;
        }
        if (frame_polygons) gx_add(DIAG_3D_POLY, frame_polygons);
        if (!async) diag_3d_frame(frame_polygons, frame_vertices);
        else if (swaps_waiting < 4) {
            swap_polys[swaps_waiting] = frame_polygons;
            swap_verts[swaps_waiting++] = frame_vertices;
        }
        frame_polygons = frame_vertices = 0;
        list->swap = p[0] & 3;
        if (pending) render3d_drop_list(pending);
        pending = list;
        list = new_list();
        list_full = false;
        break;
    case 0x60: viewport = p[0]; break;
    case 0x70: gx_hit(DIAG_3D_TEST); box_test(&E, p); break;
    case 0x71:   /* POS_TEST: also the last vertex given (VTX_XY...) */
        gx_hit(DIAG_3D_TEST);
        vtx_last[0] = (s16)p[0];
        vtx_last[1] = (s16)(p[0] >> 16);
        vtx_last[2] = (s16)p[1];
        pos_test(&E, p);
        break;
    case 0x72: gx_hit(DIAG_3D_TEST); vec_test(&E, p[0]); break;
    }
}

/* GXFIFO: a word of command numbers, then the parameters of each one in turn. */
static u32 fifo_cmds;          /* command numbers still to run, lowest byte first */
static int fifo_left;          /* how many of them */
static u32 fifo_cmd;           /* the one waiting for its parameters (fifo_need > 0) */
static int fifo_need, fifo_have;
static u32 fifo_params[32];

static void run(u32 cmd, const u32 *p);
static void publish(void);

/* Runs the queued commands that take no parameter, up to one that needs some. */
static void fifo_next(void) {
    while (fifo_left > 0) {
        u32 cmd = fifo_cmds & 0xFF;
        fifo_cmds >>= 8;
        fifo_left--;
        if (param_count[cmd]) {
            fifo_cmd = cmd;
            fifo_need = param_count[cmd];
            fifo_have = 0;
            return;
        }
        if (cmd) run(cmd, fifo_params);
    }
    fifo_need = 0;
}

static inline void fifo_word(u32 word) {
    if (fifo_need == 0) {
        fifo_cmds = word;
        fifo_left = 4;
        fifo_next();
    } else {
        fifo_params[fifo_have++] = word;
        if (fifo_have == fifo_need) {
            run(fifo_cmd, fifo_params);
            fifo_next();
        }
    }
}

/* The same for words that follow one another, from a word of command numbers: the parameters are read
 * where they are, and the commands that models are made of (a texture coordinate, a vertex) go
 * straight to what they do. Returns the words taken: up to a command whose parameters are not all
 * there, which waits for them as fifo_next() leaves it. */
static u32 fifo_block(const u32 *w, u32 n) {
    u32 i = 0;
    while (i < n) {
        for (u32 cmds = w[i++]; cmds; cmds >>= 8) {
            const u32 cmd = cmds & 0xFF, need = param_count[cmd];
            if (need > n - i) {
                fifo_cmds = cmds >> 8;
                fifo_left = 3;
                fifo_cmd = cmd;
                fifo_need = (int)need;
                fifo_have = 0;
                return i;
            }
            const u32 *p = &w[i];
            i += need;
            if (async) {
                if (cmd) run(cmd, p);
                continue;
            }
            switch (cmd) {
            case 0: break;
            case 0x20: cmd_now[cmd]++; set_color(p[0]); break;
            case 0x22: cmd_now[cmd]++; texcoord(p[0]); break;
            case 0x23: cmd_now[cmd]++; vertex((s16)p[0], (s16)(p[0] >> 16), (s16)p[1]); break;
            case 0x25: cmd_now[cmd]++; vertex((s16)p[0], (s16)(p[0] >> 16), vtx_last[2]); break;
            case 0x26: cmd_now[cmd]++; vertex((s16)p[0], vtx_last[1], (s16)(p[0] >> 16)); break;
            case 0x27: cmd_now[cmd]++; vertex(vtx_last[0], (s16)p[0], (s16)(p[0] >> 16)); break;
            default: execute(cmd, p); break;
            }
        }
    }
    return i;
}

void gpu3d_fifo_write(u32 word) {
    PROF_PHASE(PH_GPU3D);
    diag_hit(DIAG_3D_WORDS);
    fifo_word(word);
    if (async) publish();
    PROF_END();
}

/* Words one after the other, as many gpu3d_fifo_write (a DMA to the FIFO: some 12000 words a
 * frame in the field). */
void gpu3d_fifo_write_words(const u32 *words, u32 n) {
    PROF_PHASE(PH_GPU3D);
    diag_add(DIAG_3D_WORDS, n);
    for (u32 i = 0; i < n;) {
        if (fifo_need == 0) i += fifo_block(words + i, n - i);
        else fifo_word(words[i++]);
    }
    if (async) publish();
    PROF_END();
}

void O_SendWords(void);   /* the game's own (recomp.py, original_name) */

/* NitroSDK's loop that sends r2 bytes from r0 to the register r1, a word at a time: most of the 3D models
 * go to the FIFO by it. As many words at once as the time given lets pass before the next event: the
 * game sees the same registers at the same times as with its own code (8 instructions a word). */
void hook_SendWords(void) {
    if ((cpu.r[1] & ~0x3Fu) != 0x04000400u || ((cpu.r[0] | cpu.r[2]) & 3) || (s32)cpu.r[2] <= 0 || (cpu.r[0] >> 24) != 2) {
        O_SendWords();
        return;
    }
    u32 end = cpu.r[0] + cpu.r[2];
    while ((s32)cpu.r[0] < (s32)end) {
        const u32 src = cpu.r[0], room = (PAGE_MASK + 1 - (src & PAGE_MASK)) / 4;
        u32 n = (end - src) / 4;
        const u32 k = g_budget > 0 ? ((u32)g_budget + 7) / 8 : 1;   /* until the budget runs out */
        if (n > k) n = k;
        if (n > room) n = room;
        const u32 *words = (const u32 *)(const void *)(g_rpage[src >> PAGE_SHIFT] + (src & PAGE_MASK));
        gpu3d_fifo_write_words(words, n);
        g_slow_accesses += n;
        cpu.r[0] = src + 4 * n;
        cpu.r[2] = words[n - 1];
        cpu.r[12] = end;
        if ((g_budget -= (s32)(8 * n)) <= 0) {
            const u32 d = cpu.r[0] - 4 - end;   /* the flags of the loop's comparison (before the last word) */
            cpu.fn = d >> 31, cpu.fz = 0, cpu.fc = 0, cpu.fv = 0;
            rt_tick(cpu.r[14]);
            end = cpu.r[12];
        }
    }
    cpu.fn = 0, cpu.fz = 1, cpu.fc = 1, cpu.fv = 0;
}

void O_SendModel(void);

/* NitroSDK's DMA of a model's commands to the geometry FIFO (r1: source, r2: bytes), which calls r3 with the
 * argument on the stack once they are sent: 472 bytes at a time, an interrupt after each, to keep pace with the
 * DS's FIFO. Ours takes everything at once: the whole model goes in one piece, then the call, from here, as the
 * game's code does itself for an empty one. */
void hook_SendModel(void) {
    u32 src = cpu.r[1], n = cpu.r[2] / 4;
    if (n == 0 || (cpu.r[2] & 3)) {
        O_SendModel();
        return;
    }
    const u32 callback = cpu.r[3], arg = RD32A(cpu.r[13]);
    diag_hit(DIAG_3D_DMA);
    while (n) {
        const u8 *page = g_rpage[src >> PAGE_SHIFT];
        const u32 at = src & PAGE_MASK & ~3u, room = (PAGE_MASK + 1 - at) / 4, k = !page ? 1 : n < room ? n : room;
        if (page) gpu3d_fifo_write_words((const u32 *)(const void *)(page + at), k);
        else gpu3d_fifo_write(RD32A(src & ~3u));
        src += 4 * k;
        n -= k;
    }
    if (!callback) return;
    cpu.r[0] = arg;
    rt_call(callback);
}

/* Command ports: a write per parameter; a command without parameters runs on any write. */
static u32 port_cmd;
static int port_have;
static u32 port_params[32];

void gpu3d_port_write(u32 off, u32 word) {
    PROF_PHASE(PH_GPU3D);
    diag_hit(DIAG_3D_WORDS);
    u32 cmd = (off - 0x400) >> 2;
    int need = param_count[cmd];
    if (need == 0) {
        run(cmd, port_params);
    } else {
        if (cmd != port_cmd) {
            port_cmd = cmd;
            port_have = 0;
        }
        port_params[port_have++] = word;
        if (port_have == need) {
            run(cmd, port_params);
            port_have = 0;
        }
    }
    if (async) publish();
    PROF_END();
}

/* ---------------------------------------------------------------------------------------------
 * The engine on another thread (New 3DS: the third core). The game's thread splits the words it
 * sends into commands and queues them; the worker runs them, in the same order, on the same
 * state. What the game reads back (GXSTAT, the test results, the clip and vector matrices) comes
 * from the copy of the matrices that the game's thread keeps (G): the same commands, so the same
 * results at the same points of the game. Only the polygon count waits for the worker (gx_sync),
 * as do VBlank and line 215, which hand the finished frame over. On PC, DQIX_GX_ASYNC=1 does the
 * same with a thread of Windows (to check it with the replays). */

#define RING_WORDS (1u << 16)
#define RING_MASK (RING_WORDS - 1)
#define RING_WRAP 0xFFFFFFFFu        /* the rest of the ring is skipped */

static u32 ring[RING_WORDS];         /* header (command | parameters << 8), then its parameters */
static u32 ring_wr;                  /* the game's thread: where it writes next */
static u32 ring_pub;                 /* where the worker may read up to (release/acquire) */
static u32 ring_done;                /* the worker: what it has run (release/acquire) */
static u32 worker_sleeping, sync_waiting;
static u64 sync_waits, sync_ticks;   /* for the report */
volatile u8 g_core2_geo;             /* the worker is running commands (profiler) */

#ifdef __3DS__
static LightEvent work_ev, sync_ev;
static void work_signal(void) { LightEvent_Signal(&work_ev); }
static void work_wait(void) { LightEvent_Wait(&work_ev); }
static void sync_signal(void) { LightEvent_Signal(&sync_ev); }
static void sync_wait(void) { LightEvent_WaitTimeout(&sync_ev, 1000000); }
#elif defined(_WIN32)
static HANDLE work_ev, sync_ev;
static void work_signal(void) { SetEvent(work_ev); }
static void work_wait(void) { WaitForSingleObject(work_ev, INFINITE); }
static void sync_signal(void) { SetEvent(sync_ev); }
static void sync_wait(void) { WaitForSingleObject(sync_ev, 1); }
#else   /* (no worker) */
static void work_signal(void) {}
static void work_wait(void) {}
static void sync_signal(void) {}
static void sync_wait(void) {}
#endif

/* What was queued becomes the worker's. Waking it is a system call: done once some work has
 * piled up (the game writes many commands one word at a time), or when the game must wait. */
#define WAKE_WORDS 512
static u32 woken_at;

static void wake(bool now) {
    __atomic_store_n(&ring_pub, ring_wr, __ATOMIC_RELEASE);
    if (!now && ring_wr - woken_at < WAKE_WORDS) return;
    woken_at = ring_wr;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&worker_sleeping, __ATOMIC_RELAXED)) work_signal();
}

static void publish(void) { wake(false); }

/* Until the worker has run all that was queued. */
static void wait_done(u32 upto) {
    if (__atomic_load_n(&ring_done, __ATOMIC_ACQUIRE) == upto) return;
    wake(true);
    PROF_PHASE(PH_WAIT_GEO);
    u64 t0 = host_ticks();
    for (u32 spin = 0; __atomic_load_n(&ring_done, __ATOMIC_ACQUIRE) != upto; spin++) {
        if (spin < 4000) continue;
        __atomic_store_n(&sync_waiting, 1, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (__atomic_load_n(&ring_done, __ATOMIC_ACQUIRE) != upto) sync_wait();
        __atomic_store_n(&sync_waiting, 0, __ATOMIC_RELAXED);
    }
    sync_waits++;
    sync_ticks += host_ticks() - t0;
    PROF_END();
}

/* Before anything the game reads back from the engine (or the report): the worker caught up. */
static void gx_sync(void) {
    if (!async) return;
    wait_done(ring_wr);
    for (int i = 0; i < DIAG_COUNT; i++) {
        if (worker_hits[i]) {
            diag_add(i, worker_hits[i]);
            worker_hits[i] = 0;
        }
    }
    for (u32 i = 0; i < swaps_waiting; i++) diag_3d_frame(swap_polys[i], swap_verts[i]);
    swaps_waiting = 0;
}

/* Room for `n` words in a row (the worker frees them as it goes). */
static void ring_room(u32 n) {
    if (ring_wr + n - __atomic_load_n(&ring_done, __ATOMIC_ACQUIRE) > RING_WORDS) wait_done(ring_wr);
}

static void run(u32 cmd, const u32 *p) {
    if (!async) {
        execute(cmd, p);
        return;
    }
    if ((cmd >= 0x10 && cmd <= 0x1C) || (cmd >= 0x70 && cmd <= 0x72)) matrix_or_test(&G, cmd, p);
    u32 n = param_count[cmd], at = ring_wr & RING_MASK;
    if (at + 1 + n > RING_WORDS) {   /* each command in one piece */
        ring_room(RING_WORDS - at);
        ring[at] = RING_WRAP;
        ring_wr += RING_WORDS - at;
        at = 0;
    }
    ring_room(1 + n);
    ring[at] = cmd | n << 8;
    for (u32 i = 0; i < n; i++) ring[at + 1 + i] = p[i];
    ring_wr += 1 + n;
}

static void worker_run(void) {
    u32 r = 0;
    for (;;) {
        u32 w = __atomic_load_n(&ring_pub, __ATOMIC_ACQUIRE);
        for (u32 spin = 0; r == w && spin < 2000; spin++) w = __atomic_load_n(&ring_pub, __ATOMIC_ACQUIRE);
        if (r == w) {   /* (a short wait first: the game often sends more at once) */
            __atomic_store_n(&worker_sleeping, 1, __ATOMIC_RELAXED);
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (__atomic_load_n(&ring_pub, __ATOMIC_ACQUIRE) == r) work_wait();
            __atomic_store_n(&worker_sleeping, 0, __ATOMIC_RELAXED);
            continue;
        }
        g_core2_geo = 1;
        while (r != w) {
            u32 at = r & RING_MASK, head = ring[at];
            if (head == RING_WRAP) {
                r += RING_WORDS - at;
                continue;
            }
            execute(head & 0xFF, &ring[at + 1]);
            r += 1 + (head >> 8);
        }
        g_core2_geo = 0;
        __atomic_store_n(&ring_done, r, __ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (__atomic_load_n(&sync_waiting, __ATOMIC_RELAXED)) sync_signal();
    }
}

#if defined(__3DS__) && defined(DQIX_GX_ASYNC)
static void worker_main(void *arg) {
    (void)arg;
    worker_run();
}
#elif defined(_WIN32)
static DWORD WINAPI worker_main(LPVOID arg) {
    (void)arg;
    worker_run();
    return 0;
}
#else
static void (*const worker_unused)(void) __attribute__((unused)) = worker_run;
#endif

static void async_start(void) {
#if defined(__3DS__) && defined(DQIX_GX_ASYNC)
    /* Off by default: on the New 3DS the third core already draws the 2D and the 3D, and
     * is what limits the pictures shown (field, 2026-12-20: 2D 4.6 -> 13 ms and 3D 15 -> 26 ms
     * per picture with the geometry there, 30 -> 15-25 pictures shown per second; again on 2026-12-29 with
     * the screens put together by the GPU: 57 -> 29 in a town). */
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    if (!n3ds) return;
    LightEvent_Init(&work_ev, RESET_ONESHOT);
    LightEvent_Init(&sync_ev, RESET_ONESHOT);
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    /* above the 3D's and the 2D's threads of that core: the game may be waiting for it */
    G = E;
    async = threadCreate(worker_main, NULL, 0x4000, prio - 2, 2, true) != NULL;
#elif defined(_WIN32)
    if (!getenv("DQIX_GX_ASYNC")) return;
    work_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    sync_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    G = E;
    async = true;   /* before the thread reads it */
    if (!CreateThread(NULL, 1u << 20, worker_main, NULL, 0, NULL)) async = false;
#endif
    LOGI("3d", "%s", async ? "géométrie 3D calculée sur le troisième cœur" : "géométrie 3D calculée par le cœur du jeu");
}

/* ---------------------------------------------------------------------------------------------
 * Frames */

static u32 tex_gen = 1;

/* VRAMCNT was written. The game can only write a texture or palette bank while it is mapped
 * elsewhere (to the ARM9): the textures may have changed when a bank comes back to them. */
static u8 seen_cnt[7];
static u64 tex_gen_bumps;
/* The same, slot by slot (the texture slots, the palette slots): the game remaps one bank or two
 * nearly every frame, and the textures of the other slots stay as they are. Never 0. */
static u32 gen_next = 1;
static u32 slot_gen[4] = {1, 1, 1, 1}, pal_gen[6] = {1, 1, 1, 1, 1, 1};

void gpu3d_vram_changed(void) {
    bool bump = false;
    for (int b = 0; b < 7; b++) {
        u8 cnt = g_vramcnt[b];
        bool tex = (cnt & 0x80) && (cnt & (b < 2 ? 3 : 7)) == 3;
        if (tex && cnt != seen_cnt[b]) {
            bump = true;
            u32 g = ++gen_next, ofs = (cnt >> 3) & 3;   /* the slots it holds now (map_slots) */
            if (b < 4) slot_gen[ofs] = g;
            else if (b == 4) for (int i = 0; i < 4; i++) pal_gen[i] = g;
            else pal_gen[(ofs & 1) + (ofs >> 1) * 4] = g;
        }
        seen_cnt[b] = cnt;
    }
    if (bump) {
        tex_gen++;
        tex_gen_bumps++;
    }
}

/* The texture and texture palette slots, from VRAMCNT (banks A-D: textures; E-G: palettes). */
static void map_slots(GxList *l) {
    static const u32 bank_offset[7] = {0x00000, 0x20000, 0x40000, 0x60000, 0x80000, 0x90000, 0x94000};
    memset(l->tex_slot, 0, sizeof l->tex_slot);
    memset(l->pal_slot, 0, sizeof l->pal_slot);
    memcpy(l->tex_slot_gen, slot_gen, sizeof slot_gen);
    memcpy(l->pal_slot_gen, pal_gen, sizeof pal_gen);
    for (int b = 0; b < 7; b++) {
        u8 cnt = g_vramcnt[b];
        if (!(cnt & 0x80)) continue;
        u32 mst = cnt & (b < 2 ? 3 : 7), ofs = (cnt >> 3) & 3;
        if (mst != 3) continue;
        u8 *mem = g_vram + bank_offset[b];
        if (b < 4) l->tex_slot[ofs] = mem;
        else if (b == 4) for (int i = 0; i < 4; i++) l->pal_slot[i] = mem + 0x4000 * i;
        else l->pal_slot[(ofs & 1) + (ofs >> 1) * 4] = mem;
    }
}

void gpu3d_init(void) {
    memcpy(E.proj, identity, sizeof(Mtx));
    memcpy(E.pos, identity, sizeof(Mtx));
    memcpy(E.vec, identity, sizeof(Mtx));
    memcpy(E.tex, identity, sizeof(Mtx));
    E.clip_dirty = true;
    render3d_init();
    list = new_list();
    async_start();
}

/* At VBlank, the frame finished by SWAP_BUFFERS is taken (one swapped later waits for the next
 * VBlank, as on a DS). */
void gpu3d_vblank(void) {
    gx_sync();
    if (!pending) return;
    if (latched) render3d_drop_list(latched);
    latched = pending;
    pending = NULL;
}

/* At line 215, where a DS starts rendering: the frame goes to the renderer, with the rendering
 * registers and the texture memory of now. The game loads its textures at the start of VBlank,
 * for the frame it has just finished; handed over at VBlank, that frame was drawn with what the
 * texture memory held before (one frame with a stale texture: small squares of another colour). */
void gpu3d_frame(void) {
    if (!latched) return;
    PROF_PHASE(PH_GPU3D);
    gx_sync();
    GxList *l = latched;
    latched = NULL;
    l->disp3dcnt = io_reg16(0x060);
    l->clear_color = io_reg16(0x350) | (io_reg16(0x352) << 16);
    l->clear_depth = io_reg16(0x354) & 0x7FFF;
    l->fog_color = io_reg16(0x358) | (io_reg16(0x35A) << 16);
    l->fog_offset = io_reg16(0x35C) & 0x7FFF;
    l->alpha_ref = io_reg16(0x340) & 31;
    for (int i = 0; i < 32; i += 2) {
        u16 v = (u16)io_reg16(0x360 + i);
        l->fog_table[i] = (u8)(v & 0x7F);
        l->fog_table[i + 1] = (u8)((v >> 8) & 0x7F);
    }
    for (int i = 0; i < 8; i++) l->edge_color[i] = (u16)io_reg16(0x330 + 2 * i);
    for (int i = 0; i < 32; i++) l->toon[i] = (u16)io_reg16(0x380 + 2 * i);
    map_slots(l);
    l->tex_gen = tex_gen;
    if (l->disp3dcnt & (1 << 14)) diag_hit(DIAG_3D_CLEAR_BITMAP);
    if (l->disp3dcnt & (1 << 4)) diag_hit(DIAG_3D_ANTIALIAS);
    render3d_submit(l);
    PROF_END();
}

/* ---------------------------------------------------------------------------------------------
 * What the game reads back */

/* What the game reads: the engine's, or the copy of the game's thread (the engine's is then
 * never read). */
static inline Matrices *seen(void) { return async ? &G : &E; }

u32 gpu3d_gxstat(void) {
    const Matrices *m = seen();
    return (m->box_result ? 2u : 0u) | (m->st.pos_sp & 31) << 8 | (m->st.proj_sp & 1) << 13 |
           (m->st.error ? 1u << 15 : 0) | 1u << 25 | 1u << 26;   /* FIFO empty, engine idle */
}

void gpu3d_gxstat_write(u32 value) {
    if (value & 0x8000) seen()->st.error = false;
}

u32 gpu3d_ram_count(void) {
    gx_sync();
    return (list->ds_np & 0xFFF) | (list->ds_nv & 0x1FFF) << 16;
}

static u32 result_word(Matrices *m, u32 off) {
    if (off < 0x630) return (u32)m->pos_result[(off - 0x620) >> 2];
    if (off < 0x640) {
        u32 i = (off - 0x630) >> 1;
        u32 lo = i < 3 ? (u16)m->vec_result[i] : 0, hi = i + 1 < 3 ? (u16)m->vec_result[i + 1] : 0;
        return lo | hi << 16;
    }
    if (off < 0x680) return (u32)clip_of(m)[(off - 0x640) >> 2];
    u32 i = (off - 0x680) >> 2;   /* the vector matrix, 3x3 */
    return (u32)m->vec[(i / 3) * 4 + i % 3];
}

u32 gpu3d_read(u32 off) {
    diag_hit(DIAG_3D_READ);
    return result_word(seen(), off & ~3u) >> ((off & 2) * 8);
}

/* CLEAR_COLOR (0x04000350): colour in bits 0-14, alpha in bits 16-20. */
u16 gpu3d_clear_color(void) {
    u16 lo = (u16)io_reg16(0x350), hi = (u16)io_reg16(0x352);
    return (u16)((lo & 0x7FFF) | ((hi & 0x1F) ? 0x8000 : 0));
}

/* The commands seen, for the report: "name count" for each one used. */
void gpu3d_describe(char *out, size_t size) {   /* (the writer's thread on the console: no gx_sync) */
    static const struct { u8 cmd; const char *name; } names[] = {
        {0x10, "MTX_MODE"},     {0x11, "MTX_PUSH"},      {0x12, "MTX_POP"},       {0x13, "MTX_STORE"},
        {0x14, "MTX_RESTORE"},  {0x15, "MTX_IDENTITY"},  {0x16, "MTX_LOAD_4x4"},  {0x17, "MTX_LOAD_4x3"},
        {0x18, "MTX_MULT_4x4"}, {0x19, "MTX_MULT_4x3"},  {0x1A, "MTX_MULT_3x3"},  {0x1B, "MTX_SCALE"},
        {0x1C, "MTX_TRANS"},    {0x20, "COLOR"},         {0x21, "NORMAL"},        {0x22, "TEXCOORD"},
        {0x23, "VTX_16"},       {0x24, "VTX_10"},        {0x25, "VTX_XY"},        {0x26, "VTX_XZ"},
        {0x27, "VTX_YZ"},       {0x28, "VTX_DIFF"},      {0x29, "POLYGON_ATTR"},  {0x2A, "TEXIMAGE_PARAM"},
        {0x2B, "PLTT_BASE"},    {0x30, "DIF_AMB"},       {0x31, "SPE_EMI"},       {0x32, "LIGHT_VECTOR"},
        {0x33, "LIGHT_COLOR"},  {0x34, "SHININESS"},     {0x40, "BEGIN_VTXS"},    {0x41, "END_VTXS"},
        {0x50, "SWAP_BUFFERS"}, {0x60, "VIEWPORT"},      {0x70, "BOX_TEST"},      {0x71, "POS_TEST"},
        {0x72, "VEC_TEST"},
    };
    size_t n = 0;
    out[0] = 0;
    for (size_t i = 0; i < sizeof names / sizeof names[0] && n + 40 < size; i++) {
        u64 c = cmd_counts[names[i].cmd];
        if (c) n += (size_t)snprintf(out + n, size - n, "%s%s %llu", n ? ", " : "", names[i].name, (unsigned long long)c);
    }
    u64 other = 0;
    for (int c = 0; c < 256; c++)
        if (!param_count[c] && c != 0x11 && c != 0x15 && c != 0x41 && c != 0) other += cmd_counts[c];
    if (other && n + 40 < size) n += (size_t)snprintf(out + n, size - n, "%sinconnues %llu", n ? ", " : "", (unsigned long long)other);
    if (n + 60 < size)
        n += (size_t)snprintf(out + n, size - n, " ; banques de textures remises %llu fois", (unsigned long long)tex_gen_bumps);
    if (async && n + 100 < size)
        snprintf(out + n, size - n, " ; géométrie sur le troisième cœur : le jeu l'a attendue %llu fois, %.0f ms en tout",
                 (unsigned long long)sync_waits, (double)sync_ticks * 1000.0 / (double)g_host_tick_hz);
}
