/* Check of the interpreter against the recompiled code: the same functions, from the same
 * state, must leave the same registers and the same memory. Run with DQIX_SELFTEST=interp: the
 * tests start once the game has unpacked itself, then the program exits.
 *
 * The functions are the game's own: soft floating point and division (dense in flag
 * arithmetic), string and memory helpers, and the unpacker of the ARM9 binary (long loops,
 * ldm/stm, conditional code). */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dispatch.h"
#include "runtime.h"

#define RT_RETURN 0xFFFF0F00u
#define MAIN_RAM_SIZE (4u << 20)
#define STACK_TOP 0x023FF000u
#define SCRATCH 0x023F0000u /* buffers for the string and memory tests, below the stack */

/* The compressed ARM9 binary as read from the cartridge (main_pc.c). */
extern u8 *g_arm9_image;
extern u32 g_arm9_addr, g_arm9_size, g_arm9_params;
extern bool g_interp_all;

static u32 rng_state = 0x9E3779B9u;
static u32 rnd(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return rng_state;
}

/* A float or double word: often a "normal" value, sometimes a special one. */
static u32 rnd_float(void) {
    static const u32 special[] = {0, 0x80000000u, 0x3F800000u, 0xBF800000u, 0x7F800000u, 0xFF800000u,
                                  0x7FC00000u, 0x00000001u, 0x007FFFFFu, 0x7F7FFFFFu};
    u32 k = rnd() % 16;
    if (k < 3) return special[rnd() % (sizeof special / sizeof special[0])];
    u32 exp = 100 + rnd() % 56;
    return (rnd() & 0x80000000u) | (exp << 23) | (rnd() & 0x7FFFFF);
}

static u32 rnd_double_hi(void) {
    u32 k = rnd() % 16;
    if (k == 0) return 0;
    if (k == 1) return 0x7FF00000u;
    u32 exp = 1000 + rnd() % 47;
    return (rnd() & 0x80000000u) | (exp << 20) | (rnd() & 0xFFFFF);
}

static u8 *ram_before, *ram_after;
static u8 dtcm_before[sizeof g_dtcm], dtcm_after[sizeof g_dtcm];
static Cpu cpu_before, cpu_after;

static int run_case(const char *name, u32 addr, int n_args, const u32 *args, void (*setup)(void)) {
    memcpy(&cpu, &cpu_before, sizeof cpu);
    memcpy(g_main_ram, ram_before, MAIN_RAM_SIZE);
    memcpy(g_dtcm, dtcm_before, sizeof g_dtcm);
    if (setup) setup();
    for (int i = 0; i < n_args; i++) cpu.r[i] = args[i];
    cpu.r[13] = STACK_TOP;
    cpu.r[14] = RT_RETURN;
    Cpu start = cpu;
    u8 *ram_start = malloc(MAIN_RAM_SIZE);
    memcpy(ram_start, g_main_ram, MAIN_RAM_SIZE);

    g_budget = 0x7FFFFFFF;
    rt_call(addr);
    memcpy(&cpu_after, &cpu, sizeof cpu);
    memcpy(ram_after, g_main_ram, MAIN_RAM_SIZE);
    memcpy(dtcm_after, g_dtcm, sizeof g_dtcm);

    cpu = start;
    memcpy(g_main_ram, ram_start, MAIN_RAM_SIZE);
    memcpy(g_dtcm, dtcm_before, sizeof g_dtcm);
    free(ram_start);
    g_budget = 0x7FFFFFFF;
    g_interp_all = true;
    interp_run(addr);
    g_interp_all = false;

    int bad = 0;
    for (int r = 0; r <= 13; r++) {
        if (cpu.r[r] != cpu_after.r[r]) {
            if (!bad) LOGE("test", "%s (%08X %08X %08X %08X) :", name, args[0], n_args > 1 ? args[1] : 0,
                           n_args > 2 ? args[2] : 0, n_args > 3 ? args[3] : 0);
            LOGE("test", "  r%d : recompilé %08X, interprété %08X", r, cpu_after.r[r], cpu.r[r]);
            bad = 1;
        }
    }
    for (u32 off = 0; off < MAIN_RAM_SIZE; off++) {
        if (g_main_ram[off] != ram_after[off]) {
            LOGE("test", "%s : mémoire différente en %08X (recompilé %02X, interprété %02X)", name, 0x02000000u + off,
                 ram_after[off], g_main_ram[off]);
            bad = 1;
            break;
        }
    }
    if (memcmp(g_dtcm, dtcm_after, sizeof g_dtcm) != 0) {
        LOGE("test", "%s : DTCM différente", name);
        bad = 1;
    }
    return bad;
}

static u32 find(const char *name) {
    for (int i = 0; i < g_module_count; i++) {
        const GuestModule *m = &g_modules[i];
        for (int k = 0; k < m->func_count; k++)
            if (strcmp(m->funcs[k].name, name) == 0) return m->funcs[k].addr | m->funcs[k].thumb;
    }
    fatal("fonction %s introuvable", name);
}

static void fill_strings(void) {
    for (u32 i = 0; i < 0x200; i++) {
        u32 v = rnd() % 8 ? 'a' + rnd() % 4 : 0;
        WR8(SCRATCH + i, v);
    }
}

static void place_arm9_image(void) {
    mem_copy_in(0x02280000u, g_arm9_image, g_arm9_size);
}

void selftest_interp(void) {
    ram_before = malloc(MAIN_RAM_SIZE);
    ram_after = malloc(MAIN_RAM_SIZE);
    memcpy(&cpu_before, &cpu, sizeof cpu);
    cpu_before.cpsr_ctl = (cpu_before.cpsr_ctl & ~0x1Fu) | MODE_SYS;
    memcpy(ram_before, g_main_ram, MAIN_RAM_SIZE);
    memcpy(dtcm_before, g_dtcm, sizeof g_dtcm);

    struct {
        const char *name;
        int n_args, kind; /* 0: integers, 1: floats, 2: doubles, 3: strings */
        int count;
    } tests[] = {
        {"_fadd", 2, 1, 300}, {"_fsub", 2, 1, 300}, {"_fmul", 2, 1, 300}, {"_fdiv", 2, 1, 300},
        {"_ffix", 1, 1, 200}, {"_fflt", 1, 0, 200}, {"_ddiv", 4, 2, 300}, {"_d2f", 2, 2, 200},
        {"_dfix", 2, 2, 200}, {"_dflt", 1, 0, 200}, {"_s32_div_f", 2, 0, 300}, {"_u32_div_f", 2, 0, 300},
        {"_ll_udiv", 4, 0, 300}, {"strlen", 1, 3, 50}, {"strcmp", 2, 3, 100}, {"memcpy", 3, 3, 50},
        {"memset", 3, 3, 50},
    };
    int failures = 0, cases = 0;
    for (size_t t = 0; t < sizeof tests / sizeof tests[0]; t++) {
        u32 addr = find(tests[t].name);
        int bad = 0;
        for (int c = 0; c < tests[t].count && bad < 3; c++) {
            u32 a[4];
            for (int i = 0; i < 4; i++) {
                switch (tests[t].kind) {
                case 1: a[i] = rnd_float(); break;
                case 2: break;
                case 3: a[i] = SCRATCH + rnd() % 0x100; break;
                default: a[i] = rnd() >> (rnd() % 32); break;
                }
            }
            if (tests[t].kind == 2) { /* doubles: pairs of words, the high one holds the exponent */
                a[0] = rnd();
                a[1] = rnd_double_hi();
                a[2] = rnd();
                a[3] = rnd_double_hi();
            }
            if (strcmp(tests[t].name, "memcpy") == 0 || strcmp(tests[t].name, "memset") == 0) a[2] = rnd() % 0x80;
            if (strcmp(tests[t].name, "memset") == 0) a[1] = rnd() & 0xFF;
            bad += run_case(tests[t].name, addr, tests[t].n_args, a, tests[t].kind == 3 ? fill_strings : NULL);
            cases++;
        }
        failures += bad;
        LOGI("test", "%-12s %s", tests[t].name, bad ? "ÉCHEC" : "ok");
    }

    /* The unpacker of the ARM9 binary, on a copy of the compressed image placed elsewhere. */
    u32 end = 0x02280000u + (g_arm9_params - g_arm9_addr);
    u32 arg[1] = {end};
    int bad = run_case("décompression ARM9", 0x02000970u, 1, arg, place_arm9_image);
    cases++;
    failures += bad;
    LOGI("test", "%-12s %s", "décompression ARM9", bad ? "ÉCHEC" : "ok");

    LOGI("test", "%d cas, %d en échec", cases, failures);
    exit(failures ? 1 : 0);
}
