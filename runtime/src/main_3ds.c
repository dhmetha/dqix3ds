/* 3DS entry point: every model (3DS, 3DS XL, 2DS, New 3DS, New 3DS XL, New 2DS XL).
 *
 * Files live on the SD card, in /3ds/dqix3ds/:
 *   dqix.nds     the user's own dump of the game, unless the application carries it (romfs)
 *   dqix.sav     the save, raw (the format of flashcarts and DS emulators)
 *   diag/<date>_<time>/  one folder per launch: the log (journal.log), the report, the inputs
 *                to replay the session on PC, the captures (diag.c); the last 10 are kept
 *
 * The game is shown on both screens (2D engines only for now: no 3D yet), the speed above it.
 * It runs at the DS's pace, one frame per VBlank of the console; when the console runs late,
 * a frame in two at most is not drawn, so the game keeps its pace. The load shows how much of
 * each frame the console needs (over 100 %: too slow), the line below it where the time goes:
 * per frame, the 2D engines, the display on the screens, and how busy the DS's processor is. */

#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "platform.h"

#define DATA_DIR "sdmc:/3ds/dqix3ds"
#define TICKS_PER_SECOND 268111856.0   /* SYSCLOCK_ARM11 */

const u64 g_host_tick_hz = SYSCLOCK_ARM11;
u64 host_ticks(void) { return svcGetSystemTick(); }

static bool new3ds;
static u64 run_start;          /* when the game got control back after the last VBlank */
static u64 stat_start, stat_busy;
static u32 stat_frames, stat_shown;
static u64 deadline;           /* when the current frame should end, VBlank of the console */
#define FRAME_TICKS (TICKS_PER_SECOND / 59.8261)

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
 * Screens. Both are RGB565, double buffered; the DS pictures sit in the middle (256x192 in
 * 400x240 on top, in 320x240 below). The band above the top picture shows the speed. A touch
 * on the bottom screen outside the DS picture switches it between the game and the log, except
 * in the band right of the picture, which takes a capture for the developers (diag.c).
 * Text uses the 8x8 font of libctru's console (one byte per row, bit 7 on the left). */

#define TOP_X 72
#define BOTTOM_X 32
#define PIC_Y 24
#define LOG_COLS 40
#define LOG_ROWS 30

static bool show_log;
static bool video_on;           /* the game has drawn at least one frame */
static char status_text[64] = "";
static int full_clears = 2;     /* screens to clear whole (both buffers), after a change of layout */
static char error_text[3][64];
static char notice_text[64];    /* a short message under the top picture */
static u64 notice_frame;        /* frame when it goes away */

static char log_rows[LOG_ROWS][LOG_COLS + 1];
static u16 log_color[LOG_ROWS];
static int log_head, log_count;

#define WHITE 0xFFFF
#define GREY 0x8410
#define RED 0xF800
#define YELLOW 0xFFE0

void platform_log(int level, const char *cat, const char *msg) {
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
    for (; *text; text++, x += 8) {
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
 * columns at a time, so that each row of the picture is read in one go (one cache line). */
static void draw_picture(u16 *fb, int x0, const u16 *pic) {
    for (int x = 0; x < 256; x += 16) {
        u16 *col = fb + (x0 + x) * 240 + (239 - PIC_Y);
        const u16 *src = pic + x;
        for (int y = 0; y < 192; y++, src += 256)
            for (int i = 0; i < 16; i++) col[i * 240 - y] = rgb565(src[i]);
    }
}

/* Clears the rows y0..y1-1 of a framebuffer of `width` columns. */
static void clear_rows(u16 *fb, int width, int y0, int y1) {
    for (int x = 0; x < width; x++) memset(fb + x * 240 + (240 - y1), 0, (size_t)(y1 - y0) * 2);
}

static void present(void) {
    u16 w, h;
    u16 *top_fb = (u16 *)gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &w, &h);
    u16 *bot_fb = (u16 *)gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, &w, &h);
    /* the pictures cover their area; only the text bands change otherwise */
    if (full_clears > 0 || show_log || !video_on) {
        memset(top_fb, 0, 400 * 240 * 2);
        memset(bot_fb, 0, 320 * 240 * 2);
        if (full_clears > 0) full_clears--;
    } else {
        clear_rows(top_fb, 400, 0, PIC_Y);
        clear_rows(top_fb, 400, PIC_Y + 192, 240);
    }
    int top = gpu2d_top_engine();
    if (video_on) draw_picture(top_fb, TOP_X, g_screen[top]);
    draw_text(top_fb, 0, 0, new3ds ? "Dragon Quest IX - dqix3ds  (New 3DS)" : "Dragon Quest IX - dqix3ds  (3DS)", GREY);
    draw_text(top_fb, 0, 8, status_text, WHITE);
    draw_text(top_fb, 0, 16, g_prof_summary, GREY);
    for (int i = 0; i < 3; i++)
        if (error_text[i][0]) draw_text(top_fb, 0, 216 + 8 * i, error_text[i], i == 0 ? RED : WHITE);
    if (!error_text[0][0] && notice_text[0] && g_frame < notice_frame) draw_text(top_fb, 0, 224, notice_text, YELLOW);
    if (show_log || !video_on) {
        for (int i = 0; i < log_count; i++) {
            int row = (log_head + i) % LOG_ROWS;
            draw_text(bot_fb, 0, 8 * i, log_rows[row], log_color[row]);
        }
    } else {
        draw_picture(bot_fb, BOTTOM_X, g_screen[top ^ 1]);
        draw_text(bot_fb, 4, 224, "Toucher hors de l'image : journal", GREY);
        draw_text(bot_fb, 4, 232, "A droite de l'image : capture", GREY);
    }
    gfxFlushBuffers();
    gfxSwapBuffers();
}

void platform_exit(int code) {
    diag_close(code ? "arrêt sur erreur" : "fin normale");
    if (code != 0) {
        show_log = true;
        full_clears = 2;
        snprintf(error_text[0], sizeof error_text[0], "Erreur : le jeu s'est arrete.");
        snprintf(error_text[1], sizeof error_text[1], "Detail en bas, et dans /3ds/dqix3ds/diag/");
        snprintf(error_text[2], sizeof error_text[2], "START : quitter");
        log_flush();
        while (aptMainLoop()) {
            hidScanInput();
            if (hidKeysDown() & KEY_START) break;
            present();
            gspWaitForVBlank();
        }
    }
    romfsExit();
    gfxExit();
    exit(code);
}

void platform_vblank(void) {
    u64 now = svcGetSystemTick();
    stat_busy += now - run_start;

    if (!aptMainLoop()) platform_exit(0);   /* closed from the HOME menu */
    hidScanInput();
    u32 held = hidKeysHeld(), down = hidKeysDown();
    /* The 3DS buttons have the DS layout (A B Select Start Right Left Up Down R L X Y); the
     * circle pad also works as the D-pad. */
    u32 buttons = held & 0xFFF;
    if (held & KEY_CPAD_RIGHT) buttons |= KEY_DRIGHT;
    if (held & KEY_CPAD_LEFT) buttons |= KEY_DLEFT;
    if (held & KEY_CPAD_UP) buttons |= KEY_DUP;
    if (held & KEY_CPAD_DOWN) buttons |= KEY_DDOWN;
    touchPosition touch;
    hidTouchRead(&touch);
    int tx = touch.px - BOTTOM_X, ty = touch.py - PIC_Y;
    bool inside = tx >= 0 && tx < 256 && ty >= 0 && ty < 192;
    if ((down & KEY_TOUCH) && !show_log && touch.px >= BOTTOM_X + 256) {
        /* right of the picture: a capture for the developers */
        int n = diag_capture("touche");
        if (n) snprintf(notice_text, sizeof notice_text, "Capture %d enregistree (image %llu)", n, (unsigned long long)g_frame);
        else snprintf(notice_text, sizeof notice_text, "Capture impossible");
        notice_frame = g_frame + 120;
        full_clears = 2;
    } else if ((down & KEY_TOUCH) && (!inside || show_log)) {   /* any touch leaves the log */
        show_log = !show_log;
        full_clears = 2;
    }
    input_set(buttons, (held & KEY_TOUCH) && inside && !show_log, tx, ty);
    const u32 quit = KEY_L | KEY_R | KEY_START | KEY_SELECT;
    if ((held & quit) == quit) platform_exit(0);

    if (++stat_frames == 60) {
        double elapsed = (double)(now - stat_start) / TICKS_PER_SECOND;
        double fps = elapsed > 0 ? stat_frames / elapsed : 0;
        double load = 100.0 * (double)stat_busy / TICKS_PER_SECOND / (stat_frames / 59.8261);
        double shown = elapsed > 0 ? stat_shown / elapsed : 0;
        snprintf(status_text, sizeof status_text, "%4.1f images/s (%.0f affichees)  charge %3.0f %%", fps, shown, load);
        if (g_frame % 600 == 0) LOGI("vitesse", "%.1f images/s (%.0f affichées), charge %.0f %%", fps, shown, load);
        stat_frames = 0;
        stat_shown = 0;
        stat_busy = 0;
        stat_start = now;
    }

    bool drawn = !g_gpu2d_skip;
    if (drawn) {
        if (!video_on) full_clears = 2;
        video_on = true;
        u64 before = svcGetSystemTick();
        present();
        u64 spent = svcGetSystemTick() - before;
        stat_busy += spent;   /* drawing the screens counts in the load */
        g_prof_ticks[PROF_PRESENT] += spent;
        stat_shown++;
    }

    /* On time, wait for the console's VBlank (the next frame starts in step with the screen).
     * Late, go on at once without drawing the next frame (never two in a row), to catch up; far
     * behind, give up catching up. */
    now = svcGetSystemTick();
    deadline += (u64)FRAME_TICKS;
    if (now + (u64)(FRAME_TICKS / 32) < deadline) {   /* half a millisecond of margin */
        gspWaitForVBlank();
        deadline = svcGetSystemTick();
        diag_wait(deadline - now);
        g_gpu2d_skip = false;
    } else {
        if (now > deadline + 4 * (u64)FRAME_TICKS) deadline = now;
        g_gpu2d_skip = drawn;
    }
    run_start = svcGetSystemTick();
}

int main(void) {
    gfxInit(GSP_RGB565_OES, GSP_RGB565_OES, false);
    /* New 3DS: 804 MHz and the L2 cache. No effect on the other models. */
    osSetSpeedupEnable(true);
    APT_CheckNew3DS(&new3ds);

    mkdir("sdmc:/3ds", 0777);
    mkdir(DATA_DIR, 0777);

    BootOptions opt;
    memset(&opt, 0, sizeof opt);
    opt.rom_path = DATA_DIR "/dqix.nds";
    if (R_SUCCEEDED(romfsInit()) && file_exists("romfs:/dqix.nds")) opt.rom_path = "romfs:/dqix.nds";
    else if (!file_exists(opt.rom_path))
        fatal("ROM introuvable. Copie ta ROM de Dragon Quest IX (europeenne) en %s", opt.rom_path);
    opt.save_path = DATA_DIR "/dqix.sav";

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

    /* The session folder for the developers, with the log in it (diag.c). */
    DiagStart ds = {new3ds ? "New 3DS" : "3DS", DATA_DIR, opt.save_path, opt.clock, opt.language, opt.user_name};
    const char *session = diag_open(&ds);
    char log_path[700];
    snprintf(log_path, sizeof log_path, "%s/journal.log", session ? session : DATA_DIR);
    log_open(log_path);
    LOGI("console", "%s", new3ds ? "New 3DS (804 MHz)" : "3DS (268 MHz)");

    run_start = stat_start = deadline = svcGetSystemTick();
    runtime_run(&opt);
}
