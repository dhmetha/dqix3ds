/* Sampling profiler of the console (New 3DS): a thread on the third core looks 2000 times a
 * second at what the game's thread is running: g_prof_fn, the generated function (set by its
 * L(), recomp.py) or a phase of the runtime (PROF_PHASE). The session report then lists where
 * the time goes (sampler_report), the measure that matters for the speed on the console.
 * It also notes what the third core itself was doing (g_core2_2d, g_core2_3d): the sampler
 * stops the thread that runs there, so the marks of that thread are the ones that count. */

#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dispatch.h"
#include "runtime.h"
#include "sampler.h"

#define SLOTS 16384   /* functions and phases seen; a power of two */

typedef struct {
    u32 key;     /* g_prof_fn */
    u32 count;
} Slot;

static Slot slots[SLOTS];
static volatile u32 total, lost;

/* The last 2 seconds of samples, each with the number of the frame it fell in (g_frame_seq),
 * so that a frame that took long can be explained (sampler_frame_top). */
#define RING 4096
static u32 ring_key[RING];
static u16 ring_seq[RING];
static volatile u32 ring_pos;
volatile u32 g_frame_seq;
static u32 core2[C2_COUNT];
static volatile u32 by_phase[PH_COUNT];
static Thread thread;

static void sampler_main(void *arg) {
    (void)arg;
    for (;;) {
        svcSleepThread(500000);   /* 0.5 ms: each look also costs the third core a thread switch */
        /* the 3D's thread, when it computes, is the one running (higher priority) */
        u8 d3 = g_core2_3d, d2 = g_core2_2d;
        u8 a = g_core2_geo ? C2_3D_GEOMETRY : (d3 == C2_3D_POLYGONS || d3 == C2_3D_AFTER) ? d3 : d2 != C2_IDLE ? d2 : d3;
        if (a < C2_COUNT) core2[a]++;
        u32 k = (u32)(uintptr_t)g_prof_fn;
        u32 rp = ring_pos;
        ring_key[rp & (RING - 1)] = k;
        by_phase[k < PH_COUNT ? k : 0]++;
        ring_seq[rp & (RING - 1)] = (u16)g_frame_seq;
        __atomic_store_n(&ring_pos, rp + 1, __ATOMIC_RELEASE);
        u32 h = (k * 2654435761u) >> 18;
        for (u32 probe = 0;; probe++, h = (h + 1) & (SLOTS - 1)) {
            if (slots[h].key == k || (!slots[h].key && !slots[h].count)) {
                slots[h].key = k;
                slots[h].count++;
                break;
            }
            if (probe == 64) {
                lost++;
                break;
            }
        }
        total++;
    }
}

void sampler_console_start(void) {
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    /* above the 2D, 3D and geometry threads of the same core: it only wakes to look */
    thread = threadCreate(sampler_main, NULL, 0x1000, prio - 2, 2, true);
    if (thread) LOGI("profil", "échantillonneur sur le troisième cœur : le rapport dira où va le temps");
}

static const char *const phase_names[PH_COUNT] = {
    [0] = "code du jeu (fonction pas encore notée)",
    [PH_GPU3D] = "géométrie 3D (commandes du jeu, gpu3d.c)",
    [PH_GPU2D] = "2D : registres des lignes (gpu2d_line)",
    [PH_WAIT_2D] = "attente de la 2D du troisième cœur",
    [PH_VBLANK] = "VBlank : affichage, entrées, rapports",
    [PH_WAIT_VBLANK] = "attente de la VBlank (temps libre)",
    [PH_INTERP] = "interpréteur",
    [PH_EVENTS] = "événements du DS (lignes, timers, DMA)",
    [PH_WAIT_GEO] = "attente de la géométrie 3D du troisième cœur",
    [PH_GEO_MATRIX] = "géométrie 3D : matrices",
    [PH_GEO_VERTEX] = "géométrie 3D : sommets",
    [PH_GEO_POLYGON] = "géométrie 3D : polygones",
    [PH_GEO_LIGHT] = "géométrie 3D : éclairage",
};

void sampler_window(float *share) {
    static u32 last[PH_COUNT];
    u32 d[PH_COUNT], all = 0;
    for (int i = 0; i < PH_COUNT; i++) {
        const u32 n = by_phase[i];
        d[i] = n - last[i];
        last[i] = n;
        all += d[i];
    }
    for (int i = 0; i < PH_COUNT; i++) share[i] = all ? 100.0f * (float)d[i] / (float)all : 0;
}

/* What the processor of the game's core does and waits for. It counts the cycles and two kinds of events at a
 * time: each pair gets two frames (one drawn by the game, one not) in turn. */
static const struct { const char *name; PerfCounterEvent event; } counters[] = {
    {"instr", PERFCOUNTEREVT_CORE_INST_EXECUTED},
    {"attente_code", PERFCOUNTEREVT_CORE_STALL_BY_LACK_OF_INST},
    {"attente_donnee", PERFCOUNTEREVT_CORE_STALL_BY_DATA_HAZARD},
    {"attente_lsu", PERFCOUNTEREVT_CORE_STALL_BY_LSU_FULL},
    {"defaut_code", PERFCOUNTEREVT_CORE_INST_CACHE_MISS},
    {"defaut_lecture", PERFCOUNTEREVT_CORE_DATA_CACHE_READ_MISS},
    {"defaut_ecriture", PERFCOUNTEREVT_CORE_DATA_CACHE_WRITE_MISS},
    {"lectures", PERFCOUNTEREVT_CORE_DATA_CACHE_READ},
    {"utlb_code", PERFCOUNTEREVT_CORE_INST_MICRO_TLB_MISS},
    {"utlb_donnee", PERFCOUNTEREVT_CORE_DATA_MICRO_TLB_MISS},
    {"tlb", PERFCOUNTEREVT_CORE_MAIN_TLB_MISS},
    {"ecritures", PERFCOUNTEREVT_CORE_DATA_CACHE_WRITE},
    {"sauts", PERFCOUNTEREVT_CORE_BRANCH_INST},
    {"sauts_rates", PERFCOUNTEREVT_CORE_BRANCH_MISS_PREDICTED},
};
#define PAIRS (sizeof counters / sizeof counters[0] / 2)
static u64 counted[PAIRS][3];   /* the two events, the cycles */
static u32 counted_frames[PAIRS], counter_frame;

static u32 counter_value(PerfCounterRegister reg) {
    u64 v = 0;
    svcControlPerformanceCounter(&v, PERFCOUNTEROP_GET_VALUE, reg, 0);
    return (u32)v;
}

void sampler_counters(int end) {
    static int state;   /* 0: not asked for yet; 1: counting; -1: refused */
    static u32 before[3];
    u64 out;
    if (state < 0) return;
    if (!state) {
        const Result r = svcControlPerformanceCounter(&out, PERFCOUNTEROP_ENABLE, 0, 0);
        state = R_SUCCEEDED(r) ? 1 : -1;
        LOGI("profil", "compteurs du processeur : %08lX", (unsigned long)r);
        if (state < 0) return;
    }
    const u32 pair = counter_frame / 2 % PAIRS;
    if (!end) {
        if (!(counter_frame & 1))
            for (u32 i = 0; i < 2; i++)
                svcControlPerformanceCounter(&out, PERFCOUNTEROP_SET_EVENT, PERFCOUNTERREG_CORE_COUNT_REG_0 + i, counters[2 * pair + i].event);
        for (u32 i = 0; i < 3; i++) before[i] = counter_value(PERFCOUNTERREG_CORE_COUNT_REG_0 + i);
        return;
    }
    for (u32 i = 0; i < 3; i++) counted[pair][i] += counter_value(PERFCOUNTERREG_CORE_COUNT_REG_0 + i) - before[i];
    counted_frames[pair]++;
    counter_frame++;
}

void sampler_counters_line(char *out, size_t size) {
    size_t len = 0;
    u64 cycles = 0;
    u32 frames = 0;
    for (u32 p = 0; p < PAIRS; p++) cycles += counted[p][2], frames += counted_frames[p];
    len += (size_t)snprintf(out, size, "cycles %.0f", frames ? (double)cycles / frames : 0);
    for (u32 i = 0; i < 2 * PAIRS && len < size; i++)
        len += (size_t)snprintf(out + len, size - len, " %s %.0f", counters[i].name,
                                counted_frames[i / 2] ? (double)counted[i / 2][i % 2] / counted_frames[i / 2] : 0);
    memset(counted, 0, sizeof counted);
    memset(counted_frames, 0, sizeof counted_frames);
}

#define TOP 60

/* The names of the TOP functions, in one pass over the tables: the report is written by the
 * game's thread every 10 seconds, it must stay short. */
static void name_top(const Slot *top, int n, char names[][160]) {
    for (int i = 0; i < n; i++) snprintf(names[i], 160, "code %08lX", (unsigned long)top[i].key);
    for (int m = 0; m < g_module_count; m++) {
        const GuestModule *mod = &g_modules[m];
        for (int f = 0; f < mod->func_count; f++) {
            u32 key = (u32)(uintptr_t)mod->funcs[f].fn;
            for (int i = 0; i < n; i++)
                if (top[i].key == key) {
                    snprintf(names[i], 160, "%s (%s %08lX)", mod->funcs[f].name ? mod->funcs[f].name : "?", mod->name,
                             (unsigned long)mod->funcs[f].addr);
                    break;
                }
        }
    }
}

/* "name (module address)" of a game function, or the name of a phase. */
static void name_key(u32 key, char *out, size_t size) {
    if (key < PH_COUNT) {
        snprintf(out, size, "%s", phase_names[key]);
        return;
    }
    snprintf(out, size, "code %08lX", (unsigned long)key);
    for (int m = 0; m < g_module_count; m++) {
        const GuestModule *mod = &g_modules[m];
        for (int f = 0; f < mod->func_count; f++)
            if ((u32)(uintptr_t)mod->funcs[f].fn == key) {
                snprintf(out, size, "%s (%s %08lX)", mod->funcs[f].name ? mod->funcs[f].name : "?", mod->name,
                         (unsigned long)mod->funcs[f].addr);
                return;
            }
    }
}

void sampler_frame_top(u32 seq, char *out, size_t size) {
    out[0] = 0;
    if (!thread) return;
    enum { KEYS = 48 };
    u32 keys[KEYS], counts[KEYS], n = 0, all = 0;
    u32 end = __atomic_load_n(&ring_pos, __ATOMIC_ACQUIRE);
    for (u32 i = end > RING ? end - RING : 0; i < end; i++) {
        if (ring_seq[i & (RING - 1)] != (u16)seq) continue;
        u32 k = ring_key[i & (RING - 1)], j = 0;
        all++;
        while (j < n && keys[j] != k) j++;
        if (j == n) {
            if (n == KEYS) continue;
            keys[n] = k;
            counts[n++] = 0;
        }
        counts[j]++;
    }
    if (!all) return;
    size_t len = 0;
    for (int t = 0; t < 3; t++) {
        u32 best = 0;
        for (u32 j = 1; j < n; j++)
            if (counts[j] > counts[best]) best = j;
        if (!n || !counts[best]) break;
        char name[160];
        name_key(keys[best], name, sizeof name);
        int w = snprintf(out + len, size - len, "%s%s %u %%", t ? ", " : "", name, (unsigned)(100 * counts[best] / all));
        if (w < 0 || (size_t)w >= size - len) break;
        len += (size_t)w;
        counts[best] = 0;
    }
}

void sampler_report(FILE *f) {
    u32 n = total;
    if (!thread || n < 100) return;
    /* the TOP game functions by count (insertion into a short sorted list), and the phases */
    static Slot top[TOP];
    static u32 phases[PH_COUNT];
    int ntop = 0;
    u32 game = 0;
    memset(phases, 0, sizeof phases);
    for (int i = 0; i < SLOTS; i++) {
        Slot sl = slots[i];
        if (!sl.count) continue;
        if (sl.key < PH_COUNT) {
            phases[sl.key] += sl.count;
            continue;
        }
        game += sl.count;
        if (ntop == TOP && sl.count <= top[TOP - 1].count) continue;
        int j = ntop < TOP ? ntop++ : TOP - 1;
        while (j > 0 && top[j - 1].count < sl.count) {
            top[j] = top[j - 1];
            j--;
        }
        top[j] = sl;
    }
    static char names[TOP][160];
    name_top(top, ntop, names);
    fprintf(f, "\n== Où va le temps du cœur du jeu (%lu échantillons, un toutes les 0,5 ms) ==\n", (unsigned long)n);
    fprintf(f, "%6.2f %%  code du jeu traduit (toutes les fonctions ci-dessous)\n", 100.0 * game / n);
    for (int p = 0; p < PH_COUNT; p++)
        if (phases[p]) fprintf(f, "%6.2f %%  %s\n", 100.0 * phases[p] / n, phase_names[p]);
    fprintf(f, "Fonctions du jeu les plus coûteuses (sans ce qu'elles appellent) :\n");
    for (int i = 0; i < ntop; i++) fprintf(f, "%6.2f %%  %s\n", 100.0 * top[i].count / n, names[i]);
    if (lost) fprintf(f, "(%lu échantillons perdus : table pleine)\n", (unsigned long)lost);
    static const char *const core2_names[C2_COUNT] = {
        [C2_IDLE] = "libre",
        [C2_2D_LINES] = "2D : lignes (le reste : luminosité, préparation)",
        [C2_2D_OBJS] = "2D : sprites et fenêtres",
        [C2_2D_BGS] = "2D : fonds et ligne 3D",
        [C2_2D_COMPOSE] = "2D : superposition, fond de couleur",
        [C2_2D_PAINT] = "2D : superposition, couches posées",
        [C2_2D_FINAL] = "2D : superposition, mélanges et effets",
        [C2_2D_PICTURES] = "2D : images vers les écrans de la console",
        [C2_3D_POLYGONS] = "3D : polygones et textures pour la puce graphique",
        [C2_3D_GPU] = "3D : attente de la puce graphique (libre)",
        [C2_3D_AFTER] = "3D : image relue, contours, brouillard, conversion",
        [C2_3D_GEOMETRY] = "3D : géométrie (commandes du jeu, gpu3d.c)",
    };
    fprintf(f, "Le troisième cœur :\n");
    for (int a = 0; a < C2_COUNT; a++)
        if (core2[a]) fprintf(f, "%6.2f %%  %s\n", 100.0 * core2[a] / n, core2_names[a]);
}
