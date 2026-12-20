/* Threads of the game (NitroSDK OSThread, "ProcessorContext" in dqix-decomp).
 *
 * The SDK switches threads by saving the CPU registers into the thread structure and loading
 * another thread's (SaveContext / RestoreContext, and the interrupt handler's own version).
 * Recompiled code keeps its registers in C locals and its return addresses on the host stack,
 * so the runtime gives each thread its own coroutine instead, and replaces these functions
 * (see [hooks] in config/game.toml). The SDK's bookkeeping (ready list, priorities, current
 * thread) is left to the game's code.
 *
 * Addresses below are those of the European game (YDQP). */

#include <stdio.h>
#include <string.h>

#include "coro.h"
#include "dispatch.h"
#include "runtime.h"

#define SDK_THREAD_STATE 0x02111304u   /* +0 reschedule flag (u16), +4 current thread, +8 first thread,
                                          +0xC switch callback */
#define SDK_IRQ_WAIT_QUEUE 0x027E0060u /* threads waiting for an interrupt (DTCM) */
#define CP_SAVE_CONTEXT 0x020CD5A4u    /* saves the divider and square root registers */
#define CP_RESTORE_CONTEXT 0x020CD5E4u

/* Thread structure offsets */
#define CTX_CPSR 0x00
#define CTX_R0 0x04
#define CTX_PC 0x40
#define CTX_CP 0x48
#define CTX_STATE 0x64
#define CTX_NEXT 0x68

#define STACK_SIZE CORO_STACK_THREAD
#define MAX_THREADS 64

typedef struct {
    u32 r[16];
    u32 fn, fz, fc, fv, fq;
    u32 cpsr;
} Regs;

typedef struct {
    u32 ctx;        /* guest thread structure, 0 if not known yet */
    Coro *coro;
    Regs regs;      /* registers while switched out */
    bool fresh;     /* created by the game, never run: starts from its thread structure */
    bool used;
} Thread;

static Thread threads[MAX_THREADS];
static Thread *current;
static u32 pending_switch;

static void save_regs(Regs *r) {
    memcpy(r->r, cpu.r, sizeof r->r);
    r->fn = cpu.fn; r->fz = cpu.fz; r->fc = cpu.fc; r->fv = cpu.fv; r->fq = cpu.fq;
    r->cpsr = cpu_get_cpsr();
}

static void load_regs(const Regs *r) {
    cpu_set_cpsr(r->cpsr);   /* mode first: it swaps the banked sp and lr */
    memcpy(cpu.r, r->r, sizeof r->r);
}

static Thread *find(u32 ctx) {
    for (int i = 0; i < MAX_THREADS; i++)
        if (threads[i].used && threads[i].ctx == ctx) return &threads[i];
    return NULL;
}

static Thread *alloc_thread(u32 ctx) {
    for (int i = 0; i < MAX_THREADS; i++) {
        if (!threads[i].used) {
            memset(&threads[i], 0, sizeof threads[i]);
            threads[i].used = true;
            threads[i].ctx = ctx;
            return &threads[i];
        }
    }
    fatal("trop de threads");
}

static void thread_main(void *arg) {
    Thread *t = arg;
    u32 ctx = t->ctx;
    u32 cpsr = RD32A(ctx + CTX_CPSR);
    cpu_set_cpsr(cpsr);
    for (int i = 0; i < 15; i++) cpu.r[i] = RD32A(ctx + CTX_R0 + 4 * i);
    u32 pc = RD32A(ctx + CTX_PC) - 4;   /* stored +4: the SDK resumes with subs pc, lr, #4 */
    u32 lr = cpu.r[14];
    LOGI("thread", "démarrage du thread %08X : %s, pile %08X", ctx, dispatch_describe(pc), cpu.r[13]);
    rt_call(pc | ((cpsr & CPSR_T) ? 1 : 0));
    /* The thread function returned: on to lr (the SDK's thread exit), which never comes back. */
    rt_return_elsewhere(lr, 0);
    fatal("le thread %08X a continué après sa fin", ctx);
}

/* Switch to the thread of `ctx`. Returns when the current thread is switched back in. */
static void switch_to(u32 ctx) {
    Thread *next = find(ctx);
    if (!next) {
        next = alloc_thread(ctx);
        next->fresh = true;
    }
    if (next == current) return;
    Thread *me = current;
    save_regs(&me->regs);
    if (next->fresh) {
        next->fresh = false;
        if (next->coro) coro_destroy(next->coro);
        next->coro = coro_create(thread_main, next, STACK_SIZE);
    }
    LOGD("thread", "thread %08X -> %08X", me->ctx, next->ctx);
    current = next;
    coro_switch(next->coro);
    /* Back in this thread. */
    load_regs(&me->regs);
}

void threads_init(void) {
    memset(threads, 0, sizeof threads);
    current = alloc_thread(0);
    current->coro = coro_self();
}

/* SaveContext(ctx): the current thread is about to be switched out. Returns 0, as the SDK's
 * does the first time (it returns 1 when the thread is resumed, which here happens inside
 * RestoreContext instead). */
void hook_SaveContext(void) {
    u32 ctx = cpu.r[0];
    if (current->ctx != ctx) {
        Thread *old = find(ctx);
        if (old && old != current) old->used = false;
        current->ctx = ctx;
    }
    cpu_call(CP_SAVE_CONTEXT, ctx + CTX_CP, 0, 0, 0);
    cpu.r[0] = 0;
}

/* RestoreContext(ctx): run that thread. The SDK's never returns; ours returns when the calling
 * thread is resumed, and its caller (SwitchContext) then returns, as after SaveContext. */
void hook_RestoreContext(void) {
    u32 ctx = cpu.r[0];
    cpu_call(CP_RESTORE_CONTEXT, ctx + CTX_CP, 0, 0, 0);
    switch_to(ctx);
}

void O_main_020C75C4(void);

/* PopulateContext: a thread structure gets a new entry point; if it held a thread before, that
 * thread's coroutine is dropped. */
void hook_PopulateContext(void) {
    u32 ctx = cpu.r[0];
    O_main_020C75C4();
    Thread *t = find(ctx);
    if (t && t != current) {
        t->fresh = true;
    }
}

/* End of an interrupt (OS_IrqHandler_ThreadSwitch): wakes the threads that waited for an
 * interrupt, and if the SDK asked for a reschedule, picks the thread to run. The switch itself
 * happens once the interrupt has returned (threads_after_irq), when the interrupted thread's
 * registers are exact. */
void hook_IrqThreadSwitch(void) {
    u32 q = RD32A(SDK_IRQ_WAIT_QUEUE);
    if (q) {
        while (q) {
            WR32A(q + CTX_STATE, 1);
            WR32A(q + 0x78, 0);
            WR32A(q + 0x7C, 0);
            u32 n = RD32A(q + 0x80);
            WR32A(q + 0x80, 0);
            q = n;
        }
        WR32A(SDK_IRQ_WAIT_QUEUE, 0);
        WR32A(SDK_IRQ_WAIT_QUEUE + 4, 0);
        WR16(SDK_THREAD_STATE, 1);
    }
    if (RD16(SDK_THREAD_STATE)) {
        WR16(SDK_THREAD_STATE, 0);
        u32 next = RD32A(SDK_THREAD_STATE + 8);
        while (next && RD16(next + CTX_STATE) != 1) next = RD32A(next + CTX_NEXT);
        u32 cur = RD32A(SDK_THREAD_STATE + 4);
        if (next && next != cur) {
            u32 cb = RD32A(SDK_THREAD_STATE + 0xC);
            if (cb) {
                Regs saved;
                save_regs(&saved);
                cpu_call(cb, cur, next, 0, 0);
                load_regs(&saved);
            }
            WR32A(SDK_THREAD_STATE + 4, next);
            if (current->ctx == 0) current->ctx = cur;
            cpu_call(CP_SAVE_CONTEXT, cur + CTX_CP, 0, 0, 0);
            cpu_call(CP_RESTORE_CONTEXT, next + CTX_CP, 0, 0, 0);
            pending_switch = next;
        }
    }
    /* ldr pc, [sp], #4: back to the BIOS part of the interrupt */
    cpu.r[13] += 4;
}

void threads_after_irq(void) {
    if (!pending_switch) return;
    u32 ctx = pending_switch;
    pending_switch = 0;
    switch_to(ctx);
}

/* ---------------------------------------------------------------------------------------------
 * Debugging: where each thread is. The guest stack holds the return addresses its functions
 * pushed; a word that points just after a call inside a known function is taken as one. */

static bool after_call(u32 ret) {
    if (ret & 1) {
        u32 a = (ret & ~1u) - 2;
        if (!mem_ptr(a - 2)) return false;
        u16 lo = RD16(a), hi = RD16(a - 2);
        return ((lo & 0xE800) == 0xE800 && (hi & 0xF800) == 0xF000) || (lo & 0xFF87) == 0x4780;
    }
    if ((ret & 3) || !mem_ptr(ret - 4)) return false;
    u32 op = RD32A(ret - 4);
    return (op & 0x0F000000) == 0x0B000000 || (op & 0xFE000000) == 0xFA000000 || (op & 0x0FFFFFF0) == 0x012FFF30;
}

static void report_one(const char *what, u32 ctx, u32 sp, u32 lr) {
    char chain[1024];
    size_t len = 0;
    chain[0] = 0;
    int found = 0;
    for (u32 a = sp; a < sp + 0x600 && found < 10 && mem_ptr(a); a += 4) {
        u32 w = RD32A(a);
        if (!after_call(w) || !dispatch_containing(w & ~1u, NULL)) continue;
        len += (size_t)snprintf(chain + len, sizeof chain - len, "\n        < %s", dispatch_describe(w));
        if (len >= sizeof chain) break;
        found++;
    }
    LOGD("thread", "thread %08X %s, état %u, lr=%s, sp=%08X%s", ctx, what, ctx ? RD32A(ctx + CTX_STATE) : 0,
         dispatch_describe(lr), sp, chain);
}

void threads_report(void) {
    for (int i = 0; i < MAX_THREADS; i++) {
        Thread *t = &threads[i];
        if (!t->used) continue;
        if (t == current) report_one("(en cours)", t->ctx, cpu.r[13], cpu.r[14]);
        else report_one(t->fresh ? "(pas encore lancé)" : "(en attente)", t->ctx, t->regs.r[13], t->regs.r[14]);
    }
}
