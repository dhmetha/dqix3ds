/* Sampling profiler for the PC build (Windows), to find where the host time goes: a thread
 * stops the game's thread about 4000 times a second and notes where it was. Started by
 * DQIX_PROFILE=<file>; tools/profile.py turns the file into a list of functions.
 *
 * File: the program's load address, then per sample the DS frame number and the address
 * (all u64). */

#include <stdio.h>
#include <stdlib.h>

#include <windows.h>

#include "sampler.h"

static HANDLE target;
static volatile LONG running;
static HANDLE thread;
static unsigned long long *samples;
static size_t count, capacity;
static const char *out_path;
static const volatile unsigned long long *frame;

static DWORD WINAPI sampler_main(LPVOID arg) {
    LARGE_INTEGER freq, next, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&next);
    const LONGLONG period = freq.QuadPart / 4000;
    while (running) {
        next.QuadPart += period;
        do {
            SwitchToThread();
            QueryPerformanceCounter(&now);
        } while (now.QuadPart < next.QuadPart && running);
        if (SuspendThread(target) == (DWORD)-1) continue;
        CONTEXT ctx;
        ctx.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(target, &ctx) && count + 2 <= capacity) {
            samples[count++] = *frame;
            samples[count++] = ctx.Rip;
        }
        ResumeThread(target);
    }
    return 0;
}

static void sampler_stop(void) {
    if (!running) return;
    InterlockedExchange(&running, 0);
    WaitForSingleObject(thread, INFINITE);
    FILE *f = fopen(out_path, "wb");
    if (!f) return;
    unsigned long long base = (unsigned long long)(size_t)GetModuleHandleW(NULL);
    fwrite(&base, sizeof base, 1, f);
    fwrite(samples, sizeof *samples, count, f);
    fclose(f);
    fprintf(stderr, "profil : %zu échantillons dans %s\n", count / 2, out_path);
}

void sampler_start(const char *path, const volatile unsigned long long *frame_counter) {
    frame = frame_counter;
    capacity = 32u << 20;
    samples = malloc(capacity * sizeof *samples);
    if (!samples) return;
    out_path = path;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &target,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, 0))
        return;
    running = 1;
    thread = CreateThread(NULL, 0, sampler_main, NULL, 0, NULL);
    if (!thread) {
        running = 0;
        return;
    }
    atexit(sampler_stop);
}
