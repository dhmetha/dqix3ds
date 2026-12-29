/* From a DS address to the C function the recompiler made from the code there.
 *
 * Static modules (main, ITCM) are always there. Overlays share addresses: the one actually in
 * memory is recognized by a few words of its code (its fingerprint), checked on every lookup
 * through the shared area, so an overlay swap is never missed. */

#include <stdio.h>
#include <string.h>

#include "dispatch.h"
#include "runtime.h"

static const GuestFunc *find_exact(const GuestModule *m, u32 addr) {
    int lo = 0, hi = m->func_count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        u32 a = m->funcs[mid].addr;
        if (a == addr) return &m->funcs[mid];
        if (a < addr) lo = mid + 1;
        else hi = mid - 1;
    }
    return NULL;
}

static const GuestFunc *find_containing(const GuestModule *m, u32 addr) {
    int lo = 0, hi = m->func_count - 1, best = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (m->funcs[mid].addr <= addr) {
            best = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return best >= 0 ? &m->funcs[best] : NULL;
}

static bool module_loaded(const GuestModule *m) {
    if (m->overlay_id < 0) return true;
    for (int i = 0; i < m->fingerprint_count; i++) {
        const u8 *p = mem_ptr(m->fingerprint[i].addr);
        u32 v;
        if (!p) return false;
        memcpy(&v, p, 4);
        if (v != m->fingerprint[i].value) return false;
    }
    return true;
}

/* Small cache of the last lookups. Entries in an overlay are checked again before use. */
#define CACHE_SIZE 4096
static struct {
    u32 addr;
    const GuestFunc *func;
    const GuestModule *module;
} cache[CACHE_SIZE];

const GuestFunc *dispatch_lookup(u32 addr, const GuestModule **module) {
    unsigned slot = (addr >> 2) & (CACHE_SIZE - 1);
    if (cache[slot].addr == addr && cache[slot].func && module_loaded(cache[slot].module)) {
        if (module) *module = cache[slot].module;
        return cache[slot].func;
    }
    for (int i = 0; i < g_module_count; i++) {
        const GuestModule *m = &g_modules[i];
        if (addr < m->start || addr >= m->end || !module_loaded(m)) continue;
        if (module) *module = m;
        const GuestFunc *f = m->funcs ? find_exact(m, addr) : NULL;
        if (f) {
            cache[slot].addr = addr;
            cache[slot].func = f;
            cache[slot].module = m;
            return f;
        }
        if (m->interpreted) return NULL;
    }
    return NULL;
}

const GuestFunc *dispatch_containing(u32 addr, const GuestModule **module) {
    for (int i = 0; i < g_module_count; i++) {
        const GuestModule *m = &g_modules[i];
        if (addr < m->start || addr >= m->end || !module_loaded(m) || !m->funcs) continue;
        const GuestFunc *f = find_containing(m, addr);
        if (f) {
            if (module) *module = m;
            return f;
        }
    }
    return NULL;
}

const char *dispatch_describe(u32 addr) {
    static char buf[4][160];
    static int next;
    char *out = buf[next++ & 3];
    const GuestModule *m = NULL;
    const GuestFunc *f = dispatch_containing(addr & ~1u, &m);
    if (f && (addr & ~1u) - f->addr < 0x10000) {
        if ((addr & ~1u) == f->addr) snprintf(out, sizeof buf[0], "%s (%s %08X)", f->name, m->name, f->addr);
        else snprintf(out, sizeof buf[0], "%s+0x%X (%s %08X)", f->name, (addr & ~1u) - f->addr, m->name, f->addr);
    } else {
        snprintf(out, sizeof buf[0], "%08X", addr);
    }
    return out;
}

const char *guest_name(u32 addr) { return dispatch_describe(addr); }

/* ---------------------------------------------------------------------------------------------
 * Services for the generated code */

static int call_depth;

/* The code that calls through a pointer goes on with its own r4-r11 and sp, by the calling convention. A function
 * for which it is not proven: said once in the log if it did not keep them. */
static void call_unproven(const GuestFunc *f, u32 target) {
    u32 before[8], sp = cpu.r[13];
    static u32 said[16];
    memcpy(before, &cpu.r[4], sizeof before);
    if (f) f->fn();
    else interp_run(target);
    if (LIKELY(sp == cpu.r[13] && memcmp(before, &cpu.r[4], sizeof before) == 0)) return;
    unsigned k = 0;
    while (k < 16 && said[k] && said[k] != target) k++;
    if (k == 16 || said[k]) return;
    said[k] = target;
    LOGW("flot", "%s ne rend pas les registres comme il les a reçus", dispatch_describe(target));
}

void rt_call(u32 target) {
    u32 addr = target & ~1u;
    const GuestModule *m = NULL;
    const GuestFunc *f = dispatch_lookup(addr, &m);
    if (UNLIKELY(++call_depth > 4000)) fatal("pile d'appels trop profonde en appelant %s", dispatch_describe(addr));
    if (LIKELY(f != NULL && !f->unproven)) {
        f->fn();
    } else {
        /* (no function: code decrypted at run time, or found where none was; it is interpreted) */
        if (!f && !mem_ptr(addr)) fatal("appel d'une adresse hors mémoire : %08X (lr=%s)", target, dispatch_describe(cpu.r[14]));
        call_unproven(f, target);
    }
    call_depth--;
}

/* A jump to another function made while lr no longer holds our caller's return (hand-written
 * code uses lr as a scratch register: the Mobiclip decoder). The code jumped to may return to
 * lr, or to our caller, through a return address it pops: the latter is a plain return of the
 * function that jumped (`tail_expect`), which rt_return_elsewhere recognizes at that depth
 * instead of running the caller's code a level deeper each time. A function entered this way
 * that jumps on the same way passes the expectation along (its lr_in is not a return). */
static u32 tail_expect, tail_lr;
static int tail_depth = -1;
static bool tail_hit;

static void tail_run(void (*fn)(void), u32 target, u32 lr, u32 expect) {
    bool inherit = call_depth == tail_depth && ((expect ^ tail_lr) & ~1u) == 0;
    if (inherit) expect = tail_expect;
    u32 saved_expect = tail_expect, saved_lr = tail_lr;
    int saved_depth = tail_depth;
    if (UNLIKELY(++call_depth > 4000)) fatal("pile d'appels trop profonde en sautant vers %s", dispatch_describe(target));
    tail_expect = expect;
    tail_lr = lr;
    tail_depth = call_depth;
    tail_hit = false;
    if (fn) fn();
    else interp_run(target);
    call_depth--;
    bool hit = tail_hit;
    tail_hit = false;
    tail_expect = saved_expect;
    tail_lr = saved_lr;
    tail_depth = saved_depth;
    if (!hit) rt_return_elsewhere(lr, expect);   /* it returned to lr: the code goes on there */
    /* the code is now back at `expect`: for an inherited one, the jump of the function that
     * called us returned too */
    if (inherit) tail_hit = true;
}

void rt_tail_fn(void (*fn)(void), u32 lr, u32 expect) { tail_run(fn, 0, lr, expect); }

/* A call made by setting lr (analysis.py): one level deeper, like rt_call, so that the jumps
 * of the function called are not taken for those of the caller (tail_run). */
void rt_lr_call(void (*fn)(void)) {
    if (UNLIKELY(++call_depth > 4000)) fatal("pile d'appels trop profonde");
    fn();
    call_depth--;
}

void rt_tail_addr(u32 target, u32 lr, u32 expect) {
    const GuestFunc *f = dispatch_lookup(target & ~1u, NULL);
    if (!f && !mem_ptr(target & ~1u)) fatal("saut vers une adresse hors mémoire : %08X", target);
    tail_run(f ? f->fn : NULL, target, lr, expect);
}

void rt_return_elsewhere(u32 target, u32 ret) {
    if (call_depth == tail_depth && ((target ^ tail_expect) & ~1u) == 0) {
        tail_hit = true;   /* the function that jumped returns to its caller (tail_run) */
        return;
    }
    LOGT("flot", "retour vers %s au lieu de %s", dispatch_describe(target), dispatch_describe(ret));
    cpu.r[14] = ret;
    rt_call(target);
}

void rt_bad_jump(u32 site, u32 target) {
    fatal("saut imprévu en %s vers %08X", dispatch_describe(site), target);
}

void rt_unimplemented(u32 addr, u32 raw) {
    fatal("instruction non traduite en %s : %08X", dispatch_describe(addr), raw);
}

void rt_bad_stack(u32 sp) {
    fatal("pile hors de la mémoire principale : %08X", sp);
}

/* Overlays in memory (bit = overlay number), for the scenes of the report (diag.c). */
u64 g_overlay_mask;

/* Called once per frame: logs the overlays that came in or went away. */
void dispatch_track_overlays(void) {
    static bool loaded[256];
    for (int i = 0; i < g_module_count && i < 256; i++) {
        const GuestModule *m = &g_modules[i];
        if (m->overlay_id < 0 || !m->funcs) continue;
        bool now = module_loaded(m);
        if (now != loaded[i]) {
            loaded[i] = now;
            if (m->overlay_id < 64) {
                if (now) g_overlay_mask |= 1ull << m->overlay_id;
                else g_overlay_mask &= ~(1ull << m->overlay_id);
            }
            LOGI("overlay", "%s %s", m->name, now ? "chargé" : "remplacé");
        }
    }
}
