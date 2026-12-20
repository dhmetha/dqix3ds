/* Coroutines: each thread of the game runs on its own host stack (coro_win32.c on PC,
 * coro_ctr.c on 3DS). */
#pragma once

#include <stddef.h>

/* Host stack sizes. Recompiled code calls the way the game does, so the depth follows the
 * game's own; on PC the stacks are only reserved, on 3DS they are real memory, and
 * coro_report logs how much each one used. */
#ifdef __3DS__
#define CORO_STACK_GAME (1u << 20)
#define CORO_STACK_THREAD (256u << 10)
#else
#define CORO_STACK_GAME (16u << 20)
#define CORO_STACK_THREAD (8u << 20)
#endif

typedef struct Coro Coro;

/* The coroutine of the code running now (the host thread, on first call). */
Coro *coro_self(void);
Coro *coro_create(void (*fn)(void *), void *arg, size_t stack_size);
void coro_switch(Coro *to);
void coro_destroy(Coro *c);
/* Logs the stack use of every coroutine (where the platform can measure it). */
void coro_report(void);
