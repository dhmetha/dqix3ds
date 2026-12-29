/* Threads of the game (NitroSDK OSThread, "ProcessorContext" in dqix-decomp).
 *
 * The SDK switches threads by saving the CPU registers into the thread structure and loading
 * another thread's (SaveContext / RestoreContext, and the interrupt handler's own version).
 * Recompiled code keeps its registers in C locals and its return addresses on the host stack,
 * so the runtime gives each thread its own coroutine instead, and replaces these functions
 * (see [hooks] in config/game.toml). The SDK's bookkeeping (ready list, priorities, current
 * thread) is left to the game's code.
 *
 * The addresses below depend on the version of the game: [addresses] in config/game.toml. */

#include <stdio.h>
#include <string.h>

#include "coro.h"
#include "dispatch.h"
#include "runtime.h"

#define SDK_THREAD_STATE (g_version.thread_state)     /* +0 reschedule flag (u16), +4 current thread,
                                                          +8 first thread, +0xC switch callback */
#define SDK_IRQ_WAIT_QUEUE (g_version.irq_wait_queue) /* threads waiting for an interrupt (DTCM) */
#define CP_SAVE_CONTEXT (g_version.cp_save_context)   /* saves the divider and square root registers */
#define CP_RESTORE_CONTEXT (g_version.cp_restore_context)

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
    u32 entry;      /* its function, for the report */
    u64 virt, host; /* DS time and host time it ran since the last report */
} Thread;

static Thread threads[MAX_THREADS];
static Thread *current;
static u32 pending_switch;
static u64 last_virt, last_host;
u32 g_thread_switches;
static u64 loader_calls, loader_idle;   /* background loader: calls, and calls that waited */

/* The time since the last switch goes to the current thread. */
static void account(void) {
    u64 v = time_now(), h = host_ticks();
    if (current) {
        current->virt += v - last_virt;
        current->host += h - last_host;
    }
    last_virt = v;
    last_host = h;
}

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
    SP_SET(cpu.r[13]);
    u32 pc = RD32A(ctx + CTX_PC) - 4;   /* stored +4: the SDK resumes with subs pc, lr, #4 */
    u32 lr = cpu.r[14];
    t->entry = pc;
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
    account();
    g_thread_switches++;
    current = next;
    /* the profiler's "function running": this thread's again when it comes back (otherwise the
     * resumed thread's work is counted on the last function called before the switch) */
    void (*prof)(void) = g_prof_fn;
    coro_switch(next->coro);
    /* Back in this thread. */
    g_prof_fn = prof;
    load_regs(&me->regs);
}

void threads_init(void) {
    memset(threads, 0, sizeof threads);
    current = alloc_thread(0);
    current->coro = coro_self();
}

/* The SDK's two functions, done here when the game's code is the one expected (all three
 * versions): at a switch they were a call into the game and 16 register accesses, which made
 * the game's file lookups (thousands of switches a frame while loading) slow on the console.
 * Same writes to the thread structure and the stack, same registers left, as the game's code.
 * The expected code is known by a hash of its words (FNV-1a, 16 and 15 words): the game's code
 * itself is not copied here. */
#define CP_SAVE_WORDS 16
#define CP_SAVE_HASH 0xB53FC0F9u
#define CP_RESTORE_WORDS 15
#define CP_RESTORE_HASH 0x519D942Fu
static int cp_native = -1;   /* -1 until checked */

static bool code_is(u32 addr, int n, u32 hash) {
    u32 h = 0x811C9DC5u;
    for (int i = 0; i < n; i++) {
        if (!mem_ptr(addr + 4 * i)) return false;
        h = (h ^ RD32A(addr + 4 * i)) * 0x01000193u;
    }
    return h == hash;
}

/* CP_SaveContext(a) */
static void cp_save_here(u32 a) {
    WR32A(cpu.r[13] - 4, cpu.r[4]);             /* push {r4} (popped back at the end) */
    u32 p[6];
    u16 divcnt, sqrtcnt;
    io_math_save(p, &divcnt, &sqrtcnt);
    for (int i = 0; i < 6; i++) WR32A(a + 4 * i, p[i]);
    WR16(a + 0x18, divcnt);
    WR16(a + 0x1A, sqrtcnt);
    cpu.r[0] = a + 0x18;
    cpu.r[1] = 0x040002B8;
    cpu.r[2] = sqrtcnt;
    cpu.r[3] = p[5];
    cpu.r[12] = divcnt;
}

/* CP_RestoreContext(a) */
static void cp_restore_here(u32 a) {
    WR32A(cpu.r[13] - 4, cpu.r[4]);             /* push {r4} */
    u32 p[6];
    for (int i = 0; i < 6; i++) p[i] = RD32A(a + 4 * i);
    io_math_restore(p, (u16)RD16(a + 0x18), (u16)RD16(a + 0x1A));
    cpu.r[0] = a + 0x10;
    cpu.r[1] = 0x040002B8;
    cpu.r[2] = p[4];
    cpu.r[3] = p[5];
    cpu.r[12] = p[3];
}

/* The divider's registers of a thread, saved or reloaded (by the game's code: not counted as
 * the running function by the profiler, the thread's own work follows). */
static void cp_call(u32 fn, u32 ctx) {
    if (cp_native < 0) {
        cp_native = code_is(CP_SAVE_CONTEXT, CP_SAVE_WORDS, CP_SAVE_HASH) &&
                     code_is(CP_RESTORE_CONTEXT, CP_RESTORE_WORDS, CP_RESTORE_HASH);
        LOGD("thread", "registres du diviseur à chaque changement de thread : %s",
             cp_native ? "par le runtime" : "par le code du jeu (pas celui attendu)");
    }
    if (cp_native) {
        if (fn == CP_SAVE_CONTEXT) cp_save_here(ctx + CTX_CP);
        else cp_restore_here(ctx + CTX_CP);
        return;
    }
    void (*prof)(void) = g_prof_fn;
    cpu_call(fn, ctx + CTX_CP, 0, 0, 0);
    g_prof_fn = prof;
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
    cp_call(CP_SAVE_CONTEXT, ctx);
    cpu.r[0] = 0;
}

/* RestoreContext(ctx): run that thread. The SDK's never returns; ours returns when the calling
 * thread is resumed, and its caller (SwitchContext) then returns, as after SaveContext. */
void hook_RestoreContext(void) {
    u32 ctx = cpu.r[0];
    cp_call(CP_RESTORE_CONTEXT, ctx);
    switch_to(ctx);
}

void O_PopulateContext(void);   /* the game's own PopulateContext (recomp.py, original_name) */

/* PopulateContext: a thread structure gets a new entry point; if it held a thread before, that
 * thread's coroutine is dropped. */
void hook_PopulateContext(void) {
    u32 ctx = cpu.r[0];
    O_PopulateContext();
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
            cp_call(CP_SAVE_CONTEXT, cur);
            cp_call(CP_RESTORE_CONTEXT, next);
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
    /* where the time went since the last report (every 600 images) */
    account();
    u64 virt = 0, host = 0;
    for (int i = 0; i < MAX_THREADS; i++) {
        virt += threads[i].virt;
        host += threads[i].host;
    }
    char line[512];
    size_t len = 0;
    line[0] = 0;
    for (int i = 0; i < MAX_THREADS && virt && host; i++) {
        Thread *t = &threads[i];
        if (!t->used || (!t->virt && !t->host)) continue;
        len += (size_t)snprintf(line + len, sizeof line - len, "%s%s %.0f %% (hôte %.0f %%)", len ? ", " : "",
                                t->entry ? dispatch_describe(t->entry) : "principal", 100.0 * (double)t->virt / (double)virt,
                                100.0 * (double)t->host / (double)host);
        if (len >= sizeof line) break;
        t->virt = t->host = 0;
    }
    if (len) LOGI("thread", "temps par thread : %s", line);
    if (loader_calls)
        LOGI("thread", "chargeur en arrière-plan : %llu appels, %llu sans effet suivis d'une attente d'interruption",
             (unsigned long long)loader_calls, (unsigned long long)loader_idle);
    loader_calls = loader_idle = 0;
    /* (the stacks walked only for debug lines: on the game's thread, every 10 seconds) */
    for (int i = 0; i < MAX_THREADS && g_log_level >= LOG_DEBUG; i++) {
        Thread *t = &threads[i];
        if (!t->used) continue;
        if (t == current) report_one("(en cours)", t->ctx, cpu.r[13], cpu.r[14]);
        else report_one(t->fresh ? "(pas encore lancé)" : "(en attente)", t->ctx, t->regs.r[13], t->regs.r[14]);
    }
}

/* BackgroundLoaderThreadFunction(loader) (main 0202F754 in the European version):
 *     for (;;) loader->Process();
 * When a task waits for the main thread (a fence, or the main thread's lock on the loader),
 * Process returns at once without sleeping, and the thread polls until an interrupt lets the
 * main thread run again: some 2000 calls per frame in the field, as much host time as the rest
 * of the game. A call that changed nothing in the loader, with no interrupt and no other
 * thread in between, means the next ones will not either until an interrupt: the time goes
 * on to that interrupt, as Halt does. The game sees the same thing at the same time, minus the
 * calls that did nothing. */
#define LOADER_SIZE 0x794   /* sizeof(BackgroundLoader) (dqix-decomp) */

void hook_BackgroundLoaderThread(void) {
    u32 sp = cpu.r[13];                 /* push {r4, lr} */
    WR32A(sp - 8, cpu.r[4]);
    WR32A(sp - 4, cpu.r[14]);
    cpu.r[13] = sp - 8;
    cpu.r[4] = cpu.r[0];                /* mov r4, r0 */
    const u32 back = g_version.loader_thread + 0x18;   /* after its blx r1 */
    static u8 before[LOADER_SIZE];
    for (;;) {
        u32 loader = cpu.r[4];
        const u8 *obj = mem_ptr(loader);
        if (obj && !mem_ptr(loader + LOADER_SIZE - 1)) obj = NULL;
        if (obj) memcpy(before, obj, LOADER_SIZE);
        u32 irqs = g_irq_count, switches = g_thread_switches;
        cpu.r[0] = loader;
        cpu.r[1] = RD32A(RD32A(loader));   /* Process, first in the vtable */
        cpu.r[14] = back;
        rt_call(cpu.r[1]);
        loader_calls++;
        if (obj && g_irq_count == irqs && g_thread_switches == switches && cpu.r[4] == loader &&
            memcmp(before, mem_ptr(loader), LOADER_SIZE) == 0) {
            loader_idle++;
            time_halt();
        }
        g_budget -= 5;                     /* b back to the call */
        if (g_budget <= 0) rt_tick(back);
    }
}
