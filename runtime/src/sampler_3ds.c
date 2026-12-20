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
static u32 core2[C2_COUNT];
static Thread thread;

static void sampler_main(void *arg) {
    (void)arg;
    for (;;) {
        svcSleepThread(500000);   /* 0.5 ms: each look also costs the third core a thread switch */
        u8 a = g_core2_2d;
        if (a == C2_IDLE) a = g_core2_3d;
        if (a < C2_COUNT) core2[a]++;
        u32 k = (u32)(uintptr_t)g_prof_fn;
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
    /* above the 2D and 3D threads of the same core: it only wakes to look */
    thread = threadCreate(sampler_main, NULL, 0x1000, prio - 2, 2, true);
    if (thread) LOGI("profil", "échantillonneur sur le troisième cœur : le rapport dira où va le temps");
}

static const char *const phase_names[PH_COUNT] = {
    [0] = "code du jeu (fonctions non notées : DQIX3DS_PROFILE_FUNCTIONS)",
    [PH_GPU3D] = "géométrie 3D (commandes du jeu, gpu3d.c)",
    [PH_GPU2D] = "2D : registres des lignes (gpu2d_line)",
    [PH_WAIT_2D] = "attente de la 2D du troisième cœur",
    [PH_VBLANK] = "VBlank : affichage, entrées, rapports",
    [PH_WAIT_VBLANK] = "attente de la VBlank (temps libre)",
    [PH_INTERP] = "interpréteur",
    [PH_EVENTS] = "événements du DS (lignes, timers, DMA)",
};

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
        [C2_2D_LINES] = "2D : lignes",
        [C2_2D_PICTURES] = "2D : images vers les écrans de la console",
        [C2_3D_POLYGONS] = "3D : polygones et textures pour la puce graphique",
        [C2_3D_GPU] = "3D : attente de la puce graphique (libre)",
        [C2_3D_AFTER] = "3D : image relue, contours, brouillard, conversion",
    };
    fprintf(f, "Le troisième cœur :\n");
    for (int a = 0; a < C2_COUNT; a++)
        if (core2[a]) fprintf(f, "%6.2f %%  %s\n", 100.0 * core2[a] / n, core2_names[a]);
}
