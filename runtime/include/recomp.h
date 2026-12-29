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

extern Cpu cpu;

/* Instructions left before the runtime catches up with the hardware (see TICK). */
extern s32 g_budget;

/* The generated function running on the game's thread (set by L(), at its start and after each
 * call), or a phase of the runtime (PROF_PHASE): read by the console's sampling profiler. */
extern void (*volatile g_prof_fn)(void);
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
/* ldm/stm whose words are not all in one plain page: a word at a time, going up. */
void mem_read_words(u32 addr, u32 *out, u32 n);
void mem_write_words(u32 addr, const u32 *in, u32 n);

static inline u32 ror32(u32 v, u32 s) {
    s &= 31;
    return s ? (v >> s) | (v << (32 - s)) : v;
}

static inline u32 RD32A(u32 a) {
    u8 *p = g_rpage[a >> PAGE_SHIFT];
    if (LIKELY(p != NULL)) return *(const u32 *)(p + (a & PAGE_MASK & ~3u));
    return mem_slow_read32(a & ~3u);
}
static inline u32 RD32(u32 a) { return ror32(RD32A(a), (a & 3) * 8); }
static inline u32 RD16(u32 a) {
    u8 *p = g_rpage[a >> PAGE_SHIFT];
    if (LIKELY(p != NULL)) return *(const u16 *)(p + (a & PAGE_MASK & ~1u));
    return mem_slow_read16(a & ~1u);
}
static inline u32 RDS16(u32 a) { return (u32)(s32)(s16)RD16(a); }
static inline u32 RD8(u32 a) {
    u8 *p = g_rpage[a >> PAGE_SHIFT];
    if (LIKELY(p != NULL)) return p[a & PAGE_MASK];
    return mem_slow_read8(a);
}
static inline u32 RDS8(u32 a) { return (u32)(s32)(s8)RD8(a); }

static inline void WR32A(u32 a, u32 v) {
    u8 *p = g_wpage[a >> PAGE_SHIFT];
    if (LIKELY(p != NULL)) *(u32 *)(p + (a & PAGE_MASK & ~3u)) = v;
    else mem_slow_write32(a & ~3u, v);
}
#define WR32 WR32A
static inline void WR16(u32 a, u32 v) {
    u8 *p = g_wpage[a >> PAGE_SHIFT];
    if (LIKELY(p != NULL)) *(u16 *)(p + (a & PAGE_MASK & ~1u)) = (u16)v;
    else mem_slow_write16(a & ~1u, v);
}
static inline void WR8(u32 a, u32 v) {
    u8 *p = g_wpage[a >> PAGE_SHIFT];
    if (LIKELY(p != NULL)) p[a & PAGE_MASK] = (u8)v;
    else mem_slow_write8(a, v);
}

/* ---------------------------------------------------------------------------------------------
 * Flags. The generated code keeps them in locals fn, fz, fc, fv. */

#define MRS_CPSR() (cpu.cpsr_ctl | (fn << 31) | (fz << 30) | (fc << 29) | (fv << 28) | (cpu.fq << 27))
#define SET_FLAGS(v) do { u32 v_ = (v); fn = v_ >> 31; fz = (v_ >> 30) & 1; fc = (v_ >> 29) & 1; \
    fv = (v_ >> 28) & 1; cpu.fq = (v_ >> 27) & 1; } while (0)

#define LOGIC_FLAGS(res, c) (fn = (res) >> 31, fz = (res) == 0, fc = (c))
#define ADD_FLAGS(a, b) do { u32 a_ = (a), b_ = (b), r_ = a_ + b_; fn = r_ >> 31; fz = r_ == 0; \
    fc = r_ < a_; fv = (~(a_ ^ b_) & (a_ ^ r_)) >> 31; } while (0)
#define SUB_FLAGS(a, b) do { u32 a_ = (a), b_ = (b), r_ = a_ - b_; fn = r_ >> 31; fz = r_ == 0; \
    fc = a_ >= b_; fv = ((a_ ^ b_) & (a_ ^ r_)) >> 31; } while (0)
#define ADDS(d, a, b) do { u32 a_ = (a), b_ = (b), r_ = a_ + b_; fn = r_ >> 31; fz = r_ == 0; \
    fc = r_ < a_; fv = (~(a_ ^ b_) & (a_ ^ r_)) >> 31; (d) = r_; } while (0)
#define SUBS(d, a, b) do { u32 a_ = (a), b_ = (b), r_ = a_ - b_; fn = r_ >> 31; fz = r_ == 0; \
    fc = a_ >= b_; fv = ((a_ ^ b_) & (a_ ^ r_)) >> 31; (d) = r_; } while (0)
#define RSBS(d, a, b) SUBS(d, b, a)
#define ADCS(d, a, b) do { u32 a_ = (a), b_ = (b); u64 w_ = (u64)a_ + b_ + fc; u32 r_ = (u32)w_; \
    fn = r_ >> 31; fz = r_ == 0; fc = (u32)(w_ >> 32); fv = (~(a_ ^ b_) & (a_ ^ r_)) >> 31; (d) = r_; } while (0)
#define SBCS(d, a, b) do { u32 a_ = (a), b_ = (b), nb_ = fc ^ 1, r_ = a_ - b_ - nb_; fn = r_ >> 31; \
    fz = r_ == 0; fc = (u64)a_ >= (u64)b_ + nb_; fv = ((a_ ^ b_) & (a_ ^ r_)) >> 31; (d) = r_; } while (0)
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

/* Backward branches: when the budget runs out, the runtime catches up (timers, display,
 * interrupts) while the CPU state is exact. */
#define TICK(n, addr, save) do { if (UNLIKELY((g_budget -= (n)) <= 0)) { save; rt_tick(addr); L(); } } while (0)

/* A return goes where the code says; if that is not where the caller expects, follow it. */
#define RETCHK(v) do { if (UNLIKELY((((v) ^ lr_in) & ~1u) != 0)) { rt_return_elsewhere((v), lr_in); return; } } while (0)

/* After a jump to another function: if lr was changed before the jump, the callee "returned"
 * there, not to our caller. */
#define TAILRET(lr) do { if (UNLIKELY(((((lr)) ^ lr_in) & ~1u) != 0)) rt_return_elsewhere((lr), lr_in); } while (0)
