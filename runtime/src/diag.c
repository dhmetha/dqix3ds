/* Diagnostics: one folder per run (a "session") with what the developers need to move on,
 * the same on PC and on the console. See runtime.h for the files.
 *
 * A "scene" is the set of overlays in memory (the game loads one per part of the game: menus,
 * field, battle...): speed and the missing features are reported scene by scene. */

#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <direct.h>
#define MAKE_DIR(p) _mkdir(p)
#else
#define MAKE_DIR(p) mkdir(p, 0777)
#endif

#ifdef __3DS__
#include <3ds.h>
#endif
#include "dispatch.h"
#include "gx.h"
#include "platform.h"
#include "sampler.h"
#include "runtime.h"

#define KEEP_SESSIONS 10           /* older session folders are deleted */
#define REPORT_EVERY 600           /* frames between two reports (10 s) */
#define DS_FPS 59.8261

extern u64 g_overlay_mask;          /* dispatch.c: overlays in memory, bit = overlay number */
void gpu3d_describe(char *out, size_t size);

DiagCounter g_diag[DIAG_COUNT];

static const char *const counter_names[DIAG_COUNT] = {
    [DIAG_3D_WORDS] = "3D : mots envoyés au moteur géométrique",
    [DIAG_3D_DMA] = "3D : transferts DMA vers le moteur géométrique",
    [DIAG_3D_SWAP] = "3D : images 3D terminées par le jeu (SWAP_BUFFERS)",
    [DIAG_3D_POLY] = "3D : polygones envoyés",
    [DIAG_3D_TEST] = "3D : tests de visibilité (boîte, position, vecteur)",
    [DIAG_3D_READ] = "3D : lectures de résultats (matrices, tests)",
    [DIAG_3D_SHOWN] = "3D : lignes où la couche 3D est à l'écran",
    [DIAG_3D_WIREFRAME] = "3D : polygones en fil de fer (alpha 0), pas dessinés",
    [DIAG_3D_CLEAR_BITMAP] = "3D : fond 3D tiré d'une image (DISP3DCNT bit 14), pas dessiné",
    [DIAG_3D_LIST_FULL] = "3D : polygones au-delà de la mémoire de polygones, perdus",
    [DIAG_3D_ANTIALIAS] = "3D : anticrénelage demandé, pas fait",
    [DIAG_CAPTURE] = "2D : capture d'écran demandée (DISPCAPCNT), non faite",
    [DIAG_MOSAIC] = "2D : mosaïque sur une couche affichée, non faite",
    [DIAG_MAIN_MEM_DISPLAY] = "2D : affichage depuis la mémoire principale, non fait",
    [DIAG_SND_LIST] = "son : listes de commandes du son",
};

/* Counters that are statistics of things done, not things missing. */
static bool is_stat(int c) {
    return c == DIAG_3D_WORDS || c == DIAG_3D_DMA || c == DIAG_3D_SWAP || c == DIAG_3D_POLY || c == DIAG_3D_TEST ||
           c == DIAG_3D_READ || c == DIAG_3D_SHOWN;
}

static bool active, opened;
static char dir[700];
static FILE *keys_file, *speed_file, *hash_file;
static char platform_name[32], session_name[32];

/* ---------------------------------------------------------------------------------------------
 * Writing the session files. The console's SD card can keep a write waiting for a tenth of a
 * second or more, and the game showed it: every 10 seconds, the report and the files' buffers
 * went out and a picture stayed on the screens 130 to 250 ms. On the console, the game's
 * thread only copies what it writes into memory; a thread of its own writes it to the card
 * (on the system core when the system lends it, else below the game: it runs while the game
 * waits for the VBlank or the 2D). On PC, written at once. */

#ifdef __3DS__
#define PEND_FILES 8
#define PEND_MAX (512 << 10)   /* beyond, the game's thread writes it out itself */
typedef struct {
    FILE *f;
    char *data;
    size_t len, cap;
} Pend;
static Pend pend[PEND_FILES];         /* under pend_lock */
static size_t pend_total;             /* under pend_lock */
static char *pend_report;             /* the latest report, not written yet (under pend_lock) */
static size_t pend_report_len;
static LightLock pend_lock, io_lock;  /* io_lock: whoever writes to the card */
static LightEvent io_event;
static Thread io_thread;
static volatile bool io_quit;
static bool io_ready;
static int io_core = -1;
static u64 io_rounds, io_ticks, io_worst;

static void write_report_file(const char *data, size_t len);
static void write_report(const char *end);

/* The report of every 10 seconds is built by the writer thread too: put together on the game's
 * thread (formatting, the profiler's names), it held a picture on the screens some 50 ms. */
static volatile bool report_wanted;
static LightLock report_lock;         /* one report built at a time */

/* Writes out what waits (io_lock held). */
static void io_write_out(void) {
    Pend taken[PEND_FILES];
    LightLock_Lock(&pend_lock);
    memcpy(taken, pend, sizeof pend);
    for (int i = 0; i < PEND_FILES; i++) {
        pend[i].data = NULL;
        pend[i].len = pend[i].cap = 0;
    }
    pend_total = 0;
    char *report = pend_report;
    size_t report_len = pend_report_len;
    pend_report = NULL;
    LightLock_Unlock(&pend_lock);
    u64 t0 = svcGetSystemTick();
    for (int i = 0; i < PEND_FILES; i++) {
        if (taken[i].f && taken[i].len) {
            fwrite(taken[i].data, 1, taken[i].len, taken[i].f);
            fflush(taken[i].f);
        }
        free(taken[i].data);
    }
    if (report) {
        write_report_file(report, report_len);
        free(report);
    }
    u64 t = svcGetSystemTick() - t0;
    io_rounds++;
    io_ticks += t;
    if (t > io_worst) io_worst = t;
}

static void io_main(void *arg) {
    (void)arg;
    while (!io_quit) {
        LightEvent_Wait(&io_event);
        LightLock_Lock(&io_lock);
        io_write_out();
        LightLock_Unlock(&io_lock);
        if (report_wanted) {   /* built in memory, handed back to this thread (pend_report) */
            report_wanted = false;
            write_report(NULL);
        }
    }
}

static void session_io_start(void) {
    if (io_ready) return;
    LightLock_Init(&pend_lock);
    LightLock_Init(&io_lock);
    LightLock_Init(&report_lock);
    LightEvent_Init(&io_event, RESET_ONESHOT);
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    u32 limit = 0;   /* (main_3ds.c may have set more, for its scaler) */
    bool core1 = (R_SUCCEEDED(APT_GetAppCpuTimeLimit(&limit)) && limit >= 20) || R_SUCCEEDED(APT_SetAppCpuTimeLimit(20));
    if (core1 && (io_thread = threadCreate(io_main, NULL, 0x4000, prio, 1, false)))
        io_core = 1;
    else if ((io_thread = threadCreate(io_main, NULL, 0x4000, prio < 0x3F ? prio + 1 : prio, -2, false)))
        io_core = 0;
    io_ready = io_thread != NULL;
    LOGI("diag", "fichiers de la session écrits %s", io_core == 1 ? "par un fil sur le cœur du système"
                                                   : io_core == 0 ? "par un fil sous le jeu, sur son cœur"
                                                                  : "par le fil du jeu");
}
#endif

#ifdef __3DS__
static void tracked_flush(void);
#endif

/* Everything waiting goes to the card now, from the calling thread. */
void session_sync(void) {
#ifdef __3DS__
    if (!io_ready) return;
    LightLock_Lock(&io_lock);
    io_write_out();
    tracked_flush();   /* (all of it readable from another FILE: the live copy reads them) */
    LightLock_Unlock(&io_lock);
#endif
}

/* The files appended to, and how much the game's thread wrote to each (session_write). */
#define TRACKED_FILES 8
static struct {
    FILE *f;
    char name[24];
    volatile size_t size;
} tracked[TRACKED_FILES];
static int tracked_count;

void session_track(FILE *f, const char *name, size_t already) {
    if (!f || tracked_count == TRACKED_FILES) return;
    tracked[tracked_count].f = f;
    snprintf(tracked[tracked_count].name, sizeof tracked[0].name, "%s", name);
    tracked[tracked_count].size = already;
    __atomic_store_n(&tracked_count, tracked_count + 1, __ATOMIC_RELEASE);
}

int session_tracked(int i, const char **name, size_t *size) {
    if (i < 0 || i >= __atomic_load_n(&tracked_count, __ATOMIC_ACQUIRE)) return 0;
    *name = tracked[i].name;
    *size = tracked[i].size;
    return 1;
}

bool session_is_tracked(const char *name) {
    for (int i = 0; i < __atomic_load_n(&tracked_count, __ATOMIC_ACQUIRE); i++)
        if (strcmp(tracked[i].name, name) == 0) return true;
    return false;
}

#ifdef __3DS__
static void tracked_flush(void) {
    for (int i = 0; i < tracked_count; i++)
        if (tracked[i].f) fflush(tracked[i].f);
}
#endif

static void tracked_add(FILE *f, size_t n) {
    for (int i = 0; i < tracked_count; i++)
        if (tracked[i].f == f) tracked[i].size += n;
}

void session_write(FILE *f, const void *data, size_t n) {
    if (!f || !n) return;
#ifdef __3DS__
    if (io_ready) {
        LightLock_Lock(&pend_lock);
        tracked_add(f, n);
        Pend *p = NULL;
        for (int i = 0; i < PEND_FILES && !p; i++)
            if (pend[i].f == f) p = &pend[i];
        for (int i = 0; i < PEND_FILES && !p; i++)
            if (!pend[i].f) (p = &pend[i])->f = f;
        bool kept = false;
        if (p && p->len + n > p->cap) {
            size_t cap = p->cap ? p->cap * 2 : 4096;
            while (cap < p->len + n) cap *= 2;
            char *grown = realloc(p->data, cap);
            if (grown) {
                p->data = grown;
                p->cap = cap;
            }
        }
        if (p && p->len + n <= p->cap) {
            memcpy(p->data + p->len, data, n);
            p->len += n;
            pend_total += n;
            kept = true;
        }
        bool full = pend_total > PEND_MAX;
        LightLock_Unlock(&pend_lock);
        if (kept) {
            if (full) session_sync();
            return;
        }
        LightLock_Lock(&io_lock);   /* (no room: in order, at once) */
        io_write_out();
        fwrite(data, 1, n, f);
        LightLock_Unlock(&io_lock);
        return;
    }
#endif
    tracked_add(f, n);
    fwrite(data, 1, n, f);
}

/* What `f` holds goes to the card: soon, on the console; at once on PC. */
void session_flush(FILE *f) {
    if (!f) return;
#ifdef __3DS__
    if (io_ready) {
        LightEvent_Signal(&io_event);
        return;
    }
#endif
    fflush(f);
}

/* Before fclose(f): its pending bytes are written and its slot freed. */
void session_forget(FILE *f) {
    if (!f) return;
    session_sync();
#ifdef __3DS__
    if (io_ready) LightLock_Lock(&io_lock);   /* (the live copy flushes the tracked files) */
#endif
    for (int i = 0; i < tracked_count; i++)
        if (tracked[i].f == f) tracked[i].f = NULL;
#ifdef __3DS__
    if (!io_ready) return;
    LightLock_Lock(&pend_lock);
    for (int i = 0; i < PEND_FILES; i++)
        if (pend[i].f == f) {
            if (pend[i].len) fwrite(pend[i].data, 1, pend[i].len, f);
            pend_total -= pend[i].len;
            free(pend[i].data);
            memset(&pend[i], 0, sizeof pend[i]);
        }
    LightLock_Unlock(&pend_lock);
    LightLock_Unlock(&io_lock);
#endif
}

/* Writes to a session file, and to its live copy on the PC (live_append). */
static void out(FILE *f, const char *name, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void out(FILE *f, const char *name, const char *fmt, ...) {
    if (!f) return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n >= (int)sizeof buf) n = (int)sizeof buf - 1;
    session_write(f, buf, (size_t)n);
    live_append(name, buf, (size_t)n);
}

static FILE *open_in_dir(const char *name, const char *mode) {
    char path[800];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    return fopen(path, mode);
}

/* ---------------------------------------------------------------------------------------------
 * Dates (proleptic Gregorian calendar, Howard Hinnant's algorithms) */

s64 diag_days_from_civil(int y, int m, int d) {
    y -= m <= 2;
    s64 era = (y >= 0 ? y : y - 399) / 400;
    s64 yoe = y - era * 400;
    s64 doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    s64 doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

void diag_civil(s64 t, int *y, int *mo, int *d, int *h, int *mi, int *s, int *wday) {
    s64 days = t >= 0 ? t / 86400 : (t - 86399) / 86400, sec = t - days * 86400;
    *h = (int)(sec / 3600);
    *mi = (int)(sec / 60 % 60);
    *s = (int)(sec % 60);
    *wday = (int)((days % 7 + 11) % 7);   /* 1 January 1970 was a Thursday (4) */
    days += 719468;
    s64 era = (days >= 0 ? days : days - 146096) / 146097;
    s64 doe = days - era * 146097;
    s64 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    s64 doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    s64 mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *mo = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = (int)(yoe + era * 400 + (*mo <= 2));
}

/* ---------------------------------------------------------------------------------------------
 * Scenes */

typedef struct {
    u64 mask;
    u32 first_frame, frames, skipped, late;
    u64 ticks, busy, prof[PROF_COUNT], halted;
    u64 counts[DIAG_COUNT];
    u32 swaps, max_polygons, max_vertices;
    u64 r3d_ticks, r3d_max;   /* drawing the 3D (render3d.c), on whichever core */
    u32 r3d_frames;
    R3dStats r3d;             /* its parts, when the GPU draws */
    double worst_fps;
    u32 worst_frame;
} Scene;

#define MAX_SCENES 64
static Scene scenes[MAX_SCENES];
static int scene_count, cur_scene = -1;

static const char *scene_name(int i, char *buf, size_t size) {
    if (i < 0) return "(aucune)";
    size_t n = 0;
    buf[0] = 0;
    for (int b = 0; b < 64; b++)
        if (scenes[i].mask >> b & 1) n += (size_t)snprintf(buf + n, size > n ? size - n : 0, "%sov%03d", n ? "+" : "", b);
    if (!n) snprintf(buf, size, "(sans overlay)");
    return buf;
}

static int find_scene(u64 mask) {
    for (int i = 0; i < scene_count; i++)
        if (scenes[i].mask == mask) return i;
    if (scene_count == MAX_SCENES) return MAX_SCENES - 1;   /* full: the last one gathers the rest */
    Scene *s = &scenes[scene_count];
    memset(s, 0, sizeof *s);
    s->mask = mask;
    s->first_frame = (u32)g_frame;
    s->worst_fps = 1e9;
    char name[400];
    LOGI("diag", "nouvelle scène %d : %s", scene_count, scene_name(scene_count, name, sizeof name));
    return scene_count++;
}

/* ---------------------------------------------------------------------------------------------
 * Counters */

void diag_new_frame_slow(DiagCounter *c) {
    if (c->frames++ == 0) {
        c->first = (u32)g_frame;
        c->scene = cur_scene < 0 ? 0 : (u32)cur_scene;
    }
    c->last = (u32)g_frame;
    c->seen_frame = (u32)g_frame + 1;
}

typedef struct {
    bool used;
    u8 kind;
    u32 key;
    u64 count, ticks;
    u32 first, last, scene;
    char desc[100];
} Named;
#define NAMED_SIZE 512
static Named named[NAMED_SIZE];
static int named_used;

static const char *const named_kinds[DN_COUNT] = {
    [DN_INTERP] = "code interprété (pas de fonction recompilée)",
    [DN_IO_READ] = "registre inconnu lu",
    [DN_IO_WRITE] = "registre inconnu écrit",
    [DN_UNMAPPED] = "accès hors mémoire (page de 4 Kio)",
    [DN_ARM7] = "ARM7 : canal PXI non géré",
    [DN_SND_CMD] = "son : commande",
    [DN_CARD] = "carte : commande inconnue",
};

static void named_describe(Named *n) {
    switch (n->kind) {
    case DN_INTERP: snprintf(n->desc, sizeof n->desc, "%s", dispatch_describe(n->key)); break;
    case DN_SND_CMD: {
        static const char *const snd[] = {
            "START_SEQ", "STOP_SEQ", "PREPARE_SEQ", "START_PREPARED_SEQ", "PAUSE_SEQ", "SKIP_SEQ",
            "PLAYER_PARAM", "TRACK_PARAM", "MUTE_TRACK", "ALLOCATABLE_CHANNEL", "PLAYER_LOCAL_VAR",
            "PLAYER_GLOBAL_VAR", "START_TIMER", "STOP_TIMER", "SETUP_CHANNEL_PCM", "SETUP_CHANNEL_PSG",
            "SETUP_CHANNEL_NOISE", "SETUP_CAPTURE", "SETUP_ALARM", "CHANNEL_TIMER", "CHANNEL_VOLUME",
            "CHANNEL_PAN", "SURROUND_DECAY", "MASTER_VOLUME", "MASTER_PAN", "OUTPUT_SELECTOR",
            "LOCK_CHANNEL", "UNLOCK_CHANNEL", "STOP_UNLOCKED_CHANNEL", "SHARED_WORK", "INVALIDATE_SEQ",
            "INVALIDATE_BANK", "INVALIDATE_WAVE", "READ_DRIVER_INFO",
        };
        snprintf(n->desc, sizeof n->desc, "%u %s", n->key, n->key < sizeof snd / sizeof snd[0] ? snd[n->key] : "?");
        break;
    }
    case DN_ARM7: snprintf(n->desc, sizeof n->desc, "canal %u", n->key); break;
    case DN_CARD: snprintf(n->desc, sizeof n->desc, "%02X", n->key); break;
    default: snprintf(n->desc, sizeof n->desc, "%08X", n->key); break;
    }
}

void diag_named(int kind, u32 key, u64 ticks) {
    u32 h = ((key * 2654435761u) ^ (u32)kind * 0x9E37u) & (NAMED_SIZE - 1);
    for (int probe = 0; probe < NAMED_SIZE; probe++, h = (h + 1) & (NAMED_SIZE - 1)) {
        Named *n = &named[h];
        if (n->used && n->kind == kind && n->key == key) {
            n->count++;
            n->ticks += ticks;
            n->last = (u32)g_frame;
            return;
        }
        if (!n->used) {
            if (named_used >= NAMED_SIZE * 3 / 4) return;   /* full enough: the rest is dropped */
            named_used++;
            n->used = true;
            n->kind = (u8)kind;
            n->key = key;
            n->count = 1;
            n->ticks = ticks;
            n->first = n->last = (u32)g_frame;
            n->scene = cur_scene < 0 ? 0 : (u32)cur_scene;
            named_describe(n);
            return;
        }
    }
}

/* ---------------------------------------------------------------------------------------------
 * Speed */

static u64 last_tick, wait_ticks;
static u64 prof_last[PROF_COUNT], halted_last, count_last[DIAG_COUNT];
static struct {
    u32 frames, drawn, late;
    u64 ticks, busy, prof[PROF_COUNT], halted, polys;
    u32 swaps;
    u64 r3d_ticks, r3d_max;
    u32 r3d_frames;
    R3dStats r3d;
} sec;

void diag_wait(u64 ticks) { wait_ticks += ticks; }

void diag_prof_reset(void) {
    memset(prof_last, 0, sizeof prof_last);
    halted_last = 0;
}

void diag_3d_frame(u32 polygons, u32 vertices) {
    if (cur_scene < 0) return;
    Scene *s = &scenes[cur_scene];
    s->swaps++;
    if (polygons > s->max_polygons) s->max_polygons = polygons;
    if (vertices > s->max_vertices) s->max_vertices = vertices;
}

static R3dStats r3d_window;
R3dStats *diag_r3d_window(void) { return &r3d_window; }

static double ms(u64 ticks, u32 frames) {
    return frames ? (double)ticks * 1000.0 / (double)g_host_tick_hz / frames : 0.0;
}

static void speed_second(void) {
    render3d_take_stats(&sec.r3d);
    r3d_window.prep += sec.r3d.prep;
    r3d_window.gpu += sec.r3d.gpu;
    r3d_window.gpu_frames += sec.r3d.gpu_frames;
    sec.r3d_ticks = sec.r3d.ticks;
    sec.r3d_frames = sec.r3d.frames;
    sec.r3d_max = sec.r3d.max;
    if (cur_scene >= 0) {
        Scene *s = &scenes[cur_scene];
        s->r3d_ticks += sec.r3d_ticks;
        s->r3d_frames += sec.r3d_frames;
        if (sec.r3d_max > s->r3d_max) s->r3d_max = sec.r3d_max;
        s->r3d.gpu_frames += sec.r3d.gpu_frames;
        s->r3d.prep += sec.r3d.prep;
        s->r3d.gpu += sec.r3d.gpu;
        s->r3d.after += sec.r3d.after;
        s->r3d.batches += sec.r3d.batches;
        s->r3d.splits += sec.r3d.splits;
        s->r3d.draw += sec.r3d.draw;
        s->r3d.split += sec.r3d.split;
    }
    if (!speed_file || !sec.frames) return;
    double secs = (double)sec.ticks / (double)g_host_tick_hz;
    double fps = secs > 0 ? sec.frames / secs : 0, shown = secs > 0 ? sec.drawn / secs : 0;
    double load = 100.0 * (double)sec.busy / (double)g_host_tick_hz / (sec.frames / DS_FPS);
    u64 parts = sec.prof[PROF_GPU2D] + sec.prof[PROF_GPU3D] + sec.prof[PROF_PRESENT] + sec.prof[PROF_INTERP];
    double ds = 100.0 - 100.0 * (double)sec.halted / ((double)sec.frames * CYCLES_PER_FRAME);
    out(speed_file, "vitesse.csv", "%llu,%d,%.1f,%.1f,%.0f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.0f,%u,%u,%llu,%u,%.2f,%.2f\n",
            (unsigned long long)g_frame, cur_scene, fps, shown, load, ms(sec.busy, sec.frames),
            ms(sec.busy > parts ? sec.busy - parts : 0, sec.frames), ms(sec.prof[PROF_GPU2D], sec.frames),
            ms(sec.prof[PROF_GPU3D], sec.frames), ms(sec.prof[PROF_PRESENT], sec.frames),
            ms(sec.prof[PROF_INTERP], sec.frames), ds < 0 ? 0 : ds, sec.late, sec.swaps,
            sec.swaps ? (unsigned long long)(sec.polys / sec.swaps) : 0ull, sec.r3d_frames,
            ms(sec.r3d_ticks, sec.r3d_frames), ms(sec.r3d_max, 1));
    if (cur_scene >= 0 && fps < scenes[cur_scene].worst_fps) {
        scenes[cur_scene].worst_fps = fps;
        scenes[cur_scene].worst_frame = (u32)g_frame;
    }
}

/* ---------------------------------------------------------------------------------------------
 * Report */

typedef struct {
    u32 frame;
    char why[40], file[40];
} Capture;
static Capture captures[100];
static int capture_count;

#ifdef __3DS__
/* rapport.txt, replaced whole (a reader never sees half of it). */
static void write_report_file(const char *data, size_t len) {
    FILE *f = open_in_dir("rapport.txt.tmp", "w");
    if (!f) return;
    fwrite(data, 1, len, f);
    fclose(f);
    char from[800], to[800];
    snprintf(from, sizeof from, "%s/rapport.txt.tmp", dir);
    snprintf(to, sizeof to, "%s/rapport.txt", dir);
    remove(to);
    rename(from, to);
}
#endif

static void build_report(const char *end);

/* The report, on the writer thread every 10 seconds (report_soon), at once otherwise. The last
 * one (`end`) replaces any one still waiting to be written, so that it stays the last. */
static void write_report(const char *end) {
#ifdef __3DS__
    if (io_ready) {
        LightLock_Lock(&report_lock);
        if (end) {
            LightLock_Lock(&io_lock);
            LightLock_Lock(&pend_lock);
            free(pend_report);
            pend_report = NULL;
            LightLock_Unlock(&pend_lock);
            report_wanted = false;
            build_report(end);
            LightLock_Unlock(&io_lock);
        } else {
            build_report(NULL);
        }
        LightLock_Unlock(&report_lock);
        return;
    }
#endif
    build_report(end);
}

static void report_soon(void) {
#ifdef __3DS__
    if (io_ready) {
        report_wanted = true;
        LightEvent_Signal(&io_event);
        return;
    }
#endif
    write_report(NULL);
}

static void build_report(const char *end) {
    if (!active) return;
#ifdef __3DS__
    /* written in memory: the card is the writer thread's business, and the PC gets it from here */
    char *mem = NULL;
    size_t mem_len = 0;
    FILE *f = io_ready && !end ? open_memstream(&mem, &mem_len) : NULL;
    bool in_memory = f != NULL;
    if (!f) f = open_in_dir("rapport.txt.tmp", "w");
#else
    FILE *f = open_in_dir("rapport.txt.tmp", "w");
#endif
    if (!f) return;
    char name[400], cmds[1600];
    double secs = (double)g_frame / DS_FPS;
    fprintf(f, "dqix3ds : rapport de session\n\n");
    fprintf(f, "Session %s, %s, Dragon Quest IX version %s (%s)\n", session_name, platform_name, g_version.name,
            g_version.code);
    fprintf(f, "Écrit à l'image %llu (%d min %02d s de jeu DS)%s%s\n", (unsigned long long)g_frame, (int)secs / 60,
            (int)secs % 60, end ? " ; " : "", end ? end : "");
    fprintf(f, "Rejouer sur PC : python dqix3ds.py replay <ce dossier>\n");

    fprintf(f, "\n== Ce que le jeu utilise et qui manque ou reste partiel (par ordre d'apparition) ==\n");
    fprintf(f, "%-9s %-9s %-9s %-14s  %s\n", "1re img", "dern.", "images", "nombre", "quoi (scène de la 1re fois)");
    bool done[DIAG_COUNT] = {false};
    for (;;) {
        int best = -1;
        for (int i = 0; i < DIAG_COUNT; i++)
            if (!done[i] && !is_stat(i) && g_diag[i].frames && (best < 0 || g_diag[i].first < g_diag[best].first)) best = i;
        if (best < 0) break;
        done[best] = true;
        const DiagCounter *c = &g_diag[best];
        fprintf(f, "%-9u %-9u %-9u %-14llu  %s (%s)\n", c->first, c->last, c->frames, (unsigned long long)c->count,
                counter_names[best], scene_name((int)c->scene, name, sizeof name));
    }
    gpu3d_describe(cmds, sizeof cmds);
    if (cmds[0]) fprintf(f, "\nCommandes 3D reçues : %s\n", cmds);
    render3d_describe(cmds, sizeof cmds);
    fprintf(f, "Rendu 3D : %s\n", cmds);
    cart_describe(cmds, sizeof cmds);
    fprintf(f, "Cartouche : %s\n", cmds);
    {
        double copy_ms, copy_kib;
        gpu2d_copy_stats(&copy_ms, &copy_kib);
        if (copy_kib > 0)
            fprintf(f, "2D : mémoire graphique copiée à chaque VBlank pour être dessinée pendant l'image suivante : "
                    "%.0f Kio, %.2f ms ; images non dessinées : %llu sans nouvelle image 3D, %llu le fil de la 2D étant "
                    "encore sur la précédente\n",
                    copy_kib, copy_ms, (unsigned long long)gpu2d_sync_skips(), (unsigned long long)gpu2d_busy_drops());
    }
#ifdef __3DS__
    if (io_ready)
        fprintf(f, "Fichiers de la session : écrits sur la carte SD par un fil à part (cœur %d), %llu fois, "
                "%.1f ms en moyenne, pire %.1f ms (sans faire attendre le jeu)\n", io_core,
                (unsigned long long)io_rounds, io_rounds ? (double)io_ticks / io_rounds * 1000.0 / SYSCLOCK_ARM11 : 0.0,
                (double)io_worst * 1000.0 / SYSCLOCK_ARM11);
#endif
#ifdef __3DS__
    platform_smoothness(cmds, sizeof cmds);
    fprintf(f, "Fluidité sur la session : %s\n", cmds);
    platform_sound_describe(cmds, sizeof cmds);
    fprintf(f, "Son : %s\n", cmds);
    sampler_report(f);
#endif

    fprintf(f, "\n== Détails, par ordre d'apparition ==\n");
    fprintf(f, "%-9s %-9s %-12s %-10s  %s\n", "1re img", "dern.", "nombre", "temps ms", "quoi");
    static bool ndone[NAMED_SIZE];
    memset(ndone, 0, sizeof ndone);
    for (;;) {
        int best = -1;
        for (int i = 0; i < NAMED_SIZE; i++)
            if (named[i].used && !ndone[i] && (best < 0 || named[i].first < named[best].first)) best = i;
        if (best < 0) break;
        ndone[best] = true;
        const Named *n = &named[best];
        fprintf(f, "%-9u %-9u %-12llu %-10.1f  %s : %s (%s)\n", n->first, n->last, (unsigned long long)n->count,
                (double)n->ticks * 1000.0 / (double)g_host_tick_hz, named_kinds[n->kind], n->desc,
                scene_name((int)n->scene, name, sizeof name));
    }

    fprintf(f, "\n== Vitesse par scène ==\n");
    fprintf(f, "img/s : images DS par seconde réelle (59,8 = vitesse d'origine) ; affichées : celles dessinées.\n");
    fprintf(f, "charge : temps de travail / temps d'une image DS (plus de 100 %% = trop lent).\n");
    fprintf(f, "ms par image : jeu (code du jeu et le reste), 2D, 3D, affichage, interpréteur.\n");
    fprintf(f, "DS occupée : part du temps où le processeur de la DS ne dort pas (100 %% : le jeu est à sa limite).\n");
    fprintf(f, "dessin 3D : temps pour dessiner une image 3D (sur le troisième cœur de la New 3DS, il ne compte pas dans la charge).\n");
    for (int i = 0; i < scene_count; i++) {
        const Scene *s = &scenes[i];
        if (!s->frames) continue;
        double secs_s = (double)s->ticks / (double)g_host_tick_hz;
        u64 parts = s->prof[PROF_GPU2D] + s->prof[PROF_GPU3D] + s->prof[PROF_PRESENT] + s->prof[PROF_INTERP];
        double ds = 100.0 - 100.0 * (double)s->halted / ((double)s->frames * CYCLES_PER_FRAME);
        fprintf(f, "\nscène %d : %s\n", i, scene_name(i, name, sizeof name));
        fprintf(f, "  %u images à partir de l'image %u ; %.1f img/s, %.1f affichées/s ; %u images en retard\n", s->frames,
                s->first_frame, secs_s > 0 ? s->frames / secs_s : 0, secs_s > 0 ? (s->frames - s->skipped) / secs_s : 0,
                s->late);
        fprintf(f, "  charge %.0f %% (%.2f ms/image) : jeu %.2f, 2D %.2f, 3D %.2f, affichage %.2f, interpréteur %.2f ; "
                   "DS occupée %.0f %%\n",
                100.0 * ms(s->busy, s->frames) / (1000.0 / DS_FPS), ms(s->busy, s->frames),
                ms(s->busy > parts ? s->busy - parts : 0, s->frames), ms(s->prof[PROF_GPU2D], s->frames),
                ms(s->prof[PROF_GPU3D], s->frames), ms(s->prof[PROF_PRESENT], s->frames),
                ms(s->prof[PROF_INTERP], s->frames), ds < 0 ? 0 : ds);
        if (s->worst_fps < 1e8) fprintf(f, "  pire seconde : %.1f img/s (image %u)\n", s->worst_fps, s->worst_frame);
        if (s->swaps)
            fprintf(f, "  3D : %.1f images 3D par seconde de jeu DS, %.0f polygones par image 3D (max %u, sommets max %u)\n",
                    s->swaps * DS_FPS / s->frames, (double)s->counts[DIAG_3D_POLY] / s->swaps, s->max_polygons,
                    s->max_vertices);
        if (s->r3d_frames)
            fprintf(f, "  dessin 3D : %u images, %.2f ms par image (pire %.2f ms)\n", s->r3d_frames,
                    ms(s->r3d_ticks, s->r3d_frames), ms(s->r3d_max, 1));
        if (s->r3d.gpu_frames) {
            u32 n = s->r3d.gpu_frames;
            fprintf(f, "    par la puce graphique : préparation %.2f ms (dont lots envoyés %.2f ms, polygones à trous "
                       "%.2f ms), attente de la puce %.2f ms, relecture (contours, brouillard, conversion) %.2f ms ; "
                       "%.0f lots et %.0f polygones à trous par image\n",
                    ms(s->r3d.prep, n), ms(s->r3d.draw, n), ms(s->r3d.split, n), ms(s->r3d.gpu, n),
                    ms(s->r3d.after, n), (double)s->r3d.batches / n, (double)s->r3d.splits / n);
        }
        bool any = false;
        for (int c = 0; c < DIAG_COUNT; c++)
            if (s->counts[c] && !is_stat(c)) {
                if (!any) fprintf(f, "  manques :");
                fprintf(f, "%s %s %llu", any ? "," : "", counter_names[c], (unsigned long long)s->counts[c]);
                any = true;
            }
        if (any) fprintf(f, "\n");
    }

    fprintf(f, "\n== Captures ==\n");
    if (!capture_count) fprintf(f, "(aucune : sur la console, toucher l'écran du bas à droite de l'image ; F12 sur PC)\n");
    for (int i = 0; i < capture_count; i++)
        fprintf(f, "n° %d, image %u (%s) : %s.png, %s.bin\n", i + 1, captures[i].frame, captures[i].why,
                captures[i].file, captures[i].file);
    fprintf(f, "\nEmpreintes de la mémoire pour le rejeu : empreintes.txt ; vitesse seconde par seconde : vitesse.csv\n");
    fclose(f);
#ifdef __3DS__
    if (in_memory) {
        if (!mem) return;
        live_whole("rapport.txt", mem, mem_len);
        LightLock_Lock(&pend_lock);
        free(pend_report);
        pend_report = mem;
        pend_report_len = mem_len;
        LightLock_Unlock(&pend_lock);
        LightEvent_Signal(&io_event);
        return;
    }
#endif
    char from[800], to[800];
    snprintf(from, sizeof from, "%s/rapport.txt.tmp", dir);
    snprintf(to, sizeof to, "%s/rapport.txt", dir);
    remove(to);
    rename(from, to);
    live_file("rapport.txt");
}

static void flush_all(void) {
    session_flush(keys_file);
    session_flush(speed_file);
    session_flush(hash_file);
}

/* FNV-1a over the words of main RAM: the same run gives the same values on every platform.
 * Since 2026-12-20, a sixteenth of it at each of the 16 frames from a multiple of 600 on (the
 * line keeps that multiple): read at once, the 4 MiB held a picture on the console's screens.
 * Sessions recorded before (no "empreintes=morceaux" in session.txt) are replayed with
 * DQIX_HASH_WHOLE, the whole RAM at the multiple of 600. */
#define HASH_PIECES 16
static bool hash_whole;
static u32 hash_acc;

static u32 ram_hash_part(u32 h, u32 piece, u32 pieces) {
    const u32 *p = (const u32 *)g_main_ram;
    u32 words = MAIN_RAM_SIZE / 4 / pieces;
    for (u32 i = piece * words, e = i + words; i < e; i++) h = (h ^ p[i]) * 0x01000193u;
    return h;
}

void diag_frame(void) {
    if (!active) return;
    u64 now = host_ticks();
    cur_scene = find_scene(g_overlay_mask);
    Scene *s = &scenes[cur_scene];
    if (last_tick) {
        u64 elapsed = now - last_tick;
        u64 busy = elapsed > wait_ticks ? elapsed - wait_ticks : 0;
        bool drawn = !g_gpu2d_skip;
        bool late = busy > (u64)((double)g_host_tick_hz / DS_FPS);
        s->frames++;
        s->ticks += elapsed;
        s->busy += busy;
        if (!drawn) s->skipped++;
        if (late) s->late++;
        sec.frames++;
        sec.drawn += drawn;
        sec.late += late;
        sec.ticks += elapsed;
        sec.busy += busy;
        for (int i = 0; i < PROF_COUNT; i++) {
            u64 d = g_prof_ticks[i] - prof_last[i];
            prof_last[i] = g_prof_ticks[i];
            s->prof[i] += d;
            sec.prof[i] += d;
        }
        u64 h = g_halted_cycles - halted_last;
        halted_last = g_halted_cycles;
        s->halted += h;
        sec.halted += h;
    }
    for (int c = 0; c < DIAG_COUNT; c++) {
        u64 d = g_diag[c].count - count_last[c];
        count_last[c] = g_diag[c].count;
        s->counts[c] += d;
        if (c == DIAG_3D_POLY) sec.polys += d;
        if (c == DIAG_3D_SWAP) sec.swaps += (u32)d;
    }
    last_tick = now;
    wait_ticks = 0;

    if (sec.frames >= 60) {
        speed_second();
        memset(&sec, 0, sizeof sec);
    }
    u32 phase = (u32)(g_frame % REPORT_EVERY);
    if (hash_whole) {
        if (phase == 0)
            out(hash_file, "empreintes.txt", "%llu %08X\n", (unsigned long long)g_frame,
                ram_hash_part(0x811C9DC5u, 0, 1));
    } else if (phase < HASH_PIECES && g_frame >= REPORT_EVERY) {
        hash_acc = ram_hash_part(phase ? hash_acc : 0x811C9DC5u, phase, HASH_PIECES);
        if (phase == HASH_PIECES - 1)
            out(hash_file, "empreintes.txt", "%llu %08X\n", (unsigned long long)(g_frame - phase), hash_acc);
    }
    if (phase == 0) {
        flush_all();
        report_soon();
    }
}

/* ---------------------------------------------------------------------------------------------
 * Inputs */

static u32 in_buttons;
static bool in_touch;
static int in_x, in_y, in_stick = -1;

void diag_input(u32 buttons, bool touching, int x, int y, int stick) {
    if (!keys_file) return;
    if (!touching) x = y = 0;
    if (stick < 0) stick = -1;
    if (buttons == in_buttons && touching == in_touch && x == in_x && y == in_y && stick == in_stick) return;
    in_buttons = buttons;
    in_touch = touching;
    in_x = x;
    in_y = y;
    in_stick = stick;
    static const char *const names[] = {"A", "B", "SELECT", "START", "RIGHT", "LEFT", "UP", "DOWN", "R", "L", "X", "Y"};
    char line[160];
    int n = snprintf(line, sizeof line, "%llu:", (unsigned long long)g_frame);
    bool first = true;
    for (int b = 0; b < 12; b++)
        if (buttons >> b & 1) {
            n += snprintf(line + n, sizeof line - (size_t)n, "%s%s", first ? "" : "+", names[b]);
            first = false;
        }
    if (touching) {
        n += snprintf(line + n, sizeof line - (size_t)n, "%sTOUCH@%d/%d", first ? "" : "+", x, y);
        first = false;
    }
    if (stick >= 0) n += snprintf(line + n, sizeof line - (size_t)n, "%sSTICK@%d", first ? "" : "+", stick);
    out(keys_file, "touches.txt", "%s\n", line);
}

/* ---------------------------------------------------------------------------------------------
 * Captures */

int diag_capture(const char *why) {
    if (!active || capture_count >= (int)(sizeof captures / sizeof captures[0])) return 0;
    Capture *c = &captures[capture_count];
    c->frame = (u32)g_frame;
    snprintf(c->why, sizeof c->why, "%s", why);
    snprintf(c->file, sizeof c->file, "capture_%02d_%06llu", capture_count + 1, (unsigned long long)g_frame);
    char path[800];
    snprintf(path, sizeof path, "%s/%s.png", dir, c->file);
    if (!png_write_screens(path)) return 0;
    snprintf(path, sizeof path, "%s/%s.bin", dir, c->file);
    FILE *f = fopen(path, "wb");
    if (f) {   /* VRAM, palettes, OAM, then the registers 0x04000000-0x04001FFF */
        fwrite(g_vram, 1, sizeof g_vram, f);
        fwrite(g_palette, 1, 0x800, f);
        fwrite(g_oam, 1, 0x800, f);
        for (u32 off = 0; off < 0x2000; off += 2) {
            u16 v = (u16)io_reg16(off);
            fwrite(&v, 2, 1, f);
        }
        fclose(f);
    }
    capture_count++;
    char live_name[64];
    snprintf(live_name, sizeof live_name, "%s.png", c->file);
    live_file(live_name);
    snprintf(live_name, sizeof live_name, "%s.bin", c->file);
    live_file(live_name);
    LOGI("diag", "capture %d à l'image %llu (%s)", capture_count, (unsigned long long)g_frame, why);
    gpu2d_describe();
    out(keys_file, "touches.txt", "# capture %d image %llu\n", capture_count, (unsigned long long)g_frame);
    flush_all();
    log_flush();
    report_soon();
    return capture_count;
}

/* ---------------------------------------------------------------------------------------------
 * Session */

bool diag_is_session_name(const char *n) {
    /* 2026-12-20_14h03m22, maybe followed by _2 ... */
    static const char pat[] = "dddd-dd-dd_ddhddmdd";
    for (int i = 0; pat[i]; i++) {
        if (!n[i]) return false;
        if (pat[i] == 'd' ? (n[i] < '0' || n[i] > '9') : n[i] != pat[i]) return false;
    }
    return true;
}

static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* Deletes the oldest session folders, keeping KEEP_SESSIONS - 1 (the new one comes next). */
static void prune_sessions(const char *base) {
    DIR *d = opendir(base);
    if (!d) return;
    char *list[256];
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) && n < 256)
        if (diag_is_session_name(e->d_name)) list[n++] = strdup(e->d_name);
    closedir(d);
    qsort(list, (size_t)n, sizeof list[0], cmp_str);
    for (int i = 0; i < n; i++) {
        if (i < n - (KEEP_SESSIONS - 1)) {
            char path[700], file[1000];
            snprintf(path, sizeof path, "%s/%s", base, list[i]);
            DIR *sd = opendir(path);
            if (sd) {
                while ((e = readdir(sd))) {
                    if (e->d_name[0] == '.') continue;
                    snprintf(file, sizeof file, "%s/%s", path, e->d_name);
                    remove(file);
                }
                closedir(sd);
            }
            rmdir(path);
        }
        free(list[i]);
    }
}

static void copy_file(const char *from, const char *to) {
    FILE *in = fopen(from, "rb");
    if (!in) return;
    FILE *out = fopen(to, "wb");
    if (out) {
        static char buf[0x10000];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
        fclose(out);
    }
    fclose(in);
}

const char *diag_open(const DiagStart *st) {
    char base[600];
    snprintf(base, sizeof base, "%.590s/diag", st->base_dir);
    MAKE_DIR(base);
    prune_sessions(base);

    int y, mo, d, h, mi, s, wd;
    diag_civil(st->clock, &y, &mo, &d, &h, &mi, &s, &wd);
    snprintf(session_name, sizeof session_name, "%04d-%02d-%02d_%02dh%02dm%02d", y, mo, d, h, mi, s);
    snprintf(dir, sizeof dir, "%s/%s", base, session_name);
    for (int k = 2; MAKE_DIR(dir) != 0 && k < 100; k++) {
        snprintf(session_name + 19, sizeof session_name - 19, "_%d", k);
        snprintf(dir, sizeof dir, "%s/%s", base, session_name);
    }
    snprintf(platform_name, sizeof platform_name, "%s", st->platform);

    FILE *f = open_in_dir("session.txt", "w");
    if (!f) {
        LOGW("diag", "impossible de créer le dossier de diagnostic %s", dir);
        return NULL;
    }
    fprintf(f, "# dqix3ds : début de la session, pour la rejouer sur PC (python dqix3ds.py replay <ce dossier>)\n");
    fprintf(f, "plateforme=%s\n", st->platform);
    fprintf(f, "jeu=%s\n", g_version.code);   /* the version of the game: replay takes the same ROM */
    fprintf(f, "horloge=%04d-%02d-%02d %02d:%02d:%02d\n", y, mo, d, h, mi, s);
    fprintf(f, "langue=%d\n", st->language);
    fprintf(f, "son=canaux\n");   /* the 16 channels play (older sessions: "durees", the sequences' lengths only) */
    hash_whole = getenv("DQIX_HASH_WHOLE") != NULL;   /* (replay of an older session) */
    if (!hash_whole) fprintf(f, "empreintes=morceaux\n");   /* RAM hashed in 16 pieces (ram_hash_part) */
    fprintf(f, "nom=");
    for (int i = 0; i < 10 && st->user_name && st->user_name[i]; i++) fprintf(f, "%04X", st->user_name[i]);
    fprintf(f, "\n");
    FILE *sv = st->save_path ? fopen(st->save_path, "rb") : NULL;
    if (sv) {
        fclose(sv);
        char to[800];
        snprintf(to, sizeof to, "%s/sauvegarde_debut.sav", dir);
        copy_file(st->save_path, to);
        fprintf(f, "sauvegarde=sauvegarde_debut.sav\n");
    } else {
        fprintf(f, "sauvegarde=\n");
    }
    fclose(f);

    keys_file = open_in_dir("touches.txt", "w");
    hash_file = open_in_dir("empreintes.txt", "w");
    speed_file = open_in_dir("vitesse.csv", "w");
    int head = speed_file ? fprintf(speed_file, "image,scène,img/s,affichées/s,charge %%,ms travail,ms jeu,ms 2D,ms 3D,ms affichage,"
                                    "ms interpréteur,DS occupée %%,images en retard,images 3D,polygones par image 3D,"
                                    "images 3D dessinées,ms par dessin 3D,pire dessin 3D ms\n") : 0;
    session_track(keys_file, "touches.txt", 0);
    session_track(hash_file, "empreintes.txt", 0);
    session_track(speed_file, "vitesse.csv", head > 0 ? (size_t)head : 0);
    active = opened = true;
    LOGI("diag", "session %s", dir);
#ifdef __3DS__
    session_io_start();
#endif
    return dir;
}

/* (the session once closed keeps its name and its folder: the end screen still sends them) */
const char *diag_session_name(void) { return opened ? session_name : NULL; }
const char *diag_session_dir(void) { return opened ? dir : NULL; }
void diag_flush(void) {
#ifdef __3DS__
    if (io_ready) {
        session_sync();
        return;
    }
#endif
    flush_all();
}

void diag_close(const char *why) {
    if (!active) return;
    speed_second();
    write_report(why);
    active = false;
    session_forget(keys_file);
    session_forget(speed_file);
    session_forget(hash_file);
    if (keys_file) fclose(keys_file);
    if (speed_file) fclose(speed_file);
    if (hash_file) fclose(hash_file);
    keys_file = speed_file = hash_file = NULL;
}
