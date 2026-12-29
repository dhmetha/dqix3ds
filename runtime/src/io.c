/* ARM9 I/O registers (0x04000000-0x04FFFFFF).
 *
 * The hardware answers at once: a DMA copies everything when it starts, the divider and the
 * square root have their result as soon as the operands are written, a cartridge read has its
 * data ready immediately. 3D commands go to gpu3d.c; other plain registers (display, 3D
 * settings...) are stored, and read by the engines that use them.
 *
 * The ARM7 is not emulated yet: what the ARM9 sends it through the IPC registers goes to
 * arm7.c, which answers the way the real one would for what the game needs. */

#include <stdlib.h>
#include <string.h>

#include "dispatch.h"
#include "runtime.h"

static u8 regs[0x2000]; /* raw storage for 0x04000000-0x04001FFF */
#define REG16(off) (*(u16 *)&regs[(off)])
#define REG32(off) (*(u32 *)&regs[(off)])

/* Offset of an I/O address (always 0x04xxxxxx, see is_io in mem.c). A mask, not
 * `addr - 0x04000000`: from the subtraction GCC folds `regs - 0x04000000` into one
 * constant address, below the 3DSX base, that Luma's loader refuses to relocate
 * (the 3DSX then crashes `loader` at launch). */
#define IO_OFF(addr) ((addr) & 0x00FFFFFFu)

static u32 ime, ie, iflags;
static u16 dispstat;
static u16 keyinput = 0x03FF;
static u32 gxstat_ctl;

void time_force_tick(void);
u32 time_vcount(void);
bool time_in_hblank(void);
void arm7_sync_from_arm9(u32 value, bool irq);
void arm7_fifo_from_arm9(u32 word);

/* ---------------------------------------------------------------------------------------------
 * Interrupts */

void io_raise_irq(u32 bits) {
    iflags |= bits;
    if (ie & bits) time_force_tick();
}

bool io_irq_pending(void) { return ime && (ie & iflags); }

/* The geometry FIFO interrupt follows a level: while the condition chosen in GXSTAT bits
 * 30-31 holds (FIFO less than half full, or empty), IF bit 21 is set again as soon as the
 * game clears it. Commands are not queued here, so the FIFO is always empty. */
static void gx_fifo_irq(void) {
    u32 mode = gxstat_ctl >> 30;
    if (mode == 1 || mode == 2) io_raise_irq(IRQ_GXFIFO);
}

static void clear_iflags(u32 bits) {
    iflags &= ~bits;
    if (bits & IRQ_GXFIFO) gx_fifo_irq();
}
bool io_irq_waiting(void) { return (ie & iflags) != 0; }

/* ---------------------------------------------------------------------------------------------
 * DMA */

typedef struct {
    u32 src, dst, cnt;
    u32 cur_src, cur_dst;
} Dma;
static Dma dma[4];
static u32 dma_fill[4];

static int dma_mode(int ch) { return (dma[ch].cnt >> 27) & 7; }
static bool dma_enabled(int ch) { return dma[ch].cnt >> 31; }

static void dma_store(int ch) {
    REG32(0xB0 + 12 * ch) = dma[ch].src;
    REG32(0xB4 + 12 * ch) = dma[ch].dst;
    REG32(0xB8 + 12 * ch) = dma[ch].cnt;
}

static void dma_run(int ch) {
    Dma *d = &dma[ch];
    u32 ctl = d->cnt >> 16;
    u32 count = d->cnt & 0x1FFFFF;
    if (count == 0) count = 0x200000;
    bool word = ctl & (1 << 10);
    int dst_ctl = (ctl >> 5) & 3, src_ctl = (ctl >> 7) & 3;
    s32 unit = word ? 4 : 2;
    s32 dinc = (dst_ctl == 0 || dst_ctl == 3) ? unit : dst_ctl == 1 ? -unit : 0;
    s32 sinc = src_ctl == 0 ? unit : src_ctl == 1 ? -unit : 0;
    u32 s = d->cur_src, t = d->cur_dst;
    LOGT("dma", "DMA%d %08X -> %08X, %u x %d octets, mode %d", ch, s, t, count, unit, dma_mode(ch));
    if (word && dinc == 0 && (t & ~0x3Fu) == 0x04000400u) {
        /* to the geometry FIFO, the usual way of sending a 3D model: straight to the engine, a
         * page of plain memory at a time when the source goes up (the engine never writes the
         * game's memory: the words are the same as read one by one) */
        u32 i = 0;
        if (sinc == 4) {
            while (i < count) {
                const u8 *sp = g_rpage[(s & ~3u) >> PAGE_SHIFT];
                if (!sp) break;
                u32 room = (PAGE_MASK + 1 - (s & PAGE_MASK & ~3u)) / 4, n = count - i;
                if (n > room) n = room;
                gpu3d_fifo_write_words((const u32 *)(sp + (s & PAGE_MASK & ~3u)), n);
                i += n;
                s += n * 4;
            }
        }
        for (; i < count; i++, s += (u32)sinc) gpu3d_fifo_write(RD32A(s));
    } else {
        u32 i = 0;
        if (sinc == unit && dinc == unit) {
            /* memory to memory, both going up: a page at a time, while both sides are plain
             * memory (else, and for what is left, word by word below) */
            const u32 align = ~(u32)(unit - 1);
            while (i < count) {
                u32 sa = s & align, ta = t & align;
                const u8 *sp = g_rpage[sa >> PAGE_SHIFT];
                u8 *tp = g_wpage[ta >> PAGE_SHIFT];
                if (!sp || !tp) break;
                sp += sa & PAGE_MASK;
                tp += ta & PAGE_MASK;
                u32 room_s = PAGE_MASK + 1 - (sa & PAGE_MASK), room_t = PAGE_MASK + 1 - (ta & PAGE_MASK);
                u32 room = room_s < room_t ? room_s : room_t, bytes = (count - i) * (u32)unit;
                if (bytes > room) bytes = room;
                /* a forward copy onto itself a little further repeats the start: as the DS */
                if (tp > sp && tp < sp + bytes) break;
                memmove(tp, sp, bytes);
                i += bytes / (u32)unit;
                s += bytes;
                t += bytes;
            }
        }
        for (; i < count; i++) {
            if (word) WR32A(t, RD32A(s));
            else WR16(t, RD16(s));
            s += (u32)sinc;
            t += (u32)dinc;
        }
    }
    d->cur_src = s;
    d->cur_dst = dst_ctl == 3 ? d->dst : t;
    if (ctl & (1 << 14)) io_raise_irq(IRQ_DMA0 << ch);
    if (!(ctl & (1 << 9)) || dma_mode(ch) == 0) {
        d->cnt &= ~0x80000000u;
        dma_store(ch);
    }
}

static void card_dma_pump(void);

static void dma_write_cnt(int ch, u32 value) {
    Dma *d = &dma[ch];
    bool was = dma_enabled(ch);
    d->cnt = value;
    if (!was && dma_enabled(ch)) {
        d->cur_src = d->src;
        d->cur_dst = d->dst;
        int mode = dma_mode(ch);
        if (mode == 0) dma_run(ch);
        else if (mode == 5) card_dma_pump();
        else if (mode == 7) { /* geometry FIFO: the FIFO takes everything at once */
            diag_hit(DIAG_3D_DMA);
            dma_run(ch);
        }
    }
}

static void dma_trigger(int mode) {
    for (int ch = 0; ch < 4; ch++)
        if (dma_enabled(ch) && dma_mode(ch) == mode) dma_run(ch);
}

/* ---------------------------------------------------------------------------------------------
 * Display timing (time.c calls these) */

void frontend_vblank(void);

void io_display_line(u32 line) {
    if (line == 192) {
        if (dispstat & (1 << 3)) io_raise_irq(IRQ_VBLANK);
        dma_trigger(1);
    }
    u32 lyc = (dispstat >> 8) | ((u32)(dispstat & 0x80) << 1);
    if (line == lyc && (dispstat & (1 << 5))) io_raise_irq(IRQ_VCOUNT);
}

void io_display_hblank(u32 line) {
    if (line < 192) {
        PROF_PHASE(PH_GPU2D);
        /* the time it takes, measured on one drawn frame in 4 (reading the clock costs a
         * system call on 3DS) */
        static u32 drawn;
        if (line == 0 && !g_gpu2d_skip) drawn++;
        if (g_gpu2d_skip || drawn % 4) {
            gpu2d_line((int)line);
        } else {
            u64 t0 = host_ticks();
            gpu2d_line((int)line);
            g_prof_ticks[PROF_GPU2D] += 4 * (host_ticks() - t0);
        }
        PROF_END();
    }
    if (dispstat & (1 << 4)) io_raise_irq(IRQ_HBLANK);
    if (line < 192) dma_trigger(2);
}

static u16 read_dispstat(void) {
    u32 line = time_vcount();
    u32 lyc = (dispstat >> 8) | ((u32)(dispstat & 0x80) << 1);
    u16 v = dispstat & 0xFFB8;
    if (line >= 192 && line < 262) v |= 1;
    if (time_in_hblank()) v |= 2;
    if (line == lyc) v |= 4;
    return v;
}

/* ---------------------------------------------------------------------------------------------
 * Timers */

typedef struct {
    u16 reload, ctl;
    u32 counter;
    u64 last;
} Timer;
static Timer timers[4];
static const u32 prescale_shift[4] = {0, 6, 8, 10};
/* The next overflow that matters: it only moves when a timer overflows or is set again (counting brings `counter`
 * and `last` forward together). */
static u64 timer_next;
static bool timer_next_known;

static bool timer_running(int i) { return (timers[i].ctl & 0x80) && !(i > 0 && (timers[i].ctl & 4)); }

static void timer_add(int i, u64 ticks) {
    Timer *t = &timers[i];
    u64 c = t->counter + ticks;
    while (c >= 0x10000) {
        timer_next_known = false;
        u64 period = 0x10000 - t->reload;
        u64 extra = (c - 0x10000) / period;   /* overflows beyond the first */
        c = t->reload + (c - 0x10000) % period;
        if (t->ctl & 0x40) io_raise_irq(IRQ_TIMER0 << i);
        if (i < 3 && (timers[i + 1].ctl & 0x84) == 0x84) timer_add(i + 1, 1 + extra);
        break;
    }
    t->counter = (u32)c;
}

void io_timers_update(u64 now) {
    for (int i = 0; i < 4; i++) {
        Timer *t = &timers[i];
        if (!timer_running(i)) {
            t->last = now;
            continue;
        }
        u32 shift = prescale_shift[t->ctl & 3];
        u64 ticks = (now - t->last) >> shift;
        t->last += ticks << shift;
        if (ticks) timer_add(i, ticks);
    }
}

/* Next time a timer overflow matters (it raises an interrupt, maybe through a cascade). */
u64 io_timers_next_event(void) {
    if (LIKELY(timer_next_known)) return timer_next;
    u64 best = UINT64_MAX;
    for (int i = 0; i < 4; i++) {
        if (!timer_running(i)) continue;
        bool matters = false;
        for (int j = i; j < 4; j++) {
            if (timers[j].ctl & 0x40) { matters = true; break; }
            if (j + 1 >= 4 || (timers[j + 1].ctl & 0x84) != 0x84) break;
        }
        if (!matters) continue;
        u32 shift = prescale_shift[timers[i].ctl & 3];
        u64 when = timers[i].last + ((u64)(0x10000 - timers[i].counter) << shift);
        if (when < best) best = when;
    }
    timer_next = best;
    timer_next_known = true;
    return best;
}

static u16 timer_read(int i) {
    io_timers_update(time_now());
    return (u16)timers[i].counter;
}

static void timer_write_ctl(int i, u16 value) {
    io_timers_update(time_now());
    Timer *t = &timers[i];
    bool was = t->ctl & 0x80;
    timer_next_known = false;
    t->ctl = value & 0xC7;
    if (!was && (t->ctl & 0x80)) {
        t->counter = t->reload;
        t->last = time_now();
    }
    time_force_tick();
}

/* ---------------------------------------------------------------------------------------------
 * IPC with the ARM7 */

static u32 ipcsync9;          /* ARM9 side of IPCSYNC: output nibble (bits 8-11), IRQ enable (bit 14) */
static u32 arm7_sync_out;     /* ARM7's output nibble, seen in bits 0-3 */
static u16 fifocnt9 = 0;
static u32 fifo7to9[16];
static int fifo7to9_head, fifo7to9_count;
static u32 fifo_last;
static bool fifo_error;

void ipc_arm7_set_sync(u32 value, bool irq) {
    arm7_sync_out = value & 0xF;
    if (irq && (ipcsync9 & (1 << 14))) io_raise_irq(IRQ_IPC_SYNC);
}

bool ipc_arm7_send(u32 word) {
    if (fifo7to9_count >= 16) return false;
    fifo7to9[(fifo7to9_head + fifo7to9_count++) % 16] = word;
    if ((fifocnt9 & (1 << 10)) && (fifocnt9 & 0x8000)) io_raise_irq(IRQ_IPC_RECV);
    return true;
}

static u16 read_fifocnt(void) {
    u16 v = fifocnt9 & ((1 << 2) | (1 << 10) | 0x8000);
    v |= 1;                                   /* send FIFO: the ARM7 empties it at once */
    if (fifo7to9_count == 0) v |= 1 << 8;
    if (fifo7to9_count == 16) v |= 1 << 9;
    if (fifo_error) v |= 1 << 14;
    return v;
}

static void write_fifocnt(u16 value) {
    if (value & (1 << 14)) fifo_error = false;
    bool send_irq_was = fifocnt9 & (1 << 2), recv_irq_was = fifocnt9 & (1 << 10);
    fifocnt9 = value & ((1 << 2) | (1 << 10) | 0x8000);
    if (!send_irq_was && (fifocnt9 & (1 << 2))) io_raise_irq(IRQ_IPC_SEND_EMPTY);
    if (!recv_irq_was && (fifocnt9 & (1 << 10)) && fifo7to9_count) io_raise_irq(IRQ_IPC_RECV);
}

static u32 fifo_recv(void) {
    if (!(fifocnt9 & 0x8000)) return fifo_last;
    if (fifo7to9_count == 0) {
        fifo_error = true;
        return fifo_last;
    }
    fifo_last = fifo7to9[fifo7to9_head];
    fifo7to9_head = (fifo7to9_head + 1) % 16;
    fifo7to9_count--;
    return fifo_last;
}

/* ---------------------------------------------------------------------------------------------
 * Cartridge (the game reads the ROM through these registers, a 512-byte block at a time) */

static u16 auxspicnt;
static u32 romctrl;
static u8 card_cmd[8];
static u8 card_buf[0x4000];
static u32 card_pos, card_len;

static void card_finish(void) {
    romctrl &= ~((1u << 31) | (1u << 23));
    if (auxspicnt & (1 << 14)) io_raise_irq(IRQ_CARD_DONE);
}

static void card_start(void) {
    u32 bs = (romctrl >> 24) & 7;
    u32 len = bs == 0 ? 0 : bs == 7 ? 4 : 0x100u << bs;
    u8 c = card_cmd[0];
    if (len > sizeof card_buf) len = sizeof card_buf;
    if (c == 0xB7) {
        u32 addr = ((u32)card_cmd[1] << 24) | ((u32)card_cmd[2] << 16) | ((u32)card_cmd[3] << 8) | card_cmd[4];
        if (addr < 0x8000) addr = 0x8000 + (addr & 0x1FF);
        cart_read(addr, card_buf, len);
        LOGT("carte", "lecture ROM %08X, %u octets", addr, len);
    } else if (c == 0xB8) {
        for (u32 i = 0; i < len; i += 4) {
            u32 id = cart_chip_id();
            memcpy(card_buf + i, &id, 4);
        }
    } else {
        diag_named(DN_CARD, c, 0);
        memset(card_buf, 0xFF, len);
        LOGD("carte", "commande carte %02X %02X %02X %02X %02X %02X %02X %02X", card_cmd[0], card_cmd[1],
             card_cmd[2], card_cmd[3], card_cmd[4], card_cmd[5], card_cmd[6], card_cmd[7]);
    }
    card_pos = 0;
    card_len = len;
    if (len == 0) {
        card_finish();
        return;
    }
    romctrl |= 1u << 23;
    card_dma_pump();
}

static u32 card_read_data(void) {
    if (!(romctrl & (1u << 31)) || card_pos >= card_len) return 0xFFFFFFFFu;
    u32 v;
    memcpy(&v, card_buf + card_pos, 4);
    card_pos += 4;
    if (card_pos >= card_len) card_finish();
    return v;
}

/* The usual card DMA (a word at each request, from the card's data register to memory going
 * up, repeated, no interrupt of its own): the rest of the block at once, as the words one by one
 * would leave it. False if channel `ch` is set otherwise, or the memory is not plain. */
static bool card_dma_block(int ch) {
    Dma *d = &dma[ch];
    u32 ctl = d->cnt >> 16;
    if ((d->cnt & 0x1FFFFF) != 1 || !(ctl & (1 << 10)) || !(ctl & (1 << 9)) || (ctl & (1 << 14)) ||
        ((ctl >> 5) & 3) != 0 || ((ctl >> 7) & 3) != 2 || (d->cur_src & ~3u) != 0x04100010u ||
        (card_pos & 3) || ((card_len - card_pos) & 3))
        return false;
    u32 t = d->cur_dst & ~3u, bytes = card_len - card_pos;
    for (u32 a = t; a < t + bytes; a = (a | PAGE_MASK) + 1)
        if (!g_wpage[a >> PAGE_SHIFT]) return false;
    for (u32 done = 0; done < bytes;) {
        u32 a = t + done, room = PAGE_MASK + 1 - (a & PAGE_MASK), n = bytes - done < room ? bytes - done : room;
        memcpy(g_wpage[a >> PAGE_SHIFT] + (a & PAGE_MASK), card_buf + card_pos + done, n);
        done += n;
    }
    d->cur_dst = t + bytes;
    card_pos = card_len;
    card_finish();
    return true;
}

/* A DMA channel set to "cartridge" start mode copies each word as the card delivers it. */
static void card_dma_pump(void) {
    for (int ch = 0; ch < 4; ch++)
        if (dma_enabled(ch) && dma_mode(ch) == 5) {
            if ((romctrl & (1u << 31)) && card_pos < card_len && card_dma_block(ch)) return;
            break;
        }
    for (int guard = 0; (romctrl & (1u << 31)) && card_pos < card_len && guard < 0x10000; guard++) {
        int ch;
        for (ch = 0; ch < 4; ch++)
            if (dma_enabled(ch) && dma_mode(ch) == 5) break;
        if (ch == 4) return;
        dma_run(ch);
    }
}

/* ---------------------------------------------------------------------------------------------
 * Divider and square root
 *
 * Worked out when a result (or DIVCNT) is read, not at each write of a parameter: a 64-bit
 * division set up by 32-bit writes was otherwise made 9 times, and the 3DS has no division
 * instruction (the game's Vector3fix_Normalize alone took 2 % of the game's time). */

static bool div_dirty, sqrt_dirty;

/* The 3DS has no division instruction, but its floating-point unit divides and takes square roots:
 * near enough, then put right in whole numbers. */
static inline double wide_double(u64 v) { return (double)(u32)(v >> 32) * 4294967296.0 + (double)(u32)v; }

static u32 root64(u64 v) {
    const double r = __builtin_sqrt(wide_double(v));
    u64 q = r >= 4294967295.0 ? 0xFFFFFFFFu : (u32)r;
    while (q * q > v) q--;
    while (q < 0xFFFFFFFFu && (q + 1) * (q + 1) <= v) q++;
    return (u32)q;
}

static u64 divide64(u64 n, u64 d, u64 *rest) {   /* d: not 0 */
    u64 q = 0;
    if ((n | d) >> 32) {
        const double dd = wide_double(d);
        while (n >= d) {
            const double e = wide_double(n) / dd * (1.0 - 0x1p-50);   /* (never too much) */
            const u32 high = (u32)(e * 0x1p-32);
            u64 k = (u64)high << 32 | (u32)(e - (double)high * 4294967296.0);
            if (!k) k = 1;
            q += k;
            n -= k * d;
        }
    } else {
        q = (u32)n / (u32)d;
        n = (u32)n % (u32)d;
    }
    *rest = n;
    return q;
}

static void math_div(void) {
    const u32 mode = REG16(0x280) & 3;   /* 0: 32 bits by 32; 1, 3: 64 by 32; 2: 64 by 64 */
    s64 num, den, q, r;
    memcpy(&num, &regs[0x290], 8);
    memcpy(&den, &regs[0x298], 8);
    const bool by_zero = den == 0;
    if (mode == 0) num = (s32)num;
    if (mode != 2) den = (s32)den;
    if (den == 0) {
        q = num < 0 ? 1 : -1;
        if (mode == 0) q ^= (s64)-1 << 32;   /* (the sign's half the other way round) */
        r = num;
    } else {
        u64 rest;
        q = (s64)divide64(num < 0 ? -(u64)num : (u64)num, den < 0 ? -(u64)den : (u64)den, &rest);
        if ((num ^ den) < 0) q = -q;
        r = num < 0 ? -(s64)rest : (s64)rest;
        if (mode == 0 && num == INT32_MIN && den == -1) q = (s64)(u32)INT32_MIN;
    }
    memcpy(&regs[0x2A0], &q, 8);
    memcpy(&regs[0x2A8], &r, 8);
    if (by_zero) REG16(0x280) |= 1 << 14;
    else REG16(0x280) &= ~(1 << 14);
}

static void math_sqrt(void) {
    u64 v;
    memcpy(&v, &regs[0x2B8], 8);
    if (!(REG16(0x2B0) & 1)) v &= 0xFFFFFFFFu;
    REG32(0x2B4) = root64(v);
}

/* The game's vectors made one long (NitroSDK's VEC_Normalize, a few hundred times a frame), without
 * going through the registers: 1 / length as (2^56 / length^2) * 2 length. */
void O_Normalize(void);

void hook_Normalize(void) {
    const u32 from = cpu.r[0], to = cpu.r[1];
    const s64 x = (s32)RD32A(from), y = (s32)RD32A(from + 4), z = (s32)RD32A(from + 8);
    const u64 length2 = (u64)(x * x) + (u64)(y * y) + (u64)(z * z);
    if (!length2 || length2 >> 63) {
        O_Normalize();
        return;
    }
    u64 rest;
    const u64 scale = divide64(1ull << 56, length2, &rest) * (u64)(s64)(s32)root64(length2 << 2);
    for (u32 i = 0; i < 12; i += 4)
        WR32A(to + i, (u32)((s64)(scale * (u64)(s64)(s32)RD32A(from + i) + (1ull << 44)) >> 45));
}

/* The results, before register `off` is read. */
static inline void math_settle(u32 off) {
    if (off < 0x280 || off >= 0x2C0) return;
    if (off < 0x2B0) {
        if (div_dirty) {
            div_dirty = false;
            math_div();
        }
    } else if (sqrt_dirty) {
        sqrt_dirty = false;
        math_sqrt();
    }
}

/* ---------------------------------------------------------------------------------------------
 * Register access */

static void unknown_access(const char *what, u32 addr) {
    static u32 seen[64];
    static int n;
    diag_named(what[0] == 'l' ? DN_IO_READ : DN_IO_WRITE, addr, 0);
    for (int i = 0; i < n; i++)
        if (seen[i] == addr) return;
    if (n < 64) seen[n++] = addr;
    LOGD("io", "%s registre %08X", what, addr);
}

u32 io_read16(u32 addr) {
    u32 off = IO_OFF(addr);
    if (off >= sizeof regs) {
        if (addr == 0x04100000 || addr == 0x04100002) return (u16)(fifo_recv() >> (addr & 2) * 8);
        if (addr == 0x04100010 || addr == 0x04100012) return (u16)card_read_data();
        unknown_access("lecture", addr);
        return 0;
    }
    switch (off) {
    case 0x004: return read_dispstat();
    case 0x006: return time_vcount();
    case 0x100: case 0x104: case 0x108: case 0x10C: return timer_read((off - 0x100) / 4);
    case 0x130: return keyinput;
    case 0x180: return (ipcsync9 & 0x4F00) | arm7_sync_out;
    case 0x184: return read_fifocnt();
    case 0x1A0: return auxspicnt;
    case 0x1A4: return (u16)romctrl;
    case 0x1A6: return (u16)(romctrl >> 16);
    case 0x208: return ime;
    case 0x210: return (u16)ie;
    case 0x212: return (u16)(ie >> 16);
    case 0x214: return (u16)iflags;
    case 0x216: return (u16)(iflags >> 16);
    case 0x600: return (u16)gpu3d_gxstat();          /* GXSTAT: tests, matrix stacks; FIFO empty, 3D idle */
    case 0x602: return (u16)((gpu3d_gxstat() | gxstat_ctl) >> 16);
    case 0x604: return (u16)gpu3d_ram_count();
    case 0x606: return (u16)(gpu3d_ram_count() >> 16);
    }
    if (off >= 0x620 && off < 0x6A4) return gpu3d_read(off & ~1u) & 0xFFFF;   /* test and matrix results */
    math_settle(off);
    return REG16(off & ~1u);
}

u32 io_read32(u32 addr) {
    if (addr == 0x04100000) return fifo_recv();
    if (addr == 0x04100010) return card_read_data();
    if (addr == 0x040001A4) return romctrl;   /* polled for each word of a card read */
    if (IO_OFF(addr) >= 0x620 && IO_OFF(addr) < 0x6A4) return gpu3d_read(IO_OFF(addr) & ~3u);
    return io_read16(addr) | (io_read16(addr + 2) << 16);
}

u32 io_read8(u32 addr) { return (io_read16(addr & ~1u) >> ((addr & 1) * 8)) & 0xFF; }

static void write_reg16(u32 off, u32 value);

void io_write32(u32 addr, u32 value) {
    u32 off = IO_OFF(addr);
    if (off == 0x188) { /* IPC FIFO send */
        if (fifocnt9 & 0x8000) arm7_fifo_from_arm9(value);
        return;
    }
    if (off >= 0x400 && off < 0x600) { /* geometry commands */
        if (off < 0x440) gpu3d_fifo_write(value);
        else gpu3d_port_write(off & ~3u, value);
        return;
    }
    if (off >= 0xB0 && off < 0xE0 && (off - 0xB0) % 12 == 8) { /* DMA count + control at once */
        int ch = (off - 0xB0) / 12;
        REG32(off) = value;
        dma_write_cnt(ch, value);
        return;
    }
    if (off == 0x1A4) {
        u32 was = romctrl;
        romctrl = (value & ~(1u << 23)) | (romctrl & (1u << 23));
        if (!(was & (1u << 31)) && (value & (1u << 31))) card_start();
        return;
    }
    if (off == 0x1A8 || off == 0x1AC) {
        memcpy(&card_cmd[off - 0x1A8], &value, 4);
        return;
    }
    if (off == 0x210) { ie = value; time_force_tick(); return; }
    if (off == 0x214) { clear_iflags(value); return; }
    if (off == 0x600) { gxstat_ctl = value & 0xC0000000u; gpu3d_gxstat_write(value); gx_fifo_irq(); return; }
    write_reg16(off, value & 0xFFFF);
    write_reg16(off + 2, value >> 16);
}

void io_write16(u32 addr, u32 value) {
    u32 off = IO_OFF(addr);
    if (off >= 0x400 && off < 0x600) { /* geometry commands take whole words */
        diag_named(DN_IO_WRITE, addr, 0);
        return;
    }
    write_reg16(off, value & 0xFFFF);
}

void io_write8(u32 addr, u32 value) {
    u32 off = IO_OFF(addr);
    value &= 0xFF;
    if (off >= 0x240 && off < 0x24A) { /* VRAMCNT_A-I, WRAMCNT */
        if (off == 0x247) {
            g_wramcnt = (u8)value;
            mem_map_wram();
        } else {
            int bank = off < 0x247 ? off - 0x240 : off - 0x241;
            if (g_vramcnt[bank] != (u8)value) render3d_vram_changing(bank);
            g_vramcnt[bank] = (u8)value;
            mem_map_vram();
            gpu3d_vram_changed();
        }
        regs[off] = (u8)value;
        return;
    }
    if (off == 0x208) { ime = value & 1; time_force_tick(); return; }
    if (off >= 0x1A8 && off < 0x1B0) { card_cmd[off - 0x1A8] = (u8)value; return; }
    if (off == 0x1A7) { /* top byte of ROMCTRL: start bit */
        io_write32(0x040001A4, (romctrl & 0x00FFFFFF) | (value << 24));
        return;
    }
    if (off == 0x214 || off == 0x215 || off == 0x216 || off == 0x217) {
        clear_iflags(value << ((off - 0x214) * 8));
        return;
    }
    if (off >= sizeof regs) {
        unknown_access("écriture 8 bits", addr);
        return;
    }
    u32 half = REG16(off & ~1u);
    half = (off & 1) ? (half & 0x00FF) | (value << 8) : (half & 0xFF00) | value;
    write_reg16(off & ~1u, half);
}

/* DQIX_WATCH_IO=04001000-04001010 logs the game's writes to those registers (debugging). */
static u32 watch_lo = 1, watch_hi = 0;

static void write_reg16(u32 off, u32 value) {
    if (UNLIKELY(off >= watch_lo && off < watch_hi))
        LOGI("io", "écriture %08X = %04X (%s)", 0x04000000 + off, value & 0xFFFF, guest_name(cpu.r[14]));
    if (off >= sizeof regs) {
        unknown_access("écriture", 0x04000000 + off);
        return;
    }
    switch (off) {
    case 0x004: dispstat = (u16)((dispstat & 0x0047) | (value & 0xFFB8)); return;
    case 0x006: return;
    case 0x100: case 0x104: case 0x108: case 0x10C: timers[(off - 0x100) / 4].reload = (u16)value; return;
    case 0x102: case 0x106: case 0x10A: case 0x10E: timer_write_ctl((off - 0x102) / 4, (u16)value); return;
    case 0x130: return;
    case 0x180: {
        ipcsync9 = value & 0x4F00;
        arm7_sync_from_arm9((value >> 8) & 0xF, value & (1 << 13));
        return;
    }
    case 0x184: write_fifocnt((u16)value); return;
    case 0x1A0: auxspicnt = (u16)value; return;
    case 0x1A2: return; /* SPI data for the save chip: the game goes through the ARM7 for that */
    case 0x1A4: io_write32(0x040001A4, (romctrl & 0xFFFF0000u) | value); return;
    case 0x1A6: io_write32(0x040001A4, (romctrl & 0x0000FFFFu) | (value << 16)); return;
    case 0x1A8: case 0x1AA: case 0x1AC: case 0x1AE:
        card_cmd[off - 0x1A8] = (u8)value;
        card_cmd[off - 0x1A8 + 1] = (u8)(value >> 8);
        return;
    case 0x208: ime = value & 1; time_force_tick(); return;
    case 0x210: ie = (ie & 0xFFFF0000u) | value; time_force_tick(); return;
    case 0x212: ie = (ie & 0x0000FFFFu) | (value << 16); time_force_tick(); return;
    case 0x214: clear_iflags(value); return;
    case 0x216: clear_iflags(value << 16); return;
    case 0x240: case 0x242: case 0x244: case 0x246: case 0x248:
        io_write8(0x04000000 + off, value & 0xFF);
        if (off != 0x248 || 1) io_write8(0x04000000 + off + 1, value >> 8);
        return;
    case 0x600: gpu3d_gxstat_write(value); return;
    case 0x602: gxstat_ctl = (value & 0xC000) << 16; gx_fifo_irq(); return;
    case 0x066: if (value & 0x8000) diag_hit(DIAG_CAPTURE); break;   /* DISPCAPCNT enable */
    }
    REG16(off) = (u16)value;
    if ((off & 0xEFE0) == 0x0020 && (off & 0x8)) { /* BG2X/Y, BG3X/Y of either engine */
        gpu2d_affine_written(off);
        return;
    }
    if (off >= 0xB0 && off < 0xE0) { /* DMA: source, destination, count, control */
        int ch = (off - 0xB0) / 12, part = (off - 0xB0) % 12;
        if (part < 4) dma[ch].src = REG32(0xB0 + 12 * ch);
        else if (part < 8) dma[ch].dst = REG32(0xB4 + 12 * ch);
        else dma_write_cnt(ch, REG32(0xB8 + 12 * ch));
        return;
    }
    if (off >= 0x280 && off < 0x2B0) div_dirty = true;
    else if (off >= 0x2B0 && off < 0x2C0) sqrt_dirty = true;
}

void io_init(void) {
    const char *watch = getenv("DQIX_WATCH_IO");
    if (watch) {
        char *end;
        watch_lo = IO_OFF((u32)strtoul(watch, &end, 16));
        watch_hi = *end == '-' ? IO_OFF((u32)strtoul(end + 1, NULL, 16)) : watch_lo + 2;
    }
    memset(regs, 0, sizeof regs);
    div_dirty = sqrt_dirty = false;
    ime = ie = iflags = 0;
    REG16(0x130) = 0x3FF;
    REG32(0x304) = 0x0003; /* POWCNT1: LCDs and 2D engine A on */
    for (int i = 0; i < 4; i++) dma_fill[i] = 0;
}

void io_set_keys(u16 keys) { keyinput = keys; }

/* The divider's and square root's parameters and modes, as the SDK saves and reloads them for
 * each thread (CP_SaveContext, CP_RestoreContext; threads.c does it here, at each switch): the
 * results are not needed for that, and writing the parameters sets the computation going again,
 * as a write of the game's does. */
void io_math_save(u32 params[6], u16 *divcnt_mode, u16 *sqrtcnt_mode) {
    memcpy(params, &regs[0x290], 16);       /* DIV_NUMER, DIV_DENOM */
    memcpy(params + 4, &regs[0x2B8], 8);    /* SQRT_PARAM */
    *divcnt_mode = REG16(0x280) & 3;
    *sqrtcnt_mode = REG16(0x2B0) & 1;
}

void io_math_restore(const u32 params[6], u16 divcnt, u16 sqrtcnt) {
    memcpy(&regs[0x290], params, 16);
    REG16(0x280) = divcnt;
    REG16(0x2B0) = sqrtcnt;
    memcpy(&regs[0x2B8], params + 4, 8);
    div_dirty = sqrt_dirty = true;
}

u32 io_reg16(u32 off) {
    if (off >= sizeof regs) return 0;
    math_settle(off);
    return REG16(off & ~1u);
}
const u16 *io_regs16(u32 off) { return (const u16 *)&regs[off & 0x1FFE]; }
