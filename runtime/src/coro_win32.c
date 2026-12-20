/* Coroutines on Windows: fibers. */

#include <stdlib.h>
#include <windows.h>

#include "coro.h"
#include "runtime.h"

struct Coro {
    void *fiber;
    void (*fn)(void *);
    void *arg;
    ULONG_PTR low, high;   /* reserved stack range, known once it runs */
    size_t size;
    Coro *next_all;
};

static Coro *all;

static Coro host;
static Coro *current;

Coro *coro_self(void) {
    if (!current) {
        host.fiber = ConvertThreadToFiber(NULL);
        if (!host.fiber) fatal("ConvertThreadToFiber a échoué");
        current = &host;
    }
    return current;
}

static void WINAPI trampoline(void *p) {
    Coro *c = p;
    GetCurrentThreadStackLimits(&c->low, &c->high);
    c->fn(c->arg);
    fatal("une coroutine s'est terminée");
}

Coro *coro_create(void (*fn)(void *), void *arg, size_t stack_size) {
    coro_self();
    Coro *c = calloc(1, sizeof *c);
    c->fn = fn;
    c->arg = arg;
    /* Stack committed page by page as it grows: what is committed is what was used. */
    c->fiber = CreateFiberEx(4096, stack_size, 0, trampoline, c);
    if (!c->fiber) fatal("CreateFiberEx a échoué");
    c->size = stack_size;
    c->next_all = all;
    all = c;
    return c;
}

void coro_switch(Coro *to) {
    coro_self();
    if (to == current) return;
    current = to;
    SwitchToFiber(to->fiber);
}

void coro_destroy(Coro *c) {
    if (!c || c == current || c == &host) return;
    DeleteFiber(c->fiber);
    free(c);
}

/* Fibers commit their stacks on demand: the committed top of the stack is the deepest use. */
void coro_report(void) {
    for (Coro *c = all; c; c = c->next_all) {
        if (!c->high) continue;
        /* From the bottom of the reservation up: reserved, guard page, then committed. */
        MEMORY_BASIC_INFORMATION mbi;
        ULONG_PTR a = c->low;
        while (a < c->high && VirtualQuery((void *)a, &mbi, sizeof mbi) && mbi.State != MEM_COMMIT)
            a = (ULONG_PTR)mbi.BaseAddress + mbi.RegionSize;
        size_t used = c->high - a;
        LOGD("pile", "coroutine : %u Kio utilisés", (unsigned)(used >> 10));
    }
}
