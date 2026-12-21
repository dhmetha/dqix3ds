/* What the geometry engine (gpu3d.c) hands the 3D renderer (render3d.c): the polygons of one 3D
 * frame, as the DS keeps them in its polygon and vertex memories, and the rendering registers.
 *
 * Polygons are already clipped to the view volume: their vertices are in clip coordinates
 * (-w <= x, y, z <= w, 20.12 fixed point), with their colour and texture coordinates. The
 * renderer maps them to the screen with the polygon's viewport. */
#pragma once

#include "runtime.h"

#define GX_MAX_POLYS 2048                 /* the DS's polygon memory */
#define GX_MAX_VERTS (GX_MAX_POLYS * 10)  /* a polygon has up to 10 vertices once clipped */

typedef struct {
    s32 x, y, z, w;      /* clip coordinates, 20.12 */
    s32 s, t;            /* texture coordinates, in 1/16 texel */
    u8 r, g, b;          /* colour, 0-63 */
    u8 pad;
} GxVertex;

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
    GxPolygon p[GX_MAX_POLYS];
    u32 nv, np;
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
bool render3d_begin_frame(u32 seq);      /* line 0: takes the picture of list `seq` for this frame (or
                                          * the newest finished; 3DS) (true: one not shown before) */
u64 render3d_frames_drawn(void);
u32 render3d_lists(void);                /* lists handed over so far */
u64 render3d_last_list_frame(void);      /* g_frame of the last one */
void render3d_wait_drawn(u32 seq, long long max_ns);   /* 2D thread: until list `seq` (or a newer one) is drawn */
/* The 3D picture of a line, for the 2D compositor: colour (bit 15 set where something is drawn)
 * and alpha (0-31). NULL before the first 3D frame. */
const u16 *render3d_line(int line, const u8 **alpha);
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
void pica3d_describe(char *out, size_t size);
