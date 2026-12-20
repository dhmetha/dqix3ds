/* ARMv5TE interpreter, for the code that could not be recompiled ahead of time: overlay 29,
 * whose code the game decrypts at run time, and any code found where no recompiled function
 * starts.
 *
 * It works on `cpu` directly. A call or a jump to the start of a recompiled function runs that
 * function in C, then goes on where it returns. Interpretation ends when the code jumps to the
 * address it was called to return to (lr at entry). */

#include <string.h>

#include "dispatch.h"
#include "runtime.h"

typedef struct {
    u32 cur;         /* address of the instruction being executed */
    u32 next;        /* address of the next one */
    bool thumb;
    u32 exit;        /* return address of the interpreted call */
    bool done;
} Interp;

/* Self-test: interpret everything, even code that has a recompiled function. */
bool g_interp_all;

static bool interpreted_at(u32 addr) {
    if (g_interp_all) return true;
    const GuestModule *m = NULL;
    const GuestFunc *f = dispatch_lookup(addr & ~1u, &m);
    return f == NULL;
}

/* Control goes to `target` (bit 0: Thumb). */
static void branch(Interp *it, u32 target) {
    for (;;) {
        if (((target ^ it->exit) & ~1u) == 0) {
            it->done = true;
            return;
        }
        if (interpreted_at(target)) {
            it->thumb = target & 1;
            it->next = target & (it->thumb ? ~1u : ~3u);
            return;
        }
        /* A recompiled function: it returns to lr. */
        u32 ret = cpu.r[14];
        rt_call(target);
        target = ret;
    }
}

/* ---------------------------------------------------------------------------------------------
 * Helpers */

static bool cond_ok(u32 cond) {
    switch (cond) {
    case 0: return cpu.fz;
    case 1: return !cpu.fz;
    case 2: return cpu.fc;
    case 3: return !cpu.fc;
    case 4: return cpu.fn;
    case 5: return !cpu.fn;
    case 6: return cpu.fv;
    case 7: return !cpu.fv;
    case 8: return cpu.fc && !cpu.fz;
    case 9: return !cpu.fc || cpu.fz;
    case 10: return cpu.fn == cpu.fv;
    case 11: return cpu.fn != cpu.fv;
    case 12: return !cpu.fz && cpu.fn == cpu.fv;
    case 13: return cpu.fz || cpu.fn != cpu.fv;
    case 14: return true;
    default: return false;
    }
}

static u32 shift_imm(u32 v, u32 type, u32 amt, u32 *c) {
    switch (type) {
    case 0:
        if (amt == 0) return v;
        *c = (v >> (32 - amt)) & 1;
        return v << amt;
    case 1:
        if (amt == 0) { *c = v >> 31; return 0; }
        *c = (v >> (amt - 1)) & 1;
        return v >> amt;
    case 2:
        if (amt == 0) { *c = v >> 31; return (u32)((s32)v >> 31); }
        *c = (v >> (amt - 1)) & 1;
        return (u32)((s32)v >> amt);
    default:
        if (amt == 0) { u32 r = (v >> 1) | (*c << 31); *c = v & 1; return r; } /* rrx */
        *c = (v >> (amt - 1)) & 1;
        return ror32(v, amt);
    }
}

static u32 shift_reg(u32 v, u32 type, u32 amt, u32 *c) {
    switch (type) {
    case 0: return lsl_c(v, amt, c);
    case 1: return lsr_c(v, amt, c);
    case 2: return asr_c(v, amt, c);
    default: return ror_c(v, amt, c);
    }
}

static void set_nz(u32 r) { cpu.fn = r >> 31; cpu.fz = r == 0; }

static u32 op_add(u32 a, u32 b, u32 carry_in, bool s) {
    u64 w = (u64)a + b + carry_in;
    u32 r = (u32)w;
    if (s) {
        set_nz(r);
        cpu.fc = (u32)(w >> 32);
        cpu.fv = (~(a ^ b) & (a ^ r)) >> 31;
    }
    return r;
}

static u32 op_sub(u32 a, u32 b, u32 carry_in, bool s) {
    u32 nb = carry_in ^ 1, r = a - b - nb;
    if (s) {
        set_nz(r);
        cpu.fc = (u64)a >= (u64)b + nb;
        cpu.fv = ((a ^ b) & (a ^ r)) >> 31;
    }
    return r;
}

static u32 reg_read(const Interp *it, int n) { return n == 15 ? it->cur + (it->thumb ? 4 : 8) : cpu.r[n]; }

/* Register of the user bank, for ldm/stm with ^ outside user/system mode. */
static u32 *user_reg(int n) {
    u32 mode = cpu.cpsr_ctl & 0x1F;
    if ((n == 13 || n == 14) && mode != MODE_USR && mode != MODE_SYS)
        return n == 13 ? &cpu.bank_r13[BANK_USR] : &cpu.bank_r14[BANK_USR];
    return &cpu.r[n];
}

static void undefined(const Interp *it, u32 op) {
    fatal("instruction non interprétable en %08X%s : %08X", it->cur, it->thumb ? " (thumb)" : "", op);
}

/* ---------------------------------------------------------------------------------------------
 * ARM */

static void arm_data_processing(Interp *it, u32 op) {
    u32 opc = (op >> 21) & 15, rn = (op >> 16) & 15, rd = (op >> 12) & 15;
    bool s = op & (1u << 20);
    u32 c = cpu.fc, b, a;
    if (op & (1u << 25)) {
        u32 rot = ((op >> 8) & 15) * 2;
        b = ror32(op & 0xFF, rot);
        if (rot) c = b >> 31;
        a = reg_read(it, rn);
    } else if (op & 0x10) {
        u32 rm = op & 15;
        u32 vm = rm == 15 ? it->cur + 12 : cpu.r[rm];
        b = shift_reg(vm, (op >> 5) & 3, cpu.r[(op >> 8) & 15] & 0xFF, &c);
        a = rn == 15 ? it->cur + 12 : cpu.r[rn];
    } else {
        b = shift_imm(reg_read(it, op & 15), (op >> 5) & 3, (op >> 7) & 31, &c);
        a = reg_read(it, rn);
    }
    u32 r = 0;
    bool write = true, logical = false;
    switch (opc) {
    case 0x0: r = a & b; logical = true; break;
    case 0x1: r = a ^ b; logical = true; break;
    case 0x2: r = op_sub(a, b, 1, s && rd != 15); break;
    case 0x3: r = op_sub(b, a, 1, s && rd != 15); break;
    case 0x4: r = op_add(a, b, 0, s && rd != 15); break;
    case 0x5: r = op_add(a, b, cpu.fc, s && rd != 15); break;
    case 0x6: r = op_sub(a, b, cpu.fc, s && rd != 15); break;
    case 0x7: r = op_sub(b, a, cpu.fc, s && rd != 15); break;
    case 0x8: r = a & b; logical = true; write = false; break;
    case 0x9: r = a ^ b; logical = true; write = false; break;
    case 0xA: op_sub(a, b, 1, true); write = false; break;
    case 0xB: op_add(a, b, 0, true); write = false; break;
    case 0xC: r = a | b; logical = true; break;
    case 0xD: r = b; logical = true; break;
    case 0xE: r = a & ~b; logical = true; break;
    case 0xF: r = ~b; logical = true; break;
    }
    if (s && logical && (rd != 15 || !write)) {
        set_nz(r);
        cpu.fc = c;
    }
    if (!write) return;
    if (rd == 15) {
        if (s) cpu_set_cpsr(cpu.spsr); /* exception return */
        branch(it, s ? r | ((cpu.cpsr_ctl & CPSR_T) ? 1 : 0) : r & ~1u);
        return;
    }
    cpu.r[rd] = r;
}

static void arm_multiply(u32 op) {
    u32 rd = (op >> 16) & 15, rn = (op >> 12) & 15, rs = (op >> 8) & 15, rm = op & 15;
    bool s = op & (1u << 20);
    switch ((op >> 21) & 7) {
    case 0: case 1: {
        u32 r = cpu.r[rm] * cpu.r[rs] + ((op & (1u << 21)) ? cpu.r[rn] : 0);
        cpu.r[rd] = r;
        if (s) set_nz(r);
        return;
    }
    default: {
        bool sign = op & (1u << 22), acc = op & (1u << 21);
        u64 p = sign ? (u64)((s64)(s32)cpu.r[rm] * (s32)cpu.r[rs]) : (u64)cpu.r[rm] * cpu.r[rs];
        if (acc) p += ((u64)cpu.r[rd] << 32) | cpu.r[rn];
        cpu.r[rn] = (u32)p;
        cpu.r[rd] = (u32)(p >> 32);
        if (s) { cpu.fn = (u32)(p >> 63); cpu.fz = p == 0; }
        return;
    }
    }
}

static u32 load32(u32 a) { return RD32(a); }

static void arm_extra_load_store(Interp *it, u32 op) {
    u32 rn = (op >> 16) & 15, rd = (op >> 12) & 15, sh = (op >> 5) & 3;
    bool pre = op & (1u << 24), up = op & (1u << 23), wb = (op & (1u << 21)) || !pre, load = op & (1u << 20);
    u32 off = (op & (1u << 22)) ? (((op >> 4) & 0xF0) | (op & 15)) : cpu.r[op & 15];
    u32 base = reg_read(it, rn);
    u32 moved = up ? base + off : base - off;
    u32 a = pre ? moved : base;
    if (load) {
        u32 v = sh == 1 ? RD16(a) : sh == 2 ? RDS8(a) : RDS16(a);
        if (wb && rn != 15) cpu.r[rn] = moved;
        cpu.r[rd] = v;
        if (rd == 15) branch(it, v);
        return;
    }
    if (sh == 1) {
        u32 v = rd == 15 ? it->cur + 12 : cpu.r[rd];
        WR16(a, v);
        if (wb && rn != 15) cpu.r[rn] = moved;
        return;
    }
    /* ldrd (sh == 2) / strd (sh == 3) */
    if (sh == 2) {
        u32 lo = RD32A(a & ~3u), hi = RD32A((a & ~3u) + 4);
        if (wb && rn != 15) cpu.r[rn] = moved;
        cpu.r[rd] = lo;
        cpu.r[rd + 1] = hi;
    } else {
        WR32A(a & ~3u, cpu.r[rd]);
        WR32A((a & ~3u) + 4, cpu.r[rd + 1]);
        if (wb && rn != 15) cpu.r[rn] = moved;
    }
}

static void arm_misc(Interp *it, u32 op) {
    if ((op & 0x0FBF0FFF) == 0x010F0000) { /* mrs */
        cpu.r[(op >> 12) & 15] = (op & (1u << 22)) ? cpu.spsr : cpu_get_cpsr();
        return;
    }
    if ((op & 0x0FB0FFF0) == 0x0120F000) { /* msr register */
        rt_msr((op >> 22) & 1, (op >> 16) & 15, cpu.r[op & 15]);
        return;
    }
    if ((op & 0x0FFFFFF0) == 0x012FFF10) { /* bx */
        branch(it, cpu.r[op & 15]);
        return;
    }
    if ((op & 0x0FFFFFF0) == 0x012FFF30) { /* blx register */
        u32 t = cpu.r[op & 15];
        cpu.r[14] = it->cur + 4;
        branch(it, t);
        return;
    }
    if ((op & 0x0FFF0FF0) == 0x016F0F10) { /* clz */
        u32 v = cpu.r[op & 15];
        cpu.r[(op >> 12) & 15] = v ? (u32)__builtin_clz(v) : 32;
        return;
    }
    if ((op & 0x0F900FF0) == 0x01000050) { /* qadd, qsub, qdadd, qdsub */
        u32 rm = cpu.r[op & 15], rn = cpu.r[(op >> 16) & 15], kind = (op >> 21) & 3;
        if (kind & 2) rn = qadd_sat(rn, rn);
        cpu.r[(op >> 12) & 15] = (kind & 1) ? qsub_sat(rm, rn) : qadd_sat(rm, rn);
        return;
    }
    if ((op & 0x0F900090) == 0x01000080) { /* v5TE signed multiplies */
        u32 rd = (op >> 16) & 15, ra = (op >> 12) & 15, rs = (op >> 8) & 15, rm = op & 15;
        u32 x = (op >> 5) & 1, y = (op >> 6) & 1;
        s32 hx = (s16)(x ? cpu.r[rm] >> 16 : cpu.r[rm]);
        s32 hy = (s16)(y ? cpu.r[rs] >> 16 : cpu.r[rs]);
        switch ((op >> 21) & 3) {
        case 0: cpu.r[rd] = qadd_flag((u32)(hx * hy), cpu.r[ra]); return;
        case 1: {
            u32 p = (u32)(((s64)(s32)cpu.r[rm] * hy) >> 16);
            cpu.r[rd] = x ? p : qadd_flag(p, cpu.r[ra]);
            return;
        }
        case 2: {
            u64 p = (((u64)cpu.r[rd] << 32) | cpu.r[ra]) + (u64)((s64)hx * hy);
            cpu.r[ra] = (u32)p;
            cpu.r[rd] = (u32)(p >> 32);
            return;
        }
        default: cpu.r[rd] = (u32)(hx * hy); return;
        }
    }
    undefined(it, op);
}

static void arm_load_store(Interp *it, u32 op) {
    u32 rn = (op >> 16) & 15, rd = (op >> 12) & 15;
    bool pre = op & (1u << 24), up = op & (1u << 23), byte = op & (1u << 22);
    bool wb = (op & (1u << 21)) || !pre, load = op & (1u << 20);
    u32 off;
    if (op & (1u << 25)) {
        u32 c = cpu.fc;
        off = shift_imm(cpu.r[op & 15], (op >> 5) & 3, (op >> 7) & 31, &c);
    } else {
        off = op & 0xFFF;
    }
    u32 base = reg_read(it, rn);
    u32 moved = up ? base + off : base - off;
    u32 a = pre ? moved : base;
    if (load) {
        u32 v = byte ? RD8(a) : load32(a);
        if (wb && rn != 15) cpu.r[rn] = moved;
        if (rd == 15) {
            branch(it, v);
            return;
        }
        cpu.r[rd] = v;
        return;
    }
    u32 v = rd == 15 ? it->cur + 12 : cpu.r[rd];
    if (byte) WR8(a, v);
    else WR32(a, v);
    if (wb && rn != 15) cpu.r[rn] = moved;
}

static void arm_block(Interp *it, u32 op) {
    u32 rn = (op >> 16) & 15, list = op & 0xFFFF;
    bool pre = op & (1u << 24), up = op & (1u << 23), user = op & (1u << 22);
    bool wb = op & (1u << 21), load = op & (1u << 20);
    u32 n = (u32)__builtin_popcount(list);
    u32 base = cpu.r[rn];
    u32 start = up ? base + (pre ? 4 : 0) : base - 4 * n + (pre ? 0 : 4);
    u32 end = up ? base + 4 * n : base - 4 * n;
    u32 a = start;
    if (load) {
        u32 pc_val = 0;
        bool exc_return = user && (list & 0x8000);
        for (int r = 0; r < 16; r++) {
            if (!(list & (1u << r))) continue;
            u32 v = RD32A(a);
            a += 4;
            if (r == 15) pc_val = v;
            else if (user && !exc_return) *user_reg(r) = v;
            else cpu.r[r] = v;
        }
        if (wb) {
            bool in_list = list & (1u << rn);
            bool last = in_list && !(list & ~((2u << rn) - 1));
            if (!in_list || (list == (1u << rn)) || !last) cpu.r[rn] = end;
        }
        if (list & 0x8000) {
            if (exc_return) cpu_set_cpsr(cpu.spsr);
            branch(it, pc_val);
        }
        return;
    }
    for (int r = 0; r < 16; r++) {
        if (!(list & (1u << r))) continue;
        u32 v = r == 15 ? it->cur + 12 : (user ? *user_reg(r) : cpu.r[r]);
        WR32A(a, v);
        a += 4;
    }
    if (wb) cpu.r[rn] = end;
}

static void arm_step(Interp *it, u32 op) {
    u32 cond = op >> 28;
    if (cond == 0xF) {
        if ((op & 0x0E000000) == 0x0A000000) { /* blx immediate: to Thumb */
            s32 off = ((s32)(op << 8) >> 6) | (((op >> 24) & 1) << 1);
            cpu.r[14] = it->cur + 4;
            branch(it, (it->cur + 8 + (u32)off) | 1);
            return;
        }
        if ((op & 0x0D70F000) == 0x0550F000) return; /* pld */
        undefined(it, op);
    }
    if (!cond_ok(cond)) return;
    switch ((op >> 25) & 7) {
    case 0:
        if ((op & 0x0FC000F0) == 0x00000090 || (op & 0x0F8000F0) == 0x00800090) { arm_multiply(op); return; }
        if ((op & 0x0FB00FF0) == 0x01000090) { /* swp */
            u32 a = cpu.r[(op >> 16) & 15], rm = cpu.r[op & 15];
            u32 v;
            if (op & (1u << 22)) { v = RD8(a); WR8(a, rm); }
            else { v = RD32(a); WR32(a, rm); }
            cpu.r[(op >> 12) & 15] = v;
            return;
        }
        if ((op & 0x90) == 0x90 && (op & 0x60)) { arm_extra_load_store(it, op); return; }
        if ((op & 0x01900000) == 0x01000000) { arm_misc(it, op); return; }
        arm_data_processing(it, op);
        return;
    case 1:
        if ((op & 0x01900000) == 0x01000000) {
            if (op & (1u << 21)) { /* msr immediate */
                u32 rot = ((op >> 8) & 15) * 2;
                rt_msr((op >> 22) & 1, (op >> 16) & 15, ror32(op & 0xFF, rot));
                return;
            }
            undefined(it, op);
        }
        arm_data_processing(it, op);
        return;
    case 2: case 3:
        if (((op >> 25) & 7) == 3 && (op & 0x10)) undefined(it, op);
        arm_load_store(it, op);
        return;
    case 4: arm_block(it, op); return;
    case 5: {
        s32 off = (s32)(op << 8) >> 6;
        if (op & (1u << 24)) cpu.r[14] = it->cur + 4;
        branch(it, it->cur + 8 + (u32)off);
        return;
    }
    case 6: undefined(it, op); return;
    default:
        if (op & (1u << 24)) {
            rt_swi((op >> 16) & 0xFF);
            return;
        }
        if (op & 0x10) {
            int cp = (op >> 8) & 15, opc1 = (op >> 21) & 7, crn = (op >> 16) & 15, crm = op & 15, opc2 = (op >> 5) & 7;
            u32 rd = (op >> 12) & 15;
            if (op & (1u << 20)) {
                u32 v = rt_mrc(cp, opc1, crn, crm, opc2);
                if (rd == 15) { cpu.fn = v >> 31; cpu.fz = (v >> 30) & 1; cpu.fc = (v >> 29) & 1; cpu.fv = (v >> 28) & 1; }
                else cpu.r[rd] = v;
            } else {
                rt_mcr(cp, opc1, crn, crm, opc2, reg_read(it, rd));
            }
            return;
        }
        undefined(it, op);
    }
}

/* ---------------------------------------------------------------------------------------------
 * Thumb */

static void thumb_step(Interp *it, u32 hw) {
    u32 top5 = hw >> 11;
    if (top5 < 3) { /* lsl, lsr, asr by immediate */
        u32 rd = hw & 7, v = cpu.r[(hw >> 3) & 7], amt = (hw >> 6) & 31, c = cpu.fc;
        u32 r = shift_imm(v, top5, amt, &c);
        if (top5 == 0 && amt == 0) c = cpu.fc;
        cpu.r[rd] = r;
        set_nz(r);
        cpu.fc = c;
        return;
    }
    if (top5 == 3) { /* add, sub register or 3-bit immediate */
        u32 rd = hw & 7, a = cpu.r[(hw >> 3) & 7];
        u32 b = (hw & (1u << 10)) ? (hw >> 6) & 7 : cpu.r[(hw >> 6) & 7];
        cpu.r[rd] = (hw & (1u << 9)) ? op_sub(a, b, 1, true) : op_add(a, b, 0, true);
        return;
    }
    if (top5 < 8) { /* mov, cmp, add, sub with 8-bit immediate */
        u32 rd = (hw >> 8) & 7, imm = hw & 0xFF;
        switch (top5 & 3) {
        case 0: cpu.r[rd] = imm; set_nz(imm); break;
        case 1: op_sub(cpu.r[rd], imm, 1, true); break;
        case 2: cpu.r[rd] = op_add(cpu.r[rd], imm, 0, true); break;
        default: cpu.r[rd] = op_sub(cpu.r[rd], imm, 1, true); break;
        }
        return;
    }
    if ((hw & 0xFC00) == 0x4000) { /* ALU operations */
        u32 rd = hw & 7, rs = (hw >> 3) & 7, a = cpu.r[rd], b = cpu.r[rs], c = cpu.fc, r;
        switch ((hw >> 6) & 15) {
        case 0x0: r = a & b; cpu.r[rd] = r; set_nz(r); break;
        case 0x1: r = a ^ b; cpu.r[rd] = r; set_nz(r); break;
        case 0x2: r = lsl_c(a, b & 0xFF, &c); cpu.r[rd] = r; set_nz(r); cpu.fc = c; break;
        case 0x3: r = lsr_c(a, b & 0xFF, &c); cpu.r[rd] = r; set_nz(r); cpu.fc = c; break;
        case 0x4: r = asr_c(a, b & 0xFF, &c); cpu.r[rd] = r; set_nz(r); cpu.fc = c; break;
        case 0x5: cpu.r[rd] = op_add(a, b, cpu.fc, true); break;
        case 0x6: cpu.r[rd] = op_sub(a, b, cpu.fc, true); break;
        case 0x7: r = ror_c(a, b & 0xFF, &c); cpu.r[rd] = r; set_nz(r); cpu.fc = c; break;
        case 0x8: set_nz(a & b); break;
        case 0x9: cpu.r[rd] = op_sub(0, b, 1, true); break;
        case 0xA: op_sub(a, b, 1, true); break;
        case 0xB: op_add(a, b, 0, true); break;
        case 0xC: r = a | b; cpu.r[rd] = r; set_nz(r); break;
        case 0xD: r = a * b; cpu.r[rd] = r; set_nz(r); break;
        case 0xE: r = a & ~b; cpu.r[rd] = r; set_nz(r); break;
        default: r = ~b; cpu.r[rd] = r; set_nz(r); break;
        }
        return;
    }
    if ((hw & 0xFC00) == 0x4400) { /* high registers, bx, blx */
        u32 rs = (hw >> 3) & 15, rd = (hw & 7) | ((hw >> 4) & 8);
        u32 v = reg_read(it, rs);
        switch ((hw >> 8) & 3) {
        case 0:
            if (rd == 15) { branch(it, (reg_read(it, 15) + v) | 1); return; }
            cpu.r[rd] += v;
            return;
        case 1: op_sub(reg_read(it, rd), v, 1, true); return;
        case 2:
            if (rd == 15) { branch(it, v | 1); return; }
            cpu.r[rd] = v;
            return;
        default:
            if (hw & 0x80) cpu.r[14] = (it->cur + 2) | 1;
            branch(it, v);
            return;
        }
    }
    if (top5 == 9) { /* ldr rd, [pc, #imm] */
        cpu.r[(hw >> 8) & 7] = RD32A(((it->cur + 4) & ~3u) + (hw & 0xFF) * 4);
        return;
    }
    if ((hw & 0xF000) == 0x5000) { /* register offset */
        u32 rd = hw & 7, a = cpu.r[(hw >> 3) & 7] + cpu.r[(hw >> 6) & 7];
        switch ((hw >> 9) & 7) {
        case 0: WR32(a, cpu.r[rd]); break;
        case 1: WR16(a, cpu.r[rd]); break;
        case 2: WR8(a, cpu.r[rd]); break;
        case 3: cpu.r[rd] = RDS8(a); break;
        case 4: cpu.r[rd] = RD32(a); break;
        case 5: cpu.r[rd] = RD16(a); break;
        case 6: cpu.r[rd] = RD8(a); break;
        default: cpu.r[rd] = RDS16(a); break;
        }
        return;
    }
    if ((hw & 0xE000) == 0x6000) { /* ldr/str/ldrb/strb immediate */
        u32 rd = hw & 7, base = cpu.r[(hw >> 3) & 7], imm = (hw >> 6) & 31;
        bool byte = hw & (1u << 12), load = hw & (1u << 11);
        u32 a = base + (byte ? imm : imm * 4);
        if (load) cpu.r[rd] = byte ? RD8(a) : RD32(a);
        else if (byte) WR8(a, cpu.r[rd]);
        else WR32(a, cpu.r[rd]);
        return;
    }
    if ((hw & 0xF000) == 0x8000) { /* ldrh/strh immediate */
        u32 rd = hw & 7, a = cpu.r[(hw >> 3) & 7] + ((hw >> 6) & 31) * 2;
        if (hw & (1u << 11)) cpu.r[rd] = RD16(a);
        else WR16(a, cpu.r[rd]);
        return;
    }
    if ((hw & 0xF000) == 0x9000) { /* sp-relative */
        u32 rd = (hw >> 8) & 7, a = cpu.r[13] + (hw & 0xFF) * 4;
        if (hw & (1u << 11)) cpu.r[rd] = RD32(a);
        else WR32(a, cpu.r[rd]);
        return;
    }
    if ((hw & 0xF000) == 0xA000) { /* add rd, pc|sp, #imm */
        u32 base = (hw & (1u << 11)) ? cpu.r[13] : ((it->cur + 4) & ~3u);
        cpu.r[(hw >> 8) & 7] = base + (hw & 0xFF) * 4;
        return;
    }
    if ((hw & 0xFF00) == 0xB000) { /* add/sub sp */
        u32 imm = (hw & 0x7F) * 4;
        cpu.r[13] += (hw & 0x80) ? -imm : imm;
        return;
    }
    if ((hw & 0xF600) == 0xB400) { /* push / pop */
        u32 list = hw & 0xFF;
        if (hw & (1u << 11)) {
            u32 a = cpu.r[13];
            for (int r = 0; r < 8; r++)
                if (list & (1u << r)) { cpu.r[r] = RD32A(a); a += 4; }
            if (hw & 0x100) {
                u32 v = RD32A(a);
                cpu.r[13] = a + 4;
                branch(it, v);
                return;
            }
            cpu.r[13] = a;
        } else {
            u32 n = (u32)__builtin_popcount(list) + ((hw & 0x100) ? 1 : 0);
            u32 a = cpu.r[13] - 4 * n;
            cpu.r[13] = a;
            for (int r = 0; r < 8; r++)
                if (list & (1u << r)) { WR32A(a, cpu.r[r]); a += 4; }
            if (hw & 0x100) WR32A(a, cpu.r[14]);
        }
        return;
    }
    if ((hw & 0xF000) == 0xC000) { /* ldmia/stmia */
        u32 rb = (hw >> 8) & 7, list = hw & 0xFF, a = cpu.r[rb];
        if (hw & (1u << 11)) {
            for (int r = 0; r < 8; r++)
                if (list & (1u << r)) { cpu.r[r] = RD32A(a); a += 4; }
            if (!(list & (1u << rb))) cpu.r[rb] = a;
        } else {
            for (int r = 0; r < 8; r++)
                if (list & (1u << r)) { WR32A(a, cpu.r[r]); a += 4; }
            cpu.r[rb] = a;
        }
        return;
    }
    if ((hw & 0xF000) == 0xD000) { /* conditional branch, swi */
        u32 cond = (hw >> 8) & 15;
        if (cond == 15) { rt_swi(hw & 0xFF); return; }
        if (cond == 14) undefined(it, hw);
        if (cond_ok(cond)) branch(it, (it->cur + 4 + (u32)((s32)(s8)(hw & 0xFF) * 2)) | 1);
        return;
    }
    if (top5 == 0x1C) {
        s32 off = ((s32)(hw << 21)) >> 20;
        branch(it, (it->cur + 4 + (u32)off) | 1);
        return;
    }
    if (top5 == 0x1E) { /* bl/blx, first half */
        s32 off = ((s32)(hw << 21)) >> 9;
        cpu.r[14] = it->cur + 4 + (u32)off;
        return;
    }
    if (top5 == 0x1F || top5 == 0x1D) { /* bl/blx, second half */
        u32 target = cpu.r[14] + ((hw & 0x7FF) << 1);
        cpu.r[14] = (it->cur + 2) | 1;
        branch(it, top5 == 0x1F ? target | 1 : target & ~3u);
        return;
    }
    if ((hw & 0xFF00) == 0xBE00) undefined(it, hw); /* bkpt */
    undefined(it, hw);
}

/* ---------------------------------------------------------------------------------------------
 * Entry */

void interp_run(u32 entry) {
    static u32 seen[256];
    static int nseen;
    static u32 seen_interpreted[256 / 32];   /* entries in a module made to be interpreted (ov029) */
    bool first = true, interpreted_module = false;
    for (int i = 0; i < nseen; i++)
        if (seen[i] == entry) {
            first = false;
            interpreted_module = seen_interpreted[i >> 5] >> (i & 31) & 1;
        }
    if (first) {
        const GuestModule *m = NULL;
        dispatch_lookup(entry & ~1u, &m);
        interpreted_module = m && m->interpreted;
        if (nseen < 256) {
            if (interpreted_module) seen_interpreted[nseen >> 5] |= 1u << (nseen & 31);
            seen[nseen++] = entry;
        }
        if (m && m->interpreted)
            LOGD("interp", "%08X dans %s (appelé depuis %s) : interprété", entry, m->name, dispatch_describe(cpu.r[14]));
        else
            LOGW("interp", "code sans fonction recompilée en %08X (appelé depuis %s) : interprété", entry,
                 dispatch_describe(cpu.r[14]));
    }
    PROF_PHASE(PH_INTERP);
    Interp it = {.exit = cpu.r[14]};
    u64 count = 0, t0 = host_ticks();
    branch(&it, entry);
    while (!it.done) {
        if (--g_budget <= 0) rt_tick(it.next);
        u32 pc = it.cur = it.next;
        count++;
        if (it.thumb) {
            it.next = pc + 2;
            thumb_step(&it, RD16(pc));
        } else {
            it.next = pc + 4;
            arm_step(&it, RD32A(pc));
        }
    }
    PROF_END();
    u64 spent = host_ticks() - t0;
    g_prof_ticks[PROF_INTERP] += spent;
    g_total_ticks[HT_INTERP] += spent;
    if (!interpreted_module) diag_named(DN_INTERP, entry & ~1u, spent);
    if (first) LOGD("interp", "%08X : retour r0=%08X après %llu instructions", entry, cpu.r[0], (unsigned long long)count);
}
