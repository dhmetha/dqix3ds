/* What the geometry engine (gpu3d.c) hands the 3D renderer (render3d.c): the polygons of one 3D
 * frame, as the DS keeps them in its polygon and vertex memories, and the rendering registers.
 *
 * Polygons are already clipped to the view volume: their vertices are in clip coordinates
 * (-w <= x, y, z <= w, 20.12 fixed point), with their colour and texture coordinates. The
 * renderer maps them to the screen with the polygon's viewport. In a list for a wide picture
 * (GxList.wide), the polygons of the scene are clipped further out: -1.25 w <= x <= 1.25 w. */
#pragma once

#include "runtime.h"

#define GX_MAX_POLYS 2048                 /* the DS's polygon memory */
#define GX_MAX_VERTS (GX_MAX_POLYS * 10)  /* a polygon has up to 10 vertices once clipped */
#define GX_LIST_POLYS (GX_MAX_POLYS * 3 / 2)   /* kept: the DS's, and those only a wide picture shows */

typedef struct {
    s32 x, y, z, w;      /* clip coordinates, 20.12 */
    s32 s, t;            /* texture coordinates, in 1/16 texel */
    u8 r, g, b;          /* colour, 0-63 */
    u8 pad;
    u32 group;           /* GxList.g: the vertices sent under the same matrices */
} GxVertex;

/* Vertices sent one after the other under one clip matrix: what moves as a whole. Two frames of the
 * game are matched group by group for the pictures in between (render3d.c, mid_list). */
#define GX_GROUPS 1024
typedef struct {
    s32 m[16];           /* the clip matrix, 20.12 */
    u32 key;             /* of the vertices as the game sent them: the same thing has the same one */
    u32 verts;
} GxGroup;

typedef struct {
    u32 attr;            /* POLYGON_ATTR (latched at BEGIN_VTXS) */
    u32 tex;             /* TEXIMAGE_PARAM */
    u32 pal;             /* PLTT_BASE */
    u32 viewport;        /* VIEWPORT: x1, y1, x2, y2, one byte each (y from the bottom) */
    u32 first;           /* first vertex in GxList.v */
    u8 count;            /* vertices */
    u8 translucent;      /* drawn after the opaque ones */
    s16 ymin, ymax;      /* rows it covers, for the order of translucent polygons */
} GxPolygon;

typedef struct GxList {
    GxVertex v[GX_MAX_VERTS];
    GxPolygon p[GX_LIST_POLYS];
    GxGroup g[GX_GROUPS];
    u32 ng;
    u64 frame;           /* g_frame when it was handed over */
    u32 nv, np;          /* kept */
    u32 ds_nv, ds_np;    /* the DS's, which the game reads: without those only a wide picture shows */
    bool wide;           /* built for a wide picture (g_wide3d): the scene goes on beyond the DS's edges */
    u32 swap;            /* SWAP_BUFFERS: bit 0 translucent order as sent, bit 1 W-buffer */
    /* rendering registers and memory mapping, taken at the VBlank that shows the frame */
    u32 disp3dcnt;
    u32 clear_color;     /* CLEAR_COLOR: colour, fog bit 15, alpha 16-20, polygon ID 24-29 */
    u32 clear_depth;
    u32 fog_color;
    u32 fog_offset;
    u32 alpha_ref;
    u8 fog_table[32];
    u16 edge_color[8];
    u16 toon[32];
    u8 *tex_slot[4];     /* host memory of the four texture slots (128 KiB), NULL if not mapped */
    u8 *pal_slot[6];     /* and of the six texture palette slots (16 KiB) */
    u32 tex_gen;         /* changes when texture or palette memory may have changed */
    u32 tex_slot_gen[4]; /* the same, slot by slot: the slots a texture reads (gpu3d.c) */
    u32 pal_slot_gen[6];
    int state;           /* render3d.c's bookkeeping */
    u32 seq;             /* render3d.c: its number among the lists handed over (render3d_lists) */
    u8 *saved_tex[4];    /* render3d.c: copies of slots the game took back before the list was drawn */
    u8 *saved_pal[6];
} GxList;

/* What render3d.c keeps per pixel besides colour and depth, for the outlines and the fog. */
#define GXA_OPAQUE_ID 0x3Fu             /* polygon ID of the opaque pixel */
#define GXA_TRANS_ID_SHIFT 8            /* polygon ID of the last translucent pixel */
#define GXA_FOG (1u << 16)
#define GXA_EDGE (1u << 17)             /* opaque pixel: can get an edge colour */
#define GXA_STENCIL (1u << 18)          /* shadow mask */
#define GXA_TRANS (1u << 19)            /* a translucent pixel was drawn here */

/* render3d.c */
void render3d_init(void);
GxList *render3d_new_list(void);         /* an empty list to build a 3D frame into */
void render3d_drop_list(GxList *list);   /* a list that will not be shown after all */
void render3d_submit(GxList *list);      /* the frame to show from now on (VBlank); the renderer keeps it */
void render3d_draw_queued(void);         /* fast_forward(): the list handed over last is for a picture, draw it */
bool render3d_begin_frame(u32 seq);      /* line 0: takes the picture of list `seq` for this frame (or
                                          * the newest finished; 3DS) (true: one not shown before) */
u64 render3d_frames_drawn(void);
u32 render3d_lists(void);                /* lists handed over so far */
u64 render3d_last_list_frame(void);      /* g_frame of the last one */
void render3d_wait_drawn(u32 seq, long long max_ns);   /* 2D thread: until list `seq` (or a newer one) is drawn */
/* The 3D picture of a line, for the 2D compositor: colour (bit 15 set where something is drawn)
 * and alpha (0-31). NULL before the first 3D frame. */
const u16 *render3d_line(int line, const u8 **alpha);
/* The 3D at the size of the 3DS's screens (New 3DS, pictures enlarged by main_3ds.c): the GPU
 * draws it at 320x240, the outlines and the fog are worked out at that size, and the compositor's
 * 256x192 picture is taken from it (4 pixels of every 5, in both directions). Set before
 * render3d_init. */
#define HIRES_W 320
#define HIRES_H 240
extern bool g_hires3d;
/* Wide pictures (with g_hires3d): when the 3D shows on the top screen (POWCNT1 bit 15), its
 * frames are drawn 400 pixels wide, the whole screen: the DS's view in the middle 320 columns, and
 * the scene beyond its left and right edges on 40 columns on each side, the height and the
 * camera unchanged. The game's text and windows (orthographic projection) and the polygons of a
 * smaller viewport keep the DS's edges. What the game reads (the polygon and vertex counts) stays
 * the DS's. Set by render3d_init. */
#define WIDE_W 400
#define WIDE_X ((WIDE_W - HIRES_W) / 2)   /* the DS's view begins at that column */
extern bool g_wide3d;
/* The picture of the frame being drawn (render3d_begin_frame) at that size: RGB565, rows from the
 * top, *w (HIRES_W, or WIDE_W) pixels wide; NULL when there is none (software 3D, no 3D yet). */
const u16 *render3d_hires(int *w);
/* The pixels of a line of that frame's 3D where the screens show the DS picture enlarged instead:
 * flat polygons, the game's text, icons and windows (1); NULL when the line has none. */
const u8 *render3d_flat_line(int line);
void render3d_describe(char *out, size_t size);   /* for the report */
/* Time spent drawing, frames drawn and the longest one since the last call (any thread). */
/* Drawing time since the last call (host ticks), for the reports; prep/gpu/after split it when
 * the GPU draws (after: read-back pass with the outlines and the fog). */
typedef struct {
    u64 ticks, max, prep, gpu, after, draw, split;
    u64 batches, splits;
    u32 frames, gpu_frames;
} R3dStats;
void render3d_take_stats(R3dStats *s);
R3dStats *diag_r3d_window(void);   /* diag.c: their sum since the caller last cleared it */
/* A texture decoded as render3d.c keeps them: red, green, blue 0-63 in bytes 0-2, alpha 0-31 in
 * byte 3, rows from the top. */
void render3d_decode_texture(const GxList *l, u32 *out, u32 tex, u32 pal, u32 w, u32 h);
/* Whether a cached texture must be decoded again: true when `fresh` (just put in the cache), or
 * when a slot it reads was remapped since *stamp and its bytes differ from *hash. Updates both. */
bool render3d_texture_changed(const GxList *l, u32 tex, u32 pal, u32 w, u32 h, bool fresh, u32 *stamp, u64 *hash);

/* A vertex on the screen: position in DS pixels (y from the top), depth (Z buffer: 24 bits), 1/w,
 * and the colour (0-63, 16 bits of fraction) and texture coordinates (texels, 16 bits of
 * fraction) times 1/w: all of them vary linearly on the screen. */
typedef struct { float x, y, z, iw, r, g, b, s, t; } GxSV;

/* Outlines: on a DS only the pixels on the edge of the polygon that drew them can get one. A
 * polygon whose texture has holes is drawn as two parts, the ring of its edge pixels and its
 * inside (render3d_inset gives the inside's corners, 0 when it has none: all edge). */
bool render3d_has_holes(const GxList *l, const GxPolygon *p);
int render3d_inset(const GxSV *v, int n, GxSV *in);
/* Translucent polygons in the order the DS draws them; returns how many. */
u32 render3d_translucent_order(const GxList *l, const GxPolygon **order);

/* A picture as the 3DS's GPU gives it back. */
typedef struct {
    const u32 *color;   /* RGBA8 words, red in the top byte */
    const u32 *depth;   /* depth (24 bits) and stencil (8 bits: 0x80 opaque pixel that can get an
                         * outline, 0x40 fog, 0-0x3F polygon ID) words; NULL if not read back */
    int w, h;           /* the picture's size: 256x192, or HIRES_W (WIDE_W) x HIRES_H */
    bool rows_flip;     /* the bottom row comes first */
    bool stencil_low;   /* depth << 8 | stencil, else stencil << 24 | depth */
    u64 prep_ticks;     /* host ticks: polygons and textures made ready for the GPU */
    u64 gpu_ticks;      /* waiting for the GPU (drawing, then the read-back) */
    u64 draw_ticks;     /* of prep_ticks: handing the batches to citro3d */
    u64 split_ticks;    /* of prep_ticks: the polygons with holes */
    u32 batches;        /* draw calls */
    u32 splits;         /* polygons with holes drawn as two parts */
} GpuPicture;

/* pica3d.c (3DS): the same drawing on the 3DS's GPU, read back into *out (with the depth when
 * `depth`, for the outlines and the fog); false when the GPU cannot draw (then render3d.c draws
 * in software). */
bool pica3d_draw(const GxList *l, bool depth, GpuPicture *out);
/* The whole picture made by the GPU (New 3DS, g_direct3d): each 3D frame stays in the video memory
 * (a scene, 0-2) with its outlines and its fog, and pica3d_compose puts the screens together from
 * it and the 2D, straight into the back framebuffers: nothing is read back.
 * The 2D gives, for engine A, what lies over the 3D (Overlay.over: RGBA8 words, red in the top
 * byte, colour times alpha; the 3D shows through by 1 - alpha) and under it (Overlay.under, seen
 * where the scene is transparent), and engine B's picture. */
extern bool g_direct3d;
#define OVER_ROWS 208          /* 192 lines, then one row for each side of a wide screen: what lies over the
                                * 3D beyond the DS's left (row 192) and right (row 193) edges, line by line */
typedef struct {
    u32 *over;                 /* 256 x OVER_ROWS, linear memory */
    u16 *under, *other;        /* 256 x 192, RGB565, linear memory: under the 3D; engine B */
    int over_first, over_end;  /* the lines of `over` that hold something (none: first >= end) */
    bool sees_3d;              /* some pixel lets the 3D through */
    bool blends_3d;            /* the 3D's own alpha mixes it with what is under (a second target of BLDCNT);
                                * otherwise any pixel of it that is not wholly transparent hides that */
    bool again;                /* the same 2D as the call before, over another scene */
    bool other_changed;        /* engine B's picture is not the one of the frame before */
    bool over_new;             /* lines of engine A were drawn since the last call */
    int other_first, other_end;   /* the lines of engine B drawn since then (none: first >= end) */
} Overlay;
extern Overlay g_overlay;
void pica3d_state(char *out, size_t size);           /* where it is, for the note of a sudden stop */
bool pica3d_direct_init(void);                       /* once, at the start: sets g_direct3d */
/* A vertex of the list in a picture in between: its clip coordinates there, 20.12. */
typedef struct { float x, y, z, w; } GxPoint;
/* The list's picture into `scene` and, `mid` not NULL, the one in between into `mid_scene` (-1: into
 * `scene`, instead of the list's own). */
bool pica3d_draw_scenes(const GxList *l, int scene, const GxPoint *mid, int mid_scene, GpuPicture *out);
/* `scene`: -1 for none; `see_under`: it has transparent pixels; `wide`: drawn WIDE_W pixels wide. */
/* `screens`: those to put together (bit 0 the top one, bit 1 the bottom one); the other keeps its picture. */
void pica3d_compose(int scene, bool see_under, bool wide, int top_engine, unsigned screens, u16 *top_fb, u16 *bottom_fb);
/* The GPU's time since the last call (ms): the scenes', the screens'. */
void pica3d_take_times(float *scenes, float *screens);
/* render3d.c: the scene of the frame being drawn (render3d_begin_frame), as pica3d_compose takes it */
int render3d_scene(bool *see_under, bool *wide);
/* The scene of the moment halfway between the frame before and that one, or -1: shown first, it makes
 * 60 pictures a second of the game's 30. */
#define MID_SCENE 3   /* and the next one, in turn: one is drawn while the other may still be shown */
u64 render3d_scene_moment(int scene);   /* the moment a scene shows, in half frames */
int render3d_mid_scene(void);
/* One texel per DS pixel, not turned, no perspective: the game's text, icons and windows drawn with
 * the 3D, which are enlarged like the 2D. */
bool render3d_is_flat(const GxList *l, const GxPolygon *p);
/* The fog's density (0-128) by depth (24 bits) >> 14. */
void render3d_fog_densities(const GxList *l, u8 density_of[0x8000 >> 5]);
u32 pica3d_refreshes(void);              /* refreshes of the screens so far */
void pica3d_describe(char *out, size_t size);
void render3d_mid_describe(char *out, size_t size);   /* the halfway pictures, for the log */
