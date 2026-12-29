"""Recompiler: turns every analyzed function into a C function.

The generated code follows the machine closely. Each DS register is a C local (`r0`..`r14`)
and each condition flag too (`fn`, `fz`, `fc`, `fv`); the compiler keeps them in host
registers. The shared CPU state (`cpu` in the runtime) is only touched where another piece of
code can see it: `S()` stores the locals into it before a call, a return or a runtime
service, `L()` reloads them after (and notes the function for the console's profiler:
`PROF_FN`). r15 is never a variable: an instruction that reads it gets its address as a
constant.

- Direct calls become C calls, branches inside a function become `goto`.
- Indirect calls and jumps go through `rt_call`, which finds the C function for an address
  (choosing the overlay loaded at that moment) or hands the address to the interpreter.
- Jump tables become `switch` statements.
- Backward branches count down an instruction budget (`TICK`): when it runs out, the runtime
  catches up with the hardware (timers, display, interrupts) at a point where `cpu` is exact.
- A function listed in `[hooks]` of the game config is replaced by a runtime function; its
  original code is still generated, named after the hook (`O_PopulateContext` for
  `hook_PopulateContext`), the same in every version of the game.

Output: `funcs.h` (prototypes), one C file per batch of functions, `table.c` (address ->
function tables per module, overlay regions and the words that tell which overlay is loaded)
and `version.c` (which version of the game this is, and the addresses the runtime itself uses
in it: [addresses] in the game config).
"""

from __future__ import annotations

import bisect
import json
import re
from collections import defaultdict
from dataclasses import dataclass
from pathlib import Path

from .analysis import Analysis, FunctionInfo, JumpTable, Program
from .arm import AL, ASR, LR, LSL, LSR, PC, ROR, RRX, SP, Flow, Insn, format_insn
from .functions import Function

COND = {
    0: "fz", 1: "!fz", 2: "fc", 3: "!fc", 4: "fn", 5: "!fn", 6: "fv", 7: "!fv",
    8: "(fc && !fz)", 9: "(!fc || fz)", 10: "(fn == fv)", 11: "(fn != fv)",
    12: "(!fz && fn == fv)", 13: "(fz || fn != fv)",
}
SHIFT_FN = {LSL: "lsl", LSR: "lsr", ASR: "asr", ROR: "ror"}
INSNS_PER_FILE = 12000
# Markers of a direct call, replaced once every function is generated (_call_registers).
CALL_SAVE = "@save "
CALL_LOAD = "@load "
# Calls that let any code run, with any register: the registers must all be in `cpu`.
OPAQUE = re.compile(r"\b(rt_call|rt_swi|rt_msr|rt_mcr|rt_mrc|rt_exception_return|rt_bad_jump|rt_unimplemented)\(")
DIRECT_CALL = re.compile(r"\b(F_\w+)\(\);|\brt_lr_call\((F_\w+)\);")


def cname(fn: Function) -> str:
    return f"F_{fn.module}_{fn.addr:08X}"


def hex32(v: int) -> str:
    return f"0x{v & 0xFFFFFFFF:X}u"


SIZES = {"": 4, "h": 2, "sh": 2, "b": 1, "sb": 1}   # bytes of a load or a store, by its suffix


class GenError(Exception):
    pass


@dataclass
class Target:
    """Where a call or a jump to another function goes: a C function or the dispatcher."""
    func: Function | None
    addr: int
    thumb: bool

    def call(self) -> str:
        if self.func is not None:
            return f"{cname(self.func)}();"
        return f"rt_call({hex32(self.addr | int(self.thumb))});"


class FunctionGen:
    def __init__(self, prog: Program, an: Analysis, fi: FunctionInfo):
        self.prog = prog
        self.an = an
        self.fi = fi
        self.fn = fi.fn
        self.mem = prog.modules[fi.fn.module].mem
        self.out: list[str] = []
        self.addrs = sorted(fi.insns)
        self.tables = {jt.addr: jt for jt in fi.jump_tables}
        self.dynamic = {i.addr for i in fi.dynamic}
        self.labels = set(fi.labels)
        for jt in fi.jump_tables:
            self.labels.update(t for t in jt.targets if t in fi.insns)
        self.labels.update(fi.local_jumps.values())
        self.uses_lr_in = False
        self.continues = False  # the instruction just generated goes on to the next one
        self.unimplemented = 0

    # -- helpers ----------------------------------------------------------------------------

    def target(self, addr: int, thumb: bool) -> Target:
        module, _ = self.prog.target_module(self.fn.module, addr)
        if module is not None and module not in self.an.interpreted:
            f = self.prog.by_module.get(module, {}).get(addr)
            if f is not None and f.thumb == thumb:
                return Target(f, addr, thumb)
        return Target(None, addr, thumb)

    def reg(self, n: int, i: Insn, pc_extra: int = 0) -> str:
        if n == PC:
            return hex32(i.pc_value + pc_extra)
        return f"r{n}"

    def emit(self, line: str, depth: int = 1) -> None:
        self.out.append("    " * depth + line)

    def label(self, addr: int) -> str:
        return f"L_{addr:08X}"

    def shifted(self, i: Insn, need_carry: bool) -> tuple[str, str | None, list[str]]:
        """Operand 2 of an instruction: (value expression, carry expression, setup statements)."""
        if i.imm is not None and i.rm < 0:
            carry = None
            if need_carry:
                carry = "fc" if i.rot == 0 else str(i.imm >> 31)
            return hex32(i.imm), carry, []
        extra = 4 if i.shift_reg >= 0 else 0
        rm = self.reg(i.rm, i, extra)
        if i.shift_reg >= 0:
            rs = f"({self.reg(i.shift_reg, i, 4)} & 0xFF)"
            name = SHIFT_FN[i.shift]
            if need_carry:
                return "sv", "sc", [f"u32 sc = fc, sv = {name}_c({rm}, {rs}, &sc);"]
            return f"{name}_r({rm}, {rs})", None, []
        n = i.shift_imm
        if i.shift == RRX:
            carry = f"({rm} & 1)" if need_carry else None
            return f"(({rm} >> 1) | (fc << 31))", carry, []
        if i.shift == LSL:
            if n == 0:
                return rm, ("fc" if need_carry else None), []
            return f"({rm} << {n})", (f"(({rm} >> {32 - n}) & 1)" if need_carry else None), []
        if i.shift == LSR:
            if n == 32:
                return "0u", (f"({rm} >> 31)" if need_carry else None), []
            return f"({rm} >> {n})", (f"(({rm} >> {n - 1}) & 1)" if need_carry else None), []
        if i.shift == ASR:
            if n == 32:
                return f"(u32)((s32){rm} >> 31)", (f"({rm} >> 31)" if need_carry else None), []
            return f"(u32)((s32){rm} >> {n})", (f"(({rm} >> {n - 1}) & 1)" if need_carry else None), []
        if i.shift == ROR:
            return f"ror32({rm}, {n})", (f"(({rm} >> {n - 1}) & 1)" if need_carry else None), []
        raise GenError(f"décalage inconnu en {i.addr:08X}")

    # -- control flow -----------------------------------------------------------------------

    def leave_to(self, t: Target) -> list[str]:
        """Jump to another function: the callee returns straight to our caller. If the code
        changed lr before jumping, the callee returns to lr or to our caller (rt_tail_fn)."""
        self.uses_lr_in = True
        if t.func is not None:
            other = f"rt_tail_fn({cname(t.func)}, r14, lr_in);"
        else:
            other = f"rt_tail_addr({hex32(t.addr | int(t.thumb))}, r14, lr_in);"
        return ["S();", f"if (UNLIKELY((r14 ^ lr_in) & ~1u)) {{ {other} return; }}", t.call(), "return;"]

    def dynamic_jump(self, value: str) -> list[str]:
        """Jump to an address known only at run time. Going back to our caller is a return."""
        self.uses_lr_in = True
        return [f"u32 t = {value};", "S();",
                "if ((t ^ lr_in) & ~1u) { if (UNLIKELY((r14 ^ lr_in) & ~1u)) rt_tail_addr(t, r14, lr_in); else rt_call(t); }",
                "return;"]

    def ret(self, value: str | None) -> list[str]:
        """Return to the caller. `value` is the address the code jumps to, checked in debug builds."""
        out = ["S();"]
        if value is not None:
            self.uses_lr_in = True
            out.append(f"RETCHK({value});")
        return out + ["return;"]

    def call_to(self, i: Insn, t: Target) -> list[str]:
        ret = i.addr + i.size
        if t.func is not None:   # registers saved and reloaded: only those the callee can touch
            name = cname(t.func)
            return [f"r14 = {hex32(ret | int(i.thumb))};", f"{CALL_SAVE}{name}", t.call(), f"{CALL_LOAD}{name}"]
        return [f"r14 = {hex32(ret | int(i.thumb))};", "S();", t.call(), "L();"]

    # -- instructions -----------------------------------------------------------------------

    def gen_data_processing(self, i: Insn) -> list[str]:
        op = i.op
        logical = op in ("and", "eor", "orr", "bic", "mov", "mvn", "tst", "teq")
        need_carry = i.setflags and logical
        b, carry, setup = self.shifted(i, need_carry)
        a = self.reg(i.rn, i, 4 if i.shift_reg >= 0 else 0) if i.rn >= 0 else None
        rd = f"r{i.rd}" if 0 <= i.rd < PC else None
        out = list(setup)

        if logical:
            res = {"and": f"{a} & {b}", "eor": f"{a} ^ {b}", "orr": f"{a} | {b}", "bic": f"{a} & ~{b}",
                   "mov": b, "mvn": f"~{b}", "tst": f"{a} & {b}", "teq": f"{a} ^ {b}"}[op]
            if not i.setflags:
                return out + [f"{rd} = {res};"]
            if rd is None and op not in ("tst", "teq"):
                raise GenError("écriture de pc non traitée")
            out.append(f"{{ u32 c_ = {carry}, res = {res}; LOGIC_FLAGS(res, c_);"
                       + (f" {rd} = res;" if rd else "") + " }")
            return out

        # arithmetic
        if op in ("cmp", "cmn"):
            return out + [f"{'SUB' if op == 'cmp' else 'ADD'}_FLAGS({a}, {b});"]
        macro = {"add": "ADD", "sub": "SUB", "rsb": "RSB", "adc": "ADC", "sbc": "SBC", "rsc": "RSC"}[op]
        if rd is None:
            raise GenError("écriture de pc non traitée")
        if i.setflags:
            return out + [f"{macro}S({rd}, {a}, {b});"]
        plain = {"add": f"{a} + {b}", "sub": f"{a} - {b}", "rsb": f"{b} - {a}",
                 "adc": f"{a} + {b} + fc", "sbc": f"{a} - {b} - (fc ^ 1)", "rsc": f"{b} - {a} - (fc ^ 1)"}[op]
        return out + [f"{rd} = {plain};"]

    def dp_value(self, i: Insn) -> list[str]:
        """Value an instruction writing pc computes, into `t` (for indirect jumps through mov/add)."""
        b, _, setup = self.shifted(i, False)
        a = self.reg(i.rn, i) if i.rn >= 0 else None
        expr = {"mov": b, "mvn": f"~{b}", "add": f"{a} + {b}", "sub": f"{a} - {b}", "rsb": f"{b} - {a}",
                "orr": f"{a} | {b}", "and": f"{a} & {b}", "eor": f"{a} ^ {b}", "bic": f"{a} & ~{b}"}.get(i.op)
        if expr is None:
            raise GenError(f"saut par {i.op} non traité")
        return setup + [f"u32 v = {expr};"]

    def mem_access(self, i: Insn) -> tuple[list[str], str]:
        """Address computation of a single load/store: (statements, address expression).
        Writeback is done in the statements, after the address is known."""
        base = self.reg(i.rn, i)
        if i.imm is not None:
            off = hex32(i.imm) if i.imm else None
        else:
            off, _, setup = self.shifted(i, False)
            if setup:
                raise GenError("décalage par registre dans un accès mémoire")
        sign = "+" if i.up else "-"
        moved = f"{base} {sign} {off}" if off else base
        if not (i.writeback and i.rn != PC):
            return [], moved
        out = [f"u32 a = {moved if i.pre else base};", f"r{i.rn} = {'a' if i.pre else moved};"]
        return out, "a"

    def field(self, i: Insn, size: int) -> str | None:
        """The arguments of an access at a constant distance from a register (a field, a local variable), for
        RD32_AT and the like: one test of the register does for all the fields. None: not such an access."""
        if i.imm is None or i.writeback or i.rn == PC or not i.up or i.imm >= 4096 or i.imm % size:
            return None
        if size < 4 and i.imm == 0:   # (as likely a pointer into bytes or halfwords, not aligned to words)
            return None
        return f"r{i.rn}, {hex32(i.imm)}"

    def aligned(self, i: Insn) -> bool:
        return i.rn == SP and (i.imm is not None and i.imm % 4 == 0)

    def gen_load_store(self, i: Insn) -> list[str]:
        mem = i.mem
        # Literal pool load: the value is a constant of the function.
        if (i.load and mem == "" and i.lit_addr is not None and not i.writeback and i.lit_addr % 4 == 0
                and (i.lit_addr in self.fi.data_words) and self.mem.contains(i.lit_addr, 4)):
            return [f"r{i.rd} = {hex32(self.mem.u32(i.lit_addr))};"]
        if i.rd == PC:
            raise GenError("pc chargé hors des cas connus")
        if not i.load:
            # The value stored is read before writeback (str rX, [rX], #4 stores the old rX).
            pre, addr = self.mem_access(i)
            if mem == "d":
                if not pre:
                    pre = [f"u32 a = {addr};"]
                    addr = "a"
                vals = [f"u32 v0 = r{i.rd}, v1 = r{i.rd + 1};"]
                writes = [f"WR32A({addr} & ~3u, v0);", f"WR32A(({addr} & ~3u) + 4, v1);"]
                return vals + pre + writes
            fn = {"": "WR32", "h": "WR16", "b": "WR8"}[mem]
            if fn == "WR32" and self.aligned(i):
                fn = "WR32A"
            v = self.reg(i.rd, i, 4)
            at = self.field(i, SIZES[mem])
            if at:
                return [f"{fn}_AT({at}, {v});"]
            if not pre:
                return [f"{fn}({addr}, {v});"]
            return [f"u32 v = {v};"] + pre + [f"{fn}({addr}, v);"]
        pre, addr = self.mem_access(i)
        if mem == "d":
            if not pre:
                pre = [f"u32 a = {addr};"]
                addr = "a"
            return pre + [f"r{i.rd + 1} = RD32A(({addr} & ~3u) + 4);", f"r{i.rd} = RD32A({addr} & ~3u);"]
        fn = {"": "RD32", "h": "RD16", "b": "RD8", "sb": "RDS8", "sh": "RDS16"}[mem]
        if fn == "RD32" and self.aligned(i):
            fn = "RD32A"
        at = self.field(i, SIZES[mem])
        if at:
            return [f"r{i.rd} = {fn}_AT({at});"]
        return pre + [f"r{i.rd} = {fn}({addr});"]

    def multiple(self, i: Insn) -> tuple[list[str], list[tuple[int, str]]]:
        """ldm/stm: (setup with writeback for stm, list of (register, address expr))."""
        regs = [r for r in range(16) if i.regs & (1 << r)]
        n = len(regs)
        base = self.reg(i.rn, i)
        if i.up:
            start = 4 if i.pre else 0
        else:
            start = -4 * n + (0 if i.pre else 4)
        slots = [(r, f"a + {start + 4 * k}" if start + 4 * k >= 0 else f"a - {-(start + 4 * k)}")
                 for k, r in enumerate(regs)]
        slots = [(r, "a" if expr == "a + 0" else expr) for r, expr in slots]
        setup = [f"u32 a = {base};"]
        if i.writeback and (i.regs & (1 << i.rn)):
            raise GenError("ldm/stm avec écriture du registre de base dans la liste")
        return setup, slots

    def writeback_multiple(self, i: Insn) -> list[str]:
        if not i.writeback:
            return []
        n = bin(i.regs).count("1")
        return [f"r{i.rn} = a {'+' if i.up else '-'} {4 * n};"]

    @staticmethod
    def block(slots: list[tuple[int, str]], where: str) -> list[str]:
        """ldm/stm of several words: where they all are in memory (lo_: the address of the lowest one, p_:
        its place; the others follow it). If they are not in one piece, mem_read_words/mem_write_words
        take them a word at a time, in the same order."""
        return [f"u32 lo_ = ({slots[0][1]}) & ~3u;", f"u32 *p_ = {where}(lo_, {len(slots)});"]

    def gen_ldm(self, i: Insn) -> list[str]:
        setup, slots = self.multiple(i)
        out = list(setup)
        pc_val = None
        if i.user and not (i.regs & (1 << PC)):
            raise GenError("ldm des registres utilisateur")
        n = len(slots)
        if n >= 2:
            out += self.block(slots, "block_r")
            out += [f"u32 v_[{n}];", "const u32 *q_ = v_;",
                    "if (LIKELY(p_ != NULL)) q_ = p_;",
                    f"else mem_read_words(lo_, v_, {n});"]
        for k, (r, a) in enumerate(slots):
            value = f"q_[{k}]" if n >= 2 else f"RD32A({a})"
            if r == PC:
                out.append(f"u32 v = {value};")
                pc_val = "v"
            else:
                out.append(f"r{r} = {value};")
        out += self.writeback_multiple(i)
        if pc_val is None:
            return out
        if i.user:  # ldm ... {pc}^ : return from exception
            return out + ["S();", "rt_exception_return();", "return;"]
        if i.flow == Flow.RETURN:
            return out + self.ret(pc_val)
        return out + self.indirect(i, pc_val)

    def gen_stm(self, i: Insn) -> list[str]:
        if i.user:
            raise GenError("stm des registres utilisateur")
        setup, slots = self.multiple(i)
        out = list(setup)
        n = len(slots)
        if n >= 2:
            values = [self.reg(r, i, 4) for r, _ in slots]
            out += self.block(slots, "block_w")
            out.append("if (LIKELY(p_ != NULL)) {")
            out += [f"    p_[{k}] = {v};" for k, v in enumerate(values)]
            out.append("} else {")
            out.append(f"    const u32 v_[{n}] = {{{', '.join(values)}}};")
            out.append(f"    mem_write_words(lo_, v_, {n});")
            out.append("}")
            return out + self.writeback_multiple(i)
        for r, a in slots:
            out.append(f"WR32A({a}, {self.reg(r, i, 4)});")
        return out + self.writeback_multiple(i)

    def indirect(self, i: Insn, value: str) -> list[str]:
        """Jump through a computed address `value` (already evaluated into a variable)."""
        if i.addr in self.fi.local_jumps:
            return [f"goto {self.label(self.fi.local_jumps[i.addr])};"]
        if i.addr in self.fi.resolved:
            t, th = self.fi.resolved[i.addr]
            return self.leave_to(self.target(t, th))
        prev = self.fi.insns.get(i.addr - 4) if not i.thumb else None
        if (prev is not None and prev.op == "mov" and prev.rd == LR and prev.rm == PC and prev.imm is None
                and not prev.conditional):
            # mov lr, pc ; bx rX : an old-style call, returning to the next instruction
            self.continues = True
            return [f"u32 t = {value};", "S();", "rt_call(t);", "L();"]
        return self.dynamic_jump(value)

    def gen_jump_table(self, i: Insn, jt: JumpTable) -> list[str]:
        if jt.kind == "ldr_pc":
            index = f"r{i.rm}"
            cases = [(k, t) for k, t in enumerate(jt.targets)]
            out = [f"switch ({index}) {{"]
            for k, t in cases:
                if t in self.fi.insns:
                    out.append(f"    case {k}: goto {self.label(t)};")
            out.append(f"    default: rt_bad_jump({hex32(i.addr)}, RD32({hex32(jt.table_addr)} + ({index} << 2))); return;")
            out.append("}")
            return out
        # add pc, pc, rX, lsl #2: the target is computed, then matched against the known ones
        out = [f"u32 t = {hex32(i.pc_value)} + (r{i.rm} << 2);", "switch (t) {"]
        for t in jt.targets:
            if t in self.fi.insns:
                out.append(f"    case {hex32(t)}: goto {self.label(t)};")
        out.append(f"    default: rt_bad_jump({hex32(i.addr)}, t); return;")
        out.append("}")
        return out

    def gen_branch(self, i: Insn) -> list[str]:
        t = i.target
        if t not in self.fi.insns or t not in self.labels or i.target_thumb != i.thumb:
            return self.leave_to(self.target(t, i.target_thumb))
        out = []
        if t <= i.addr:  # loop: let the runtime catch up from time to time
            n = bisect.bisect_right(self.addrs, i.addr) - bisect.bisect_left(self.addrs, t)
            out.append(f"TICK({max(1, n)}, {hex32(i.addr)});")
        return out + [f"goto {self.label(t)};"]

    def gen_lr_call(self, i: Insn) -> list[str] | None:
        """A jump after which the code had set lr itself (`add lr, pc, #k`): a call, then on
        where lr points (analysis.py)."""
        ret = self.fi.lr_calls[i.addr]
        if i.flow == Flow.BRANCH:
            t = self.target(i.target, i.target_thumb)
            if t.func is not None:
                name = cname(t.func)
                call = [f"{CALL_SAVE}{name}", f"rt_lr_call({name});", f"{CALL_LOAD}{name}"]
            else:
                call = ["S();", t.call(), "L();"]
        else:
            if i.op == "bx":
                pre, value = [], f"r{i.rm}"
            elif i.op in ("ldm", "ldr"):
                return None
            else:
                pre, value = self.dp_value(i), "v"
            call = pre + [f"u32 t = {value};", "S();", "rt_call(t);", "L();"]
        if ret in self.fi.insns:
            return call + [f"goto {self.label(ret)};"]
        return call + self.leave_to(self.target(ret, False))   # it returns into another function

    def gen_insn(self, i: Insn) -> list[str]:
        op = i.op
        flow = i.flow
        if i.addr in self.fi.lr_calls:
            out = self.gen_lr_call(i)
            if out is not None:
                return out
        if flow == Flow.BRANCH:
            return self.gen_branch(i)
        if flow == Flow.CALL:
            return self.call_to(i, self.target(i.target, i.target_thumb))
        if flow == Flow.ICALL:
            if op in ("bl_suffix", "blx_suffix"):
                return [f"rt_unimplemented({hex32(i.addr)}, {hex32(i.raw)});"]
            if i.addr in self.fi.resolved:  # register loaded with a constant just before
                t, th = self.fi.resolved[i.addr]
                return self.call_to(i, self.target(t, th))
            ret = hex32((i.addr + i.size) | int(i.thumb))
            return [f"u32 t = r{i.rm};", f"r14 = {ret};", "S();", "rt_call(t);", "L();"]
        if flow == Flow.SWI:
            n = i.imm >> 16 if not i.thumb else i.imm
            return ["S();", f"rt_swi({n});", "L();"]
        if flow == Flow.UNDEF:
            return [f"rt_unimplemented({hex32(i.addr)}, {hex32(i.raw)});"]

        if flow == Flow.RETURN:
            if op == "bx":
                return self.ret(f"r{i.rm}")
            if op == "mov" and not i.setflags:
                return self.ret("r14")
            if op in ("sub", "mov") and i.setflags:  # subs pc, lr, #4 / movs pc, lr
                return ["S();", "rt_exception_return();", "return;"]
            if op == "ldm":
                return self.gen_ldm(i)
            if op == "ldr":
                pre, addr = self.mem_access(i)
                return pre + [f"u32 v = RD32A({addr});"] + self.ret("v")
            raise GenError(f"retour par {op} non traité")

        if flow == Flow.IBRANCH:
            if i.addr in self.tables:
                return self.gen_jump_table(i, self.tables[i.addr])
            if op == "bx":
                return self.indirect(i, f"r{i.rm}")
            if op == "ldm":
                return self.gen_ldm(i)
            if op == "ldr":
                if i.addr in self.fi.resolved or i.addr in self.fi.local_jumps:
                    return self.indirect(i, "0")
                pre, addr = self.mem_access(i)
                return pre + [f"u32 v = RD32({addr});"] + self.indirect(i, "v")
            if i.addr in self.fi.resolved or i.addr in self.fi.local_jumps:
                return self.indirect(i, "0")
            return self.dp_value(i) + self.indirect(i, "v")

        if op in ("and", "eor", "sub", "rsb", "add", "adc", "sbc", "rsc", "tst", "teq", "cmp", "cmn",
                  "orr", "mov", "bic", "mvn"):
            return self.gen_data_processing(i)
        if op in ("ldr", "str"):
            return self.gen_load_store(i)
        if op == "ldm":
            return self.gen_ldm(i)
        if op == "stm":
            return self.gen_stm(i)
        if op in ("mul", "mla"):
            acc = f" + r{i.ra}" if op == "mla" else ""
            out = [f"r{i.rd} = r{i.rm} * r{i.rs}{acc};"]
            if i.setflags:
                out.append(f"fn = r{i.rd} >> 31; fz = r{i.rd} == 0;")
            return out
        if op in ("umull", "smull", "umlal", "smlal"):
            if op[0] == "u":
                prod = f"(u64)r{i.rm} * r{i.rs}"
            else:
                prod = f"(u64)((s64)(s32)r{i.rm} * (s32)r{i.rs})"
            if op.endswith("mlal"):
                prod = f"((((u64)r{i.rn} << 32) | r{i.rd}) + {prod})"
            out = [f"u64 p = {prod};", f"r{i.rd} = (u32)p;", f"r{i.rn} = (u32)(p >> 32);"]
            if i.setflags:
                out.append("fn = (u32)(p >> 63); fz = p == 0;")
            return out
        if op in ("smla", "smul"):
            x = f"(s32)(s16)(r{i.rm}{' >> 16' if i.x else ''})"
            y = f"(s32)(s16)(r{i.rs}{' >> 16' if i.y else ''})"
            if op == "smul":
                return [f"r{i.rd} = (u32)({x} * {y});"]
            return [f"r{i.rd} = qadd_flag((u32)({x} * {y}), r{i.ra});"]
        if op in ("smlaw", "smulw"):
            y = f"(s64)(s16)(r{i.rs}{' >> 16' if i.y else ''})"
            prod = f"(u32)(((s64)(s32)r{i.rm} * {y}) >> 16)"
            if op == "smulw":
                return [f"r{i.rd} = {prod};"]
            return [f"r{i.rd} = qadd_flag({prod}, r{i.ra});"]
        if op == "smlalxy":
            x = f"(s64)(s16)(r{i.rm}{' >> 16' if i.x else ''})"
            y = f"(s64)(s16)(r{i.rs}{' >> 16' if i.y else ''})"
            return [f"u64 p = (((u64)r{i.rd} << 32) | r{i.ra}) + (u64)({x} * {y});",
                    f"r{i.ra} = (u32)p;", f"r{i.rd} = (u32)(p >> 32);"]
        if op in ("qadd", "qsub", "qdadd", "qdsub"):
            n = f"r{i.rn}"
            if op in ("qdadd", "qdsub"):
                n = f"qadd_sat({n}, {n})"
            fn = "qadd_sat" if op in ("qadd", "qdadd") else "qsub_sat"
            return [f"r{i.rd} = {fn}(r{i.rm}, {n});"]
        if op == "clz":
            return [f"r{i.rd} = r{i.rm} ? (u32)__builtin_clz(r{i.rm}) : 32u;"]
        if op == "swp":
            if i.mem == "b":
                return [f"u32 a = r{i.rn}, v = RD8(a);", f"WR8(a, r{i.rm});", f"r{i.rd} = v;"]
            return [f"u32 a = r{i.rn}, v = RD32(a);", f"WR32(a, r{i.rm});", f"r{i.rd} = v;"]
        if op == "mrs":
            return [f"r{i.rd} = {'cpu.spsr' if i.spsr else 'MRS_CPSR()'};"]
        if op == "msr":
            value = hex32(i.imm) if i.imm is not None else f"r{i.rm}"
            if not i.spsr and i.mask == 8:
                return [f"SET_FLAGS({value});"]
            return [f"u32 v = {value};", "S();", f"rt_msr({int(i.spsr)}, {i.mask}, v);", "L();"]
        if op == "mcr":
            return [f"u32 v = {self.reg(i.rd, i)};", "S();",
                    f"rt_mcr({i.cp}, {i.cp_opc1}, {i.crn}, {i.crm}, {i.cp_opc2}, v);", "L();"]
        if op == "mrc":
            return ["S();", f"u32 v = rt_mrc({i.cp}, {i.cp_opc1}, {i.crn}, {i.crm}, {i.cp_opc2});", "L();",
                    f"r{i.rd} = v;" if i.rd != PC else "SET_FLAGS(v);"]
        if op == "pld":
            return []
        return [f"rt_unimplemented({hex32(i.addr)}, {hex32(i.raw)});"]

    # -- whole function ---------------------------------------------------------------------

    def used_regs(self) -> list[int]:
        used = {SP, LR, 0, 1, 2, 3}
        for i in self.fi.insns.values():
            for r in (i.rd, i.rn, i.rm, i.rs, i.ra, i.shift_reg):
                if 0 <= r < PC:
                    used.add(r)
            if i.op in ("ldm", "stm"):
                used.update(r for r in range(15) if i.regs & (1 << r))
            if i.op in ("umull", "umlal", "smull", "smlal") or (i.op in ("ldr", "str") and i.mem == "d"):
                used.add(i.rd + 1 if i.mem == "d" else i.rd)
        return sorted(used)

    def generate(self, name: str) -> list[str]:
        fi = self.fi
        body: list[str] = []
        for addr in self.addrs:
            i = fi.insns[addr]
            if addr in self.labels:
                body.append(f"{self.label(addr)}:;")
            self.continues = False
            try:
                stmts = self.gen_insn(i)
            except GenError as e:
                stmts = [f"rt_unimplemented({hex32(i.addr)}, {hex32(i.raw)}); /* {e} */"]
            self.unimplemented += sum(1 for st in stmts if st.startswith("rt_unimplemented"))
            comment = f"/* {addr:08X}: {format_insn(i)} */"
            pad = "    "
            if i.conditional and len(stmts) == 1:
                body.append(f"    if ({COND[i.cond]}) {stmts[0]} {comment}")
                pad = None
            elif i.conditional:
                body.append(f"    if ({COND[i.cond]}) {{ {comment}")
                pad = "        "
            elif len(stmts) != 1:
                body.append(f"    {{ {comment}")
                pad = "        "
            if pad is None:
                pass
            elif pad == "    ":
                body.append(f"    {stmts[0]} {comment}")
            else:
                body += [pad + st for st in stmts]
                body.append("    }")
            # Code that runs past the end of what we decoded falls into the next function.
            nxt = addr + i.size
            falls = i.flow in (Flow.SEQ, Flow.CALL, Flow.ICALL, Flow.SWI) or i.conditional or self.continues
            if falls and nxt not in fi.insns:
                t = self.target(nxt, self.fn.thumb)
                if t.func is not None:
                    body.append("    " + " ".join(self.leave_to(t)) + " /* suite dans la fonction suivante */")
                else:
                    body.append(f"    rt_bad_jump({hex32(addr)}, {hex32(nxt)}); return;")
        regs = self.used_regs()
        self.regs = regs
        rlist = ", ".join(f"r{r}" for r in regs)
        save = ", ".join([f"cpu.r[{r}] = r{r}" for r in regs] + ["cpu.fn = fn, cpu.fz = fz, cpu.fc = fc, cpu.fv = fv"])
        load = ", ".join([f"r{r} = cpu.r[{r}]" for r in regs] + [LOADED_FLAGS,
                                                                  f"PROF_FN({name})"])
        mode = "thumb" if self.fn.thumb else "arm"
        head = [f"/* {self.fn.name} ({self.fn.module} {self.fn.addr:08X}, {mode}, {self.fn.size:#x}) */",
                f"void {name}(void) {{",
                f"    u32 {rlist};",
                "    u32 fn, fz, fc, fv;",
                f"#define S() ({save})",
                f"#define L() ({load})",
                "    L();"]
        if self.uses_lr_in:
            head.append("    const u32 lr_in = cpu.r[14];")
        tail = ["#undef S", "#undef L", "}", ""]
        return head + body + tail


def _call_registers(funcs: dict[str, tuple[list[str], list[int] | None]]) -> dict[str, frozenset | None]:
    """For each function, the registers it or the functions it calls directly can read or
    write in `cpu` (None: any, through an indirect call, the runtime or the interpreter).

    A direct call then saves before it and reloads after it only those of the caller's
    registers: the others stay in the caller's C locals, untouched by the callee. An interrupt
    or a thread switch inside the callee keeps them too (the interrupt handler gives back the
    registers it uses, a thread switch saves and reloads `cpu` whole). Flags always go."""
    used: dict[str, frozenset | None] = {}
    callees: dict[str, set[str]] = {}
    for name, (lines, regs) in funcs.items():
        text = "\n".join(lines)
        if regs is None or OPAQUE.search(text):
            used[name] = None
        else:
            used[name] = frozenset(regs)
        callees[name] = {c for pair in DIRECT_CALL.findall(text) for c in pair if c and c != name}
        callees[name] |= {line.strip()[len(CALL_SAVE):] for line in lines if line.strip().startswith(CALL_SAVE)}
    out = dict(used)
    changed = True
    while changed:
        changed = False
        for name, regs in out.items():
            if regs is None:
                continue
            acc = set(regs)
            for c in callees[name]:
                cr = out.get(c)
                if cr is None:
                    acc = None
                    break
                acc |= cr
            new = None if acc is None else frozenset(acc)
            if new != regs:
                out[name] = new
                changed = True
    return out


# What a statement of the generated code writes: a register, by an assignment or a macro whose first
# argument is its destination, and the flags. Sets of registers and flags are masks: bits 0-14 for
# r0-r14, then fn, fz, fc, fv.
REG_WRITE = re.compile(r"(?<![\w.>])r(\d+) = |\b(ADDS|SUBS|RSBS|ADCS|SBCS|RSCS)\(r(\d+),")
REG = re.compile(r"(?<![\w.>])r(\d+)\b")
FLAG_WRITE = re.compile(r"\bf([nzcv]) = ")
FLAG = re.compile(r"\bf([nzcv])\b")
ALL_FLAGS = re.compile(r"\b(?:ADD_FLAGS|SUB_FLAGS|SET_FLAGS|ADDS|SUBS|RSBS|ADCS|SBCS|RSCS)\(")
WITH_CARRY = re.compile(r"\b(?:ADCS|SBCS|RSCS)\(")
LOGIC = re.compile(r"\bLOGIC_FLAGS\(")
GOTO = re.compile(r"\bgoto (L_[0-9A-F]{8});")
TICK = re.compile(r"\bTICK\((\d+), (0x[0-9A-F]+u)\);")
OPPOSITE = {COND[c]: COND[c ^ 1] for c in range(14)}
FLAG_BIT = {f: 1 << (15 + k) for k, f in enumerate("nzcv")}
FLAGS = 15 << 15
ALL = (1 << 19) - 1
# The registers the runtime's own services look at (the others come out as they went in).
RUNTIME_READS = (("rt_mcr(", 0), ("rt_mrc(", 0), ("rt_msr(", 3 << 13), ("rt_swi(", 0b110000000001111))
ENTRY, INDIRECT = "", "?"     # where a value may come from, besides the name of the function called last
# What the runtime's own C code, or a caller through a pointer, takes back from a function: the result
# (r0, r1), the registers a function gives back (r4-r11) and the stack.
FROM_ANY = 0b010111111110011
SCRATCH = ALL & ~FROM_ANY      # r2, r3, r12, lr and the flags: whatever the function called left there


def _mask(regs) -> int:
    return sum(1 << r for r in regs)


class _Op:
    """A line of a function as both analyses see it."""
    __slots__ = ("line", "kind", "callee", "reads", "writes", "gotos", "ends", "shape", "cond")

    def __init__(self, lines: list[str], n: int):
        line = lines[n]
        text = line.split("/*", 1)[0]
        body = text.strip()
        self.line = line
        self.kind = "plain"
        self.callee = None
        self.gotos = GOTO.findall(text)
        self.ends = (body.startswith(("goto ", "return;")) or body.endswith(" return;") and not body.startswith("if "))
        # how the line sits in the function: a label, the start of a block (that may be skipped), its end,
        # one statement that may be skipped, or a plain one
        head = text.rstrip()
        top = line.startswith("    ") and not line.startswith("     ")
        self.shape = ("label" if line.startswith("L_") and line.endswith(":;") else "end" if top and head == "    }" else
                      "skip" if top and head.endswith("{") and head.startswith("    if (") else
                      "open" if top and head.endswith("{") else "maybe" if top and head.startswith("    if (") else "")
        self.cond = next((c for c in OPPOSITE if head.startswith(f"    if ({c}) ")), "") if self.shape in ("skip", "maybe") else ""
        self.reads = self.writes = 0
        for marker, kind in ((CALL_SAVE, "call"), (CALL_LOAD, "back")):
            if body.startswith(marker):
                self.kind, self.callee = kind, body[len(marker):].strip()
                return
        if body == "L();":
            self.kind = "load"
        elif body.startswith("S();"):
            self.store_kind([body[4:].strip()] + [x.split("/*", 1)[0].strip() for x in lines[n + 1:n + 5]])
        else:
            if TICK.search(text):
                self.kind = "tick"
            self.reads, self.writes = _accesses(text)

    def store_kind(self, after: list[str]) -> None:
        """What comes after a save of the registers: a return, a jump to another function (`callee`, or
        INDIRECT), a call through a pointer, or something else that may look at all of them."""
        text = " ".join(after)
        first = next(x for x in after if x)
        self.kind = "opaque"
        self.reads = ALL
        for call, reads in RUNTIME_READS:
            if call in first:
                self.reads = self.writes = reads
        if first.startswith("RETCHK(") or first.startswith("return;"):
            self.kind = "return"
        elif first.startswith("rt_call("):     # through a pointer, or into another overlay
            self.kind = "indirect"
        elif first.startswith("if (UNLIKELY((r14 ^ lr_in)") or first.startswith("if ((t ^ lr_in)"):
            m = re.search(r"return; \} (?:(F_\w+)\(\);|rt_call\()", text)
            self.kind = "leave"
            self.callee = m.group(1) if m and m.group(1) and first.startswith("if (UNLIKELY") else INDIRECT


def _accesses(text: str) -> tuple[int, int]:
    """Masks of what a statement reads and writes. What it writes first and reads then counts as read. Not the
    flags mrs copies: code that saves the processor's mode takes them along, and no compiled function asks
    its caller, or the last function it called, for flags that way."""
    keeps_carry = "u32 c_ = fc, " in text      # movs, tst...: the carry stays as it is
    text = text.replace("u32 c_ = fc, ", "")
    writes = _mask({int(a or c) for a, _, c in REG_WRITE.findall(text)})
    rest = REG_WRITE.sub(" ", text)
    reads = _mask({int(r) for r in REG.findall(rest) if int(r) < 15})
    for f in FLAG_WRITE.findall(text):
        writes |= FLAG_BIT[f]
    for f in FLAG.findall(FLAG_WRITE.sub(" ", text)):
        reads |= FLAG_BIT[f]
    if ALL_FLAGS.search(text):
        writes |= FLAGS
    elif LOGIC.search(text):
        writes |= FLAGS & ~FLAG_BIT["v"] & ~(FLAG_BIT["c"] if keeps_carry else 0)
    if WITH_CARRY.search(text):
        reads |= FLAG_BIT["c"]
    if "lr_in = cpu.r[14]" in text:
        reads |= 1 << 14
    return reads, writes


class _Walk:
    """Follows a function's code from its start, with a state that says what may be true at each point (None:
    never reached), until the states at the labels no longer change."""

    def __init__(self, ops: list[_Op]):
        self.ops = ops
        self.at: dict[str, object] = {}

    def join(self, a, b):
        return b if a is None else a if b is None else self.both(a, b)

    def walk(self, state) -> list[str]:
        out = []
        before = None     # at the start of a block that may be skipped
        for op in self.ops:
            if op.shape == "label":
                label = op.line[:-2]
                state = self.at[label] = self.join(self.at.get(label), state)
                self.edge(op, state)
            elif op.shape == "end":
                state = self.edge(op, self.join(before, state))
                before = None
            elif op.shape in ("skip", "open"):
                self.edge(op, state)
                if op.shape == "skip":
                    before = state
                    if state is not None:
                        self.look(op, state)
            else:
                was = state
                line, state = self.step(op, state)
                for label in op.gotos:
                    self.at[label] = self.join(self.at.get(label), was if op.kind == "plain" else state)
                if op.ends:
                    state = None
                if op.shape == "maybe":
                    state = self.edge(op, self.join(was, state))
                if line:
                    out.append(line)
                continue
            out.append(op.line)
        return out

    def edge(self, op, state):
        return state

    def look(self, op, state) -> None:
        pass

    def run(self, start) -> list[str]:
        while True:
            seen = dict(self.at)
            out = self.walk(start)
            if seen == self.at:
                return out


# The registers a function gives back as it found them, by the calling convention: r4-r11 and sp.
KEPT = 0b10111111110000
SAVED = KEPT & ~(1 << SP)
_OFF = r"(?: ([+-]) (\d\w*))?"
SET_A = re.compile(rf"u32 a = r13{_OFF};")
SET_LO = re.compile(rf"u32 lo_ = \(a{_OFF}\) & ~3u;")
SET_SP = re.compile(rf"\br13 = (a|r13){_OFF};")
PUT = re.compile(r"^p_\[(\d+)\] = r(\d+);")
GET = re.compile(r"^r(\d+) = q_\[(\d+)\];")
PUT_ONE = re.compile(rf"\bWR32A?(?:\(a{_OFF}|_AT\(r13, (\w+)), r(\d+)\);")
GET_ONE = re.compile(rf"\br(\d+) = RD32A?(?:\(a{_OFF}|_AT\(r13, (\w+))\);")
ON_STACK = re.compile(r"\b(RDS?|WR)(32|16|8)A?(?:_AT\((r13), (\w+)|\((a(?: [+-] \d\w*)?|r13)(?=[,)]))")
PUT_PART = re.compile(rf"\bWR(?:8|16|32A?)(?:_AT\(r13, (\w+)|\(+r13{_OFF}[,)])")


def _offset(sign: str | None, value: str | None) -> int:
    n = int(value.rstrip("u"), 0) if value else 0
    return -n if sign == "-" else n


def _plus(base: int | None, n: int) -> int | None:
    return None if base is None else base + n


class _Kept(_Walk):
    """Which of KEPT a function gives back as it found them (`result`), proven from its code: it does not write
    them, or it stores them on its stack and takes them back from there before it returns, and the functions it
    calls keep them too (`keeps`). The state: sp from its value at the start (None: not known), the registers
    that hold what they did at the start, where such values are on the stack, and the present block's a and lo_,
    as sp.

    Taken from the calling convention: nothing but the function itself writes where it stored them, and a
    function reached through a pointer keeps them (rt_call looks after those for which it is not proven)."""

    START = (0, SAVED, frozenset(), None, None)

    def __init__(self, ops: dict[str, list[_Op] | None], name: str, keeps: dict[str, int], within: tuple = (),
                 asked: set[str] | None = None):
        super().__init__(ops[name])
        self.all = ops
        self.within = (*within, name)           # the functions that jumped here, one into the next
        self.keeps = keeps
        self.asked = set() if asked is None else asked   # the functions whose `keeps` the result rests on
        self.result = KEPT
        self.before: dict[_Op, tuple] = {}      # the state before each statement
        self.constant = True                    # what the block gives msr

    def both(self, a, b):
        if a == b:
            return a
        same = a[0] == b[0]
        return (a[0] if same else None, a[1] & b[1], a[2] & b[2] if same else frozenset(),
                a[3] if a[3] == b[3] else None, a[4] if a[4] == b[4] else None)

    @staticmethod
    def mask(state) -> int:
        return 0 if state is None else state[1] | (1 << SP if state[0] == 0 else 0)

    def walk(self, state):
        """Statements under one condition, as long as the flags stay as they are, run together or not at all
        (addne sp, sp, #8, then ldmne sp!, {r4, pc}): a state for each case, `yes` and `no`, until then."""
        cond, yes, no = "", None, None
        inside = stale = False
        for op in self.ops:
            if op.shape in ("skip", "maybe"):
                if cond and op.cond == OPPOSITE.get(cond):
                    cond, yes, no = op.cond, no, yes
                elif not cond or op.cond != cond:
                    state = self.join(yes, no) if cond else state
                    cond, yes, no = op.cond or "?", state, state
                    stale = not op.cond
            if op.shape == "label":
                state = self.join(yes, no) if cond else state
                cond = ""
                state = self.at[op.line[:-2]] = self.join(self.at.get(op.line[:-2]), state)
            elif op.shape == "skip":
                inside = True
            elif op.shape != "open":
                if op.shape != "end":
                    here = yes if inside or op.shape == "maybe" else self.join(yes, no) if cond else state
                    if here is not None:
                        self.before[op] = here
                    for label in op.gotos:
                        self.at[label] = self.join(self.at.get(label), here)
                    if cond:
                        yes = self.after(op, yes)
                        if not inside and op.shape != "maybe":
                            no = self.after(op, no)
                    else:
                        state = self.after(op, state)
                    stale |= bool(op.writes & FLAGS) or op.kind not in ("plain", "return", "leave")
                elif inside:
                    inside = False
                if stale and not inside:
                    if cond:
                        state, cond = self.join(yes, no), ""
                    stale = False

    def after(self, op, state):
        if state is None or op.kind == "plain" and (op.ends or op.gotos and op.shape == "maybe"):
            return None
        sp, kept, slots, a, lo = state
        if op.kind == "back":
            k = self.keeps.get(op.callee, 0)
            self.asked.add(op.callee)
            kept &= k
            if not k >> SP & 1:
                sp = None
        elif op.kind == "return":
            self.result &= self.mask(state)
        elif op.kind == "leave":
            self.result &= self.leave(op.callee, state)
        elif op.kind == "opaque":
            if op.reads == ALL:
                self.result = 0
            kept &= ~op.writes
            if op.writes >> SP & 1 and self.constant:     # (another mode, with a stack of its own; a value
                sp = None                                 # computed from the present one only masks interrupts)
        elif op.kind == "plain":
            sp, kept, slots, a, lo = self.plain(op, sp, kept, slots, a, lo)
        if sp is None:
            slots = frozenset()
        return sp, kept, slots, a, lo

    def leave(self, callee: str, state) -> int:
        """A jump to another function, which returns for this one: it may also give back what this one stored
        (the pieces of the floating point library)."""
        self.asked.add(callee)
        k = self.mask(state) & (KEPT if callee == INDIRECT else self.keeps.get(callee, 0))
        if k != KEPT and self.all.get(callee) and callee not in self.within and len(self.within) < 4:
            k |= _Kept(self.all, callee, self.keeps, self.within, self.asked).run(state).result
        return k

    def plain(self, op, sp, kept, slots, a, lo):
        text = op.line.split("/*", 1)[0].strip()
        if "u32 v = " in text:
            self.constant = "u32 v = 0x" in text
        if "u32 a = " in text:
            m = SET_A.search(text)
            a = _plus(sp, _offset(m[1], m[2])) if m else None
        if "u32 lo_ = " in text:
            m = SET_LO.search(text)
            lo = _plus(a, _offset(m[1], m[2])) if m else None
        place = reg = None
        put = PUT.match(text) or PUT_ONE.search(text)
        get = GET.match(text) or GET_ONE.search(text)
        m = put or get
        if m and m.re in (PUT, GET):
            k, reg = (m[1], int(m[2])) if put else (m[2], int(m[1]))
            place = _plus(lo, 4 * int(k))
        elif m:
            sign, value, field, reg = m.groups() if put else (m[2], m[3], m[4], m[1])
            place, reg = _plus(sp, _offset(None, field)) if field else _plus(a, _offset(sign, value)), int(reg)
        if put:
            if place is not None:
                slots = frozenset(s for s in slots if s[0] != place)
                if kept >> reg & 1:
                    slots |= {(place, reg)}
        elif sp is not None and (m := PUT_PART.search(text)):
            place = (sp + (_offset(None, m[1]) if m[1] else _offset(m[2], m[3]))) & ~3
            slots = frozenset(s for s in slots if s[0] not in (place, place + 4 * ("& ~3u" in text)))   # (strd)
        kept &= ~op.writes
        if get and place is not None and (place, reg) in slots:
            kept |= 1 << reg
        if op.writes >> SP & 1:
            m = SET_SP.search(text)
            sp = _plus(a if m[1] == "a" else sp, _offset(m[2], m[3])) if m else None
            if sp is not None:
                slots = frozenset(s for s in slots if s[0] >= sp)
        return sp, kept, slots, a, lo

    def run(self, start=START):
        while True:
            seen = dict(self.at)
            self.result = KEPT
            self.before.clear()
            self.walk(start)
            if seen == self.at:
                return self


# The functions the runtime replaces only touch the scratch registers, but these (threads.c).
THREAD_HOOKS = {"hook_IrqThreadSwitch", "hook_BackgroundLoaderThread"}


def _keeps(ops: dict[str, list[_Op] | None], free: set[str], hooks: set[str]) -> dict[str, int]:
    """_Kept for every function. `free`: those with conventions of their own (nothing is said of them); `hooks`:
    those the runtime replaces, but THREAD_HOOKS."""
    keeps = {name: KEPT if name in hooks else 0 if o is None or name in free else KEPT for name, o in ops.items()}
    rest_on = defaultdict(set)      # function -> those whose result rests on what is said of it
    todo = {name for name, k in keeps.items() if k and ops[name] is not None}
    while todo:
        again = set()
        for name in todo:
            proof = _Kept(ops, name, keeps).run()
            for other in proof.asked:
                rest_on[other].add(name)
            if proof.result & keeps[name] != keeps[name]:
                keeps[name] &= proof.result
                again |= rest_on[name]
        todo = {name for name in again if keeps[name] and ops[name] is not None}
    return keeps


class _Origins(_Walk):
    """Where the registers and flags a function reads may come from: its caller, or the last function called.
    The state gives a mask for each origin; what the function wrote itself has none.

    What a function called keeps (`keeps`) is not read again from `cpu`: the function goes on with its own. But
    `cpu` must still have it, for the next one called or for the caller: "=" and the name of the function called
    is the origin of that copy."""

    def __init__(self, ops, touched: dict[str, int], keeps: dict[str, int]):
        super().__init__(ops)
        self.touched = touched
        self.keeps = keeps
        self.read: dict[str, int] = {}      # origin -> what is read from it
        self.cond = ""                      # the condition of the block being walked
        self.under: dict[str, int] = {}     # condition -> what was written under it since the flags last changed
        self.edges: list[tuple[str, str, dict]] = []   # (call or return, function, state)

    def both(self, a, b):
        return a if a == b else {o: a.get(o, 0) | b.get(o, 0) for o in {*a, *b}}

    def look(self, op, state) -> None:
        """What a statement reads. Two statements under the same condition (movne r2, ... ldrne r0, [r2]) run
        together or not at all."""
        reads = op.reads & ~self.under.get(op.cond if op.shape == "maybe" else self.cond, 0)
        for o, m in state.items():
            if m & reads and not o.startswith("="):
                self.read[o] = self.read.get(o, 0) | m & reads

    def after_call(self, callee: str, state: dict) -> dict:
        t = ALL if callee == INDIRECT else self.touched.get(callee, ALL) | FLAGS
        k = t & self.keeps.get(callee, 0)
        out = {o: left for o, m in state.items() if (left := m & ~(t if o.startswith("=") else t & ~k))}
        out[callee] = out.get(callee, 0) | t & ~k
        if k:
            out["=" + callee] = k
        return out

    def step(self, op, state):
        if state is None:
            return op.line, None
        if op.kind == "call":
            self.edges.append(("call", op.callee, state))
        elif op.kind == "indirect":
            self.edges.append(("call", INDIRECT, state))
            state = self.after_call(INDIRECT, state)
        elif op.kind == "back":
            state = self.after_call(op.callee, state)
        elif op.kind == "leave":
            self.edges.append(("call", op.callee, state))
            self.edges.append(("return", "", self.after_call(op.callee, state)))
            self.edges.append(("return", "", state))
        elif op.kind == "return":
            self.edges.append(("return", "", state))
        elif op.kind != "load":     # (reloads after a runtime service: the values are still those saved)
            self.look(op, state)
            if op.writes:
                state = {o: m & ~op.writes for o, m in state.items() if m & ~op.writes}
                cond = op.cond if op.shape == "maybe" else self.cond
                if op.writes & FLAGS:
                    self.under.clear()
                elif cond:
                    self.under[cond] = self.under.get(cond, 0) | op.writes
        return op.line, state

    def edge(self, op, state):
        """A label, or the start or the end of what may be skipped: the state from there."""
        if op.shape == "label":
            self.under.clear()
            self.cond = ""
        elif op.shape in ("skip", "open"):
            self.cond = op.cond
            return state
        cond = op.cond or self.cond
        both = self.under.get(cond, 0) & self.under.get(OPPOSITE.get(cond, ""), 0)     # written either way
        if op.shape == "end":
            self.cond = ""
        return state and {o: m & ~both for o, m in state.items() if m & ~both} if both else state

    def run(self, start):
        while True:
            seen = dict(self.at)
            self.edges = []
            self.walk(start)
            if seen == self.at:
                return self


class _Needs:
    """For each function, what it may read of its caller's registers and flags (`enters`), and what its callers
    may read after it (`leaves`): the rest does not have to be in `cpu` at a call or at a return.

    Both follow the values through the functions that pass them on. By the calling convention, what a function
    left in a scratch register is no argument of the next call (one that pushes r3 only keeps the stack
    aligned); read right after it, it counts: the comparisons of floats give their result in the flags. A
    function reached through a pointer gives back what the convention says (FROM_ANY).

    Functions that use lr as a plain register and jump on (`odd`) have conventions of their own, and a module
    where some call each other that way (the Mobiclip decoder) too: everything is kept there. `hooks`: the
    function of the game behind each one the runtime replaces, that the runtime may call in its place."""

    def __init__(self, funcs: dict[str, list[_Op] | None], odd: set[str], touched: dict[str, int], hooks: dict[str, str]):
        self.odd = odd
        modules = {_module(name) for name in odd if any("rt_lr_call(" in op.line for op in funcs[name])}
        self.free = {name for name in funcs if _module(name) in modules} | odd
        kept_hooks = {name for name, own in hooks.items() if own not in map(original_name, THREAD_HOOKS)}
        self.keeps = _keeps(funcs, self.free, kept_hooks) | {INDIRECT: KEPT}
        self.enters = {name: ALL if ops is None or name in odd else 0 for name, ops in funcs.items()}
        self.leaves = {name: ALL if _module(name) in modules else FROM_ANY for name in funcs}
        self.enters_any = 0
        self.hooks = hooks
        edges = []
        for name, ops in funcs.items():
            if ops is None:
                continue
            flow = _Origins(ops, touched, self.kept_by(name)).run({ENTRY: ALL})
            for o, m in flow.read.items():
                self.add(name, o, m)
            for what, callee, state in flow.edges:
                if name in odd:
                    for o in state:
                        self.add(name, o.lstrip("="), ALL)
                edges.append((name, what, callee, [(o.lstrip("="), m) for o, m in state.items()]))
        self.changed = True
        while self.changed:
            self.changed = False
            for name, what, callee, state in edges:
                m = self.at_call(callee) if what == "call" else self.at_return(name)
                for o, have in state:
                    if have & m:
                        passes = o == ENTRY or what == "return" or name in self.free
                        self.add(name, o, have & m & (ALL if passes else ~SCRATCH))

    def add(self, name: str, origin: str, m: int) -> None:
        """What `name` reads comes from `origin`."""
        if origin == ENTRY:
            if m & ~self.enters[name]:
                self.enters[name] |= m
                self.enters_any |= m
                self.changed = True
        elif origin != INDIRECT and m & ~self.leaves.get(origin, ALL):
            self.leaves[origin] |= m
            if origin in self.hooks:
                self.leaves[self.hooks[origin]] |= m
            self.changed = True

    def kept_by(self, name: str) -> dict[str, int]:
        """What `name` can take for kept by each function it calls."""
        return {} if name in self.free else self.keeps

    def unproven(self, name: str) -> bool:
        """For rt_call to look after. Not the functions with conventions of their own, called by their likes, nor
        those the runtime replaces."""
        return self.keeps[name] != KEPT and name not in self.free and name not in self.hooks

    def at_call(self, callee: str) -> int:
        return self.enters_any if callee == INDIRECT else self.enters.get(callee, ALL)

    def at_return(self, name: str) -> int:
        return self.leaves[name]


def _module(name: str) -> str:
    return name.rsplit("_", 1)[0]


def _runs(items: list[tuple[int, int]]) -> list[tuple[int, int, int]]:
    """(register, place) pairs as runs of registers in a row at places in a row: (first register, its place, how many)."""
    out = []
    for r, k in items:
        if out and (r, k) == (out[-1][0] + out[-1][2], out[-1][1] + out[-1][2]):
            out[-1] = (*out[-1][:2], out[-1][2] + 1)
        else:
            out.append((r, k, 1))
    return out


class _Saves(_Walk):
    """Where a function's locals may differ from `cpu` (the state). A save then stores only those: the others
    are there already (loaded from it, or saved, and not written since); and of them, only what somebody
    may read (_Needs).

    The registers a function gives back (_Kept) go from `cpu` to its stack and back in blocks, not through the
    locals. The state says too (above LOST) which of them `cpu` may no longer have as they were at the start."""

    LOST = 32

    def __init__(self, name: str, funcs: dict[str, list[_Op] | None], regs: list[int], touched: dict[str, int], needs: _Needs):
        super().__init__(funcs[name])
        self.name = name
        self.regs = _mask(regs)
        self.touched = touched
        self.needs = needs
        self.keeps = needs.kept_by(name)
        self.before = {} if name in needs.free else _Kept(funcs, name, needs.keeps).run().before
        self.follows = dict(zip(self.ops, self.ops[1:]))
        self.done: set[_Op] = set()             # lines that went with the one before
        self.called = None                      # the function just called, for the reload that follows

    def both(self, a, b):
        return a | b

    def store(self, have: int, dirty: int, wanted: int = ALL) -> str:
        """The saves, of `have` (what this place saves) what may differ and is wanted."""
        m = have & dirty & wanted
        parts = ([f"cpu.r[{r}] = r{r}" for r in range(15) if m >> r & 1] +
                 [f"cpu.f{f} = f{f}" for f in "nzcv" if m & FLAG_BIT[f]])
        return f"({', '.join(parts)});" if parts else ""

    def load(self, have: int) -> str:
        return "(" + ", ".join([f"r{r} = cpu.r[{r}]" for r in range(15) if have >> r & 1] +
                               [LOADED_FLAGS, f"PROF_FN({self.name})"]) + ");"

    def step(self, op, state):
        if op in self.done:
            return "", None if state is None else state | op.writes
        dirty, lost = (state or 0) & ALL, (state or 0) >> self.LOST
        here = self.before.get(op)
        kept = _Kept.mask(here)
        dirty &= ~(kept & ~lost)      # as at the start, here and in `cpu`
        line = op.line
        pad = line[:len(line) - len(line.lstrip())]
        have = wanted = 0             # what is saved
        if op.kind == "call":
            have, wanted = self.regs & self.touched.get(op.callee, ALL) | FLAGS, self.needs.at_call(op.callee)
            line = pad + code if (code := self.store(have, dirty, wanted)) else ""
        elif op.kind == "back" or op.kind == "load" and self.called:
            callee = op.callee or self.called
            have, wanted = self.regs & self.touched.get(callee, ALL) & ~self.keeps.get(callee, 0) | FLAGS, 0
            line = pad + self.load(have)
            dirty &= ~have
            lost |= have & KEPT
        elif op.kind == "load":
            dirty = 0
        elif op.kind in ("return", "indirect", "leave", "opaque"):
            have = self.regs | FLAGS
            wanted = ALL
            if op.kind != "opaque" and self.name not in self.needs.odd:
                wanted = self.needs.at_return(self.name) if op.kind != "indirect" else 0
                if op.kind != "return":
                    wanted |= self.needs.at_call(op.callee or INDIRECT)
            line = line.replace("S();", self.store(have, dirty, wanted), 1)
            if not line.split("/*", 1)[0].strip():
                line = ""
        elif op.kind == "tick":
            m = TICK.search(line)
            have = (self.regs | FLAGS) & ~(kept & ~lost)
            back = self.put_back(have & dirty & KEPT & ~kept & ~lost, here)
            lost |= have & dirty & KEPT & ~kept & ~back[0]
            line = f"{line[:m.start()]}TICK({m[1]}, {m[2]}, {self.store(have, dirty)[:-1] or '(void)0'}, {back[1]});{line[m.end():]}"
            have = 0
        else:
            line, lost = self.block(op, self.on_stack(op, line, here), pad, here, kept, lost)
            dirty |= op.writes
        if op.kind in ("indirect", "opaque"):
            self.called = INDIRECT if op.kind == "indirect" and self.keeps else None
        m = have & dirty & wanted
        dirty &= ~m
        lost = lost & ~(m & kept) | m & KEPT & ~kept
        return line, (None if state is None else dirty | lost << self.LOST)

    def on_stack(self, op, line: str, here) -> str:
        """The accesses at a known distance from sp: a function's stack is in the main memory or the DTCM when it
        is called, and stays there. Looked at only where sp gets another value (SP_SET)."""
        if here is None:
            return line
        sp, _, _, a, lo = here
        if sp is not None or a is not None:
            def direct(m):
                if (a if (m[5] or "").startswith("a") else sp) is None:
                    return m[0]
                return f"{m[1]}{m[2]}_SP({m[5] or f'{m[3]} + {m[4]}'}"
            line = ON_STACK.sub(direct, line)
        if a is not None:
            line = line.replace(") & ~3u;", ");") if "u32 lo_ = " in line else line
        if lo is not None:
            line = line.replace("block_r(", "block_sp(").replace("block_w(", "block_sp(")
        if op.writes >> SP & 1 and "r13 = r13 " not in line and not SET_SP.search(line):
            line += " SP_SET(r13);" if "/*" not in line else "\n    SP_SET(r13);"
        return line

    def put_back(self, m: int, here) -> tuple[int, str]:
        """What `cpu` had of `m` at the start, put back in it after a save: from the stack. (which, code)"""
        sp, _, slots, *_ = here or (None, 0, frozenset())
        if sp is None:
            return 0, "(void)0"
        found = sorted((r, (place - sp) // 4) for place, r in slots if m >> r & 1)
        code = [f"mem_read_words(r13 + {hex32(4 * k)}, &cpu.r[{r}], {n})" for r, k, n in _runs(found)]
        if m >> SP & 1:
            code.append(f"cpu.r[13] = r13 + {hex32(-sp)}")
        return _mask({r for r, _ in found}) | m & 1 << SP, f"({', '.join(code) or '(void)0'})"

    def block(self, op, line: str, pad: str, here, kept: int, lost: int) -> tuple[str, int]:
        """A push or a pop, of registers as they were at the start: straight from `cpu` or to it."""
        text = op.line.split("/*", 1)[0].strip()
        same = kept & ~lost & SAVED
        if text.startswith("const u32 v_["):
            return REG.sub(lambda m: f"cpu.r[{m[1]}]" if same >> int(m[1]) & 1 else m[0], line), lost
        shape = PUT if PUT.match(text) else GET if GET.match(text) else None
        if shape is None or here is None:
            return line, lost
        rows = []                     # the statements in a row like this one: (register, place in the block, statement)
        while op is not None and (m := shape.match(op.line.split("/*", 1)[0].strip())):
            rows.append((int(m[2]), int(m[1]), op) if shape is PUT else (int(m[1]), int(m[2]), op))
            op = self.follows.get(op)
        self.done.update(row[2] for row in rows[1:])
        out = []
        if shape is PUT:
            runs = [run for run in _runs([(r, k) for r, k, _ in rows if same >> r & 1]) if run[2] >= 3]
            out += [f"{pad}copy_words(p_ + {k}, &cpu.r[{r}], {n});" for r, k, n in runs]
            whole = {r + i for r, _, n in runs for i in range(n)}
            out += [row[2].line for row in rows if row[0] not in whole]
        else:
            _, _, slots, _, lo = here
            back = [(r, k) for r, k, _ in rows if lost >> r & 1 and lo is not None and (lo + 4 * k, r) in slots]
            out += [f"{pad}copy_words(&cpu.r[{r}], q_ + {k}, {n});" for r, k, n in _runs(back)]
            lost &= ~_mask({r for r, _ in back})
            out += [row[2].line for row in rows]
        return "\n".join(out), lost


def _odd(lines: list[str]) -> bool:
    """A function that jumps to another one after using lr as a plain register, or sets it for a call."""
    text = "\n".join(lines[_body(lines):])
    if "rt_lr_call(" in text:
        return True
    return "rt_tail" in text and any(not re.match(r"0x[0-9A-F]+u;|q_\[\d+\];|RD32A?\(", v)
                                     for v in re.findall(r"(?<![\w.>])r14 = ([^\n]*)", text))


def _body(lines: list[str]) -> int:
    return next(k for k, line in enumerate(lines) if line == "    L();") + 1


class _Resolver:
    """Replaces the call markers and the saves of the functions by the saves and reloads they need."""

    def __init__(self, funcs: dict[str, tuple[list[str], list[int] | None]], hooks: dict[str, str]):
        self.funcs = funcs
        regs = _call_registers(funcs)
        self.touched = {name: ALL if t is None else _mask(t) for name, t in regs.items()}
        self.any_register = sum(1 for t in regs.values() if t is None)
        self.ops = {name: None if r is None else [_Op(lines, n) for n in range(_body(lines), len(lines))]
                    for name, (lines, r) in funcs.items()}
        odd = {name for name, ops in self.ops.items() if ops is not None and _odd(funcs[name][0])}
        self.needs = _Needs(self.ops, odd, self.touched, hooks)

    def resolve(self, name: str) -> list[str]:
        lines, regs = self.funcs[name]
        if regs is None:
            return [_signed(line) for line in lines]
        lines = lines[:_body(lines)] + _Saves(name, self.ops, regs, self.touched, self.needs).run(0)
        return [_signed(line) for line in lines]


LOADED_FLAGS = "fn = cpu.fn, fz = cpu.fz, fc = cpu.fc, fv = cpu.fv"


def _signed(line: str) -> str:
    """The signed conditions (N and V equal or not) by one more local, lt: a comparison sets it by comparing (recomp.h),
    which the C compiler turns into the processor's own condition; it does not find it back from N and V. Done last,
    the rest of this file only knows the DS's flags."""
    line = line.replace(LOADED_FLAGS, LOADED_FLAGS + ", lt = fn ^ fv").replace("u32 fn, fz, fc, fv;", "u32 fn, fz, fc, fv, lt;")
    line = line.replace("fn == fv", "!lt").replace("fn != fv", "lt")
    return MUL_FLAGS.sub(r"\1 lt = fn ^ fv;", line)


MUL_FLAGS = re.compile(r"(\bfn = r\d+ >> 31; fz = r\d+ == 0;)")


def original_name(hook: str) -> str:
    """The name of a hooked function's own code, for the runtime to call: O_<hook without hook_>."""
    return "O_" + hook.removeprefix("hook_")


def _hooks(config: dict) -> dict[tuple[str, int], str]:
    hooks = {}
    for key, fn in config.get("hooks", {}).items():
        module, _, addr = key.partition(":")
        hooks[(module, int(addr, 16))] = fn
    return hooks


def _c_string(text: str) -> str:
    """A C string literal: UTF-8, with every byte outside printable ASCII escaped."""
    out = []
    for b in text.encode("utf-8"):
        out.append(f"\\{b:03o}" if b < 0x20 or b >= 0x7F or b in (0x22, 0x5C) else chr(b))
    return '"' + "".join(out) + '"'


def _version_c(config: dict) -> list[str]:
    game = config["game"]
    lines = ["/* Généré par dqix3ds.py recomp : ne pas modifier. */", '#include "dispatch.h"', "",
             "const GameVersion g_version = {",
             f"    .code = {_c_string(game['game_code'])},",
             f"    .name = {_c_string(game['name'])},",
             f"    .sd_folder = {_c_string(game['sd_folder'])},"]
    lines += [f"    .{name} = {hex32(value)}," for name, value in sorted(config.get("addresses", {}).items())]
    return lines + ["};"]


def _fingerprints(prog: Program, interpreted: set[str]) -> dict[str, list[tuple[int, int]]]:
    """For each overlay, a few words at the start of its region that tell it apart from every
    other overlay loaded at the same address. Overlays start with code, which never changes."""
    by_base: dict[int, list[str]] = defaultdict(list)
    for name, mod in prog.modules.items():
        if mod.overlay_id is not None:
            by_base[mod.base].append(name)
    result = {}
    for base, names in by_base.items():
        for name in names:
            mem = prog.modules[name].mem
            others = [prog.modules[o].mem for o in names if o != name]
            words: list[tuple[int, int]] = []
            pos = base
            while mem.contains(pos, 4) and len(words) < 16:
                w = mem.u32(pos)
                words.append((pos, w))
                pos += 4
                if all(any(not m.contains(a, 4) or m.u32(a) != v for a, v in words) for m in others):
                    break
            else:
                if any(all(m.contains(a, 4) and m.u32(a) == v for a, v in words) for m in others):
                    print(f"Attention : impossible de distinguer {name} des autres overlays en {base:08X}")
            # Keep only the words that differ from at least one other overlay.
            useful = [(a, v) for a, v in words if any(not m.contains(a, 4) or m.u32(a) != v for m in others)]
            result[name] = useful or words[:1]
    return result


def generate(an: Analysis, config: dict, out_dir: Path) -> dict:
    prog = an.prog
    hooks = _hooks(config)
    out_dir.mkdir(parents=True, exist_ok=True)
    written: set[str] = set()

    def write(name: str, lines: list[str]) -> None:
        # Unchanged files keep their date, so the C compiler only redoes what changed.
        text = "\n".join(lines) + "\n"
        path = out_dir / name
        written.add(name)
        if not path.exists() or path.read_text(encoding="utf-8") != text:
            path.write_text(text, encoding="utf-8", newline="\n")

    infos = sorted(an.infos, key=lambda fi: (fi.fn.module, fi.fn.addr))
    known = {(fi.fn.module, fi.fn.addr) for fi in infos}
    for key in hooks:
        if key not in known:
            raise GenError(f"fonction remplacée introuvable : {key[0]}:{key[1]:08X}")

    # Prototypes
    proto = ["/* Généré par dqix3ds.py recomp : ne pas modifier. */", "#pragma once", ""]
    for fi in infos:
        proto.append(f"void {cname(fi.fn)}(void);")
        if (fi.fn.module, fi.fn.addr) in hooks:
            proto.append(f"void {original_name(hooks[(fi.fn.module, fi.fn.addr)])}(void);")
    proto += sorted({f"void {h}(void);" for h in hooks.values()})
    write("funcs.h", proto)

    stats = defaultdict(int)
    files: list[str] = []
    batch: list[str] = []
    batch_insns = 0
    batch_module = None
    file_no: dict[str, int] = defaultdict(int)

    def flush() -> None:
        nonlocal batch, batch_insns
        if not batch:
            return
        fname = f"{batch_module}_{file_no[batch_module]:02d}.c"
        file_no[batch_module] += 1
        text = ["/* Généré par dqix3ds.py recomp : ne pas modifier. */", '#include "recomp.h"',
                '#include "funcs.h"', ""] + batch
        write(fname, text)
        files.append(fname)
        batch = []
        batch_insns = 0

    # Every function first, then the registers each call needs (_call_registers).
    generated: dict[str, tuple[list[str], list[int] | None]] = {}
    order = []
    for fi in infos:
        hook = hooks.get((fi.fn.module, fi.fn.addr))
        gen = FunctionGen(prog, an, fi)
        if hook:
            orig = original_name(hook)
            generated[orig] = (gen.generate(orig), gen.regs)
            generated[cname(fi.fn)] = ([f"/* {fi.fn.name} : remplacée par le runtime */",
                                        f"void {cname(fi.fn)}(void) {{ {hook}(); }}", ""], None)
            order.append((fi, [orig, cname(fi.fn)]))
            stats["hooks"] += 1
        else:
            generated[cname(fi.fn)] = (gen.generate(cname(fi.fn)), gen.regs)
            order.append((fi, [cname(fi.fn)]))
        stats["unimplemented"] += gen.unimplemented
    resolver = _Resolver(generated, {f"F_{m}_{a:08X}": original_name(hook) for (m, a), hook in hooks.items()})
    stats["functions_touching_any_register"] = resolver.any_register

    for fi, names in order:
        if fi.fn.module != batch_module or batch_insns >= INSNS_PER_FILE:
            flush()
            batch_module = fi.fn.module
        for name in names:
            batch += resolver.resolve(name)
        batch_insns += len(fi.insns)
        stats["functions"] += 1
        stats["instructions"] += len(fi.insns)
    flush()

    # Address tables
    fps = _fingerprints(prog, an.interpreted)
    table = ["/* Généré par dqix3ds.py recomp : ne pas modifier. */", '#include "recomp.h"', '#include "funcs.h"',
             '#include "dispatch.h"', ""]
    by_module: dict[str, list[FunctionInfo]] = defaultdict(list)
    for fi in infos:
        by_module[fi.fn.module].append(fi)
    mod_entries = []
    for name, mod in sorted(prog.modules.items(), key=lambda kv: (kv[1].base, kv[0])):
        fis = by_module.get(name, [])
        if fis:
            table.append(f"static const GuestFunc funcs_{name}[] = {{")
            for fi in fis:
                table.append(f"    {{{hex32(fi.fn.addr)}, {cname(fi.fn)}, {int(fi.fn.thumb)}, "
                             f"{int(resolver.needs.unproven(cname(fi.fn)))}, \"{fi.fn.name}\"}},")
            table.append("};")
        fp = fps.get(name, [])
        if fp:
            table.append(f"static const FingerprintWord fp_{name}[] = {{"
                         + ", ".join(f"{{{hex32(a)}, {hex32(v)}}}" for a, v in fp) + "};")
        size = len(mod.mem.data)
        interp = int(name in an.interpreted)
        mod_entries.append(
            f"    {{\"{name}\", {mod.overlay_id if mod.overlay_id is not None else -1}, {hex32(mod.base)}, "
            f"{hex32(mod.base + size)}, {f'funcs_{name}' if fis else 'NULL'}, {len(fis)}, "
            f"{f'fp_{name}' if fp else 'NULL'}, {len(fp)}, {interp}}},")
    table.append("const GuestModule g_modules[] = {")
    table += mod_entries
    table.append("};")
    table.append(f"const int g_module_count = {len(mod_entries)};")
    write("table.c", table)
    files.append("table.c")
    write("version.c", _version_c(config))
    files.append("version.c")

    # Source list for the build
    write("sources.txt", files)
    for old in out_dir.glob("*.c"):
        if old.name not in written:
            old.unlink()
    (out_dir / "stats.json").write_text(json.dumps(stats, indent=1), encoding="utf-8")
    stats["files"] = len(files)
    return dict(stats)
