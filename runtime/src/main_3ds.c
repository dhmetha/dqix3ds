/* 3DS entry point: every model (3DS, 3DS XL, 2DS, New 3DS, New 3DS XL, New 2DS XL).
 *
 * Files live on the SD card, in the folder of the version of the game the application was built
 * from (g_version.sd_folder): /3ds/dqix3ds/ for the European one, /3ds/dqix3ds-usa/ and
 * /3ds/dqix3ds-jpn/ for the others, so that each has its own ROM and save:
 *   dqix.nds     the user's own dump of the game, unless the application carries it (romfs)
 *   dqix.sav     the save, raw (the format of flashcarts and DS emulators)
 * and, in the debug build only (DQIX_DEBUG, `python dqix3ds.py build --debug`):
 *   dqix_pilote.sav  the save while the PC drives the console (net_3ds.c), the player's
 *                own one left as it was
 *   diag/<date>_<time>/  one folder per launch: the log (journal.log), the report, the inputs
 *                to replay the session on PC, the captures (diag.c); the last 10 are kept.
 *                While the PC's Wi-Fi mode is open, it is copied there live (net_3ds.c)
 *
 * The normal build is the game alone: its pictures on both screens, no file but the save (and
 * ecrans.essai during the first seconds on New 3DS, see direct_mark), no network, nothing on the
 * screens but the game (and the speed, when it is not x1), an error screen if the game stops. The
 * debug build adds the developers' tools: the speed and the load above the picture, the log on the bottom screen, the captures, the reports, the live link
 * with the PC and its remote control, the sampling profiler of the third core.
 *
 * The game runs at the DS's pace, one frame per VBlank of the console; when the console runs late,
 * a frame in two at most is not drawn, so the game keeps its pace. ZR and ZL (the DS has
 * neither: the game never sees them) make it run faster or slower again, by steps: x1, x2,
 * x3, x4, as far as the console keeps up. The load shows how much of each frame the console
 * needs at that speed (over 100 %: too slow), the line below it where the time goes: per frame,
 * the 2D engines, the display on the screens, and how busy the DS's processor is. */

#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "dispatch.h"
#include "gx.h"
#include "platform.h"
#include "sampler.h"

#ifndef DQIX_DEBUG
/* The normal build has no live link (net_3ds.c) and no sampler (sampler_3ds.c), and no session:
 * what diag.c and log.c would hand them never comes. */
void live_append(const char *name, const void *data, size_t size) { (void)name, (void)data, (void)size; }
void live_file(const char *name) { (void)name; }
void live_whole(const char *name, const void *data, size_t size) { (void)name, (void)data, (void)size; }
void sampler_report(FILE *f) { (void)f; }
#endif

static char data_dir[64];       /* sdmc:/3ds/<sd_folder> */
static char rom_path[96], save_path[96], pilot_save_path[96], diag_dir[96];
static char title_line[64];     /* first line of the top screen */
static bool new3ds;

static void data_paths_init(void) {
    snprintf(title_line, sizeof title_line, "Dragon Quest IX %s - dqix3ds  (%s)", g_version.code,
             new3ds ? "New 3DS" : "3DS");
    snprintf(data_dir, sizeof data_dir, "sdmc:/3ds/%s", g_version.sd_folder);
    snprintf(rom_path, sizeof rom_path, "%s/dqix.nds", data_dir);
    snprintf(save_path, sizeof save_path, "%s/dqix.sav", data_dir);
    snprintf(pilot_save_path, sizeof pilot_save_path, "%s/dqix_pilote.sav", data_dir);
    snprintf(diag_dir, sizeof diag_dir, "%s/diag", data_dir);
}
#define TICKS_PER_SECOND 268111856.0   /* SYSCLOCK_ARM11 */

const u64 g_host_tick_hz = SYSCLOCK_ARM11;
u64 host_ticks(void) { return svcGetSystemTick(); }

static u64 run_start;          /* when the game got control back after the last VBlank */
static u64 stat_start, stat_busy;
static u32 stat_frames, stat_shown, stat_shown_3d;
static u64 deadline;           /* when the current frame should end, VBlank of the console */
#define FRAME_TICKS (TICKS_PER_SECOND / 59.8261)

/* Speed (ZL, ZR): g_speed DS frames per VBlank of the console. Between two VBlanks, the DS frames
 * follow each other at once; only those the screens get are drawn. Nothing between x1 and x2: the
 * game draws its 3D every other frame, so below x2 some refreshes get no 3D list of their own (the
 * pictures worked out for them at x1.5 were uneven where the 3D is heavy). */
static const char *const speed_names[] = {"x1", "x2", "x3", "x4"};   /* (from g_speed 1 on) */
#define SPEEDS (u32)(sizeof speed_names / sizeof speed_names[0])
static u32 speed_credit;       /* DS frames run since the last VBlank, below g_speed */
static bool frame_waits = true;   /* the current DS frame ends at a VBlank of the console */

/* Whether the DS frame `ahead` frames after the current one ends at a VBlank of the console. */
static bool speed_waits(u32 ahead) { return (speed_credit + ahead) % g_speed == 0; }

static bool file_exists(const char *path) {
    FILE *f = fopen(path, "rb");
    if (f) fclose(f);
    return f != NULL;
}

/* The console font has no accents: French text is shown without them. */
static void to_ascii(const char *in, char *out, size_t size) {
    static const char latin1[] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";
    size_t n = 0;
    const unsigned char *p = (const unsigned char *)in;
    while (*p && n + 1 < size) {
        u32 c = *p++;
        if (c >= 0xC0) {
            int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1;
            c &= 0x3F >> extra;
            while (extra-- && (*p & 0xC0) == 0x80) c = (c << 6) | (*p++ & 0x3F);
        }
        char a = c < 0x80 ? (char)c : (c >= 0xC0 && c <= 0xFF) ? latin1[c - 0xC0]
               : (c == 0xAB || c == 0xBB) ? '"' : c == 0x2019 ? '\'' : '?';
        out[n++] = a;
    }
    out[n] = 0;
}

/* ---------------------------------------------------------------------------------------------
 * Screens. Both are RGB565, double buffered. On the New 3DS the DS pictures are enlarged to the
 * screens' height (scale_picture(): 320x240, the whole bottom screen, the middle of the top one);
 * on the other models they sit in the middle at their size (256x192 in 400x240 on top, in
 * 320x240 below). The speed, when it is not x1, shows at the top right. Debug build: the frames
 * per second and the load go over the top of the top picture; a touch on the bottom screen
 * outside the DS picture switches it between the game and the log, except in the band right of
 * the picture, which takes a capture for the developers (diag.c); with the pictures enlarged,
 * L+R+Y and L+R+X do the same.
 * Text uses the 8x8 font of libctru's console (one byte per row, bit 7 on the left). */

#define TOP_X 72
#define BOTTOM_X 32
#define PIC_Y 24
#define LOG_COLS 40
#define LOG_ROWS 30

static bool show_log;
static bool video_on;           /* the game has drawn at least one frame */
static char status_text[64] = "";
static int full_clears = 3;     /* screens to clear whole (all the buffers), after a change of layout */

/* Three buffers for each screen. A picture handed over goes on at the screen's next VBlank: until
 * then the one before is still being shown, and with the two of libctru's gfx the next picture was
 * drawn over it (pieces of two pictures at once, whatever moved shook). */
static u16 *screen_buf[2][3];
static u8 buf_front[2] = {0, 0}, buf_next[2] = {1, 1}, buf_back[2] = {2, 2}, buf_reg[2];

static size_t screen_bytes(int s) { return (s ? 320 : 400) * 240 * sizeof(u16); }

static void screens_init(void) {
    for (int s = 0; s < 2; s++)
        for (int i = 0; i < 3; i++) {
            screen_buf[s][i] = linearAlloc(screen_bytes(s));
            if (!screen_buf[s][i]) svcBreak(USERBREAK_PANIC);
            memset(screen_buf[s][i], 0, screen_bytes(s));
        }
}

static u16 *screen_back(int s) { return screen_buf[s][buf_back[s]]; }

static void screens_swap(unsigned screens) {
    for (int s = 0; s < 2; s++) {
        if (!((screens >> s) & 1)) continue;   /* (it keeps the picture it shows) */
        const u8 fresh = buf_back[s];
        u16 *fb = screen_buf[s][fresh];
        GSPGPU_FlushDataCache(fb, screen_bytes(s));
        /* as gfxSwapBuffers: RGB565, no DMA from the VRAM, the top screen without its second eye */
        bool replaced = gspPresentBuffer(s, buf_reg[s] ^= 1, fb, fb, 240 * sizeof(u16), GSP_RGB565_OES | 0x100 | (s ? 0 : 0x40));
        if (replaced) {   /* the one before was never shown: free again */
            buf_back[s] = buf_next[s];
        } else {
            buf_back[s] = buf_front[s];
            buf_front[s] = buf_next[s];
        }
        buf_next[s] = fresh;
    }
}

static char error_text[3][64];
static bool error_red;          /* error_text[0] is an error (red) */
static bool closing;            /* closed from the HOME menu: leave at once */
#ifdef DQIX_DEBUG
static bool pilot_save;         /* the PC drove the keys: the save goes to dqix_pilote.sav */
#endif
static char notice_text[64];    /* a short message under the top picture */
static u64 notice_frame;        /* frame when it goes away */

static char log_rows[LOG_ROWS][LOG_COLS + 1];
static u16 log_color[LOG_ROWS];
static int log_head, log_count;

#define WHITE 0xFFFF
#define GREY 0x8410
#define RED 0xF800
#define YELLOW 0xFFE0
#define GREEN 0x07E0

void platform_log(int level, const char *cat, const char *msg) {
#ifndef DQIX_DEBUG
    if (level != LOG_ERROR) return;   /* (the error screen's) */
#endif
    char text[512], line[600];
    to_ascii(msg, text, sizeof text);
    snprintf(line, sizeof line, "%s: %s", cat, text);
    u16 color = level == LOG_ERROR ? RED : level == LOG_WARN ? YELLOW : WHITE;
    size_t len = strlen(line);
    for (size_t pos = 0; pos < len || pos == 0; pos += LOG_COLS) {
        int row = (log_head + log_count) % LOG_ROWS;
        if (log_count < LOG_ROWS) log_count++;
        else log_head = (log_head + 1) % LOG_ROWS;
        snprintf(log_rows[row], sizeof log_rows[row], "%.*s", LOG_COLS, line + pos);
        log_color[row] = color;
        if (len == 0) break;
    }
}

static void draw_text(u16 *fb, int x, int y, const char *text, u16 color) {
    const ConsoleFont *font = &consoleGetDefault()->font;
    for (; *text && x <= 400 - 8; text++, x += 8) {   /* (cut at the screen's edge) */
        unsigned c = (unsigned char)*text;
        if (c < font->asciiOffset || c >= font->asciiOffset + font->numChars) c = '?';
        const u8 *glyph = font->gfx + 8 * (c - font->asciiOffset);
        for (int r = 0; r < 8; r++)
            for (int b = 0; b < 8; b++)
                if (glyph[r] & (0x80 >> b)) fb[(x + b) * 240 + (239 - (y + r))] = color;
    }
}

/* DS colour (red in bits 0-4) to RGB565 (red in bits 11-15). */
static inline u16 rgb565(u16 c) {
    u32 r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    return (u16)(r << 11 | g << 6 | (g & 16) << 1 | b);
}

/* A DS picture into a framebuffer, which is stored column by column from the bottom: 16
 * columns at a time, so that each row of the picture is read in one go (one cache line), and
 * two rows at a time: their pixels sit side by side in a column, one 32-bit write for both
 * (aligned: PIC_Y is even). */
_Static_assert(PIC_Y % 2 == 0, "two rows per write need an even PIC_Y");
static void draw_picture(u16 *fb, int x0, const u16 *pic) {
    for (int x = 0; x < 256; x += 16) {
        u16 *col = fb + (x0 + x) * 240 + (239 - PIC_Y);
        const u16 *src = pic + x;
        for (int y = 0; y < 192; y += 2, src += 512)
            for (int i = 0; i < 16; i++)   /* row y at col[-y], row y + 1 just below it */
                *(u32 *)(void *)(col + i * 240 - y - 1) = rgb565(src[i + 256]) | (u32)rgb565(src[i]) << 16;
    }
}

/* Clears the rows y0..y1-1 of a framebuffer of `width` columns. */
static void clear_rows(u16 *fb, int width, int y0, int y1) {
    for (int x = 0; x < width; x++) memset(fb + x * 240 + (240 - y1), 0, (size_t)(y1 - y0) * 2);
}

/* ---------------------------------------------------------------------------------------------
 * The pictures enlarged (New 3DS, when the GPU does not put the screens together): 256x192 to
 * 320x240, x1.25, the height of the screens: the bottom one whole, the top one with a band of 40 columns on each side (the DS's 4:3, not
 * stretched). Every 4 pixels give 5, in both directions: the first and last of the 5 are the
 * pixels themselves, the three others mix two neighbours as a picture first doubled then
 * smoothed would ("sharp bilinear": crisp, without the uneven columns of a plain enlargement).
 * Done on the second core (the system's, which the game leaves free otherwise), following the
 * 2D thread line by line (platform_lines); present() waits for it at the VBlank. Without that
 * thread, where the pictures are drawn (the 2D thread, or present()). */

#define SCALED_W 320
#define TOP_SX 40                 /* the enlarged top picture's first column */
#define LANES 0x07E0F81Fu         /* RGB565 with the green moved up: two weighted sums never overlap */

static const u8 phase_row[5] = {0, 0, 1, 2, 3};      /* of the 4 source pixels, the first one mixed */
static const u8 phase_weight[5] = {32, 3, 16, 29, 32};   /* its weight in 32nds, the next one's the rest */

static inline u32 lanes(u16 ds) {
    u32 c = rgb565(ds);
    return (c | c << 16) & LANES;
}
static inline u32 mix(u32 a, u32 b, u32 wa) { return ((a * wa + b * (32 - wa)) >> 5) & LANES; }
static inline u16 unlanes(u32 x) { return (u16)(x | x >> 16); }

/* The source rows in lanes, the last three converted (each is needed by two output rows). */
typedef struct {
    const u16 *pic;
    int id[3];
    u32 rows[3][256];
} LaneRows;

static const u32 *lane_row(LaneRows *lr, int r) {
    int k = r % 3;
    if (lr->id[k] != r) {
        const u16 *src = lr->pic + r * 256;
        for (int x = 0; x < 256; x++) lr->rows[k][x] = lanes(src[x]);
        lr->id[k] = r;
    }
    return lr->rows[k];
}

/* Output row v (0-239) of the enlarged picture: 320 RGB565 pixels. */
static void scaled_row(LaneRows *lr, int v, u16 *out) {
    u32 mixed[256];
    const u32 *m;
    int a = (v / 5) * 4 + phase_row[v % 5];
    u32 w = phase_weight[v % 5];
    if (w == 32) {
        m = lane_row(lr, a);
    } else {
        const u32 *ra = lane_row(lr, a), *rb = lane_row(lr, a + 1);
        for (int x = 0; x < 256; x++) mixed[x] = mix(ra[x], rb[x], w);
        m = mixed;
    }
    for (int g = 0; g < 64; g++, m += 4, out += 5) {
        out[0] = unlanes(m[0]);
        out[1] = unlanes(mix(m[0], m[1], 3));
        out[2] = unlanes(mix(m[1], m[2], 16));
        out[3] = unlanes(mix(m[2], m[3], 29));
        out[4] = unlanes(m[3]);
    }
}

/* The DS pixel nearest the middle of pixel u of the enlarged picture (0, 1, 2, 2, 3 in each 5). */
static inline int nearest_ds(int u) { return (4 * u + 2) / 5; }

static u64 native_px;   /* pixels of the 3D drawn at the screens' size shown, for the log */

/* Output row v of the screen that shows engine A, when the 3D was drawn at the screens' size
 * (render3d_hires; h: the DS's view in its row v, SCALED_W pixels): that 3D where the DS picture
 * shows the 3D as it is (g_pure3d), the enlarged picture elsewhere. Gives the row to copy: the 3D's
 * own row when the whole line is 3D. */
static const u16 *row_with_3d(LaneRows *lr, int v, const u16 *h, u16 *out) {
    int ry = nearest_ds(v);
    int kind = g_pure3d_line[ry];
    if (kind == 2) {
        native_px += SCALED_W;
        return h;
    }
    scaled_row(lr, v, out);
    if (kind == 1) {
        const u8 *m = &g_pure3d[ry * 256];
        for (int g = 0; g < 64; g++, m += 4, h += 5, out += 5) {
            if (m[0]) out[0] = h[0], native_px++;
            if (m[1]) out[1] = h[1], native_px++;
            if (m[2]) out[2] = h[2], out[3] = h[3], native_px += 2;
            if (m[3]) out[4] = h[4], native_px++;
        }
        out -= SCALED_W;
    }
    return out;
}

/* An RGB565 colour brighter (mode 1) or darker (2) by f/16, as the DS's brightness effects. */
static inline u16 fade565(u16 c, u32 mode, u32 f) {
    u32 r = c >> 11, g = (c >> 5) & 63, b = c & 31;
    if (mode == 1) r += ((31 - r) * f) >> 4, g += ((63 - g) * f) >> 4, b += ((31 - b) * f) >> 4;
    else r -= (r * f) >> 4, g -= (g * f) >> 4, b -= (b * f) >> 4;
    return (u16)(r << 11 | g << 5 | b);
}

/* Row v of the sides of a wide top screen (WIDE_X columns each): the 3D drawn beyond the DS's
 * edges (hrow: its row, WIDE_W pixels), shown as the DS picture shows the 3D at its first and
 * last pixels (g_side3d): as it is, with the same brightness effects, or not at all (black). */
static void side_rows(int v, const u16 *hrow, u16 *left, u16 *right) {
    u32 s = g_side3d[nearest_ds(v)];
    u32 mm = (s >> 16) & 3, mf = (s >> 18) & 31;   /* master brightness */
    for (int k = 0; k < 2; k++) {
        u32 how = (s >> (2 * k)) & 3, fm = how == 2 ? (s >> 8) & 3 : 0, fe = (s >> 10) & 31;
        const u16 *src = hrow + (k ? WIDE_X + SCALED_W : 0);
        u16 *out = k ? right : left;
        if (!how) {
            memset(out, 0, WIDE_X * sizeof *out);
        } else if (!fm && !mm) {
            memcpy(out, src, WIDE_X * sizeof *out);
        } else {
            for (int u = 0; u < WIDE_X; u++) {
                u16 c = src[u];
                if (fm) c = fade565(c, fm, fe);
                if (mm) c = fade565(c, mm, mf);
                out[u] = c;
            }
        }
    }
}

/* A DS picture enlarged into a framebuffer from column x0, two rows at a time (one 32-bit write
 * for both, as in draw_picture). */
static void scale_picture(u16 *fb, int x0, const u16 *pic) {
    LaneRows lr = {.pic = pic, .id = {-1, -1, -1}};
    u16 r0[SCALED_W], r1[SCALED_W];
    for (int v = 0; v < 240; v += 2) {
        scaled_row(&lr, v, r0);
        scaled_row(&lr, v + 1, r1);
        u16 *col = fb + x0 * 240 + 238 - v;
        for (int u = 0; u < SCALED_W; u++, col += 240) *(u32 *)(void *)col = r1[u] | (u32)r0[u] << 16;
    }
}

static void scale_top(u16 *fb, const u16 *pic) {
    memset(fb, 0, TOP_SX * 240 * 2);   /* the bands (and what text was drawn on them) */
    memset(fb + (TOP_SX + SCALED_W) * 240, 0, (400 - TOP_SX - SCALED_W) * 240 * 2);
    scale_picture(fb, TOP_SX, pic);
}

static bool scaled_view;               /* the pictures are shown enlarged (New 3DS) */
static bool pictures_ready;            /* this frame's pictures are in the framebuffers */

/* The scaler, a thread on the second core. It follows the 2D thread line by line: the pictures
 * are ready soon after the last line. The back buffers go from one to the other:
 * IDLE: nobody writes them; WORKING: the scaler does (frame begun by the 2D thread);
 * DONE: they hold the pictures of a frame, not shown yet; SHOWING: present() adds its text and
 * swaps them. */
enum { SC_IDLE, SC_WORKING, SC_DONE, SC_SHOWING };
static Thread scale_thread;
static LightEvent scale_go, scale_more;
static LightLock scale_lock;
static CondVar scale_cv;
static int scale_state;                /* (with scale_lock) */
static int scale_engine;               /* the top engine of the frame being enlarged */
static volatile int lines_done;        /* lines of that frame drawn by the 2D thread */
static bool frame_scaled;              /* (2D thread) this frame goes to the scaler */
static u64 scale_ticks;                /* for the log (debug build) */
static u32 scale_count, scale_late, scale_wide;

static inline s64 ticks_to_ns(u64 t) { return (s64)(t * 1000000 / (u64)(TICKS_PER_SECOND / 1000)); }

/* Waits, scale_lock held, while the state is `busy`, until `until` (ticks): the state then. */
static int scale_wait_locked(int busy, int busy2, u64 until) {
    while (scale_state == busy || scale_state == busy2) {
        u64 now = svcGetSystemTick();
        if (now >= until) break;
        CondVar_WaitTimeout(&scale_cv, &scale_lock, ticks_to_ns(until - now));
    }
    return scale_state;
}

static void scale_set(int state) {
    LightLock_Lock(&scale_lock);
    scale_state = state;
    CondVar_Broadcast(&scale_cv);
    LightLock_Unlock(&scale_lock);
}

/* Until `need` lines are drawn: false if the 2D thread stopped giving any (50 ms). The event may
 * still be set by lines seen already (the frame before's last ones): waking up without a new line
 * means nothing, only the timeout does. */
static bool lines_wait(int need) {
    while (__atomic_load_n(&lines_done, __ATOMIC_ACQUIRE) < need)
        if (LightEvent_WaitTimeout(&scale_more, 50000000) && __atomic_load_n(&lines_done, __ATOMIC_ACQUIRE) < need) return false;
    return true;
}

/* The source rows output row v reads: from src_first(v) to src_end(v), excluded. */
static inline int src_first(int v) { return (v / 5) * 4 + phase_row[v % 5]; }
static inline int src_end(int v) { return src_first(v) + (phase_weight[v % 5] < 32 ? 2 : 1); }

/* Rows v0 to v0+15 (rows[0] to rows[15]) of a picture `width` pixels wide into a framebuffer from
 * `base` (its first column): the screens' framebuffers are column after column, 240 pixels each,
 * bottom row first; 16 rows are one cache line (32 bytes) of each column, written at once. */
static void write_block(u16 *base, int v0, const u16 *const *rows, int width) {
    u32 *d = (u32 *)(void *)(base + 224 - v0);
    for (int u = 0; u < width; u++, d += 120) {
        d[0] = rows[15][u] | (u32)rows[14][u] << 16;
        d[1] = rows[13][u] | (u32)rows[12][u] << 16;
        d[2] = rows[11][u] | (u32)rows[10][u] << 16;
        d[3] = rows[9][u] | (u32)rows[8][u] << 16;
        d[4] = rows[7][u] | (u32)rows[6][u] << 16;
        d[5] = rows[5][u] | (u32)rows[4][u] << 16;
        d[6] = rows[3][u] | (u32)rows[2][u] << 16;
        d[7] = rows[1][u] | (u32)rows[0][u] << 16;
    }
}

/* What each back buffer holds: the DS picture its 320x240 middle was enlarged from (the screens
 * take turns with three buffers each). The rows whose source did not change since are left as they
 * are. */
typedef struct {
    u16 *fb;
    bool valid;
    u16 src[192 * 256];
} Held;
static Held held[2][3];
static volatile bool fb_dirty;   /* present() drew into the back buffers itself */
static u64 blocks_done, blocks_kept;   /* for the log */

static Held *held_for(int s, u16 *fb) {
    Held *h = held[s];
    for (int i = 0; i < 3; i++)
        if (h[i].fb == fb) return &h[i];
    Held *o = !h[0].fb ? &h[0] : !h[1].fb ? &h[1] : &h[2];
    o->fb = fb;
    o->valid = false;
    return o;
}

static void scale_main(void *arg) {
    (void)arg;
    static u16 rowbuf[16][SCALED_W], sl[16][WIDE_X], sr[16][WIDE_X];
    for (;;) {
        LightEvent_Wait(&scale_go);
        LightLock_Lock(&scale_lock);
        bool work = scale_state == SC_WORKING;
        int top = scale_engine;
        LightLock_Unlock(&scale_lock);
        if (!work) continue;
        u64 t0 = svcGetSystemTick(), waited = 0;
        u16 *fb[2] = {screen_back(0),
                      screen_back(1)};
        Held *hd[2] = {held_for(0, fb[0]), held_for(1, fb[1])};
        if (fb_dirty) {
            fb_dirty = false;
            for (int i = 0; i < 6; i++) held[i / 3][i % 3].valid = false;
        }
        LaneRows lr[2] = {{.pic = g_screen[top], .id = {-1, -1, -1}}, {.pic = g_screen[top ^ 1], .id = {-1, -1, -1}}};
        const int s3d = top == 0 ? 0 : 1;   /* the screen engine A (the 3D) is on */
        const u16 *hr = NULL;
        int hw = HIRES_W;
        bool whole = true, wide = false;
        for (int v0 = 0; v0 < 240 && whole; v0 += 16) {
            int need = src_end(v0 + 15);   /* the source rows of output rows v0 to v0+15 */
            if (lines_done < need) {
                u64 w0 = svcGetSystemTick();
                whole = lines_wait(need);
                waited += svcGetSystemTick() - w0;
                if (!whole) break;
            }
            if (v0 == 0) {   /* (line 0 drawn: the frame's 3D picture is chosen) */
                hr = render3d_hires(&hw);
                wide = hr && hw == WIDE_W && s3d == 0;   /* the whole top screen */
                scale_wide += wide;
                if (!wide) {   /* the bands of the top screen */
                    memset(fb[0], 0, TOP_SX * 240 * 2);
                    memset(fb[0] + (TOP_SX + SCALED_W) * 240, 0, (400 - TOP_SX - SCALED_W) * 240 * 2);
                }
            }
            if (wide) {   /* the sides */
                const u16 *lp[16], *rp[16];
                for (int k = 0; k < 16; k++) {
                    side_rows(v0 + k, hr + (v0 + k) * WIDE_W, sl[k], sr[k]);
                    lp[k] = sl[k];
                    rp[k] = sr[k];
                }
                write_block(fb[0], v0, lp, WIDE_X);
                write_block(fb[0] + (WIDE_X + SCALED_W) * 240, v0, rp, WIDE_X);
            }
            for (int s = 0; s < 2; s++) {
                const bool with_3d = s == s3d && hr;
                const int a = src_first(v0), e = need;
                const u16 *src = lr[s].pic + a * 256;
                const size_t bytes = (size_t)(e - a) * 256 * sizeof(u16);
                blocks_done++;
                /* (present() writes its text over the top rows and the bottom ones of the top screen) */
                if (!with_3d && !(s == 0 && (v0 < 32 || v0 >= 208)) && hd[s]->valid &&
                    !memcmp(hd[s]->src + a * 256, src, bytes)) {
                    blocks_kept++;
                    continue;
                }
                const u16 *rows[16];
                const int dx = (hw - SCALED_W) / 2;   /* (the DS's view in a wide picture) */
                for (int k = 0; k < 16; k++) {
                    int v = v0 + k;
                    if (with_3d) {
                        rows[k] = row_with_3d(&lr[s], v, hr + v * hw + dx, rowbuf[k]);
                    } else {
                        scaled_row(&lr[s], v, rowbuf[k]);
                        rows[k] = rowbuf[k];
                    }
                }
                write_block(fb[s] + (s ? 0 : TOP_SX) * 240, v0, rows, SCALED_W);
                if (!with_3d) memcpy(hd[s]->src + a * 256, src, bytes);
            }
        }
        /* what the buffers hold: the picture enlarged, unless it was cut short or took the 3D drawn at their size */
        for (int s = 0; s < 2; s++) hd[s]->valid = whole && !(s == s3d && hr);
        scale_ticks += svcGetSystemTick() - t0 - waited;
        scale_count++;
        scale_set(whole ? SC_DONE : SC_IDLE);
    }
}

static char scale_status[200] = "pas une New 3DS : images à la taille de la DS";   /* for the log (debug build) */

/* The screens put together by the GPU (g_direct3d): this file is there while a start tries it, until
 * the game has run for a few seconds. Found at a start, the one before stopped short: this one reads
 * the pictures back instead (and the next one tries again). */
static char direct_mark[sizeof data_dir + 16];
static bool direct_trying;

static void direct_proved(void) {
    if (direct_trying) remove(direct_mark);
    direct_trying = false;
}

#ifdef DQIX_DEBUG
/* citro3d and libctru stop the program with svcBreak when they are misused, and the console then
 * waits for someone to switch it off. The debug build notes where that was (arret.txt, put in the
 * log by the next start) and starts again. */
static void stop_path(char *out, size_t size) { snprintf(out, size, "%s/arret.txt", data_dir); }

static void restart_now(void) {
    aptSetChainloaderToSelf();
    aptExit();
    svcExitProcess();
}

/* A forbidden memory access: libctru runs this on the thread that did it, when it asked for it. */
static void on_exception(ERRF_ExceptionInfo *info, CpuRegisters *regs) {
    char path[sizeof data_dir + 16], state[300];
    stop_path(path, sizeof path);
    FILE *f = fopen(path, "w");
    if (f) {
        pica3d_state(state, sizeof state);
        fprintf(f, "exception %d, coeur %d, pc %08lX, lr %08lX, adresse %08lX, trame %llu, %s", (int)info->type,
                (int)svcGetProcessorID(), (unsigned long)regs->pc, (unsigned long)regs->lr, (unsigned long)info->far,
                (unsigned long long)g_frame, state);
        fclose(f);
    }
    restart_now();
}

void platform_note_exceptions(void) {
    threadOnException(on_exception, RUN_HANDLER_ON_FAULTING_STACK, WRITE_DATA_TO_FAULTING_STACK);
}

void __wrap_svcBreak(UserBreakType reason) {
    static bool once;
    if (__atomic_exchange_n(&once, true, __ATOMIC_SEQ_CST))
        for (;;) svcSleepThread(1000000000);
    char path[sizeof data_dir + 16], state[300];
    stop_path(path, sizeof path);
    FILE *f = fopen(path, "w");
    if (f) {
        pica3d_state(state, sizeof state);
        fprintf(f, "appel %08lX, coeur %d, raison %d, trame %llu, %s, pile", (unsigned long)(uintptr_t)__builtin_return_address(0),
                (int)svcGetProcessorID(), (int)reason, (unsigned long long)g_frame, state);
        const u32 *sp = (const u32 *)__builtin_frame_address(0);
        for (int i = 0, n = 0; i < 200 && n < 24 && (((uintptr_t)(sp + i)) & 0xFFF || !i); i++)   /* (the stack's page: what follows may not exist) */
            if (sp[i] >= 0x00100000 && sp[i] < 0x02000000) n++, fprintf(f, " %08lX", (unsigned long)sp[i]);
        fclose(f);
    }
    restart_now();
}

static void stop_report(void) {
    char path[sizeof data_dir + 16], text[900];
    stop_path(path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return;
    size_t n = fread(text, 1, sizeof text - 1, f);
    text[n] = 0;
    fclose(f);
    remove(path);
    LOGW("console", "la fois d'avant, arrêt brutal : %s", text);
}
#endif

/* The share of the second core's time the console gives the application, in % (0: none). */
static u32 second_core(Result *rc) {
    u32 limit = 0;
    *rc = APT_GetAppCpuTimeLimit(&limit);
    if (R_SUCCEEDED(*rc) && limit >= 40) return limit;
    static const u8 tries[] = {40, 35, 30, 25, 20, 15, 10};
    for (unsigned i = 0; i < sizeof tries; i++)
        if (R_SUCCEEDED(*rc = APT_SetAppCpuTimeLimit(tries[i]))) return tries[i];
    return limit;
}

static void scale_start(void) {
    scaled_view = true;   /* (without the thread, the pictures are enlarged where they were drawn) */
    LightLock_Init(&scale_lock);
    CondVar_Init(&scale_cv);
    snprintf(direct_mark, sizeof direct_mark, "%s/ecrans.essai", data_dir);
    FILE *f = NULL;
    if (file_exists(direct_mark)) {
        LOGW("écran", "le démarrage d'avant s'est arrêté trop tôt : écrans composés sans la puce graphique cette fois");
        remove(direct_mark);
    } else {
        f = fopen(direct_mark, "w");
    }
    direct_trying = f != NULL;
    if (f) fclose(f);
    if (direct_trying && pica3d_direct_init()) {
        snprintf(scale_status, sizeof scale_status, "composés par la puce graphique, 3D à la taille des écrans");
        return;
    }
    direct_proved();   /* (not used: nothing to watch) */
    /* the second core: the console gives the application a share of its time, at most what the
     * application's header allows (one thread there, no more) */
    Result rc;
    u32 limit = second_core(&rc);
    if (!limit) {
        snprintf(scale_status, sizeof scale_status, "le deuxième cœur n'est pas accordé (code %08lX) : images agrandies par "
                 "le fil de la 2D, 3D en 256x192", (unsigned long)rc);
        return;
    }
    LightEvent_Init(&scale_go, RESET_ONESHOT);
    LightEvent_Init(&scale_more, RESET_ONESHOT);
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    scale_thread = threadCreate(scale_main, NULL, 0x4000, prio - 1, 1, true);
    g_hires3d = scale_thread != NULL;   /* the 3D drawn at the screens' size (render3d.c), shown by the thread */
    if (scale_thread)
        snprintf(scale_status, sizeof scale_status, "images agrandies par un fil sur le deuxième cœur (%lu %% de son temps), "
                 "3D à la taille des écrans", (unsigned long)limit);
    else
        snprintf(scale_status, sizeof scale_status, "pas de fil sur le deuxième cœur (%lu %% de son temps accordés) : images "
                 "agrandies par le fil de la 2D, 3D en 256x192", (unsigned long)limit);
}

static int second_scene = -1;       /* the picture to show after a halfway one */
static bool second_under, second_wide;
static volatile u32 shown_at;       /* the refresh count when the last pictures were handed over */
static unsigned long unseen;        /* pictures replaced before the screens showed them */
static void draw_notes(u16 *top_fb);
static void show_pictures(u16 *top_fb, u16 *bot_fb, bool new_3d, unsigned screens);
static void show_composed(u64 at, u16 *top_fb, u16 *bot_fb, bool new_3d, unsigned screens);
static u32 notes_key(void);
static volatile bool screens_kept;   /* the screens show what the GPU last put together */
static u64 screens_asked, screens_drawn;   /* for the log */
static bool showing_second;       /* these are the second pictures of a frame */
#ifdef DQIX_DEBUG
/* How far the world moves at each refresh: the steps between the moments of the 3D pictures shown, in
 * half frames (the last one: 9 or more, or back). Even: the same step each time (2 at x1, 4 at x2). */
#define STEP_BUCKETS 10
static u32 world_steps[STEP_BUCKETS];

static void world_step(u64 at, u32 refreshes) {
    static u64 last_at;
    const u64 step = at - last_at;
    last_at = at;
    if (!refreshes || refreshes > 30) return;
    world_steps[0] += refreshes - 1;
    world_steps[step < STEP_BUCKETS ? step : STEP_BUCKETS - 1]++;
}
#endif

/* From the 2D thread (gpu2d.c), before the first line of a frame for the screens: the frame
 * before was shown (or replaced: it was late). */
void platform_pictures_begin(int top_engine) {
    frame_scaled = false;
    if (!(scale_thread || g_direct3d) || show_log || !video_on || full_clears > 0) return;
    LightLock_Lock(&scale_lock);
    /* until the scaler has read the lines of the frame before (it reads them as they are drawn);
     * a frame enlarged and not shown yet stays for the next VBlank: this one is then not enlarged
     * (taken over, the frames finished late were never shown) */
    int state = scale_wait_locked(SC_WORKING, SC_WORKING, svcGetSystemTick() + (u64)(TICKS_PER_SECOND / 20));
    if (state == SC_IDLE) {
        scale_state = SC_WORKING;
        scale_engine = top_engine;
        __atomic_store_n(&lines_done, 0, __ATOMIC_RELEASE);
        frame_scaled = true;
    }
    LightLock_Unlock(&scale_lock);
    if (frame_scaled && scale_thread) LightEvent_Signal(&scale_go);
}

/* Which screens the next pictures change: the one of engine B when that engine drew something, the one
 * of engine A when it did or when it shows another 3D picture, the top one also when its text changed. */
static unsigned screens_changed(int scene, int top_engine, bool new_3d) {
    static int last_scene = -2, last_top = -1;
    static bool last_sees;
    static u32 last_notes;
    const u32 notes = notes_key();
    const bool sees = scene >= 0 && g_overlay.sees_3d;
    unsigned out = 0;
    if (!screens_kept || top_engine != last_top) out = 3;
    if (g_overlay.other_changed) out |= top_engine == 0 ? 2 : 1;
    if (!g_overlay.again || sees != last_sees || (sees && (new_3d || scene != last_scene))) out |= top_engine == 0 ? 1 : 2;
    if (notes != last_notes) out |= 1;
    last_scene = scene;
    last_top = top_engine;
    last_sees = sees;
    last_notes = notes;
    screens_kept = true;
    screens_asked += 2;
    screens_drawn += (out & 1) + (out >> 1);
    return out;
}

/* The GPU puts the screens together (g_direct3d, pica3d.c), into the back buffers. */
static void compose_screens(int top_engine) {
    /* engine B's picture, for the GPU: only when it changed */
    static bool pending = true;
    const u16 *b = g_screen[1];
    if (g_overlay.other_first < g_overlay.other_end) {
        const u32 *src = (const u32 *)(const void *)b;   /* (two pixels at a time) */
        u32 *dst = (u32 *)(void *)g_overlay.other;
        for (int i = g_overlay.other_first * 128; i < g_overlay.other_end * 128; i++) {
            u32 c = src[i], g = (c >> 5) & 0x001F001F;
            dst[i] = (c & 0x001F001F) << 11 | g << 6 | ((g >> 4) & 0x00010001) << 5 | ((c >> 10) & 0x001F001F);
        }
        pending = true;
        g_overlay.other_first = 192;
        g_overlay.other_end = 0;
    }
    if (!frame_scaled) return;
    g_overlay.other_changed = pending;
    pending = false;
    g_overlay.over_first &= ~3;   /* (whole groups of 4 lines: 5 on the screen) */
    g_overlay.over_end = (g_overlay.over_end + 3) & ~3;
    u16 *top_fb = screen_back(0);
    u16 *bot_fb = screen_back(1);
    bool see_under, wide;
    int scene = render3d_scene(&see_under, &wide), mid = render3d_mid_scene();
    /* the picture halfway from the frame before goes on first, this frame's at the next VBlank
     * (platform_pictures_second) */
    second_scene = -1;
    if (mid >= 0 && scene >= 0) {
        second_scene = scene;
        second_under = see_under;
        second_wide = wide;
        scene = mid;
    }
    g_overlay.again = !g_overlay.over_new;
    g_overlay.over_new = false;
    const unsigned screens = screens_changed(scene, top_engine, gpu2d_drawing_new_3d());
    const u64 at = scene >= 0 ? render3d_scene_moment(scene) : 0;   /* (before the scene is drawn over) */
    if (screens) pica3d_compose(scene, see_under, wide, top_engine, screens, top_fb, bot_fb);
    show_composed(at, top_fb, bot_fb, gpu2d_drawing_new_3d(), screens);
}

/* Pictures put together by the GPU go to the screens from here, not from the game's thread: that one
 * reaches its own VBlank within a millisecond of the refresh, now before it, now after. Never before
 * the pictures handed over last were seen (they would replace them): right after that refresh.
 * Without a halfway picture (a menu, a cut), a game that draws its 3D every other frame gets one
 * picture every two refreshes: ready now before a refresh, now after it, they would last one to three.
 * (Not faster than x1, where it draws more than that.) `at`: the moment of the 3D picture (0: none). */
static void show_composed(u64 at, u16 *top_fb, u16 *bot_fb, bool new_3d, unsigned screens) {
    static bool single;             /* the pictures before were alone too */
    static u64 list_frame;
    const u64 frame = render3d_last_list_frame();
    const bool alone = new_3d && second_scene < 0 && !showing_second, slow = !fast_forward() && frame - list_frame == 2;
    const u32 apart = alone && single && slow ? 2 : 1;
    single = alone;
    list_frame = frame;
    if (screens & 1) draw_notes(top_fb);
    static u64 seen_at;             /* when the last refresh waited for was seen */
    const u64 until = svcGetSystemTick() + (u64)(TICKS_PER_SECOND / 25);
    bool first = true;
    while (pica3d_refreshes() - shown_at < apart && svcGetSystemTick() < until) {
        const u64 next = seen_at + (u64)FRAME_TICKS, now = svcGetSystemTick(), early = (u64)(TICKS_PER_SECOND / 1500);
        /* asleep until just before the refresh, then a look every 0.3 ms */
        if (first && next > now + early && next < now + (u64)FRAME_TICKS) svcSleepThread(ticks_to_ns(next - now - early));
        else svcSleepThread(300000);
        first = false;
    }
#ifdef DQIX_DEBUG
    if (at) world_step(at, pica3d_refreshes() - shown_at);
#endif
    shown_at = pica3d_refreshes();
    seen_at = svcGetSystemTick();
    show_pictures(top_fb, bot_fb, new_3d, screens);
    scale_set(SC_IDLE);
}

void platform_pictures_second(int top_engine) {
    if (!g_direct3d || second_scene < 0) return;
    int scene = second_scene;
    second_scene = -1;
    LightLock_Lock(&scale_lock);   /* until the first one is on its way to the screens */
    u64 until = svcGetSystemTick() + (u64)(TICKS_PER_SECOND / 25);
    while (scale_state != SC_IDLE && svcGetSystemTick() < until) {
        LightLock_Unlock(&scale_lock);
        svcSleepThread(200000);
        LightLock_Lock(&scale_lock);
    }
    bool go = scale_state == SC_IDLE && !show_log && video_on && full_clears == 0;
    if (go) scale_state = SC_WORKING;
    LightLock_Unlock(&scale_lock);
    if (!go) return;
    g_overlay.again = true;
    g_overlay.other_changed = false;
    u16 *top_fb = screen_back(0), *bot_fb = screen_back(1);
    const unsigned screens = screens_changed(scene, top_engine, true);
    const u64 at = render3d_scene_moment(scene);
    if (screens) pica3d_compose(scene, second_under, second_wide, top_engine, screens, top_fb, bot_fb);
    showing_second = true;
    show_composed(at, top_fb, bot_fb, true, screens);
    showing_second = false;
}

/* ... as its lines are drawn: `done` of them. */
void platform_lines(int done) {
    if (!frame_scaled || !scale_thread) return;
    __atomic_store_n(&lines_done, done, __ATOMIC_RELEASE);
    LightEvent_Signal(&scale_more);
}

/* ... once it has drawn the frame. The game's thread is then waiting at the VBlank, and changes
 * none of this before present(). */
void platform_pictures(int top_engine) {
    if (g_direct3d) {
        compose_screens(top_engine);
        return;
    }
    if (scale_thread) {
        platform_lines(192);
        return;
    }
    if (show_log || !video_on || full_clears > 0) return;
    u16 *top_fb = screen_back(0);
    u16 *bot_fb = screen_back(1);
    if (scaled_view) {
        scale_top(top_fb, g_screen[top_engine]);
        scale_picture(bot_fb, 0, g_screen[top_engine ^ 1]);
    } else {
        draw_picture(top_fb, TOP_X, g_screen[top_engine]);
        draw_picture(bot_fb, BOTTOM_X, g_screen[top_engine ^ 1]);
    }
    pictures_ready = true;
}

/* Smoothness: the time between two pictures put on the screens (present()), in 0.25 ms steps,
 * for the "1 % low" (the slowest 1 % of the pictures shown): the average hides the jolts. */
#define SM_BUCKETS 1024   /* up to 256 ms; the last one holds the longer ones */
typedef struct {
    u32 n[SM_BUCKETS];
    u32 count, hitches;   /* hitches: more than 50 ms */
    u64 sum, worst;
} Smooth;
static Smooth sm_window, sm_session;
/* The same for the 3D pictures: the time between two pictures that bring a new 3D picture to the
 * screen. In a 3D scene, the world moves at this rate, whatever the 2D does. */
static Smooth sm3d_window, sm3d_session;
static u64 last_present, last_present_3d;

static void smooth_add(Smooth *s, u64 ticks) {
    u64 b = ticks * 4000 / (u64)TICKS_PER_SECOND;
    s->n[b < SM_BUCKETS ? b : SM_BUCKETS - 1]++;
    s->count++;
    s->sum += ticks;
    if (ticks > s->worst) s->worst = ticks;
    if (ticks > (u64)(TICKS_PER_SECOND / 20)) s->hitches++;
}

static double ticks_ms(u64 t) { return (double)t * 1000.0 / TICKS_PER_SECOND; }

/* The average length (ms) of the slowest 1 % of the intervals. */
static double smooth_low(const Smooth *s) {
    u32 want = (s->count + 99) / 100, got = 0;
    double total = 0;
    for (int b = SM_BUCKETS - 1; b >= 0 && got < want; b--) {
        u32 take = s->n[b] < want - got ? s->n[b] : want - got;
        double ms = b == SM_BUCKETS - 1 ? ticks_ms(s->worst) : (b + 0.5) * 0.25;
        total += take * ms;
        got += take;
    }
    return got ? total / got : 0;
}

static void smooth_text(const Smooth *s, char *out, size_t size) {
    if (!s->count) {
        snprintf(out, size, "aucune image affichée");
        return;
    }
    double mean = ticks_ms(s->sum) / s->count, low = smooth_low(s);
    snprintf(out, size, "%.1f ms entre deux images affichées (%.1f img/s), 1 %% les plus lentes %.1f ms (%.1f img/s), "
             "pire %.1f ms, %lu à-coups de plus de 50 ms sur %lu images",
             mean, mean > 0 ? 1000.0 / mean : 0, low, low > 0 ? 1000.0 / low : 0, ticks_ms(s->worst),
             (unsigned long)s->hitches, (unsigned long)s->count);
}

long long platform_frame_slack_ns(void) {
    /* faster than the DS, a frame that does not end at a VBlank goes on at once */
    if (!frame_waits) return 0;
    /* the frame ends at deadline + FRAME_TICKS (platform_vblank); keep 1.5 ms for the screens */
    double end = (double)deadline + FRAME_TICKS - TICKS_PER_SECOND * 0.0015;
    double left = end - (double)svcGetSystemTick();
    return left > 0 ? (long long)(left * 1e9 / TICKS_PER_SECOND) : 0;
}

void platform_smoothness(char *out, size_t size) {
    char a[200], b[200];
    smooth_text(&sm_session, a, sizeof a);
    smooth_text(&sm3d_session, b, sizeof b);
    snprintf(out, size, "%s ; images 3D nouvelles à l'écran : %s", a, b);
}

#ifdef DQIX_DEBUG
/* A DS frame that took long (over 80 ms of the console's time) is logged with what took the
 * time during it; at most one a second. */
static u64 jolt_last, jolt_prev[HT_COUNT], jolt_present, jolt_present_prev, jolt_logged;
static u32 jolt_misses_prev, jolt_switches_prev, jolt_slow_prev;

static void jolt_check(u64 now) {
    u64 frame = jolt_last ? now - jolt_last : 0;
    jolt_last = now;
    u64 d[HT_COUNT];
    for (int i = 0; i < HT_COUNT; i++) {
        d[i] = g_total_ticks[i] - jolt_prev[i];
        jolt_prev[i] = g_total_ticks[i];
    }
    u64 present_d = jolt_present - jolt_present_prev;
    jolt_present_prev = jolt_present;
    u32 misses = g_cart_misses - jolt_misses_prev;
    jolt_misses_prev = g_cart_misses;
    u32 switches = g_thread_switches - jolt_switches_prev, slow = g_slow_accesses - jolt_slow_prev;
    jolt_switches_prev = g_thread_switches;
    jolt_slow_prev = g_slow_accesses;
    u32 seq = g_frame_seq;
    g_frame_seq = seq + 1;   /* the sampler's next samples go to the next frame */
    if (frame < (u64)(TICKS_PER_SECOND / 12.5) || frame > (u64)(2 * TICKS_PER_SECOND) || !video_on || show_log) return;
    if (jolt_logged && g_frame < jolt_logged + 60) return;
    jolt_logged = g_frame;
    char top[400];
    sampler_frame_top(seq, top, sizeof top);
    u64 known = d[HT_CART] + d[HT_WAIT_2D] + d[HT_INTERP] + present_d;
    LOGI("à-coup", "image %llu : %.0f ms (ROM lue sur la carte %.0f ms, %lu morceaux ; attente de la 2D %.0f ms ; "
         "interpréteur %.0f ms ; affichage %.0f ms ; reste, le jeu et sa 3D : %.0f ms ; %lu changements de thread, "
         "%lu accès aux registres)%s%s",
         (unsigned long long)g_frame, ticks_ms(frame), ticks_ms(d[HT_CART]), (unsigned long)misses,
         ticks_ms(d[HT_WAIT_2D]), ticks_ms(d[HT_INTERP]), ticks_ms(present_d), ticks_ms(frame > known ? frame - known : 0),
         (unsigned long)switches, (unsigned long)slow, top[0] ? " ; échantillons : " : "", top);
}
#endif

/* Puts the pictures on the screens, with the text: false if there was nothing new to show (the
 * scaler late: present_owed, it is done at the next VBlank). */
static bool present_owed;
#ifdef DQIX_DEBUG
volatile int g_burst;
static bool grab_screens;
#endif
static bool pending_new_3d;   /* the pictures to show bring a new 3D picture */
/* The text over the top screen's picture. */
static void draw_notes(u16 *top_fb) {
    if (g_speed > 1) draw_text(top_fb, 400 - 8 * (int)strlen(speed_names[g_speed - 1]), 0, speed_names[g_speed - 1], YELLOW);
#ifdef DQIX_DEBUG
    draw_text(top_fb, 0, 0, title_line, GREY);
    draw_text(top_fb, 0, 8, status_text, WHITE);
    draw_text(top_fb, 0, 16, g_prof_summary, GREY);
#endif
    for (int i = 0; i < 3; i++)
        if (error_text[i][0]) draw_text(top_fb, 0, 216 + 8 * i, error_text[i], i == 0 && error_red ? RED : WHITE);
    if (!error_text[0][0] && notice_text[0] && g_frame < notice_frame) draw_text(top_fb, 0, 224, notice_text, YELLOW);
#ifdef DQIX_DEBUG
    if (!error_text[0][0]) {   /* the link with the PC (net_3ds.c) */
        int color;
        const char *net = net_status(&color);
        draw_text(top_fb, 0, 232, net, color == 1 ? GREEN : color == 2 ? RED : GREY);
    }
#endif
}

/* Changes with the text over the top screen's picture. */
static u32 notes_key(void) {
    u32 h = 0x811C9DC5u;
    const bool notice = !error_text[0][0] && notice_text[0] && g_frame < notice_frame;
    const char *texts[] = {g_speed > 1 ? speed_names[g_speed - 1] : "", error_text[0], error_text[1], error_text[2], notice ? notice_text : "",
#ifdef DQIX_DEBUG
                           status_text, g_prof_summary, net_status(&(int){0}),
#endif
    };
    for (unsigned i = 0; i < sizeof texts / sizeof texts[0]; i++)
        for (const char *t = texts[i];; t++) {
            h = (h ^ (u8)*t) * 16777619u;
            if (!*t) break;
        }
    return h;
}

/* The buffers just filled go to the screens (those of `screens`); `new_3d`: they bring a new 3D picture. */
static void show_pictures(u16 *top_fb, u16 *bot_fb, bool new_3d, unsigned screens) {
#ifdef DQIX_DEBUG
    if (!(screens & 1)) top_fb = screen_buf[0][buf_next[0]];   /* (what is seen, for the captures) */
    if (!(screens & 2)) bot_fb = screen_buf[1][buf_next[1]];
#endif
    (void)top_fb;
    (void)bot_fb;
#ifdef DQIX_DEBUG
    {   /* consecutive pictures of the bottom screen, kept in memory, sent once the last is there */
        static u8 *kept;
        static int want, have;
        static u32 at[16];
        const size_t bs = 320 * 240 * 2;
        if (g_burst && !want && (kept = malloc((size_t)g_burst * bs))) want = g_burst;
        g_burst = 0;
        if (want) {
            at[have] = (u32)g_frame;
            memcpy(kept + (size_t)have * bs, bot_fb, bs);
            if (++have == want) {
                for (int i = 0; i < want; i++) {
                    char name[48];
                    snprintf(name, sizeof name, "rafale_%06lu_%02d.raw", (unsigned long)at[i], i);
                    live_whole(name, kept + (size_t)i * bs, bs);
                }
                free(kept);
                want = have = 0;
            }
        }
    }
#endif
#ifdef DQIX_DEBUG
    if (grab_screens) {   /* the screens as they are shown, for a capture (RGB565, column by column) */
        grab_screens = false;
        const size_t ts = 400 * 240 * 2, bs = 320 * 240 * 2;
        u8 *copy = malloc(ts + bs);
        if (copy) {
            memcpy(copy, top_fb, ts);
            memcpy(copy + ts, bot_fb, bs);
            char name[40];
            snprintf(name, sizeof name, "ecran_%06llu.raw", (unsigned long long)g_frame);
            live_whole(name, copy, ts + bs);
            free(copy);
        }
    }
#endif
    screens_swap(screens);
    u64 t = svcGetSystemTick();
    if (g_direct3d) {
        /* by the refresh that shows them: a picture replaced before its refresh was never seen */
        static u32 last;
        static u64 refreshes;
        u32 at = pica3d_refreshes();
        if (at == last) {
            unseen++;
            return;
        }
        refreshes += at - last;
        last = at;
        t = (u64)((double)refreshes * FRAME_TICKS);
    }
    /* (a pause longer than 2 s: the HOME menu or the end screen, not the game) */
    if (last_present && video_on && !show_log && t - last_present < (u64)(2 * TICKS_PER_SECOND)) {
        smooth_add(&sm_window, t - last_present);
        smooth_add(&sm_session, t - last_present);
    }
    last_present = t;
    if (new_3d) {
        if (last_present_3d && video_on && !show_log && t - last_present_3d < (u64)(2 * TICKS_PER_SECOND)) {
            smooth_add(&sm3d_window, t - last_present_3d);
            smooth_add(&sm3d_session, t - last_present_3d);
        }
        last_present_3d = t;
    }
    stat_shown++;
    if (new_3d) stat_shown_3d++;
}

static bool present(void) {
    bool full = full_clears > 0 || show_log || !video_on;
    bool ready;
    if (g_direct3d && !full) {   /* (show_composed) */
        if (g_frame >= 600) direct_proved();
        present_owed = false;
        return false;
    }
    if (scale_thread || g_direct3d) {
        /* the scaler: until the time the screens need (platform_frame_slack_ns), 1 ms at least */
        LightLock_Lock(&scale_lock);
        u64 until = svcGetSystemTick() + (u64)(TICKS_PER_SECOND / 1000)
                    + (u64)(platform_frame_slack_ns() * (long long)(TICKS_PER_SECOND / 1000) / 1000000);
        int state = scale_wait_locked(SC_WORKING, SC_WORKING, until);
        if (state == SC_WORKING) {
            LightLock_Unlock(&scale_lock);
            if (!present_owed) scale_late++;
            present_owed = true;
            return false;
        }
        present_owed = false;
        ready = state == SC_DONE && !full;
        /* nothing new, the screens keep the last pictures (the back buffers hold older ones) */
        if (!full && !ready && gpu2d_async()) {
            LightLock_Unlock(&scale_lock);
            return false;
        }
        scale_state = SC_SHOWING;
        LightLock_Unlock(&scale_lock);
    } else {
        ready = pictures_ready && !full;   /* drawn by the 2D thread */
        pictures_ready = false;
    }
    u16 *top_fb = screen_back(0);
    u16 *bot_fb = screen_back(1);
    int top = gpu2d_top_engine();
    /* the pictures cover their area; only the text bands change otherwise */
    if (full || !ready) fb_dirty = true;   /* (the scaler's buffers no longer hold what it put there) */
    if (full) {
        memset(top_fb, 0, 400 * 240 * 2);
        memset(bot_fb, 0, 320 * 240 * 2);
        if (full_clears > 0) full_clears--;
    } else if (!scaled_view) {
        clear_rows(top_fb, 400, 0, PIC_Y);
        clear_rows(top_fb, 400, PIC_Y + 192, 240);
    }
    if (video_on && !ready) {
        if (scaled_view) scale_top(top_fb, g_screen[top]);
        else draw_picture(top_fb, TOP_X, g_screen[top]);
    }
    draw_notes(top_fb);
#ifdef DQIX_DEBUG
    const bool log_shown = show_log || !video_on;
#else
    const bool log_shown = show_log;   /* (the error screen) */
#endif
    if (log_shown) {
        for (int i = 0; i < log_count; i++) {
            int row = (log_head + i) % LOG_ROWS;
            draw_text(bot_fb, 0, 8 * i, log_rows[row], log_color[row]);
        }
    } else if (video_on) {
        if (!ready) {
            if (scaled_view) scale_picture(bot_fb, 0, g_screen[top ^ 1]);
            else draw_picture(bot_fb, BOTTOM_X, g_screen[top ^ 1]);
        }
#ifdef DQIX_DEBUG
        if (!scaled_view) {
            draw_text(bot_fb, 4, 224, "Toucher hors de l'image : journal", GREY);
            draw_text(bot_fb, 4, 232, "A droite de l'image : capture", GREY);
        }
#endif
    }
#ifdef DQIX_DEBUG
#endif
    shown_at = pica3d_refreshes();
    screens_kept = false;
    show_pictures(top_fb, bot_fb, pending_new_3d, 3);
    pending_new_3d = false;
    if (scale_thread || g_direct3d) scale_set(SC_IDLE);
    return true;
}

static void refresh_screens(void) {
    present();
    gspWaitForVBlank();
}

/* Last screen, after the quit buttons or an error: the reports can go to the PC over Wi-Fi
 * (net_3ds.c) before leaving. The normal build has it only after an error, with the error. */
static void end_screen(bool error) {
    show_log = true;
    full_clears = 3;
    error_red = error;
#ifndef DQIX_DEBUG
    snprintf(error_text[0], sizeof error_text[0], "Erreur : le jeu s'est arrete.");
    snprintf(error_text[1], sizeof error_text[1], "Detail sur l'ecran du bas.");
    snprintf(error_text[2], sizeof error_text[2], "START : quitter");
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START) break;
        refresh_screens();
    }
#else
    snprintf(error_text[0], sizeof error_text[0], error ? "Erreur : le jeu s'est arrete." : "Partie terminee.");
    snprintf(error_text[1], sizeof error_text[1], error ? "Detail en bas, et dans %s/" : "", diag_dir + 5);
    snprintf(error_text[2], sizeof error_text[2], "A : envoyer les rapports au PC   START : quitter");
    log_flush();
    while (aptMainLoop()) {
        live_frame();   /* the live copy gets the final report */
        if (pilot_take_action() == PILOT_RESTART) {
            aptSetChainloaderToSelf();
            live_flush(60);
            break;
        }
        hidScanInput();
        u32 down = hidKeysDown();
        if (down & KEY_START) {
            live_flush(300);
            break;
        }
        if (down & KEY_A) {
            snprintf(error_text[2], sizeof error_text[2], "Envoi des rapports... (B : annuler)");
            full_clears = 3;
            refresh_screens();
            bool ok = reports_send(diag_dir, diag_session_name(), refresh_screens);
            snprintf(error_text[2], sizeof error_text[2], ok ? "Rapports envoyes.   START : quitter"
                                                             : "Pas envoyes.  A : reessayer   START : quitter");
            full_clears = 3;
        }
        refresh_screens();
    }
#endif
}

void platform_exit(int code) {
    audio_stop();
    arm7_save_now();
    if (!code) direct_proved();
    diag_close(code ? "arrêt sur erreur" : "fin normale");
#ifdef DQIX_DEBUG
    if (!closing) end_screen(code != 0);
    else live_flush(60);   /* the end of the live copy, if the PC is there */
    net_exit();
#else
    if (!closing && code) end_screen(true);
#endif
    if (scale_thread) {   /* (it writes to the framebuffers) */
        LightLock_Lock(&scale_lock);
        scale_wait_locked(SC_WORKING, SC_WORKING, svcGetSystemTick() + (u64)(TICKS_PER_SECOND / 20));
        LightLock_Unlock(&scale_lock);
    }
    romfsExit();
    gfxExit();
    exit(code);
}

#ifdef DQIX_DEBUG
/* Every 300 frames, what they cost (log lines "mesure", read by the PC's tools): the game core's work per
 * frame, without its waits; the samples by phase; the third core's; the GPU's; the battery. */
#define MS_BUCKETS 400   /* 0.25 ms each */
static void measure_frame(u64 spent) {
    static u32 n[MS_BUCKETS], frames;
    static u64 sum, worst, wait_2d, waited, asked, drawn;
    static signed char mcu = -1;
    const u64 w = g_total_ticks[HT_WAIT_2D] - wait_2d;
    wait_2d += w;
    waited += w;
    spent = spent > w ? spent - w : 0;
    const u64 b = spent * 4000 / (u64)TICKS_PER_SECOND;
    n[b < MS_BUCKETS ? b : MS_BUCKETS - 1]++;
    sum += spent;
    if (spent > worst) worst = spent;
    if (++frames < 300) return;
    u32 late = 0, k = MS_BUCKETS;
    while (k > 0 && late < 3) late += n[--k];   /* the 1 % longest */
    u32 k90 = k, late90 = late;
    while (k90 > 0 && late90 < 30) late90 += n[--k90];
    float share[PH_COUNT], scenes, screens;
    sampler_window(share);
    pica3d_take_times(&scenes, &screens);
    R3dStats *r = diag_r3d_window();
    if (mcu < 0) mcu = R_SUCCEEDED(mcuHwcInit());
    u8 level[2] = {0, 0}, volt = 0, charge = 0;
    if (mcu) {
        MCUHWC_ReadRegister(0x0B, level, 2);
        MCUHWC_GetBatteryVoltage(&volt);
    }
    static bool ptmu;
    if (!ptmu) ptmu = R_SUCCEEDED(ptmuInit());
    if (ptmu) PTMU_GetBatteryChargeState(&charge);
    LOGI("mesure", "travail %.2f p90 %.2f p99 %.2f pire %.2f attente2d %.2f | code %.1f geo %.1f lignes %.1f vblank %.1f evt %.1f | geo mat %.1f som %.1f pol %.1f lum %.1f att %.1f | coeur3 3d %.2f 2d %.2f | "
         "puce scenes %.2f ecrans %.2f dessines %llu/%llu | batterie %.3f tension %u charge %u",
         ticks_ms(sum) / frames, k90 * 0.25, k * 0.25, ticks_ms(worst), ticks_ms(waited) / frames, share[0],
         share[PH_GPU3D] + share[PH_GEO_MATRIX] + share[PH_GEO_VERTEX] + share[PH_GEO_POLYGON] + share[PH_GEO_LIGHT], share[PH_GPU2D],
         share[PH_VBLANK], share[PH_EVENTS], share[PH_GEO_MATRIX], share[PH_GEO_VERTEX], share[PH_GEO_POLYGON],
         share[PH_GEO_LIGHT], share[PH_WAIT_GEO], ticks_ms(r->prep) / frames, ticks_ms(gpu2d_lines_ticks()) / frames, scenes / frames,
         screens / frames, (unsigned long long)(screens_drawn - drawn), (unsigned long long)(screens_asked - asked), level[0] + level[1] / 256.0,
         volt * 20u, charge);
    char line[512];
    sampler_counters_line(line, sizeof line);
    LOGI("compteurs", "%s", line);
    memset(r, 0, sizeof *r);
    drawn = screens_drawn;
    asked = screens_asked;
    memset(n, 0, sizeof n);
    frames = 0;
    sum = worst = waited = 0;
}
#endif

/* The circle pad (about -156 to 156 on each axis) is at rest closer than this to its centre. */
#define STICK_DEAD_ZONE 20

void platform_vblank(void) {
    u64 now = svcGetSystemTick();
    stat_busy += now - run_start;
#ifdef DQIX_DEBUG
    jolt_check(now);
#endif

    if (!aptMainLoop()) {   /* closed from the HOME menu: no time for the end screen */
        closing = true;
        platform_exit(0);
    }
    hidScanInput();
    u32 held = hidKeysHeld(), down = hidKeysDown();
    /* The 3DS buttons have the DS layout (A B Select Start Right Left Up Down R L X Y); the
     * circle pad also works as the D-pad (menus), and steers the hero at its own angle in the
     * field (stick.c). */
    u32 buttons = held & 0xFFF;
    if (held & KEY_CPAD_RIGHT) buttons |= KEY_DRIGHT;
    if (held & KEY_CPAD_LEFT) buttons |= KEY_DLEFT;
    if (held & KEY_CPAD_UP) buttons |= KEY_DUP;
    if (held & KEY_CPAD_DOWN) buttons |= KEY_DDOWN;
    static int stick = -1;
    circlePosition pad;
    hidCircleRead(&pad);
    bool pushed = pad.dx * pad.dx + pad.dy * pad.dy >= STICK_DEAD_ZONE * STICK_DEAD_ZONE ||
                  (held & (KEY_CPAD_RIGHT | KEY_CPAD_LEFT | KEY_CPAD_UP | KEY_CPAD_DOWN));
    stick = pushed ? stick_direction(pad.dx, -pad.dy, stick) : -1;
    touchPosition touch;
    hidTouchRead(&touch);
    int tx = touch.px - BOTTOM_X, ty = touch.py - PIC_Y;
    if (scaled_view) {   /* the enlarged picture fills the bottom screen */
        tx = touch.px * 4 / 5;
        ty = touch.py * 4 / 5;
    }
    bool inside = tx >= 0 && tx < 256 && ty >= 0 && ty < 192;
#ifdef DQIX_DEBUG
    /* (enlarged, no room around the picture: L+R+X for a capture, L+R+Y for the log) */
    const bool lr_held = (held & (KEY_L | KEY_R)) == (KEY_L | KEY_R);
    const bool capture = scaled_view ? lr_held && (down & KEY_X) && !show_log
                                     : (down & KEY_TOUCH) && !show_log && touch.px >= BOTTOM_X + 256;
    const bool switch_log = scaled_view ? (lr_held && (down & KEY_Y)) || ((down & KEY_TOUCH) && show_log)
                                        : (down & KEY_TOUCH) && (!inside || show_log);
    if (capture) {
        /* right of the picture: a capture for the developers */
        int n = diag_capture("touche");
        if (n) snprintf(notice_text, sizeof notice_text, "Capture %d enregistree (image %llu)", n, (unsigned long long)g_frame);
        else snprintf(notice_text, sizeof notice_text, "Capture impossible");
        notice_frame = g_frame + 120;
        full_clears = 3;
    } else if (switch_log) {   /* any touch leaves the log */
        show_log = !show_log;
        full_clears = 3;
    }
#endif
    bool touching = (held & KEY_TOUCH) && inside && !show_log;
    int steer = stick;
#ifdef DQIX_DEBUG
    if (pilot_input(&buttons, &touching, &tx, &ty, &steer) && !pilot_save) {
        /* keys from the PC: the player's own save is left alone from now on */
        pilot_save = true;
        arm7_redirect_save(pilot_save_path);
    }
    static u32 pilot_z;   /* ZL and ZR from the PC: for the speed (below), not for the game */
    down |= buttons & (KEY_ZL | KEY_ZR) & ~pilot_z;
    pilot_z = buttons & (KEY_ZL | KEY_ZR);
    buttons &= 0xFFF;
    input_set(buttons, touching, tx, ty, steer);
    live_frame();
    switch (pilot_take_action()) {
    case PILOT_CAPTURE: {
        grab_screens = true;
        int n = diag_capture("pilotage");
        LOGI("pilotage", n ? "capture %d faite" : "capture impossible", n);
        break;
    }
    case PILOT_VIEW:   /* the screens only: a whole capture holds the game for some 5 seconds */
        grab_screens = true;
        break;
    case PILOT_RESTART:
        LOGI("pilotage", "relance demandée par le PC");
        aptSetChainloaderToSelf();
        closing = true;
        platform_exit(0);
        break;
    case PILOT_QUIT:
        LOGI("pilotage", "arrêt demandé par le PC");
        closing = true;
        platform_exit(0);
        break;
    }
#else
    input_set(buttons, touching, tx, ty, steer);
#endif
    /* ZR faster, ZL slower (New 3DS, or the Circle Pad Pro): one step a press */
    u32 want_speed = g_speed + ((down & KEY_ZR) ? 1 : 0) - ((down & KEY_ZL) ? 1 : 0);
    if (want_speed < 1) want_speed = 1;
    if (want_speed > SPEEDS) want_speed = SPEEDS;
    if (want_speed != g_speed) {
        g_speed = want_speed;
        speed_credit = g_speed - 1;   /* this frame ends at a VBlank (below) */
        const char *const name = speed_names[g_speed - 1];
        snprintf(notice_text, sizeof notice_text, "Vitesse %s  (ZR plus vite, ZL moins vite)", name);
        notice_frame = g_frame + 120 * g_speed;   /* two seconds */
        LOGI("vitesse", "%s à partir de l'image %llu", name, (unsigned long long)g_frame);
    }

    const u32 quit = KEY_L | KEY_R | KEY_START | KEY_SELECT;
    if ((held & quit) == quit) {
        /* wait for the buttons to be let go, so that START does not leave the end screen at once */
        while (aptMainLoop() && (hidKeysHeld() & (KEY_START | KEY_A))) {
            refresh_screens();
            hidScanInput();
        }
        platform_exit(0);
    }

    if (++stat_frames == 60) {
        double elapsed = (double)(now - stat_start) / TICKS_PER_SECOND;
        double fps = elapsed > 0 ? stat_frames / elapsed : 0;
        /* (of the time a frame has at the chosen speed) */
        double load = 100.0 * (double)stat_busy / TICKS_PER_SECOND / (stat_frames / 59.8261) * g_speed;
        double shown = elapsed > 0 ? stat_shown / elapsed : 0;
        /* the game's speed (100 % = the DS's 59.8 frames per second), then what reaches the
         * screens: pictures per second, new 3D pictures per second (the world), and the slowest
         * 1 % of the latter (of the pictures, without 3D) */
        double shown_3d = elapsed > 0 ? stat_shown_3d / elapsed : 0;
        const Smooth *sw = sm3d_window.count ? &sm3d_window : &sm_window;
        double low = smooth_low(sw);
        snprintf(status_text, sizeof status_text, "jeu %3.0f%% ecran %2.0f/s 3D %2.0f/s 1%%bas %2.0f chg %3.0f%%",
                 fps * 100.0 / 59.8261, shown, shown_3d, low > 0 ? 1000.0 / low : 0, load);
        if (g_frame % 600 == 0) {
            LOGI("vitesse", "%.1f images/s (%.0f affichées), charge %.0f %%", fps, shown, load);
            char text[200];
            smooth_text(&sm_window, text, sizeof text);
            LOGI("fluidité", "%s", text);
            if (sm3d_window.count) {
                smooth_text(&sm3d_window, text, sizeof text);
                LOGI("fluidité", "3D : %s", text);
            }
            if (g_direct3d) {
                char mid[400];
                render3d_mid_describe(mid, sizeof mid);
                LOGI("fluidité", "%s", mid);
                LOGI("fluidité", "%lu images remplacées avant d'être vues", unseen);
                unseen = 0;
#ifdef DQIX_DEBUG
                int n = 0;
                for (int i = 0; i < STEP_BUCKETS; i++) n += snprintf(mid + n, sizeof mid - (size_t)n, " %lu", (unsigned long)world_steps[i]);
                memset(world_steps, 0, sizeof world_steps);
                LOGI("fluidité", "pas du monde par rafraîchissement, de 0 à 9 demi-trames :%s", mid);
#endif
                pica3d_describe(mid, sizeof mid);
                LOGI("fluidité", "%s", mid);
            }
            if (scale_count) {
                LOGI("fluidité", "images agrandies par le deuxième cœur : %.2f ms par trame, %lu montrées une VBlank plus tard ; "
                     "%.0f %% de l'écran de la 3D dessinés à sa taille ; %lu trames avec l'écran du haut large ; "
                     "%.0f %% des blocs de 16 lignes inchangés, laissés tels quels",
                     ticks_ms(scale_ticks) / scale_count, (unsigned long)scale_late,
                     (double)native_px * 100.0 / (SCALED_W * 240.0) / scale_count, (unsigned long)scale_wide,
                     blocks_done ? (double)blocks_kept * 100.0 / (double)blocks_done : 0.0);
                scale_ticks = native_px = blocks_done = blocks_kept = 0;
                scale_count = scale_late = scale_wide = 0;
            }
            memset(&sm_window, 0, sizeof sm_window);
            memset(&sm3d_window, 0, sizeof sm3d_window);
        }
        stat_frames = 0;
        stat_shown = 0;
        stat_shown_3d = 0;
        stat_busy = 0;
        stat_start = now;
    }

    bool drawn = gpu2d_shown_drawn();
    if (drawn || present_owed) {   /* (owed: the pictures of a frame before, late) */
        if (drawn) {
            if (!video_on) full_clears = 3;
            video_on = true;
            pending_new_3d |= gpu2d_shown_new_3d();
        }
        u64 before = svcGetSystemTick();
        bool shown = present();
        u64 spent = svcGetSystemTick() - before;
        stat_busy += spent;   /* drawing the screens counts in the load */
        g_prof_ticks[PROF_PRESENT] += spent;
#ifdef DQIX_DEBUG
        jolt_present += spent;
#endif
        (void)shown;
    }
    gpu2d_after_present();

    /* On time, wait for the console's VBlank (the next frame starts in step with the screen).
     * Late, go on at once without drawing the next frame (never two in a row), to catch up, if
     * drawing is what holds the game back (gpu2d_skip_helps); far behind, give up catching up.
     * Faster than the DS, the frames that do not end at a VBlank go on at once. */
    now = svcGetSystemTick();
#ifdef DQIX_DEBUG
    if (new3ds) sampler_counters(1);
    measure_frame(now - run_start);
#endif
    const bool at_vblank = ++speed_credit >= g_speed;
    if (at_vblank) speed_credit = 0;
    g_gpu2d_skip = false;
    if (at_vblank) {
        deadline += (u64)FRAME_TICKS;
        if (now + (u64)(FRAME_TICKS / 32) < deadline) {   /* half a millisecond of margin */
            PROF_PHASE(PH_WAIT_VBLANK);
            gspWaitForVBlank();
            PROF_END();
            deadline = svcGetSystemTick();
            diag_wait(deadline - now);
        } else {
            if (now > deadline + 4 * (u64)FRAME_TICKS) deadline = now;
            g_gpu2d_skip = gpu2d_may_skip();
        }
    }
    frame_waits = speed_waits(1);
    /* Faster than the DS, only the frames the screens get are drawn: the last one before a VBlank
     * (with the 2D thread, the one before it: the thread draws it during that last frame). When the
     * console does not keep up, or when the thread could not take that one, the next frame is drawn
     * once half a refresh has gone by since the last one: the pictures do not get rarer with the
     * speed asked for. */
    const bool due = fast_forward() && gpu2d_async() && svcGetSystemTick() - gpu2d_handed_at() >= (u64)(FRAME_TICKS / 2);
    if (!due && !speed_waits(gpu2d_async() ? 2 : 1)) g_gpu2d_skip = true;
#ifdef DQIX_DEBUG
    if (new3ds) sampler_counters(0);
#endif
    run_start = svcGetSystemTick();
}

#ifdef DQIX_DEBUG
/* How long the lid was closed. Nothing is logged as it closes: the console only sleeps once this has returned. */
static void lid_event(APT_HookType what, void *param) {
    static u64 closed_at;
    (void)param;
    if (what == APTHOOK_ONSLEEP) closed_at = osGetTime();
    else if (what == APTHOOK_ONWAKEUP) LOGI("console", "réveil, capot fermé pendant %llu s", (unsigned long long)(osGetTime() - closed_at) / 1000);
}
#endif

int main(void) {
    mem_window_init();
    gfxInit(GSP_RGB565_OES, GSP_RGB565_OES, false);
    screens_init();
    /* New 3DS: 804 MHz and the L2 cache. No effect on the other models. */
    osSetSpeedupEnable(true);
    APT_CheckNew3DS(&new3ds);

    data_paths_init();
#ifdef DQIX_DEBUG
    platform_note_exceptions();
#endif
    if (new3ds) scale_start();   /* (before the writer thread of diag.c, on the same core) */
    mkdir("sdmc:/3ds", 0777);
    mkdir(data_dir, 0777);

    BootOptions opt;
    memset(&opt, 0, sizeof opt);
    opt.rom_path = rom_path;
    if (R_SUCCEEDED(romfsInit()) && file_exists("romfs:/dqix.nds")) opt.rom_path = "romfs:/dqix.nds";
    else if (!file_exists(opt.rom_path))
        fatal("ROM introuvable. Copie ta ROM de Dragon Quest IX (version %s, %s) en %s", g_version.name,
              g_version.code, opt.rom_path);
    opt.save_path = save_path;

    /* Language and name of the console, as the DS firmware would have them. The DS and 3DS
     * number their languages alike up to Spanish; the game knows English, French, German,
     * Italian and Spanish. */
    opt.language = 1;
    if (R_SUCCEEDED(cfguInit())) {
        u8 lang = 1;
        if (R_SUCCEEDED(CFGU_GetSystemLanguage(&lang)) && lang >= 1 && lang <= 5) opt.language = lang;
        u16 name[0x1C / 2];
        memset(name, 0, sizeof name);
        if (R_SUCCEEDED(CFGU_GetConfigInfoBlk2(0x1C, 0x000A0000, name))) memcpy(opt.user_name, name, sizeof opt.user_name);
        cfguExit();
    }
    opt.clock = (s64)time(NULL);   /* the console's clock, local time */

#ifdef DQIX_DEBUG
    /* The session folder for the developers, with the log in it (diag.c). */
    DiagStart ds = {new3ds ? "New 3DS" : "3DS", data_dir, opt.save_path, opt.clock, opt.language, opt.user_name};
    const char *session = diag_open(&ds);
    char log_path[700];
    snprintf(log_path, sizeof log_path, "%s/journal.log", session ? session : data_dir);
    log_open(log_path);
    LOGI("console", "%s", new3ds ? "New 3DS (804 MHz)" : "3DS (268 MHz)");
    LOGI("écran", "%s", scale_status);
    stop_report();
    net_init();   /* listens for the PC, for the live copy of the session */
    if (new3ds) sampler_console_start();
#endif

    audio_start();
#ifdef DQIX_DEBUG
    static aptHookCookie lid_cookie;
    aptHook(&lid_cookie, lid_event, NULL);
#endif

    run_start = stat_start = deadline = svcGetSystemTick();
    runtime_run(&opt);
}
