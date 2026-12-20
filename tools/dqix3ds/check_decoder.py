"""`check-decoder`: compares our instruction decoder with devkitARM's objdump (ARMv5TE) over
every function of the game, instruction by instruction: mnemonic, condition, flag setting,
size, and branch targets."""

from __future__ import annotations

import re
import subprocess
from collections import Counter, defaultdict
from dataclasses import dataclass

from .arm import (COND_NAMES, DP_OP_SET, LSL, RRX, SHIFT_NAMES, SP, TEST_OPS, Insn, mnemonic)
from .modules import Module
from .toolchain import devkitarm_tool

_LINE_RE = re.compile(r"^\s*([0-9a-f]+):\s+([0-9a-f]{8}|[0-9a-f]{4} [0-9a-f]{4}|[0-9a-f]{4})\s+(.*)$")
_CONDS = ["eq", "ne", "cs", "hs", "cc", "lo", "mi", "pl", "vs", "vc", "hi", "ls", "ge", "lt", "gt", "le", "al"]
_COND_ALIAS = {"hs": "cs", "lo": "cc", "al": ""}
_LDM_ALIAS = {"ldm": "ldmia", "stm": "stmia", "ldmfd": "ldmia", "stmfd": "stmdb", "ldmea": "ldmdb",
              "stmea": "stmia", "ldmed": "ldmib", "stmed": "stmda", "ldmfa": "ldmda", "stmfa": "stmib"}
_ROOTS = set(DP_OP_SET) | set(SHIFT_NAMES) | {
    "b", "bl", "blx", "bx", "mul", "mla", "umull", "umlal", "smull", "smlal", "neg", "nop",
    "ldr", "ldrb", "ldrh", "ldrsb", "ldrsh", "ldrd", "ldrt", "ldrbt", "str", "strb", "strh", "strd", "strt",
    "strbt", "push", "pop", "ldmia", "ldmib", "ldmda", "ldmdb", "stmia", "stmib", "stmda", "stmdb",
    "swp", "swpb", "clz", "qadd", "qsub", "qdadd", "qdsub", "mrs", "msr", "mrc", "mcr", "cdp", "ldc", "stc",
    "svc", "bkpt", "pld", "udf", "smlawb", "smlawt", "smulwb", "smulwt",
} | {f"{op}{x}{y}" for op in ("smla", "smul", "smlal") for x in "bt" for y in "bt"}
_S_ROOTS = (set(DP_OP_SET) - TEST_OPS) | set(SHIFT_NAMES) | {"mul", "mla", "umull", "umlal", "smull", "smlal", "neg"}


@dataclass
class RefInsn:
    size: int
    key: tuple[str, str, str]
    target: int | None
    text: str


def _parse_mnemonic(mn: str) -> tuple[str, str, str]:
    mn = mn.split(".")[0]
    for cond in sorted(_CONDS, key=len, reverse=True) + [""]:
        for s in ("s", ""):
            suffix = s + cond
            if suffix and not mn.endswith(suffix):
                continue
            root = mn[:len(mn) - len(suffix)] if suffix else mn
            root = _LDM_ALIAS.get(root, root)
            if root == "adr":
                root = "add"
            if root in _ROOTS and (not s or root in _S_ROOTS):
                return root, s, _COND_ALIAS.get(cond, cond)
    return mn, "", ""


def run_objdump(module: Module, thumb: bool) -> dict[int, RefInsn]:
    args = [str(devkitarm_tool("objdump")), "-D", "-b", "binary", "-marmv5te",
            f"--adjust-vma={module.base:#x}", str(module.path)]
    if thumb:
        args.insert(-1, "-Mforce-thumb")
    out = subprocess.run(args, capture_output=True, text=True, check=True).stdout
    result: dict[int, RefInsn] = {}
    for line in out.splitlines():
        m = _LINE_RE.match(line)
        if not m:
            continue
        addr = int(m[1], 16)
        size = 4 if len(m[2]) >= 8 else 2
        rest = m[3].split("@")[0].strip()
        if "UNDEFINED" in rest or rest.startswith(".") or not rest:
            result[addr] = RefInsn(size, ("undef", "", ""), None, rest)
            continue
        parts = rest.split(None, 1)
        key = _parse_mnemonic(parts[0])
        target = None
        if key[0] in ("b", "bl", "blx") and len(parts) > 1:
            tm = re.match(r"([0-9a-f]+)\b", parts[1])
            if tm and not parts[1].startswith(("r", "sp", "lr", "pc", "ip", "fp", "sl", "sb")):
                target = int(tm[1], 16)
        result[addr] = RefInsn(size, key, target, rest)
    return result


def our_key(i: Insn) -> tuple[str, str, str]:
    if i.op == "undef":
        return "undef", "", ""
    m = mnemonic(i)
    s = ""
    if i.setflags and ((i.op in DP_OP_SET and i.op not in TEST_OPS)
                       or i.op in ("mul", "mla", "umull", "umlal", "smull", "smlal")):
        s = "s"
    if i.op == "mov" and i.imm is None and (i.shift_reg >= 0 or i.shift_imm or i.shift not in (LSL,)):
        m = SHIFT_NAMES[i.shift] if i.shift != RRX else "rrx"
    elif i.op == "mov" and not i.thumb and i.rd == 0 and i.rm == 0 and not s and i.cond == 14 \
            and i.imm is None and i.shift_reg < 0:
        m = "nop"
    if i.thumb and i.op == "rsb" and i.imm == 0:
        m = "neg"
    if not i.thumb and i.op in ("str", "ldr") and i.rn == SP and i.imm == 4 and i.mem == "" and i.writeback:
        if i.op == "str" and i.pre and not i.up:
            m = "push"
        elif i.op == "ldr" and not i.pre and i.up:
            m = "pop"
    if not i.thumb and m in ("push", "pop") and i.op in ("ldm", "stm") and bin(i.regs).count("1") == 1:
        m = "ldmia" if m == "pop" else "stmdb"  # objdump keeps the ldm/stm form for one register
    if i.thumb and i.raw == 0x46C0:
        m = "nop"
    if i.op == "swi":
        m = "svc"
    cond = COND_NAMES[i.cond] if i.cond < 14 else ""
    return m, s, cond


def check(modules: dict[str, Module], infos: list, log=print) -> Counter:
    """Compare every instruction the analysis reached (so data words are left out)."""
    by_module: dict[str, list] = defaultdict(list)
    for fi in infos:
        by_module[fi.fn.module].append(fi)

    stats: Counter = Counter()
    mismatch_kinds: Counter = Counter()
    examples: dict[str, list[str]] = defaultdict(list)
    for name, fis in sorted(by_module.items()):
        mod = modules[name]
        refs = {False: run_objdump(mod, False)}
        if any(fi.fn.thumb for fi in fis):
            refs[True] = run_objdump(mod, True)
        for fi in fis:
            ref_map = refs[fi.fn.thumb]
            for addr, ours in sorted(fi.insns.items()):
                ref = ref_map.get(addr)
                stats["insns"] += 1
                if ref is None:
                    stats["no_reference"] += 1
                    continue
                key = our_key(ours)
                problem = None
                if ours.size != ref.size:
                    problem = "size"
                elif key != ref.key:
                    problem = f"{key[0]} vs {ref.key[0]}"
                elif ours.target is not None and ref.target is not None and ours.target != ref.target:
                    problem = "target"
                if problem:
                    stats["mismatch"] += 1
                    mismatch_kinds[problem] += 1
                    if len(examples[problem]) < 3:
                        examples[problem].append(f"{name} {addr:08X} raw={ours.raw:08X}: ours "
                                                 f"[{key}] / objdump [{ref.text}]")
                else:
                    stats["match"] += 1

    log(f"Instructions comparées : {stats['insns']}, identiques : {stats['match']}, "
        f"différentes : {stats['mismatch']}, sans référence : {stats['no_reference']}")
    for kind, count in mismatch_kinds.most_common(25):
        log(f"  {count:6d}  {kind}")
        for ex in examples[kind]:
            log(f"          {ex}")
    return stats
