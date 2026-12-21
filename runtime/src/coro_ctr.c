/* Coroutines on 3DS: switching stacks by hand, in the 3DS process's own thread.
 *
 * A switch saves what a called function must preserve (r4-r11, lr, d8-d15) on the stack being
 * left, and reloads it from the other one. Stacks are real memory here, so they are kept small:
 * each is filled with a pattern at creation, which tells how deep it went (coro_report), and
 * ends with a guard word checked at every switch. */

#include <malloc.h>
#include <stdint.h>
#include <string.h>

#include "coro.h"
#include "runtime.h"

#define PAINT 0xA5A5A5A5u
#define GUARD 0x5AFEC0DEu
#define GUARD_WORDS 16

struct Coro {
    void *sp;              /* while switched out */
    void (*fn)(void *);
    void *arg;
    u32 *stack;            /* lowest address; NULL for the 3DS thread's own stack */
    size_t size;
    Coro *next_all;
};

static Coro host;
static Coro *current;
static Coro *all;

__attribute__((naked, noinline)) static void swap_context(void **save_sp, void *new_sp) {
    __asm__ volatile(
        ".fpu vfp\n\t"
        "push {r4-r12, lr}\n\t"   /* r12 only keeps the stack 8-byte aligned */
        "vpush {d8-d15}\n\t"
        "str sp, [r0]\n\t"
        "mov sp, r1\n\t"
        "vpop {d8-d15}\n\t"
        "pop {r4-r12, pc}\n\t");
}

__attribute__((noreturn)) static void coro_main(Coro *c) {
    c->fn(c->arg);
    fatal("une coroutine s'est terminée");
}

/* First switch into a coroutine lands here, with the coroutine in r4 and coro_main in r5. */
__attribute__((naked)) static void coro_start(void) {
    __asm__ volatile(
        "mov r0, r4\n\t"
        "bx r5\n\t");
}

Coro *coro_self(void) {
    if (!current) current = &host;
    return current;
}

Coro *coro_create(void (*fn)(void *), void *arg, size_t stack_size) {
    coro_self();
    Coro *c = calloc(1, sizeof *c);
    stack_size &= ~(size_t)7;
    c->stack = memalign(8, stack_size);
    if (!c || !c->stack) fatal("mémoire insuffisante pour une pile de %u Kio", (unsigned)(stack_size >> 10));
    c->size = stack_size;
    c->fn = fn;
    c->arg = arg;
    u32 words = (u32)(stack_size / 4);
    for (u32 i = 0; i < words; i++) c->stack[i] = i < GUARD_WORDS ? GUARD : PAINT;
    /* Frame popped by the first switch: d8-d15 (16 words), r4-r12 (9), then pc. */
    u32 *sp = c->stack + words - 26;
    memset(sp, 0, 26 * 4);
    sp[16] = (u32)(uintptr_t)c;            /* r4 */
    sp[17] = (u32)(uintptr_t)coro_main;    /* r5 */
    sp[25] = (u32)(uintptr_t)coro_start;   /* pc */
    c->sp = sp;
    c->next_all = all;
    all = c;
    return c;
}

static void check_guard(const Coro *c) {
    if (!c->stack) return;
    for (int i = 0; i < GUARD_WORDS; i++)
        if (c->stack[i] != GUARD) fatal("pile de coroutine débordée (%u Kio)", (unsigned)(c->size >> 10));
}

void coro_switch(Coro *to) {
    Coro *from = coro_self();
    if (to == from) return;
    check_guard(from);
    current = to;
    swap_context(&from->sp, to->sp);
}

void coro_destroy(Coro *c) {
    if (!c || c == current || c == &host) return;
    for (Coro **p = &all; *p; p = &(*p)->next_all) {
        if (*p == c) {
            *p = c->next_all;
            break;
        }
    }
    free(c->stack);
    free(c);
}

/* Every 10 seconds (boot.c): the game's thread must not read whole stacks for it (1 MiB for the
 * game's, it showed as a jolt). The warning only needs the words around the 3/4 mark; how deep
 * each stack went is measured only when the debug lines are written. */
void coro_report(void) {
    for (const Coro *c = all; c; c = c->next_all) {
        u32 words = (u32)(c->size / 4), unused = 0;
        if (g_log_level < LOG_DEBUG) {
            u32 mark = words / 4;   /* below it, the deepest quarter of the stack */
            bool touched = false;
            for (u32 i = mark > 32 ? mark - 32 : GUARD_WORDS; i < mark + 32 && i < words; i++)
                if (c->stack[i] != PAINT) touched = true;
            if (touched) LOGW("pile", "pile presque pleine : plus de 3/4 de %u Kio utilisés", (unsigned)(c->size >> 10));
            continue;
        }
        for (u32 i = GUARD_WORDS; i < words && c->stack[i] == PAINT; i++) unused++;
        u32 used = (words - GUARD_WORDS - unused) * 4;
        LOGD("pile", "coroutine : %u Kio utilisés sur %u", used >> 10, (unsigned)(c->size >> 10));
        if (used > c->size / 4 * 3) LOGW("pile", "pile presque pleine : %u Kio sur %u", used >> 10, (unsigned)(c->size >> 10));
    }
}
