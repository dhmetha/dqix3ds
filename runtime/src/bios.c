/* ARM9 BIOS calls (swi), done by the runtime: there is no BIOS image to run. Registers in and
 * out follow GBATEK's description of the DS BIOS. */

#include <stdlib.h>
#include <string.h>

#include "dispatch.h"
#include "runtime.h"

/* Callbacks of the "ReadByCallback" functions: a structure of guest function pointers. */
typedef struct {
    u32 open, close, get8, get16, get32;
} Callbacks;

static Callbacks read_callbacks(u32 addr) {
    Callbacks c = {RD32A(addr), RD32A(addr + 4), RD32A(addr + 8), RD32A(addr + 12), RD32A(addr + 16)};
    return c;
}

/* A source of compressed bytes: plain memory, or the game's callbacks. */
typedef struct {
    u32 src;
    const Callbacks *cb;
} Source;

static u32 src_u8(Source *s) {
    if (!s->cb) return RD8(s->src++);
    cpu_call(s->cb->get8, s->src++, 0, 0, 0);
    return cpu.r[0] & 0xFF;
}

static u32 src_u32(Source *s) {
    if (!s->cb) {
        u32 v = RD8(s->src) | (RD8(s->src + 1) << 8) | (RD8(s->src + 2) << 16) | (RD8(s->src + 3) << 24);
        s->src += 4;
        return v;
    }
    if (s->cb->get32) {
        cpu_call(s->cb->get32, s->src, 0, 0, 0);
        s->src += 4;
        return cpu.r[0];
    }
    u32 v = src_u8(s);
    v |= src_u8(s) << 8;
    v |= src_u8(s) << 16;
    v |= src_u8(s) << 24;
    return v;
}

/* Output in 8-bit units (RAM) or 16-bit units (VRAM, which ignores byte writes). */
static void out_write(u32 dst, const u8 *data, u32 size, bool wide) {
    if (!wide) {
        for (u32 i = 0; i < size; i++) WR8(dst + i, data[i]);
        return;
    }
    for (u32 i = 0; i + 1 < size; i += 2) WR16(dst + i, data[i] | (data[i + 1] << 8));
    if (size & 1) WR16(dst + size - 1, data[size - 1] | (RD8(dst + size) << 8));
}

static u32 open_source(Source *s, u32 src, u32 dst, u32 param, const Callbacks *cb) {
    s->src = src;
    s->cb = cb;
    if (!cb) return src_u32(s);
    cpu_call(cb->open, src, dst, param, 0);
    u32 header = cpu.r[0];
    s->src = src + 4;
    return header;
}

static void close_source(Source *s) {
    if (s->cb && s->cb->close) cpu_call(s->cb->close, s->src, 0, 0, 0);
}

static void lz77(u32 src, u32 dst, u32 param, const Callbacks *cb, bool wide) {
    Source s;
    u32 header = open_source(&s, src, dst, param, cb);
    if ((s32)header < 0) return;
    u32 size = header >> 8, pos = 0;
    u8 *out = malloc(size ? size : 1);
    while (pos < size) {
        u32 flags = src_u8(&s);
        for (int k = 0; k < 8 && pos < size; k++, flags <<= 1) {
            if (!(flags & 0x80)) {
                out[pos++] = (u8)src_u8(&s);
                continue;
            }
            u32 b0 = src_u8(&s), b1 = src_u8(&s);
            u32 disp = (((b0 & 0xF) << 8) | b1) + 1, len = (b0 >> 4) + 3;
            for (u32 i = 0; i < len && pos < size; i++, pos++) out[pos] = disp <= pos ? out[pos - disp] : 0;
        }
    }
    out_write(dst, out, size, wide);
    free(out);
    close_source(&s);
}

static void rl(u32 src, u32 dst, u32 param, const Callbacks *cb, bool wide) {
    Source s;
    u32 header = open_source(&s, src, dst, param, cb);
    if ((s32)header < 0) return;
    u32 size = header >> 8, pos = 0;
    u8 *out = malloc(size ? size : 1);
    while (pos < size) {
        u32 flag = src_u8(&s);
        if (flag & 0x80) {
            u32 len = (flag & 0x7F) + 3, b = src_u8(&s);
            for (u32 i = 0; i < len && pos < size; i++) out[pos++] = (u8)b;
        } else {
            u32 len = (flag & 0x7F) + 1;
            for (u32 i = 0; i < len && pos < size; i++) out[pos++] = (u8)src_u8(&s);
        }
    }
    out_write(dst, out, size, wide);
    free(out);
    close_source(&s);
}

static void huffman(u32 src, u32 dst, u32 param, const Callbacks *cb) {
    Source s;
    u32 header = open_source(&s, src, dst, param, cb);
    if ((s32)header < 0) return;
    u32 bits = header & 0xF, size = header >> 8;
    u32 tree_size = (src_u8(&s) + 1) * 2;
    u8 *tree = malloc(tree_size);
    tree[0] = (u8)(tree_size / 2 - 1);
    for (u32 i = 1; i < tree_size; i++) tree[i] = (u8)src_u8(&s);
    u8 *out = calloc(1, size + 4);
    u32 pos = 0, acc = 0, nacc = 0;
    u32 node = 1; /* offset of the root node in tree[] */
    while (pos < size) {
        u32 word = src_u32(&s);
        for (int b = 31; b >= 0 && pos < size; b--) {
            u32 n = tree[node];
            u32 child = (node & ~1u) + (n & 0x3F) * 2 + 2;
            bool right = (word >> b) & 1;
            bool leaf = right ? (n & 0x40) : (n & 0x80);
            node = child + right;
            if (leaf) {
                acc |= (u32)tree[node] << nacc;
                nacc += bits;
                node = 1;
                if (nacc == 8) {
                    out[pos++] = (u8)acc;
                    acc = nacc = 0;
                }
            }
        }
    }
    out_write(dst, out, size, true);
    free(out);
    free(tree);
    close_source(&s);
}

static void cpu_set(u32 src, u32 dst, u32 ctl, bool fast) {
    u32 count = ctl & 0x1FFFFF;
    bool fill = ctl & (1 << 24), words = fast || (ctl & (1 << 26));
    if (fast) count = (count + 7) & ~7u;
    if (words) {
        u32 v = RD32A(src);
        for (u32 i = 0; i < count; i++) WR32A(dst + 4 * i, fill ? v : RD32A(src + 4 * i));
    } else {
        u32 v = RD16(src);
        for (u32 i = 0; i < count; i++) WR16(dst + 2 * i, fill ? v : RD16(src + 2 * i));
    }
}

static void bit_unpack(u32 src, u32 dst, u32 info) {
    u32 len = RD16(info), sw = RD8(info + 2), dw = RD8(info + 3), off = RD32A(info + 4);
    bool zero = off >> 31;
    off &= 0x7FFFFFFF;
    u32 out = 0, nout = 0;
    for (u32 i = 0; i < len; i++) {
        u32 b = RD8(src + i);
        for (u32 k = 0; k < 8; k += sw) {
            u32 v = (b >> k) & ((1u << sw) - 1);
            if (v || zero) v += off;
            out |= v << nout;
            nout += dw;
            if (nout >= 32) {
                WR32A(dst, out);
                dst += 4;
                out = nout = 0;
            }
        }
    }
}

static u16 crc16(u32 crc, u32 addr, u32 len) {
    static const u16 val[8] = {0xC0C1, 0xC181, 0xC301, 0xC601, 0xCC01, 0xD801, 0xF001, 0xA001};
    for (u32 i = 0; i < len; i++) {
        crc ^= RD8(addr + i);
        for (int j = 0; j < 8; j++) {
            bool carry = crc & 1;
            crc >>= 1;
            if (carry) crc ^= (u32)val[j] << (7 - j);
        }
    }
    return (u16)crc;
}

/* IntrWait: sleeps until one of the interrupts in `flags` has been signalled by the game's
 * handler in the BIOS check word, at the end of DTCM. */
static void intr_wait(bool discard, u32 flags) {
    u32 check = g_dtcm_base + 0x3FF8;
    if (discard) WR32A(check, RD32A(check) & ~flags);
    for (;;) {
        u32 v = RD32A(check);
        if (v & flags) {
            WR32A(check, v & ~flags);
            return;
        }
        io_write8(0x04000208, 1);
        time_halt();
    }
}

void bios_swi(u32 n) {
    u32 r0 = cpu.r[0], r1 = cpu.r[1], r2 = cpu.r[2], r3 = cpu.r[3];
    switch (n) {
    case 0x03: break; /* WaitByLoop */
    case 0x04: intr_wait(r0 != 0, r1); break;
    case 0x05: intr_wait(true, 1); break;
    case 0x06: time_halt(); break;
    case 0x09: {
        s32 num = (s32)r0, den = (s32)r1;
        if (den == 0) fatal("division par zéro (swi Div)");
        s32 q = (num == INT32_MIN && den == -1) ? num : num / den;
        s32 r = (num == INT32_MIN && den == -1) ? 0 : num % den;
        cpu.r[0] = (u32)q;
        cpu.r[1] = (u32)r;
        cpu.r[3] = (u32)(q < 0 ? -q : q);
        break;
    }
    case 0x0B: cpu_set(r0, r1, r2, false); break;
    case 0x0C: cpu_set(r0, r1, r2, true); break;
    case 0x0D: {
        u32 v = r0, res = 0, bit = 1u << 30;
        while (bit > v) bit >>= 2;
        while (bit) {
            if (v >= res + bit) { v -= res + bit; res = (res >> 1) + bit; }
            else res >>= 1;
            bit >>= 2;
        }
        cpu.r[0] = res;
        break;
    }
    case 0x0E: cpu.r[0] = crc16(r0 & 0xFFFF, r1, r2); break;
    case 0x0F: cpu.r[0] = 0; break; /* IsDebugger */
    case 0x10: bit_unpack(r0, r1, r2); break;
    case 0x11: lz77(r0, r1, 0, NULL, false); break;
    case 0x12: { Callbacks cb = read_callbacks(r3); lz77(r0, r1, r2, &cb, true); break; }
    case 0x13: { Callbacks cb = read_callbacks(r3); huffman(r0, r1, r2, &cb); break; }
    case 0x14: rl(r0, r1, 0, NULL, false); break;
    case 0x15: { Callbacks cb = read_callbacks(r3); rl(r0, r1, r2, &cb, true); break; }
    default: fatal("appel BIOS swi 0x%02X non géré (lr=%s)", n, dispatch_describe(cpu.r[14]));
    }
}

void rt_swi(u32 number) {
    LOGT("bios", "swi 0x%02X r0=%08X r1=%08X r2=%08X r3=%08X", number, cpu.r[0], cpu.r[1], cpu.r[2], cpu.r[3]);
    bios_swi(number);
}
