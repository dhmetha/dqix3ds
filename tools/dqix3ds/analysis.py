"""Control-flow analysis: which bytes of each function are instructions and which are data
(literal pools, jump tables), where it calls, its jump tables, and the indirect jumps left
for the runtime to resolve.

It starts from the dqix-decomp function list and completes it:
- functions that list misses are added when code calls them;
- a function is split where another function jumps into its middle (shared tails in the
  compiler's runtime library), since a C function can only be entered at its start;
- function ends are soft: code may run past the listed size, up to the next function;
- hand-written code that calls by setting lr itself (`add lr, pc, #k` then a jump: the
  Mobiclip video decoder) has these jumps taken as calls, returning after them, and the places
  they reach through tables become entries of their own ("inner" functions, which overlap the
  code around them instead of splitting it).

This is what the recompiler needs to turn each function into C.
"""

from __future__ import annotations

import bisect
from collections import Counter, defaultdict
from dataclasses import dataclass, field

from .arm import LR, LSL, PC, Flow, Insn
from .functions import Function
from .modules import Module

_TEST_OPS = ("cmp", "cmn", "tst", "teq")


@dataclass
class JumpTable:
    addr: int            # the instruction that jumps through the table
    kind: str            # ldr_pc (table of addresses), add_pc (table of branches), computed (into code)
    table_addr: int
    targets: list[int]


@dataclass
class FunctionInfo:
    fn: Function
    insns: dict[int, Insn] = field(default_factory=dict)
    labels: set[int] = field(default_factory=set)          # branch targets inside the function
    calls: list[tuple[int, int, bool]] = field(default_factory=list)       # (site, target, thumb)
    tail_calls: list[tuple[int, int, bool]] = field(default_factory=list)  # jumps to other functions
    jump_tables: list[JumpTable] = field(default_factory=list)
    local_jumps: dict[int, int] = field(default_factory=dict)  # indirect jumps resolved inside the function
    # Indirect jumps and calls whose target is a constant (ldr pc, =f / ldr r12, =f ; bx r12):
    # site -> (target, thumb).
    resolved: dict[int, tuple[int, bool]] = field(default_factory=dict)
    data_words: set[int] = field(default_factory=set)      # literal pool and table words
    dynamic: list[Insn] = field(default_factory=list)      # indirect jumps/calls left to the runtime
    lr_calls: dict[int, int] = field(default_factory=dict)  # jump site -> where it returns (lr set before)
    inner: set[tuple[int, bool]] = field(default_factory=set)  # entries for inner functions (target, thumb)
    errors: list[str] = field(default_factory=list)
    end: int = 0                                           # end of the last instruction reached

    @property
    def code_bytes(self) -> int:
        return sum(i.size for i in self.insns.values())


class Program:
    """All modules and their functions, with lookups across modules (overlays share addresses)."""

    def __init__(self, modules: dict[str, Module], functions: list[Function]):
        self.modules = modules
        self.functions = sorted(functions, key=lambda f: (f.module, f.addr))
        self.by_module: dict[str, dict[int, Function]] = defaultdict(dict)
        self.regular: dict[str, dict[int, Function]] = defaultdict(dict)   # without the inner ones
        for f in self.functions:
            self.by_module[f.module][f.addr] = f
            if not f.inner:
                self.regular[f.module][f.addr] = f
        self._starts = {m: sorted(fs) for m, fs in self.regular.items()}

    def modules_at(self, addr: int) -> list[str]:
        return [name for name, mod in self.modules.items() if mod.mem.contains(addr)]

    def containing(self, module: str, addr: int) -> Function | None:
        starts = self._starts.get(module, [])
        k = bisect.bisect_right(starts, addr) - 1
        if k >= 0:
            f = self.regular[module][starts[k]]
            if addr < f.end:
                return f
        return None

    def next_start(self, module: str, addr: int) -> int:
        """Start of the first function after `addr` in `module`, or the module's end."""
        starts = self._starts.get(module, [])
        k = bisect.bisect_right(starts, addr)
        return starts[k] if k < len(starts) else self.modules[module].mem.end

    def target_module(self, from_module: str, target: int) -> tuple[str | None, list[str]]:
        """Which module a call or jump from `from_module` to `target` lands in.

        Returns (module, candidates). Module is None when several overlays sharing that
        address could hold the target: the runtime then picks the one that is loaded."""
        if self.modules[from_module].mem.contains(target):
            return from_module, [from_module]
        cands = [m for m in self.modules_at(target) if m != from_module]
        if len(cands) <= 1:
            return (cands[0] if cands else None), cands
        with_entry = [m for m in cands if target in self.by_module.get(m, {})]
        if len(with_entry) == 1:
            return with_entry[0], cands
        if with_entry:
            return None, with_entry
        unlisted = [m for m in cands if self.containing(m, target) is None]
        if len(unlisted) == 1:
            return unlisted[0], cands
        return None, cands


def _writes_reg(i: Insn, reg: int) -> bool:
    if i.flow in (Flow.CALL, Flow.ICALL):
        return reg in (0, 1, 2, 3, 12, 14)
    if i.op in _TEST_OPS:
        return False
    if i.op == "ldm":
        return bool(i.regs & (1 << reg)) or (i.writeback and i.rn == reg)
    if i.op in ("umull", "umlal", "smull", "smlal"):
        return reg in (i.rd, i.rn)
    if i.op == "smlalxy":
        return reg in (i.rd, i.ra)
    if i.op in ("str", "stm"):
        return i.writeback and i.rn == reg
    return i.rd == reg or (i.writeback and i.rn == reg)


def _reg_constant(fi: FunctionInfo, mem, at: Insn, reg: int) -> int | None:
    """Value of `reg` just before `at`, if a literal-pool load sets it in the same straight-line run."""
    step = 2 if at.thumb else 4
    pos = at.addr
    for _ in range(16):
        if pos in fi.labels:
            return None
        pos -= step
        prev = fi.insns.get(pos)
        if prev is None:
            return None
        if _writes_reg(prev, reg):
            if prev.op == "ldr" and not prev.mem and prev.lit_addr is not None and not prev.conditional \
                    and mem.contains(prev.lit_addr, 4):
                return mem.u32(prev.lit_addr)
            return None
    return None


# Condition codes (arm.COND_NAMES order)
_HI, _LS, _GE, _LT, _GT, _LE = 8, 9, 10, 11, 12, 13
_CC = 3


def _pc_constant(p: Insn) -> int | None:
    """Value of `add/sub rd, pc, #imm` (ARM)."""
    if p.thumb or p.op not in ("add", "sub") or p.rn != PC or p.imm is None or p.rm >= 0 or p.setflags:
        return None
    return (p.pc_value + p.imm if p.op == "add" else p.pc_value - p.imm) & 0xFFFFFFFF


def _straight_back(mem, fn: Function, at: Insn, count: int = 16):
    """The instructions before `at` in the same straight-line run, nearest first (ARM)."""
    a = at.addr
    for _ in range(count):
        a -= 4
        if a < fn.addr or not mem.contains(a, 4):
            return
        p = mem.decode(a, False)
        if p.flow == Flow.UNDEF or (p.flow in (Flow.BRANCH, Flow.IBRANCH, Flow.RETURN) and not p.conditional):
            return
        yield p


def _lr_return(mem, fn: Function, i: Insn) -> int | None:
    """Where a jump returns when the code set lr just before (`add lr, pc, #k`): it is a call.
    Hand-written code does this (the Mobiclip decoder), compilers do not. The return may be
    past the function (then an entry of its own)."""
    if i.thumb or i.flow not in (Flow.BRANCH, Flow.IBRANCH):
        return None
    for p in _straight_back(mem, fn, i, 8):
        if _writes_reg(p, LR):
            ret = _pc_constant(p) if p.rd == LR and not p.conditional else None
            if ret is not None and ret > i.addr and ret % 4 == 0 and mem.contains(ret, 4):
                return ret
            return None
    return None


def _def_of(mem, fn: Function, at: Insn, reg: int) -> list[Insn]:
    """The instructions that may have set `reg` last before `at`: the nearest one, and more
    while those are conditional (addcs r4, pc, #a ; addcc r4, pc, #b)."""
    out = []
    for p in _straight_back(mem, fn, at):
        if _writes_reg(p, reg):
            out.append(p)
            if not p.conditional or (len(out) >= 2 and out[-2].cond == (p.cond ^ 1)):
                break
    return out


def _table_targets(mem, base: int) -> list[int]:
    """Entries of a table of offsets from its own start (hand-written dispatch), either way."""
    out = []
    zeros = 0
    for k in range(64):
        a = base + 4 * k
        if not mem.contains(a, 4):
            break
        v = mem.u32(a)
        if v == 0:   # unused index
            zeros += 1
            if zeros > 4:
                break
            continue
        zeros = 0
        v = v - (1 << 32) if v & 0x80000000 else v
        t = (base + v) & 0xFFFFFFFF
        if v & 3 or not -0x20000 < v < 0x20000 or not mem.contains(t, 4):
            break
        out.append(t)
    return out


def _reg_values(mem, fn: Function, at: Insn, reg: int, depth: int = 0) -> list[int] | None:
    """Values `reg` can hold at `at` when the code computes it from pc: `add r4, pc, #a`, then
    maybe `add r4, r4, #b`, or one of two conditional ones. None: not known."""
    defs = _def_of(mem, fn, at, reg)
    if not defs:
        return None
    vals: list[int] = []
    for p in defs:
        c = _pc_constant(p)
        if c is not None:
            vals.append(c)
        elif p.op in ("add", "sub") and p.imm is not None and p.rm < 0 and 0 <= p.rn < PC \
                and not p.setflags and depth < 4:
            sub = _reg_values(mem, fn, p, p.rn, depth + 1)
            if sub is None:
                return None
            vals += [(v + p.imm if p.op == "add" else v - p.imm) & 0xFFFFFFFF for v in sub]
        else:
            return None
    return vals


def _computed_targets(mem, fn: Function, i: Insn) -> list[int]:
    """Where a computed jump of hand-written code can go, as far as the code before it tells:
    a register set from pc (`addcs r4, pc, #x ; bx r4`), or a table of offsets
    (`add r5, pc, #x ; ldr r6, [r5, r12, lsl #2] ; add pc, r6, r5`). Only used to give those
    places functions of their own: a target missed is interpreted, one too many unused."""
    if i.thumb or i.shift_reg >= 0 or i.shift_imm != 0 or i.shift != LSL:
        return []
    if i.op in ("bx", "mov") and i.rm >= 0 and i.imm is None:
        at, regs = i, [i.rm]
    elif i.op == "add" and i.rn >= 0 and i.rm >= 0:
        at, regs = i, [i.rn, i.rm]
    else:
        return []
    if len(regs) == 1:
        consts = _reg_values(mem, fn, at, regs[0])
        if consts:
            return consts
        defs = _def_of(mem, fn, at, regs[0])
        if len(defs) != 1 or defs[0].op != "add" or defs[0].shift_imm or defs[0].shift_reg >= 0 \
                or defs[0].rn < 0 or defs[0].rm < 0:
            return []
        at, regs = defs[0], [defs[0].rn, defs[0].rm]
    for load_reg, base_reg in ((regs[0], regs[1]), (regs[1], regs[0])):
        d = _def_of(mem, fn, at, load_reg)
        if len(d) != 1:
            continue
        ld = d[0]
        if ld.conditional or ld.op != "ldr" or ld.mem or not ld.pre or not ld.up or ld.writeback \
                or ld.rn != base_reg or ld.rm < 0 or ld.shift != LSL or ld.shift_imm not in (0, 2) \
                or ld.shift_reg >= 0:
            continue
        b = _def_of(mem, fn, ld, base_reg)
        base = _pc_constant(b[0]) if len(b) == 1 and not b[0].conditional else None
        # the base must still hold that value at the jump
        if base is not None and not any(_writes_reg(p, base_reg) for p in _straight_back(mem, fn, at, (at.addr - ld.addr) // 4 - 1)):
            return _table_targets(mem, base)
    return []


def _find_bound(fi: FunctionInfo, addr: int, reg: int) -> int | None:
    """Look back a few instructions for `cmp reg, #n` setting the upper bound of a jump table;
    return the last index. The compare guards either the jump itself (`addls pc, ...`) or a branch
    away for out-of-range values (`cmp r0, #n ; bgt default`). Other compares (a lower bound:
    `cmp r0, #0 ; addge pc, ...`) are skipped."""
    for back in range(1, 12):
        prev = fi.insns.get(addr - back * 4)
        if prev is None:
            continue
        if prev.op == "cmp" and prev.rn == reg and prev.imm is not None:
            # the first conditional instruction after the compare tells what it checks
            user = None
            for a in range(prev.addr + 4, addr + 4, 4):
                cand = fi.insns.get(a)
                if cand is not None and cand.cond != 14:
                    user = cand
                    break
            if user is not None and user.addr == addr:
                if user.cond in (_LS, _LE):
                    return prev.imm
                if user.cond in (_CC, _LT):
                    return prev.imm - 1
            elif user is not None and user.op == "b":
                if user.cond in (_HI, _GT):
                    return prev.imm
                if user.cond in (2, _GE):  # cs/hs
                    return prev.imm - 1
            continue
        if _writes_reg(prev, reg):
            return None
    return None


def _jump_table(fi: FunctionInfo, mem, i: Insn, limit: int) -> JumpTable | None:
    if i.thumb or i.rn != PC or i.rm < 0 or i.shift != LSL or i.shift_imm != 2 or i.shift_reg >= 0:
        return None
    table = i.addr + 8
    if i.op == "ldr" and i.pre and i.up and not i.mem:
        # ldrls pc, [pc, rX, lsl #2] ; b default ; .word case0, case1, ...
        n = _find_bound(fi, i.addr, i.rm)
        if n is None:
            n = -1
            while mem.contains(table + 4 * (n + 1), 4) and fi.fn.addr <= mem.u32(table + 4 * (n + 1)) < limit:
                n += 1
        if n < 0:
            return None
        return JumpTable(i.addr, "ldr_pc", table, [mem.u32(table + 4 * k) for k in range(n + 1)])
    if i.op == "add" and not i.setflags:
        # addls pc, pc, rX, lsl #2 ; b default ; b case0 ; b case1 ...
        n = _find_bound(fi, i.addr, i.rm)
        if n is None:
            n = -1
            while table + 4 * (n + 1) < limit:
                nxt = mem.decode(table + 4 * (n + 1), False)
                if nxt.op != "b" or nxt.conditional:
                    break
                n += 1
        if n >= 0:
            return JumpTable(i.addr, "add_pc", table, [table + 4 * k for k in range(n + 1)])
        # Computed jump into the code that follows (unrolled loops in the division routines).
        return JumpTable(i.addr, "computed", table, list(range(table, limit, 4)))
    return None


def analyze_function(prog: Program, fn: Function) -> FunctionInfo:
    fi = FunctionInfo(fn)
    mem = prog.modules[fn.module].mem
    step = 2 if fn.thumb else 4
    limit = max(fn.end, prog.next_start(fn.module, fn.addr))  # soft end: up to the next function
    starts = prog.regular[fn.module]
    work = [fn.addr]
    seen: set[int] = set()
    pending_indirect: list[Insn] = []

    def jump(site: int, target: int, thumb: bool) -> None:
        if fn.addr <= target < limit and target not in starts or target == fn.addr:
            if target != fn.addr or target in fi.insns:
                fi.labels.add(target)
            work.append(target)
        else:
            fi.tail_calls.append((site, target, thumb))

    while True:
        while work:
            addr = work.pop()
            if addr in seen:
                continue
            if addr != fn.addr and addr in starts:
                fi.tail_calls.append((addr - step, addr, fn.thumb))  # falls into the next function
                continue
            if not (fn.addr <= addr < limit) or not mem.contains(addr, step):
                fi.errors.append(f"le flot sort de la fonction en {addr:08X}")
                continue
            seen.add(addr)
            i = mem.decode(addr, fn.thumb)
            fi.insns[addr] = i
            if i.size == 4 and fn.thumb:
                seen.add(addr + 2)
            if i.lit_addr is not None and fn.addr <= i.lit_addr < limit:
                fi.data_words.add(i.lit_addr & ~3)
                if i.mem == "d":
                    fi.data_words.add((i.lit_addr & ~3) + 4)
            nxt = addr + i.size

            if i.flow == Flow.UNDEF:
                fi.errors.append(f"instruction invalide atteinte en {addr:08X} ({i.raw:08X})")
                continue
            ret = _lr_return(mem, fn, i) if not fn.thumb else None
            if ret is not None:   # a call: the target gets a function, the code goes on after it
                fi.lr_calls[addr] = ret
                if fn.addr < ret < limit and ret not in starts:
                    fi.labels.add(ret)
                    work.append(ret)
                elif ret not in starts:
                    fi.inner.add((ret, False))
                if i.flow == Flow.BRANCH:
                    fi.inner.add((i.target, i.target_thumb))
                else:
                    fi.inner.update((t, False) for t in _computed_targets(mem, fn, i))
            elif i.flow == Flow.BRANCH:
                jump(addr, i.target, i.target_thumb)
            elif i.flow == Flow.CALL:
                fi.calls.append((addr, i.target, i.target_thumb))
            elif i.flow == Flow.IBRANCH:
                jt = _jump_table(fi, mem, i, limit)
                if jt:
                    fi.jump_tables.append(jt)
                    if jt.kind == "ldr_pc":
                        fi.data_words.update(jt.table_addr + 4 * k for k in range(len(jt.targets)))
                    for t in jt.targets:
                        jump(addr, t, False)
                elif i.lit_addr is not None and mem.contains(i.lit_addr, 4):
                    t = mem.u32(i.lit_addr)  # ldr pc, =target
                    fi.tail_calls.append((addr, t & ~1, bool(t & 1)))
                    fi.resolved[addr] = (t & ~1, bool(t & 1))
                else:
                    if not fn.thumb:
                        fi.inner.update((t, False) for t in _computed_targets(mem, fn, i))
                    pending_indirect.append(i)
            elif i.flow == Flow.ICALL:
                pending_indirect.append(i)
            if i.flow in (Flow.SEQ, Flow.CALL, Flow.ICALL, Flow.SWI) or i.conditional:
                work.append(nxt)

        # Indirect jumps through a register loaded with a constant just before: `ldr r12, =f ; bx r12`.
        progress = False
        for i in pending_indirect:
            value = _reg_constant(fi, mem, i, i.rm) if i.op in ("bx", "blx", "mov") and i.rm >= 0 else None
            if value is None:
                fi.dynamic.append(i)
            elif i.flow == Flow.ICALL:
                fi.calls.append((i.addr, value & ~1, bool(value & 1)))
                fi.resolved[i.addr] = (value & ~1, bool(value & 1))
            else:
                target, thumb = value & ~1, bool(value & 1)
                if thumb == fn.thumb and fn.addr <= target < limit and target not in starts:
                    fi.local_jumps[i.addr] = target
                    fi.labels.add(target)
                    work.append(target)
                    progress = True
                else:
                    fi.tail_calls.append((i.addr, target, thumb))
                    fi.resolved[i.addr] = (target, thumb)
        pending_indirect = []
        if not progress:
            break

    fi.end = max((i.end for i in fi.insns.values()), default=fn.addr)
    return fi


def _rebuild(prog: Program, new_entries: dict[str, dict[int, bool]],
             inner: dict[str, dict[int, bool]] | None = None) -> list[Function]:
    """Add function starts: split functions that contain them, create the others. `inner`
    entries split nothing: they overlap the function around them, up to the next start."""
    inner_all = [(f.module, f.addr, f.thumb, f.name) for f in prog.functions if f.inner]
    for module, adds in (inner or {}).items():
        prefix = "func_" if module == "main" else f"func_{module}_"
        inner_all += [(module, addr, thumb, f"{prefix}{addr:08x}") for addr, thumb in adds.items()]
    result = []
    for module in set(prog.regular) | set(new_entries):
        old = sorted(prog.regular.get(module, {}).values(), key=lambda f: f.addr)
        adds = new_entries.get(module, {})
        starts = sorted(set(f.addr for f in old) | set(adds))
        mod_end = prog.modules[module].mem.end
        planned: dict[int, tuple[bool, int, str]] = {}
        for f in old:
            planned[f.addr] = (f.thumb, f.end, f.name)
        for addr, thumb in adds.items():
            container = prog.containing(module, addr)
            end = container.end if container else prog.next_start(module, addr)
            prefix = "func_" if module == "main" else f"func_{module}_"
            planned[addr] = (thumb, end, f"{prefix}{addr:08x}")
        for k, addr in enumerate(starts):
            thumb, end, name = planned[addr]
            nxt = starts[k + 1] if k + 1 < len(starts) else mod_end
            result.append(Function(module, addr, thumb, max(0, min(end, nxt) - addr), name))
    regular = Program(prog.modules, result)
    for module, addr, thumb, name in inner_all:
        if addr not in regular.regular.get(module, {}):
            size = max(4, regular.next_start(module, addr) - addr)
            result.append(Function(module, addr, thumb, size, name, inner=True))
    return result


@dataclass
class Analysis:
    prog: Program
    infos: list[FunctionInfo]
    added: list[Function]       # functions the analysis added to the dqix-decomp list
    interpreted: set[str]


def analyze(modules: dict[str, Module], seed: list[Function], interpreted: set[str],
            max_rounds: int = 30, extra: dict[str, dict[int, bool]] | None = None) -> Analysis:
    """`extra`: function starts that only indirect calls reach and that the seed list misses
    (module -> address -> thumb), found when the runtime had to interpret them."""
    funcs = [f for f in seed if f.module in modules]
    seed_keys = {(f.module, f.addr) for f in funcs}
    if extra:
        prog = Program(modules, funcs)
        adds = {m: {a: t for a, t in entries.items() if a not in prog.by_module.get(m, {})}
                for m, entries in extra.items() if m in modules}
        if any(adds.values()):
            funcs = _rebuild(prog, adds)
    for round_no in range(max_rounds + 1):
        prog = Program(modules, funcs)
        infos = [analyze_function(prog, f) for f in prog.functions if f.module not in interpreted]
        new_entries: dict[str, dict[int, bool]] = defaultdict(dict)
        new_inner: dict[str, dict[int, bool]] = defaultdict(dict)
        for fi in infos:
            for target, thumb in fi.inner:
                module = fi.fn.module
                if target not in prog.by_module.get(module, {}) and prog.modules[module].mem.contains(target, 4):
                    new_inner[module][target] = thumb
            for site, target, thumb in fi.calls + fi.tail_calls:
                module, _ = prog.target_module(fi.fn.module, target)
                if module is None or module in interpreted or target in prog.by_module.get(module, {}):
                    continue
                container = prog.containing(module, target)
                if container and container.thumb != thumb:
                    continue  # reported as an error below
                new_entries[module][target] = thumb
        if (not new_entries and not new_inner) or round_no == max_rounds:
            break
        funcs = _rebuild(prog, new_entries, new_inner)
    added = [f for f in prog.functions if (f.module, f.addr) not in seed_keys]
    return Analysis(prog, infos, added, interpreted)


@dataclass
class Report:
    stats: Counter
    dynamic: list[tuple[Function, Insn]]
    unknown_targets: list[tuple[Function, int, int]]
    shared_slot_calls: int
    errors: list[tuple[Function, str]]
    swi: Counter
    cp15: Counter
    ops: Counter


def report(an: Analysis) -> Report:
    prog = an.prog
    stats: Counter = Counter()
    swi: Counter = Counter()
    cp15: Counter = Counter()
    ops: Counter = Counter()
    dynamic, unknown, errors = [], [], []
    shared = 0
    for fi in an.infos:
        fn = fi.fn
        stats["functions"] += 1
        stats["instructions"] += len(fi.insns)
        stats["code_bytes"] += fi.code_bytes
        stats["function_bytes"] += fn.size
        stats["data_bytes"] += 4 * len(fi.data_words)
        stats["jump_tables"] += len(fi.jump_tables)
        stats["calls"] += len(fi.calls)
        stats["tail_calls"] += len(fi.tail_calls)
        for i in fi.insns.values():
            ops[i.op + (i.mem if i.op in ("ldr", "str") else "")] += 1
            if i.op == "swi":
                swi[(i.imm >> 16) if not i.thumb else i.imm] += 1
            if i.op in ("mrc", "mcr") and i.cp == 15:
                cp15[f"{i.op} c{i.crn}, c{i.crm}, {i.cp_opc2}"] += 1
        dynamic += [(fn, i) for i in fi.dynamic]
        errors += [(fn, e) for e in fi.errors]
        for site, target, thumb in fi.calls + fi.tail_calls:
            module, cands = prog.target_module(fn.module, target)
            if module is None:
                if cands and all(target in prog.by_module.get(m, {}) for m in cands):
                    shared += 1
                else:
                    unknown.append((fn, site, target))
                continue
            if module in an.interpreted:
                stats["calls_to_interpreted"] += 1
                continue
            target_fn = prog.by_module.get(module, {}).get(target)
            if target_fn is None:
                unknown.append((fn, site, target))
            elif target_fn.thumb != thumb:
                errors.append((fn, f"appel en {site:08X} vers {target:08X} avec le mauvais mode ARM/Thumb"))
    stats["functions_added"] = len(an.added)
    stats["dynamic"] = len(dynamic)
    stats["unknown_targets"] = len(unknown)
    stats["errors"] = len(errors)
    return Report(stats, dynamic, unknown, shared, errors, swi, cp15, ops)
