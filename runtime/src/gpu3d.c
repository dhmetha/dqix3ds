/* The DS geometry engine: the game's 3D commands, decoded.
 *
 * The game sends its 3D scene as commands, either packed through GXFIFO (0x04000400: one word
 * holds up to four command numbers, their parameters follow) or one by one through the command
 * ports (0x04000440-0x040005FF, one port per command, one word per parameter). Nothing is drawn
 * yet: the commands are decoded and counted (polygons, 3D frames, tests whose results the game
 * reads back), for the session report and as the base of the 3D engine to come.
 *
 * Not done yet: matrices, lighting, clipping, the rasterizer, and the results of the box,
 * position and vector tests (GXSTAT bit 1 reads as "not visible", results as 0). */

#include <stdio.h>
#include <string.h>

#include "runtime.h"

/* Parameters of each command (0 for the numbers that are not commands). */
static const u8 param_count[256] = {
    [0x10] = 1, [0x12] = 1, [0x13] = 1, [0x14] = 1, [0x16] = 16, [0x17] = 12, [0x18] = 16, [0x19] = 12,
    [0x1A] = 9, [0x1B] = 3,  [0x1C] = 3,  [0x20] = 1, [0x21] = 1,  [0x22] = 1,  [0x23] = 2, [0x24] = 1,
    [0x25] = 1, [0x26] = 1, [0x27] = 1, [0x28] = 1, [0x29] = 1, [0x2A] = 1, [0x2B] = 1, [0x30] = 1,
    [0x31] = 1, [0x32] = 1, [0x33] = 1, [0x34] = 32, [0x40] = 1, [0x50] = 1, [0x60] = 1, [0x70] = 3,
    [0x71] = 2, [0x72] = 1,
};

/* Commands executed since the start, by number (for the report). */
static u64 cmd_counts[256];

/* Primitive being sent (BEGIN_VTXS): 0 triangles, 1 quads, 2 triangle strip, 3 quad strip. */
static u32 prim_type, prim_vertices;
static u32 frame_polygons, frame_vertices;

static void vertex(void) {
    prim_vertices++;
    frame_vertices++;
    u32 n = prim_vertices;
    bool done;
    switch (prim_type) {
    case 0: done = n % 3 == 0; break;
    case 1: done = n % 4 == 0; break;
    case 2: done = n >= 3; break;
    default: done = n >= 4 && n % 2 == 0; break;
    }
    if (done) {
        frame_polygons++;
        diag_hit(DIAG_3D_POLY);
    }
}

static void execute(u32 cmd, const u32 *params) {
    cmd_counts[cmd]++;
    switch (cmd) {
    case 0x23: case 0x24: case 0x25: case 0x26: case 0x27: case 0x28:
        vertex();
        break;
    case 0x40:
        prim_type = params[0] & 3;
        prim_vertices = 0;
        break;
    case 0x50:   /* SWAP_BUFFERS: the 3D frame is complete, shown from the next VBlank */
        diag_hit(DIAG_3D_SWAP);
        diag_3d_frame(frame_polygons, frame_vertices);
        frame_polygons = frame_vertices = 0;
        break;
    case 0x70: case 0x71: case 0x72:
        diag_hit(DIAG_3D_TEST);
        break;
    }
}

/* GXFIFO: a word of command numbers, then the parameters of each one in turn. */
static u32 fifo_cmds;          /* command numbers still to run, lowest byte first */
static int fifo_left;          /* how many of them */
static u32 fifo_cmd;           /* the one waiting for its parameters (fifo_need > 0) */
static int fifo_need, fifo_have;
static u32 fifo_params[32];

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
        if (cmd) execute(cmd, fifo_params);
    }
    fifo_need = 0;
}

void gpu3d_fifo_write(u32 word) {
    diag_hit(DIAG_3D_WORDS);
    if (fifo_need == 0) {
        fifo_cmds = word;
        fifo_left = 4;
        fifo_next();
        return;
    }
    fifo_params[fifo_have++] = word;
    if (fifo_have == fifo_need) {
        execute(fifo_cmd, fifo_params);
        fifo_next();
    }
}

/* Command ports: a write per parameter; a command without parameters runs on any write. */
static u32 port_cmd;
static int port_have;
static u32 port_params[32];

void gpu3d_port_write(u32 off, u32 word) {
    diag_hit(DIAG_3D_WORDS);
    u32 cmd = (off - 0x400) >> 2;
    int need = param_count[cmd];
    if (need == 0) {
        execute(cmd, port_params);
        return;
    }
    if (cmd != port_cmd) {
        port_cmd = cmd;
        port_have = 0;
    }
    port_params[port_have++] = word;
    if (port_have == need) {
        execute(cmd, port_params);
        port_have = 0;
    }
}

void gpu3d_frame(void) {}

u32 gpu3d_read(u32 off) {
    diag_hit(DIAG_3D_READ);
    (void)off;
    return 0;
}

/* CLEAR_COLOR (0x04000350): colour in bits 0-14, alpha in bits 16-20. */
u16 gpu3d_clear_color(void) {
    u16 lo = (u16)io_reg16(0x350), hi = (u16)io_reg16(0x352);
    return (u16)((lo & 0x7FFF) | ((hi & 0x1F) ? 0x8000 : 0));
}

/* The commands seen, for the report: "name count" for each one used. */
void gpu3d_describe(char *out, size_t size) {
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
    if (other && n + 40 < size) snprintf(out + n, size - n, "%sinconnues %llu", n ? ", " : "", (unsigned long long)other);
}
