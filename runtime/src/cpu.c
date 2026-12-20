/* ARM9 state outside the generated code: processor modes and their banked registers, the
 * CP15 coprocessor (TCM placement, wait for interrupt), and interrupt entry the way the DS
 * BIOS does it. */

#include <stdio.h>
#include <string.h>

#include "dispatch.h"
#include "runtime.h"

Cpu cpu;

/* Address the runtime gives as lr when it calls the game: code that returns there has
 * finished. It lies in the BIOS area, where no game code lives. */
#define RT_RETURN 0xFFFF0F00u

static int bank_of(u32 mode) {
    switch (mode & 0x1F) {
    case MODE_FIQ: return BANK_FIQ;
    case MODE_IRQ: return BANK_IRQ;
    case MODE_SVC: return BANK_SVC;
    case MODE_ABT: return BANK_ABT;
    case MODE_UND: return BANK_UND;
    default: return BANK_USR;
    }
}

u32 cpu_get_cpsr(void) {
    return cpu.cpsr_ctl | (cpu.fn << 31) | (cpu.fz << 30) | (cpu.fc << 29) | (cpu.fv << 28) | (cpu.fq << 27);
}

void cpu_set_cpsr(u32 value) {
    int old_bank = bank_of(cpu.cpsr_ctl), new_bank = bank_of(value);
    if (old_bank != new_bank) {
        cpu.bank_r13[old_bank] = cpu.r[13];
        cpu.bank_r14[old_bank] = cpu.r[14];
        cpu.bank_spsr[old_bank] = cpu.spsr;
        cpu.r[13] = cpu.bank_r13[new_bank];
        cpu.r[14] = cpu.bank_r14[new_bank];
        cpu.spsr = cpu.bank_spsr[new_bank];
    }
    cpu.cpsr_ctl = value & 0xFF;
    cpu.fn = (value >> 31) & 1;
    cpu.fz = (value >> 30) & 1;
    cpu.fc = (value >> 29) & 1;
    cpu.fv = (value >> 28) & 1;
    cpu.fq = (value >> 27) & 1;
}

void cpu_reset(void) {
    memset(&cpu, 0, sizeof cpu);
    /* Where the cartridge loader leaves the ARM9: system mode, interrupts off. */
    cpu.cpsr_ctl = MODE_SYS | CPSR_I | CPSR_F;
}

void rt_msr(int spsr, u32 mask, u32 value) {
    u32 m = 0;
    if (mask & 1) m |= 0x000000FF;
    if (mask & 2) m |= 0x0000FF00;
    if (mask & 4) m |= 0x00FF0000;
    if (mask & 8) m |= 0xFF000000;
    if (spsr) {
        cpu.spsr = (cpu.spsr & ~m) | (value & m);
        return;
    }
    if ((cpu.cpsr_ctl & 0x1F) == MODE_USR) m &= 0xFF000000;
    u32 old = cpu_get_cpsr();
    cpu_set_cpsr((old & ~m) | (value & m));
    if ((old & CPSR_I) && !(cpu.cpsr_ctl & CPSR_I)) cpu_check_irq();
}

void rt_exception_return(void) {
    cpu_set_cpsr(cpu.spsr);
    cpu_check_irq();
}

/* ---------------------------------------------------------------------------------------------
 * CP15 */

static u32 cp15_control = 0x00012078, cp15_dtcm = 0x0300000A, cp15_itcm = 0x00000020;
static u32 cp15_misc[16][16][8];

void rt_mcr(int cp, int opc1, int crn, int crm, int opc2, u32 value) {
    (void)opc1;
    if (cp != 15) fatal("mcr vers le coprocesseur %d", cp);
    if (crn == 7) {
        if ((crm == 0 && opc2 == 4) || (crm == 8 && opc2 == 2)) time_halt();  /* wait for interrupt */
        return;                                                                  /* caches: nothing to do */
    }
    if (crn == 1 && crm == 0 && opc2 == 0) {
        cp15_control = (cp15_control & ~0x000FF085u) | (value & 0x000FF085u);
        mem_set_cp15_tcm(cp15_control, cp15_dtcm, cp15_itcm);
        return;
    }
    if (crn == 9 && crm == 1) {
        if (opc2 == 0) cp15_dtcm = value;
        else cp15_itcm = value;
        mem_set_cp15_tcm(cp15_control, cp15_dtcm, cp15_itcm);
        LOGD("cp15", "DTCM en %08X (%u Kio), ITCM %u Kio", g_dtcm_base, g_dtcm_size >> 10, g_itcm_size >> 10);
        return;
    }
    cp15_misc[crn & 15][crm & 15][opc2 & 7] = value;  /* protection unit, cache setup: kept for reads */
}

u32 rt_mrc(int cp, int opc1, int crn, int crm, int opc2) {
    (void)opc1;
    if (cp != 15) fatal("mrc depuis le coprocesseur %d", cp);
    if (crn == 0 && crm == 0) {
        if (opc2 == 1) return 0x0F0D2112;  /* cache type */
        if (opc2 == 2) return 0x00140180;  /* TCM sizes */
        return 0x41059461;                 /* ARM946E-S */
    }
    if (crn == 1 && crm == 0 && opc2 == 0) return cp15_control;
    if (crn == 9 && crm == 1) return opc2 == 0 ? cp15_dtcm : cp15_itcm;
    return cp15_misc[crn & 15][crm & 15][opc2 & 7];
}

/* ---------------------------------------------------------------------------------------------
 * Calling the game from the runtime */

void cpu_call(u32 addr, u32 r0, u32 r1, u32 r2, u32 r3) {
    u32 saved_lr = cpu.r[14];
    cpu.r[0] = r0;
    cpu.r[1] = r1;
    cpu.r[2] = r2;
    cpu.r[3] = r3;
    cpu.r[14] = RT_RETURN;
    rt_call(addr);
    cpu.r[14] = saved_lr;
}

/* Interrupt entry, as the ARM9 BIOS does it: switch to IRQ mode, push r0-r3, r12 and lr on the
 * IRQ stack, call the handler whose address the game stored at the end of DTCM, pop, and
 * return to the interrupted mode. */
static int irq_depth;

void cpu_check_irq(void) {
    if ((cpu.cpsr_ctl & CPSR_I) || !io_irq_pending() || irq_depth) return;
    irq_depth++;
    g_irq_count++;
    u32 old = cpu_get_cpsr();
    cpu_set_cpsr((old & ~0x3Fu) | MODE_IRQ | CPSR_I);
    cpu.spsr = old;
    cpu.r[14] = RT_RETURN + 4;
    u32 sp = cpu.r[13] - 24;
    WR32A(sp + 0, cpu.r[0]);
    WR32A(sp + 4, cpu.r[1]);
    WR32A(sp + 8, cpu.r[2]);
    WR32A(sp + 12, cpu.r[3]);
    WR32A(sp + 16, cpu.r[12]);
    WR32A(sp + 20, cpu.r[14]);
    cpu.r[13] = sp;
    u32 handler = RD32A(g_dtcm_base + 0x3FFC);
    cpu.r[0] = g_dtcm_base + 0x4000;
    cpu.r[14] = RT_RETURN;
    LOGT("irq", "interruption IE&IF=%08X, gestionnaire %s", io_read32(0x04000214) & io_read32(0x04000210),
         dispatch_describe(handler));
    rt_call(handler);
    sp = cpu.r[13];
    cpu.r[0] = RD32A(sp + 0);
    cpu.r[1] = RD32A(sp + 4);
    cpu.r[2] = RD32A(sp + 8);
    cpu.r[3] = RD32A(sp + 12);
    cpu.r[12] = RD32A(sp + 16);
    cpu.r[14] = RD32A(sp + 20);
    cpu.r[13] = sp + 24;
    cpu_set_cpsr(cpu.spsr);
    irq_depth--;
    threads_after_irq();
}

/* Budget exhausted: bring the hardware up to date, then take a pending interrupt.
 * `loop_addr` is the backward branch that ran out: the runtime keeps count, to tell where
 * the game spends its time (see profile_report). */
#define PROFILE_SLOTS 64
static struct { u32 addr, count; } profile[PROFILE_SLOTS];

void rt_tick(u32 loop_addr) {
    int slot = -1;
    for (int i = 0; i < PROFILE_SLOTS; i++) {
        if (profile[i].addr == loop_addr) { slot = i; break; }
        if (slot < 0 && profile[i].count == 0) slot = i;
    }
    if (slot >= 0) {
        profile[slot].addr = loop_addr;
        profile[slot].count++;
    }
    time_advance_to(time_now());
    cpu_check_irq();
}

u64 g_prof_ticks[PROF_COUNT];
u64 g_total_ticks[HT_COUNT];
u64 g_halted_cycles;
void (*volatile g_prof_fn)(void);
u32 g_irq_count;
char g_prof_summary[96];

/* Every 60 frames: host time per frame, the share of the 2D engines and of the interpreter,
 * and how busy the game kept the DS's processor (100 % = it never waited for an interrupt:
 * the runtime then runs a full frame of its instructions for each frame). */
static void host_report(void) {
    static u64 last_ticks, last_frame;
    u64 now = host_ticks(), frames = g_frame - last_frame;
    if (last_ticks && frames) {
        double total = (double)(now - last_ticks);
        double ms = total * 1000.0 / (double)g_host_tick_hz / (double)frames;
        double busy = 100.0 - 100.0 * (double)g_halted_cycles / ((double)frames * CYCLES_PER_FRAME);
        double to_ms = 1000.0 / (double)g_host_tick_hz / (double)frames;
        if (gpu2d_async())   /* the 2D drawn by the third core: its time apart */
            snprintf(g_prof_summary, sizeof g_prof_summary, "%.1f ms/image : 2D %.1f (+%.1f coeur 3), affich. %.1f, DS %.0f%%",
                     ms, (double)g_prof_ticks[PROF_GPU2D] * to_ms, (double)gpu2d_take_worker_ticks() * to_ms,
                     (double)g_prof_ticks[PROF_PRESENT] * to_ms, busy < 0 ? 0 : busy);
        else
            snprintf(g_prof_summary, sizeof g_prof_summary, "%.1f ms/image : 2D %.1f, affich. %.1f, DS %.0f%%", ms,
                     (double)g_prof_ticks[PROF_GPU2D] * to_ms, (double)g_prof_ticks[PROF_PRESENT] * to_ms,
                     busy < 0 ? 0 : busy);
        if (g_prof_ticks[PROF_INTERP] * 50 > (u64)total)   /* over 2 % */
            LOGD("profil", "interpréteur : %.0f %%", 100.0 * (double)g_prof_ticks[PROF_INTERP] / total);
        if (g_frame % 600 == 0) LOGI("profil", "%s", g_prof_summary);
        else LOGD("profil", "%s", g_prof_summary);
    }
    memset(g_prof_ticks, 0, sizeof g_prof_ticks);
    g_halted_cycles = 0;
    last_ticks = now;
    last_frame = g_frame;
}

void profile_report(void) {
    host_report();
    u32 total = 0;
    for (int i = 0; i < PROFILE_SLOTS; i++) total += profile[i].count;
    if (!total) return;
    for (int n = 0; n < 3; n++) {
        int best = -1;
        for (int i = 0; i < PROFILE_SLOTS; i++)
            if (profile[i].count && (best < 0 || profile[i].count > profile[best].count)) best = i;
        if (best < 0) break;
        LOGD("profil", "boucle %s : %u%%", dispatch_describe(profile[best].addr), profile[best].count * 100 / total);
        profile[best].count = 0;
    }
    memset(profile, 0, sizeof profile);
}
