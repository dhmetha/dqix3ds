/* What the generated code sees of the runtime: CPU state, memory access, flag helpers and the
 * runtime services it calls. Included by every generated file, so keep it lean. */
#pragma once

#include <stdint.h>
#include <stddef.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;

#if defined(__GNUC__)
#define LIKELY(x) __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define LIKELY(x) (x)
#define UNLIKELY(x) (x)
#endif

/* ---------------------------------------------------------------------------------------------
 * CPU state shared between functions. Inside a function the registers live in C locals; this
 * structure is exact only at the points where the generated code calls S(). */

enum { BANK_USR, BANK_FIQ, BANK_IRQ, BANK_SVC, BANK_ABT, BANK_UND, BANK_COUNT };

typedef struct Cpu {
    u32 r[16];
    u32 fn, fz, fc, fv, fq;          /* condition flags, 0 or 1 */
    u32 cpsr_ctl;                     /* CPSR bits 0-7: mode, T, F, I */
    u32 spsr;                         /* SPSR of the current mode */
    u32 bank_r13[BANK_COUNT], bank_r14[BANK_COUNT], bank_spsr[BANK_COUNT];
} Cpu;

typedef struct Core {
    Cpu state;
    s32 budget;                       /* instructions left before the runtime catches up with the hardware (see TICK) */
    void (*volatile prof_fn)(void);   /* the generated function running on the game's thread (set by L(), at its start and
                                       * after each call), or a phase of the runtime (PROF_PHASE): read by the console's
                                       * sampling profiler */
} Core;
/* On 3DS at a fixed place (mem.c): its address is then part of the instructions, not one more word to read. */
#ifdef __3DS__
#define CORE (*(Core *)0x0D800000u)
#else
extern Core g_core;
#define CORE g_core
#endif
#define cpu CORE.state
#define g_budget CORE.budget
#define g_prof_fn CORE.prof_fn

#ifdef DQIX_PROF_FN   /* (3DS debug build, option DQIX3DS_DEBUG) */
#define PROF_FN(f) (g_prof_fn = (f))
#else
#define PROF_FN(f) ((void)0)
#endif

/* ---------------------------------------------------------------------------------------------
 * Memory. Pages of 16 KiB map DS addresses to host memory; a NULL page goes to the slow path
 * (I/O registers, unmapped areas). The ARM9 aligns word and halfword accesses: an unaligned
 * ldr reads the aligned word and rotates it, str and strh ignore the low bits. */

#define PAGE_SHIFT 14
#define PAGE_MASK ((1u << PAGE_SHIFT) - 1)
extern u8 *g_rpage[1u << (32 - PAGE_SHIFT)];
extern u8 *g_wpage[1u << (32 - PAGE_SHIFT)];

u32 mem_slow_read32(u32 addr);
u32 mem_slow_read16(u32 addr);
u32 mem_slow_read8(u32 addr);
void mem_slow_write32(u32 addr, u32 value);
void mem_slow_write16(u32 addr, u32 value);
void mem_slow_write8(u32 addr, u32 value);

static inline u32 ror32(u32 v, u32 s) {
    s &= 31;
    return s ? (v >> s) | (v << (32 - s)) : v;
}

/* By the page table: any address. */
static inline u32 page_read32(u32 a) {
    u8 *p = g_rpage[a >> PAGE_SHIFT];
    if (LIKELY(p != NULL)) return *(const u32 *)(p + (a & PAGE_MASK & ~3u));
    return mem_slow_read32(a & ~3u);
}
static inline u32 page_read16(u32 a) {
    u8 *p = g_rpage[a >> PAGE_SHIFT];
    if (LIKELY(p != NULL)) return *(const u16 *)(p + (a & PAGE_MASK & ~1u));
    return mem_slow_read16(a & ~1u);
}
static inline u32 page_read8(u32 a) {
    u8 *p = g_rpage[a >> PAGE_SHIFT];
    if (LIKELY(p != NULL)) return p[a & PAGE_MASK];
    return mem_slow_read8(a);
}
static inline void page_write32(u32 a, u32 v) {
    u8 *p = g_wpage[a >> PAGE_SHIFT];
    if (LIKELY(p != NULL)) *(u32 *)(p + (a & PAGE_MASK & ~3u)) = v;
    else mem_slow_write32(a & ~3u, v);
}
static inline void page_write16(u32 a, u32 v) {
    u8 *p = g_wpage[a >> PAGE_SHIFT];
    if (LIKELY(p != NULL)) *(u16 *)(p + (a & PAGE_MASK & ~1u)) = (u16)v;
    else mem_slow_write16(a & ~1u, v);
}
static inline void page_write8(u32 a, u32 v) {
    u8 *p = g_wpage[a >> PAGE_SHIFT];
    if (LIKELY(p != NULL)) p[a & PAGE_MASK] = (u8)v;
    else mem_slow_write8(a, v);
}

/* The window: the main RAM, its mirror and the DTCM (0x02000000 to 0x027FFFFF), more than nine in ten of
 * the game's accesses. The 3DS maps them at one fixed place, as the DS sees them (mem.c): no table to
 * look in. One comparison tells the addresses that are in it and aligned; the others go by the table. */
#define WINDOW_DS 0x02000000u
#define WINDOW_SIZE 0x00800000u
#ifdef __3DS__
#define WINDOW_HOST 0x0D000000u
#define IN_WINDOW(a, align) LIKELY(ror32((a) - WINDOW_DS, (align)) < WINDOW_SIZE >> (align))
#define WINDOW_AT(type, a) (*(type *)((a) + (WINDOW_HOST - WINDOW_DS)))
/* The way by the table, for the game's code: called so that it keeps every register but its result (mem.c),
 * for the compiler to have them all across an access. */
#define MEM_KEPT "lr", "cc", "memory", "d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7"
#define MEM_LOAD(name) \
    static inline u32 name(u32 a) { \
        register u32 r0 __asm__("r0") = a; \
        __asm__ volatile("bl " #name "_kept" : "+r"(r0) : : MEM_KEPT); \
        return r0; \
    }
#define MEM_STORE(name) \
    static inline void name(u32 a, u32 v) { \
        register u32 r0 __asm__("r0") = a; \
        register u32 r1 __asm__("r1") = v; \
        __asm__ volatile("bl " #name "_kept" : : "r"(r0), "r"(r1) : MEM_KEPT); \
    }
MEM_LOAD(mem_read32a)   /* the word that holds the address */
MEM_LOAD(mem_read32)    /* turned, as an unaligned ldr */
MEM_LOAD(mem_read16)
MEM_LOAD(mem_read8)
MEM_STORE(mem_write32)
MEM_STORE(mem_write16)
MEM_STORE(mem_write8)
#define MEM_WORDS(name, type) \
    static inline void name(u32 addr, type *words, u32 n) { \
        register u32 r0 __asm__("r0") = addr; \
        register type *r1 __asm__("r1") = words; \
        register u32 r2 __asm__("r2") = n; \
        __asm__ volatile("bl " #name "_kept" : : "r"(r0), "r"(r1), "r"(r2) : MEM_KEPT); \
    }
MEM_WORDS(mem_read_words, u32)
MEM_WORDS(mem_write_words, const u32)
static inline u32 RD32A(u32 a) { return IN_WINDOW(a, 2) ? WINDOW_AT(const u32, a) : mem_read32a(a); }
static inline u32 RD32(u32 a) { return IN_WINDOW(a, 2) ? WINDOW_AT(const u32, a) : mem_read32(a); }
static inline u32 RD16(u32 a) { return IN_WINDOW(a, 1) ? WINDOW_AT(const u16, a) : mem_read16(a); }
static inline u32 RD8(u32 a) { return IN_WINDOW(a, 0) ? WINDOW_AT(const u8, a) : mem_read8(a); }
static inline void WR32A(u32 a, u32 v) { if (IN_WINDOW(a, 2)) WINDOW_AT(u32, a) = v; else mem_write32(a, v); }
static inline void WR16(u32 a, u32 v) { if (IN_WINDOW(a, 1)) WINDOW_AT(u16, a) = (u16)v; else mem_write16(a, v); }
static inline void WR8(u32 a, u32 v) { if (IN_WINDOW(a, 0)) WINDOW_AT(u8, a) = (u8)v; else mem_write8(a, v); }
/* The same o bytes (under 4 KiB) after a register b: the fields of an object, the local variables. Asked of b alone,
 * whatever the field, so that the compiler asks once. */
#define NEAR(b) LIKELY(ror32((b) - WINDOW_DS, 2) < (WINDOW_SIZE - 0x10000u) >> 2)
static inline u32 RD32A_AT(u32 b, u32 o) { return NEAR(b) ? WINDOW_AT(const u32, b + o) : mem_read32a(b + o); }
static inline u32 RD32_AT(u32 b, u32 o) { return NEAR(b) ? WINDOW_AT(const u32, b + o) : mem_read32(b + o); }
static inline u32 RD16_AT(u32 b, u32 o) { return NEAR(b) ? WINDOW_AT(const u16, b + o) : RD16(b + o); }
static inline u32 RD8_AT(u32 b, u32 o) { return NEAR(b) ? WINDOW_AT(const u8, b + o) : RD8(b + o); }
static inline void WR32A_AT(u32 b, u32 o, u32 v) { if (NEAR(b)) WINDOW_AT(u32, b + o) = v; else mem_write32(b + o, v); }
static inline void WR16_AT(u32 b, u32 o, u32 v) { if (NEAR(b)) WINDOW_AT(u16, b + o) = (u16)v; else WR16(b + o, v); }
static inline void WR8_AT(u32 b, u32 o, u32 v) { if (NEAR(b)) WINDOW_AT(u8, b + o) = (u8)v; else WR8(b + o, v); }
/* Where the n words from lo (aligned) are, for ldm and stm; NULL: mem_read_words, mem_write_words (and for the
 * last 64 KiB of the window, which the game hardly uses: the comparison is shorter so). */
static inline u32 *block_r(u32 lo, u32 n) { return LIKELY(lo - WINDOW_DS < WINDOW_SIZE - 0x10000u) ? &WINDOW_AT(u32, lo) : NULL; }
#define block_w block_r
/* On the stack, at a known distance from sp (recomp.py, _Saves.on_stack): in the window for sure. */
#define RD32_SP(a) WINDOW_AT(const u32, a)
#define RD16_SP(a) ((u32)WINDOW_AT(const u16, a))
#define RD8_SP(a) ((u32)WINDOW_AT(const u8, a))
#define WR32_SP(a, v) (WINDOW_AT(u32, a) = (v))
#define WR16_SP(a, v) (WINDOW_AT(u16, a) = (u16)(v))
#define WR8_SP(a, v) (WINDOW_AT(u8, a) = (u8)(v))
static inline u32 *block_sp(u32 lo, u32 n) {
    u32 *p = &WINDOW_AT(u32, lo);
    if (p == NULL) __builtin_unreachable();   /* (the other way, by mem_read_words, goes away) */
    return p;
}
#define SP_SET(sp) do { if (UNLIKELY((sp) - WINDOW_DS >= WINDOW_SIZE)) rt_bad_stack(sp); } while (0)
#else
/* ldm/stm whose words are not all in one plain page: a word at a time, going up. */
void mem_read_words(u32 addr, u32 *out, u32 n);
void mem_write_words(u32 addr, const u32 *in, u32 n);
static inline u32 RD32A(u32 a) { return page_read32(a); }
static inline u32 RD32(u32 a) { return ror32(page_read32(a), (a & 3) * 8); }
static inline u32 RD16(u32 a) { return page_read16(a); }
static inline u32 RD8(u32 a) { return page_read8(a); }
static inline void WR32A(u32 a, u32 v) { page_write32(a, v); }
static inline void WR16(u32 a, u32 v) { page_write16(a, v); }
static inline void WR8(u32 a, u32 v) { page_write8(a, v); }
static inline u32 *block_in(u8 *p, u32 lo, u32 n) {
    return LIKELY(p != NULL && (lo & PAGE_MASK) <= PAGE_MASK + 1 - 4 * n) ? (u32 *)(p + (lo & PAGE_MASK)) : NULL;
}
static inline u32 *block_r(u32 lo, u32 n) { return block_in(g_rpage[lo >> PAGE_SHIFT], lo, n); }
static inline u32 *block_w(u32 lo, u32 n) { return block_in(g_wpage[lo >> PAGE_SHIFT], lo, n); }
#define RD32A_AT(b, o) RD32A((b) + (o))
#define RD32_AT(b, o) RD32((b) + (o))
#define RD16_AT(b, o) RD16((b) + (o))
#define RD8_AT(b, o) RD8((b) + (o))
#define WR32A_AT(b, o, v) WR32A((b) + (o), v)
#define WR16_AT(b, o, v) WR16((b) + (o), v)
#define WR8_AT(b, o, v) WR8((b) + (o), v)
#define RD32_SP RD32A
#define RD16_SP RD16
#define RD8_SP RD8
#define WR32_SP WR32A
#define WR16_SP WR16
#define WR8_SP WR8
#define block_sp block_w
#define SP_SET(sp) ((void)0)
#endif
#define RDS16_SP(a) ((u32)(s32)(s16)RD16_SP(a))
#define RDS8_SP(a) ((u32)(s32)(s8)RD8_SP(a))
/* Registers pushed from `cpu` and popped to it, in one go. */
static inline void copy_words(u32 *to, const u32 *from, u32 n) { __builtin_memcpy(to, from, 4 * n); }
static inline u32 RDS16(u32 a) { return (u32)(s32)(s16)RD16(a); }
static inline u32 RDS8(u32 a) { return (u32)(s32)(s8)RD8(a); }
static inline u32 RDS16_AT(u32 b, u32 o) { return (u32)(s32)(s16)RD16_AT(b, o); }
static inline u32 RDS8_AT(u32 b, u32 o) { return (u32)(s32)(s8)RD8_AT(b, o); }
#define WR32 WR32A
#define WR32_AT WR32A_AT

/* ---------------------------------------------------------------------------------------------
 * Flags. The generated code keeps them in locals fn, fz, fc, fv, and in lt whether N and V differ: after a
 * comparison, "less than" (signed). */

#define MRS_CPSR() (cpu.cpsr_ctl | (fn << 31) | (fz << 30) | (fc << 29) | (fv << 28) | (cpu.fq << 27))
#define SET_FLAGS(v) do { u32 v_ = (v); fn = v_ >> 31; fz = (v_ >> 30) & 1; fc = (v_ >> 29) & 1; \
    fv = (v_ >> 28) & 1; lt = fn ^ fv; cpu.fq = (v_ >> 27) & 1; } while (0)

#define LOGIC_FLAGS(res, c) (fn = (res) >> 31, fz = (res) == 0, fc = (c), lt = fn ^ fv)
#define ADDS(d, a, b) do { u32 a_ = (a), b_ = (b), r_ = a_ + b_; fn = r_ >> 31; fz = r_ == 0; \
    fc = r_ < a_; fv = (~(a_ ^ b_) & (a_ ^ r_)) >> 31; lt = fn ^ fv; (d) = r_; } while (0)
#define SUBS(d, a, b) do { u32 a_ = (a), b_ = (b), r_ = a_ - b_; fn = r_ >> 31; fz = r_ == 0; \
    fc = a_ >= b_; fv = ((a_ ^ b_) & (a_ ^ r_)) >> 31; lt = (s32)a_ < (s32)b_; (d) = r_; } while (0)
#define ADD_FLAGS(a, b) do { u32 none_; ADDS(none_, a, b); } while (0)
#define SUB_FLAGS(a, b) do { u32 none_; SUBS(none_, a, b); } while (0)
#define RSBS(d, a, b) SUBS(d, b, a)
#define ADCS(d, a, b) do { u32 a_ = (a), b_ = (b); u64 w_ = (u64)a_ + b_ + fc; u32 r_ = (u32)w_; \
    fn = r_ >> 31; fz = r_ == 0; fc = (u32)(w_ >> 32); fv = (~(a_ ^ b_) & (a_ ^ r_)) >> 31; lt = fn ^ fv; (d) = r_; } while (0)
#define SBCS(d, a, b) do { u32 a_ = (a), b_ = (b), nb_ = fc ^ 1, r_ = a_ - b_ - nb_; fn = r_ >> 31; \
    fz = r_ == 0; fc = (u64)a_ >= (u64)b_ + nb_; fv = ((a_ ^ b_) & (a_ ^ r_)) >> 31; lt = fn ^ fv; (d) = r_; } while (0)
#define RSCS(d, a, b) SBCS(d, b, a)

/* Shifts by a register (amount 0-255), with and without the carry out. */
static inline u32 lsl_r(u32 v, u32 s) { return s < 32 ? v << s : 0; }
static inline u32 lsr_r(u32 v, u32 s) { return s < 32 ? v >> s : 0; }
static inline u32 asr_r(u32 v, u32 s) { return (u32)((s32)v >> (s < 32 ? s : 31)); }
static inline u32 ror_r(u32 v, u32 s) { return ror32(v, s); }
static inline u32 lsl_c(u32 v, u32 s, u32 *c) {
    if (s == 0) return v;
    if (s < 32) { *c = (v >> (32 - s)) & 1; return v << s; }
    *c = s == 32 ? (v & 1) : 0;
    return 0;
}
static inline u32 lsr_c(u32 v, u32 s, u32 *c) {
    if (s == 0) return v;
    if (s < 32) { *c = (v >> (s - 1)) & 1; return v >> s; }
    *c = s == 32 ? (v >> 31) : 0;
    return 0;
}
static inline u32 asr_c(u32 v, u32 s, u32 *c) {
    if (s == 0) return v;
    if (s < 32) { *c = (v >> (s - 1)) & 1; return (u32)((s32)v >> s); }
    *c = v >> 31;
    return (u32)((s32)v >> 31);
}
static inline u32 ror_c(u32 v, u32 s, u32 *c) {
    if (s == 0) return v;
    s &= 31;
    if (s == 0) { *c = v >> 31; return v; }
    *c = (v >> (s - 1)) & 1;
    return ror32(v, s);
}

/* Saturating arithmetic of the v5TE instructions (they set the sticky Q flag). */
static inline u32 qadd_sat(u32 a, u32 b) {
    s64 r = (s64)(s32)a + (s32)b;
    if (r > INT32_MAX) { cpu.fq = 1; return (u32)INT32_MAX; }
    if (r < INT32_MIN) { cpu.fq = 1; return (u32)INT32_MIN; }
    return (u32)r;
}
static inline u32 qsub_sat(u32 a, u32 b) {
    s64 r = (s64)(s32)a - (s32)b;
    if (r > INT32_MAX) { cpu.fq = 1; return (u32)INT32_MAX; }
    if (r < INT32_MIN) { cpu.fq = 1; return (u32)INT32_MIN; }
    return (u32)r;
}
static inline u32 qadd_flag(u32 a, u32 b) {
    u32 r = a + b;
    if (~(a ^ b) & (a ^ r) & 0x80000000u) cpu.fq = 1;
    return r;
}

/* ---------------------------------------------------------------------------------------------
 * Runtime services. Each is called with `cpu` up to date (after S()). */

void rt_call(u32 target);                         /* call the code at a DS address (bit 0: Thumb) */
void rt_return_elsewhere(u32 target, u32 ret);    /* go on at `target`, then return to `ret` */
/* A jump to another function (a C function, or a DS address) while lr (`lr`) is not the
 * caller's return (`expect`, the jumping function's lr_in): see dispatch.c. */
void rt_tail_fn(void (*fn)(void), u32 lr, u32 expect);
void rt_tail_addr(u32 target, u32 lr, u32 expect);
void rt_lr_call(void (*fn)(void));                 /* a call made by setting lr: dispatch.c */
void rt_swi(u32 number);
void rt_msr(int spsr, u32 mask, u32 value);
void rt_mcr(int cp, int opc1, int crn, int crm, int opc2, u32 value);
u32 rt_mrc(int cp, int opc1, int crn, int crm, int opc2);
void rt_exception_return(void);
void rt_tick(u32 loop_addr);
void rt_bad_jump(u32 site, u32 target);
void rt_unimplemented(u32 addr, u32 raw);
void rt_bad_stack(u32 sp);

/* Backward branches: when the budget runs out, the runtime catches up (timers, display,
 * interrupts) while the CPU state is exact. */
#define TICK(n, addr, save, back) do { if (UNLIKELY((g_budget -= (n)) <= 0)) { save; rt_tick(addr); L(); back; } } while (0)

/* A return goes where the code says; if that is not where the caller expects, follow it. */
#define RETCHK(v) do { if (UNLIKELY((v) != lr_in) && (((v) ^ lr_in) & ~1u) != 0) { rt_return_elsewhere((v), lr_in); return; } } while (0)

/* After a jump to another function: if lr was changed before the jump, the callee "returned"
 * there, not to our caller. */
#define TAILRET(lr) do { if (UNLIKELY(((((lr)) ^ lr_in) & ~1u) != 0)) rt_return_elsewhere((lr), lr_in); } while (0)
