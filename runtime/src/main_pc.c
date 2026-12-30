/* PC entry point, for development: the same runtime as on 3DS, in an SDL window (both DS
 * screens, top over bottom), with its sound.
 *
 *   dqix3ds <rom.nds> [-v|-vv] [--headless] [--scale N] [--save file.sav] [--lang N]
 *           [--name NAME | --name-utf16 HEX]
 *
 * Keys: arrows = D-pad, X = A, Z = B, S = X, A = Y, Q = L, W = R, Enter = Start,
 * Backspace or right Shift = Select, mouse on the bottom screen = stylus. Tab (held) runs as
 * fast as possible, F12 takes a capture into the session folder (diag.c), Escape quits.
 *
 * The save is the ROM's name with .sav unless --save says otherwise; --lang is the firmware
 * language (2, French, by default), --name the firmware user name.
 *
 * --headless: no window and no waiting, for test runs. Test options (environment):
 * DQIX_MAX_FRAMES=n stops after n frames; DQIX_SHOTS=f1,f2,... saves the screens at those
 * frames (shot_<frame>.png); DQIX_KEYS scripts the buttons (see scripted_input), or
 * DQIX_KEYS=@file reads them from a file (touches.txt of a session); DQIX_RTC="2026-12-20
 * 14:03:22" sets the clock at the start; DQIX_WAV=<file> records the sound (exactly the game's, without
 * waiting for a sound card); DQIX_DIAG=0 makes no session folder;
 * DQIX_SELFTEST=interp checks the interpreter, then stops; DQIX_PROFILE=<file> samples where
 * the time goes (sampler_win.c, tools/profile.py). `python dqix3ds.py replay <session>` uses
 * these to replay a session recorded on the console. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <SDL3/SDL.h>

#include "gx.h"
#include "platform.h"
#include "sampler.h"

static bool headless;

const u64 g_host_tick_hz = 1000000000;
u64 host_ticks(void) { return SDL_GetTicksNS(); }
static SDL_Window *window;
static SDL_Renderer *renderer;
static SDL_Texture *texture;

void platform_log(int level, const char *cat, const char *msg) {
    fprintf(stderr, "[%6llu] %-9s %-8s %s\n", (unsigned long long)g_frame, log_level_name(level), cat, msg);
}

/* No live copy of the session on PC: its folder is already here. */
void live_append(const char *name, const void *data, size_t size) { (void)name, (void)data, (void)size; }
void live_file(const char *name) { (void)name; }
void live_whole(const char *name, const void *data, size_t size) { (void)name, (void)data, (void)size; }

/* The sound: to the PC's sound card, or to a file. */
#define SOUND_LEAD 1300   /* samples waiting to be played: 40 ms */
static SDL_AudioStream *speaker;
static FILE *wav;

static void wav_header(u32 samples) {
    const u32 rate = 32728, bytes = samples * 4;
    const u32 h[11] = {0x46464952, 36 + bytes, 0x45564157, 0x20746D66, 16, 2u << 16 | 1, rate, rate * 4, 16u << 16 | 4, 0x61746164, bytes};
    fwrite(h, 1, sizeof h, wav);
}

static void sound_open(void) {
    const char *path = getenv("DQIX_WAV");
    if (path) {
        if (!(wav = fopen(path, "wb"))) fatal("DQIX_WAV : impossible d'écrire %s", path);
        wav_header(0);
    } else if (!headless && SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        const SDL_AudioSpec spec = {SDL_AUDIO_S16LE, 2, 32728};
        speaker = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
        if (speaker) SDL_ResumeAudioStreamDevice(speaker);
        else LOGW("son", "pas de sortie sonore : %s", SDL_GetError());
    }
}

void platform_sound(const SoundFrame *f) {
    static s16 pcm[MIXER_MAX][2];
    if (!speaker && !wav) return;
    const s32 ahead = speaker ? SDL_GetAudioStreamQueued(speaker) / (s32)sizeof *pcm : SOUND_LEAD;
    const u32 n = mixer_pace(ahead, SOUND_LEAD, g_speed);
    mixer_frame(f, pcm, n);
    if (wav) fwrite(pcm, sizeof *pcm, n, wav);
    else if (ahead < 4 * SOUND_LEAD) SDL_PutAudioStreamData(speaker, pcm, (int)(n * sizeof *pcm));   /* (Tab: too many) */
}

void platform_sound_sync(u16 stopped) { mixer_stop(stopped); }   /* (mixed at once, above) */

void platform_exit(int code) {
    if (wav) {
        const long size = ftell(wav);
        rewind(wav);
        wav_header((u32)(size - 44) / 4);
        fclose(wav);
    }
    arm7_save_now();
    diag_close(code ? "arrêt sur erreur" : "fin normale");
    fflush(stderr);
    log_flush();
    if (window) SDL_Quit();
    exit(code);
}

/* Scripted input for test runs, from DQIX_KEYS: "frame:BUTTON+BUTTON,frame:,..." holds the
 * buttons from that frame on (an empty list releases them). A button may also be TOUCH@x/y,
 * a stylus press on that pixel of the bottom screen, or STICK@d, the circle pad pushed in
 * direction d (0-255, stick.c). Entries are separated by commas or line breaks; a line
 * starting with # is a comment. DQIX_KEYS=@file reads them from that file. */
typedef struct {
    u64 frame;
    u32 mask;
    bool touch;
    int x, y, stick;
} KeyEvent;
static KeyEvent *key_events;
static size_t key_count, key_next;
static bool keys_scripted;

static char *read_text_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) fatal("DQIX_KEYS : impossible de lire %s", path);
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *text = malloc((size_t)size + 1);
    if (!text || fread(text, 1, (size_t)size, f) != (size_t)size) fatal("DQIX_KEYS : lecture de %s", path);
    text[size] = 0;
    fclose(f);
    return text;
}

static void scripted_load(void) {
    static const char *names[] = {"A", "B", "SELECT", "START", "RIGHT", "LEFT", "UP", "DOWN", "R", "L", "X", "Y"};
    const char *env = getenv("DQIX_KEYS");
    if (!env) return;
    keys_scripted = true;
    char *text = env[0] == '@' ? read_text_file(env + 1) : strdup(env);
    size_t cap = 0;
    for (char *p = text; *p;) {
        while (*p == ',' || *p == '\n' || *p == '\r' || *p == ' ') p++;
        if (!*p) break;
        if (*p == '#') {
            p += strcspn(p, "\n");
            continue;
        }
        char *end;
        unsigned long long frame = strtoull(p, &end, 10);
        if (end == p || *end != ':') fatal("DQIX_KEYS mal formé près de \"%.20s\"", p);
        p = end + 1;
        KeyEvent ev = {frame, 0, false, 0, 0, -1};
        while (*p && *p != ',' && *p != '\n' && *p != '\r') {
            size_t n = strcspn(p, "+,\r\n");
            if (n > 6 && strncmp(p, "TOUCH@", 6) == 0) ev.touch = sscanf(p + 6, "%d/%d", &ev.x, &ev.y) == 2;
            if (n > 6 && strncmp(p, "STICK@", 6) == 0 && (sscanf(p + 6, "%d", &ev.stick) != 1 || ev.stick < 0 || ev.stick > 255))
                fatal("DQIX_KEYS : direction du stick hors de 0-255 près de \"%.20s\"", p);
            for (int b = 0; b < 12; b++)
                if (strlen(names[b]) == n && strncmp(p, names[b], n) == 0) ev.mask |= 1u << b;
            p += n;
            if (*p == '+') p++;
        }
        if (key_count == cap) {
            cap = cap ? 2 * cap : 256;
            key_events = realloc(key_events, cap * sizeof *key_events);
            if (!key_events) fatal("mémoire insuffisante");
        }
        key_events[key_count++] = ev;
    }
    free(text);
    LOGI("touches", "%u changements de touches scriptés", (unsigned)key_count);
}

static bool scripted_input(void) {
    if (!keys_scripted) return false;
    while (key_next < key_count && key_events[key_next].frame <= g_frame) {
        const KeyEvent *ev = &key_events[key_next++];
        if (ev->frame != g_frame) continue;   /* frames already gone by */
        input_set(ev->mask, ev->touch, ev->x, ev->y, ev->stick);
        if (ev->touch) LOGD("touches", "boutons %03X, stylet en %d,%d", ev->mask, ev->x, ev->y);
        else LOGD("touches", "boutons %03X", ev->mask);
    }
    return true;
}

static void save_shot(void) {
    char name[64];
    snprintf(name, sizeof name, "shot_%06llu.png", (unsigned long long)g_frame);
    gpu2d_describe();
    if (getenv("DQIX_DUMP_VRAM")) { /* raw VRAM, palettes, OAM, registers: for offline analysis */
        snprintf(name, sizeof name, "vram_%06llu.bin", (unsigned long long)g_frame);
        FILE *f = fopen(name, "wb");
        if (f) {
            fwrite(g_vram, 1, sizeof g_vram, f);
            fwrite(g_palette, 1, 0x800, f);
            fwrite(g_oam, 1, 0x800, f);
            for (u32 off = 0; off < 0x2000; off += 2) {
                u16 v = (u16)io_reg16(off);
                fwrite(&v, 2, 1, f);
            }
            fclose(f);
        }
        snprintf(name, sizeof name, "shot_%06llu.png", (unsigned long long)g_frame);
    }
    if (png_write_screens(name)) LOGI("image", "capture %s", name);
    else LOGE("image", "impossible d'écrire %s", name);
    if (g_hires3d) {   /* (DQIX_CHECK_HIRES: where the screen would show the 3D at its size) */
        snprintf(name, sizeof name, "pure3d_%06llu.bin", (unsigned long long)g_frame);
        FILE *f = fopen(name, "wb");
        if (f) {
            fwrite(g_pure3d, 1, sizeof g_pure3d, f);
            fwrite(g_pure3d_line, 1, sizeof g_pure3d_line, f);
            if (g_wide3d) fwrite(g_side3d, 1, sizeof g_side3d, f);
            fclose(f);
        }
    }
}

static void shots_from_env(void) {
    const char *list = getenv("DQIX_SHOTS");
    if (!list) return;
    for (const char *p = list; *p;) {
        char *end;
        unsigned long long f = strtoull(p, &end, 10);
        if (end == p) break;
        if (f == g_frame) save_shot();
        p = *end ? end + 1 : end;
    }
}

/* ---------------------------------------------------------------------------------------------
 * Window */

static void window_open(int scale) {
    if (!SDL_Init(SDL_INIT_VIDEO)) fatal("SDL : %s", SDL_GetError());
    if (!SDL_CreateWindowAndRenderer("Dragon Quest IX - dqix3ds", 256 * scale, 384 * scale, SDL_WINDOW_RESIZABLE,
                                     &window, &renderer))
        fatal("SDL : %s", SDL_GetError());
    SDL_SetRenderVSync(renderer, 0);
    SDL_SetRenderLogicalPresentation(renderer, 256, 384, SDL_LOGICAL_PRESENTATION_LETTERBOX);
    texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_XBGR1555, SDL_TEXTUREACCESS_STREAMING, 256, 384);
    if (!texture) fatal("SDL : %s", SDL_GetError());
    SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_NEAREST);
}

static void window_input(void) {
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_EVENT_QUIT) platform_exit(0);
        if (ev.type == SDL_EVENT_KEY_DOWN && !ev.key.repeat) {
            if (ev.key.scancode == SDL_SCANCODE_ESCAPE) platform_exit(0);
            if (ev.key.scancode == SDL_SCANCODE_F12) {
                int n = diag_capture("F12");
                if (n) LOGI("image", "capture %d enregistrée dans le dossier de la session", n);
            }
        }
    }
    static const struct { SDL_Scancode key; int bit; } map[] = {
        {SDL_SCANCODE_X, 0},      {SDL_SCANCODE_Z, 1},     {SDL_SCANCODE_BACKSPACE, 2}, {SDL_SCANCODE_RSHIFT, 2},
        {SDL_SCANCODE_RETURN, 3}, {SDL_SCANCODE_RIGHT, 4}, {SDL_SCANCODE_LEFT, 5},      {SDL_SCANCODE_UP, 6},
        {SDL_SCANCODE_DOWN, 7},   {SDL_SCANCODE_W, 8},     {SDL_SCANCODE_Q, 9},         {SDL_SCANCODE_S, 10},
        {SDL_SCANCODE_A, 11},
    };
    const bool *keys = SDL_GetKeyboardState(NULL);
    u32 buttons = 0;
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (keys[map[i].key]) buttons |= 1u << map[i].bit;
    float mx, my, lx = -1, ly = -1;
    bool pressed = SDL_GetMouseState(&mx, &my) & SDL_BUTTON_LMASK;
    if (pressed) SDL_RenderCoordinatesFromWindow(renderer, mx, my, &lx, &ly);
    input_set(buttons, pressed && ly >= 192, (int)lx, (int)ly - 192, -1);
}

static void window_present(void) {
    int top = gpu2d_top_engine();
    SDL_Rect up = {0, 0, 256, 192}, down = {0, 192, 256, 192};
    SDL_UpdateTexture(texture, &up, g_screen[top], 512);
    SDL_UpdateTexture(texture, &down, g_screen[top ^ 1], 512);
    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
    SDL_RenderClear(renderer);
    SDL_RenderTexture(renderer, texture, NULL, NULL);
    SDL_RenderPresent(renderer);
}

/* Keeps to the DS frame rate (59.83 images/s) unless Tab is held. */
static void window_pace(void) {
    static Uint64 next, stat_start, stat_frames;
    const Uint64 period = (Uint64)(1e9 / 59.8261);
    Uint64 now = SDL_GetTicksNS();
    if (!SDL_GetKeyboardState(NULL)[SDL_SCANCODE_TAB]) {
        if (next == 0 || now > next + 4 * period) next = now;
        if (next > now) {
            SDL_DelayPrecise(next - now);
            diag_wait(next - now);
        }
        next += period;
    } else {
        next = 0;
    }
    if (++stat_frames == 60) {
        now = SDL_GetTicksNS();
        char title[96];
        snprintf(title, sizeof title, "Dragon Quest IX - dqix3ds - %.1f images/s",
                 stat_start ? 60e9 / (double)(now - stat_start) : 0.0);
        SDL_SetWindowTitle(window, title);
        stat_start = now;
        stat_frames = 0;
    }
}

static unsigned long long max_frames;

void platform_vblank(void) {
    bool scripted = scripted_input();
    shots_from_env();
    if (headless && g_frame % 60 == 0) LOGI("image", "image %llu", (unsigned long long)g_frame);
    if (max_frames && g_frame >= max_frames) {
        LOGI("image", "arrêt après %llu images", (unsigned long long)g_frame);
        platform_exit(0);
    }
    if (headless) return;
    if (!scripted) window_input();
    else {
        SDL_Event ev;
        while (SDL_PollEvent(&ev))
            if (ev.type == SDL_EVENT_QUIT) platform_exit(0);
    }
    window_present();
    window_pace();
}

/* The clock at the start: DQIX_RTC ("2026-12-20 14:03:22"), or the PC's local time. */
static s64 start_clock(void) {
    const char *env = getenv("DQIX_RTC");
    int y, mo, d, h, mi, s;
    if (env && sscanf(env, "%d-%d-%d%*c%d:%d:%d", &y, &mo, &d, &h, &mi, &s) == 6)
        return diag_days_from_civil(y, mo, d) * 86400 + h * 3600 + mi * 60 + s;
    if (env) fatal("DQIX_RTC mal formé : \"%s\" (attendu : 2026-12-20 14:03:22)", env);
    time_t now = time(NULL);
    const struct tm *tm = localtime(&now);
    return diag_days_from_civil(tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday) * 86400 + tm->tm_hour * 3600 +
           tm->tm_min * 60 + tm->tm_sec;
}

int main(int argc, char **argv) {
    const char *rom = NULL, *save_arg = NULL, *name_arg = NULL, *name_hex = NULL;
    int scale = 2, language = 2;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v")) g_log_level = LOG_DEBUG;
        else if (!strcmp(argv[i], "--save") && i + 1 < argc) save_arg = argv[++i];
        else if (!strcmp(argv[i], "--lang") && i + 1 < argc) language = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--name") && i + 1 < argc) name_arg = argv[++i];
        else if (!strcmp(argv[i], "--name-utf16") && i + 1 < argc) name_hex = argv[++i];
        else if (!strcmp(argv[i], "-vv")) g_log_level = LOG_TRACE;
        else if (!strcmp(argv[i], "--headless")) headless = true;
        else if (!strcmp(argv[i], "--scale") && i + 1 < argc) scale = atoi(argv[++i]);
        else rom = argv[i];
    }
    if (!rom) {
        fprintf(stderr, "usage : dqix3ds <rom.nds> [-v|-vv] [--headless] [--scale N] [--save fichier.sav] [--lang N]\n"
                        "                [--name NOM | --name-utf16 HEX]\n");
        return 2;
    }
    if (scale < 1) scale = 1;
    if (getenv("DQIX_MAX_FRAMES")) max_frames = strtoull(getenv("DQIX_MAX_FRAMES"), NULL, 10);
    g_selftest_interp = getenv("DQIX_SELFTEST") && strcmp(getenv("DQIX_SELFTEST"), "interp") == 0;
    if (g_selftest_interp) headless = true;
    log_open("dqix3ds.log");
    if (!headless) window_open(scale);

    /* The save sits next to the ROM, with the same name, unless --save gives it. */
    static char save[1024];
    if (save_arg) {
        snprintf(save, sizeof save, "%s", save_arg);
    } else {
        snprintf(save, sizeof save, "%s", rom);
        char *dot = strrchr(save, '.');
        if (dot && !strpbrk(dot, "/\\")) *dot = 0;
        strncat(save, ".sav", sizeof save - strlen(save) - 1);
    }

    if (getenv("DQIX_PROFILE")) sampler_start(getenv("DQIX_PROFILE"), &g_frame);
    scripted_load();

    BootOptions opt = {.rom_path = rom, .save_path = save, .language = language, .clock = start_clock()};
    if (name_arg)
        for (int i = 0; i < 10 && name_arg[i]; i++) opt.user_name[i] = (u8)name_arg[i];
    if (name_hex)
        for (int i = 0; i < 10 && strlen(name_hex) >= 4 * (size_t)(i + 1); i++) {
            char digits[5] = {name_hex[4 * i], name_hex[4 * i + 1], name_hex[4 * i + 2], name_hex[4 * i + 3], 0};
            opt.user_name[i] = (u16)strtoul(digits, NULL, 16);
        }

    /* The session folder (diag.c), next to the program's working folder. */
    const char *diag_env = getenv("DQIX_DIAG");
    if (!diag_env || strcmp(diag_env, "0") != 0) {
        DiagStart ds = {"PC", ".", save, opt.clock, opt.language, opt.user_name};
        diag_open(&ds);
    }
    sound_open();
    runtime_run(&opt);
}

