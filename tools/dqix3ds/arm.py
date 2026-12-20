"""ARMv5TE instruction decoder, for both ARM (32-bit) and Thumb (16-bit) code.

Thumb instructions are normalized to the ARM operation they perform (Thumb `lsl r0, r1, #2`
becomes `mov r0, r1, lsl #2` with flags set, Thumb `push` becomes `stmdb sp!`, and so on).
The analysis and the C code generator then handle a single instruction model.
"""

from __future__ import annotations

from enum import IntEnum


class Flow(IntEnum):
    SEQ = 0      # continues with the next instruction
    BRANCH = 1   # direct jump to `target`
    CALL = 2     # direct call to `target` (bl, blx immediate)
    ICALL = 3    # indirect call (blx register)
    IBRANCH = 4  # indirect jump (bx reg, mov pc / ldr pc / add pc / ldm with pc, not a return)
    RETURN = 5   # bx lr, mov pc lr, pop {..., pc}
    SWI = 6
    UNDEF = 7


AL = 14
COND_NAMES = ["eq", "ne", "cs", "cc", "mi", "pl", "vs", "vc", "hi", "ls", "ge", "lt", "gt", "le", "", "nv"]
DP_OPS = ["and", "eor", "sub", "rsb", "add", "adc", "sbc", "rsc",
          "tst", "teq", "cmp", "cmn", "orr", "mov", "bic", "mvn"]
TEST_OPS = frozenset({"tst", "teq", "cmp", "cmn"})
DP_OP_SET = frozenset(DP_OPS)
LSL, LSR, ASR, ROR, RRX = range(5)
SHIFT_NAMES = ["lsl", "lsr", "asr", "ror", "rrx"]
REG_NAMES = [f"r{i}" for i in range(13)] + ["sp", "lr", "pc"]
SP, LR, PC = 13, 14, 15


def sign_extend(value: int, bits: int) -> int:
    sign = 1 << (bits - 1)
    return (value & (sign - 1)) - (value & sign)


def ror32(value: int, amount: int) -> int:
    amount &= 31
    return ((value >> amount) | (value << (32 - amount))) & 0xFFFFFFFF if amount else value


class Insn:
    """One decoded instruction. Fields that don't apply keep their defaults (-1, None, False)."""

    __slots__ = ("addr", "raw", "size", "thumb", "cond", "op", "flow", "target", "target_thumb",
                 "rd", "rn", "rm", "rs", "ra", "imm", "rot", "shift", "shift_imm", "shift_reg",
                 "setflags", "regs", "pre", "up", "writeback", "load", "mem", "user", "spsr",
                 "mask", "cp", "cp_opc1", "cp_opc2", "crn", "crm", "pc_value", "lit_addr", "x", "y")

    def __init__(self, addr: int, raw: int, size: int, thumb: bool):
        self.addr = addr
        self.raw = raw
        self.size = size
        self.thumb = thumb
        self.cond = AL
        self.op = "undef"
        self.flow = Flow.SEQ
        self.target: int | None = None
        self.target_thumb = thumb
        self.rd = self.rn = self.rm = self.rs = self.ra = -1
        self.imm: int | None = None
        self.rot = 0
        self.shift = LSL
        self.shift_imm = 0
        self.shift_reg = -1
        self.setflags = False
        self.regs = 0
        self.pre = self.up = self.writeback = self.load = self.user = self.spsr = False
        self.mem = ""  # "", "b", "h", "sb", "sh", "d" (word when empty)
        self.mask = 0
        self.cp = self.cp_opc1 = self.cp_opc2 = self.crn = self.crm = -1
        # Value an instruction reads for r15: addr+8 in ARM, addr+4 in Thumb (word-aligned for
        # Thumb `ldr rd, [pc, #]` and `add rd, pc, #`).
        self.pc_value = addr + (4 if thumb else 8)
        self.lit_addr: int | None = None  # address of a PC-relative load with a constant offset
        self.x = self.y = 0  # halves selected by the v5TE signed multiplies

    @property
    def end(self) -> int:
        return self.addr + self.size

    @property
    def conditional(self) -> bool:
        return self.cond < AL

    def __repr__(self) -> str:
        return f"<{self.addr:08X} {format_insn(self)}>"


def _undef(i: Insn) -> Insn:
    i.op = "undef"
    i.flow = Flow.UNDEF
    return i


def _finish_pc_write(i: Insn) -> None:
    """Set the control flow of an instruction that writes r15 (other than b/bl/bx/blx)."""
    if i.op == "ldm":
        i.flow = Flow.RETURN if i.rn == SP else Flow.IBRANCH
    elif i.op == "ldr":
        is_pop = i.rn == SP and not i.pre and i.up and i.imm == 4 and i.rm < 0
        i.flow = Flow.RETURN if is_pop else Flow.IBRANCH
    elif i.op == "mov" and i.rm == LR and i.imm is None and i.shift == LSL and i.shift_imm == 0 and i.shift_reg < 0:
        i.flow = Flow.RETURN
    elif i.setflags and i.op in ("sub", "mov") and LR in (i.rn, i.rm):
        i.flow = Flow.RETURN  # exception return: subs pc, lr, #4 / movs pc, lr
    else:
        i.flow = Flow.IBRANCH


# ---------------------------------------------------------------------------------------------
# ARM


def decode_arm(addr: int, raw: int) -> Insn:
    i = Insn(addr, raw, 4, False)
    cond = raw >> 28
    i.cond = cond
    if cond == 0xF:
        return _decode_arm_unconditional(i, raw)

    group = (raw >> 25) & 7
    if group == 0:
        _decode_arm_group0(i, raw)
    elif group == 1:
        if (raw & 0x01900000) == 0x01000000:
            if raw & (1 << 21):
                i.op = "msr"
                i.spsr = bool(raw & (1 << 22))
                i.mask = (raw >> 16) & 15
                i.rot = ((raw >> 8) & 15) * 2
                i.imm = ror32(raw & 0xFF, i.rot)
            else:
                return _undef(i)
        else:
            _decode_dp(i, raw)
    elif group in (2, 3):
        if group == 3 and raw & 0x10:
            return _undef(i)  # media instructions: ARMv6 only
        _decode_ldr_str(i, raw)
    elif group == 4:
        i.op = "ldm" if raw & (1 << 20) else "stm"
        i.load = bool(raw & (1 << 20))
        i.pre = bool(raw & (1 << 24))
        i.up = bool(raw & (1 << 23))
        i.user = bool(raw & (1 << 22))
        i.writeback = bool(raw & (1 << 21))
        i.rn = (raw >> 16) & 15
        i.regs = raw & 0xFFFF
        if i.load and i.regs & (1 << PC):
            _finish_pc_write(i)
    elif group == 5:
        i.op = "bl" if raw & (1 << 24) else "b"
        i.target = (addr + 8 + (sign_extend(raw & 0xFFFFFF, 24) << 2)) & 0xFFFFFFFF
        i.flow = Flow.CALL if i.op == "bl" else Flow.BRANCH
    elif group == 6:
        i.op = "ldc" if raw & (1 << 20) else "stc"
        i.cp = (raw >> 8) & 15
        i.rn = (raw >> 16) & 15
    else:  # group 7
        if raw & (1 << 24):
            i.op = "swi"
            i.imm = raw & 0xFFFFFF
            i.flow = Flow.SWI
        elif raw & 0x10:
            i.op = "mrc" if raw & (1 << 20) else "mcr"
            i.load = i.op == "mrc"
            i.cp_opc1 = (raw >> 21) & 7
            i.crn = (raw >> 16) & 15
            i.rd = (raw >> 12) & 15
            i.cp = (raw >> 8) & 15
            i.cp_opc2 = (raw >> 5) & 7
            i.crm = raw & 15
        else:
            i.op = "cdp"
            i.cp = (raw >> 8) & 15
    return i


def _decode_arm_unconditional(i: Insn, raw: int) -> Insn:
    if (raw & 0x0E000000) == 0x0A000000:  # blx immediate: switches to Thumb
        i.op = "blx"
        i.cond = AL
        h = (raw >> 24) & 1
        i.target = (i.addr + 8 + (sign_extend(raw & 0xFFFFFF, 24) << 2) + (h << 1)) & 0xFFFFFFFF
        i.target_thumb = True
        i.flow = Flow.CALL
        return i
    if (raw & 0x0D70F000) == 0x0550F000:  # pld
        i.op = "pld"
        i.cond = AL
        i.rn = (raw >> 16) & 15
        return i
    return _undef(i)


def _decode_arm_group0(i: Insn, raw: int) -> None:
    if (raw & 0x0FC000F0) == 0x00000090:  # mul, mla
        i.op = "mla" if raw & (1 << 21) else "mul"
        i.setflags = bool(raw & (1 << 20))
        i.rd = (raw >> 16) & 15
        i.ra = (raw >> 12) & 15 if i.op == "mla" else -1
        i.rs = (raw >> 8) & 15
        i.rm = raw & 15
        return
    if (raw & 0x0F8000F0) == 0x00800090:  # umull, umlal, smull, smlal
        signed = bool(raw & (1 << 22))
        acc = bool(raw & (1 << 21))
        i.op = ("s" if signed else "u") + ("mlal" if acc else "mull")
        i.setflags = bool(raw & (1 << 20))
        i.rn = (raw >> 16) & 15  # high result register
        i.rd = (raw >> 12) & 15  # low result register
        i.rs = (raw >> 8) & 15
        i.rm = raw & 15
        return
    if (raw & 0x0FB00FF0) == 0x01000090:  # swp, swpb
        i.op = "swp"
        i.mem = "b" if raw & (1 << 22) else ""
        i.rn = (raw >> 16) & 15
        i.rd = (raw >> 12) & 15
        i.rm = raw & 15
        return
    if (raw & 0x90) == 0x90 and (raw & 0x60):  # halfword, signed and doubleword transfers
        _decode_extra_ldr_str(i, raw)
        return
    if (raw & 0x01900000) == 0x01000000:  # miscellaneous instructions
        _decode_arm_misc(i, raw)
        return
    if raw & 0x10 and raw & 0x80:
        _undef(i)
        return
    _decode_dp(i, raw)


def _decode_arm_misc(i: Insn, raw: int) -> None:
    if (raw & 0x0FBF0FFF) == 0x010F0000:
        i.op = "mrs"
        i.spsr = bool(raw & (1 << 22))
        i.rd = (raw >> 12) & 15
    elif (raw & 0x0FB0FFF0) == 0x0120F000:
        i.op = "msr"
        i.spsr = bool(raw & (1 << 22))
        i.mask = (raw >> 16) & 15
        i.rm = raw & 15
    elif (raw & 0x0FFFFFF0) == 0x012FFF10:
        i.op = "bx"
        i.rm = raw & 15
        i.flow = Flow.RETURN if i.rm == LR else Flow.IBRANCH
    elif (raw & 0x0FFFFFF0) == 0x012FFF30:
        i.op = "blx"
        i.rm = raw & 15
        i.flow = Flow.ICALL
    elif (raw & 0x0FFF0FF0) == 0x016F0F10:
        i.op = "clz"
        i.rd = (raw >> 12) & 15
        i.rm = raw & 15
    elif (raw & 0x0F900FF0) == 0x01000050:
        i.op = ["qadd", "qsub", "qdadd", "qdsub"][(raw >> 21) & 3]
        i.rn = (raw >> 16) & 15
        i.rd = (raw >> 12) & 15
        i.rm = raw & 15
    elif (raw & 0xFFF000F0) == 0xE1200070:
        i.op = "bkpt"
        i.imm = ((raw >> 4) & 0xFFF0) | (raw & 15)
        i.flow = Flow.UNDEF
    elif (raw & 0x0F900090) == 0x01000080:  # v5TE signed 16-bit multiplies
        kind = (raw >> 21) & 3
        i.x = (raw >> 5) & 1
        i.y = (raw >> 6) & 1
        i.rd = (raw >> 16) & 15
        i.ra = (raw >> 12) & 15
        i.rs = (raw >> 8) & 15
        i.rm = raw & 15
        if kind == 0:
            i.op = "smla"  # smla<x><y> rd, rm, rs, ra
        elif kind == 1:
            i.op = "smulw" if i.x else "smlaw"  # smlaw<y> / smulw<y>
            if i.op == "smulw":
                i.ra = -1
        elif kind == 2:
            i.op = "smlalxy"  # smlal<x><y> rdlo(ra), rdhi(rd), rm, rs
        else:
            i.op = "smul"
            i.ra = -1
    else:
        _undef(i)


def _decode_shifter(i: Insn, raw: int) -> None:
    """Operand 2 of data-processing instructions, register form."""
    i.rm = raw & 15
    i.shift = (raw >> 5) & 3
    if raw & 0x10:
        i.shift_reg = (raw >> 8) & 15
    else:
        amount = (raw >> 7) & 31
        if amount == 0 and i.shift in (LSR, ASR):
            amount = 32
        elif amount == 0 and i.shift == ROR:
            i.shift = RRX
        i.shift_imm = amount


def _decode_dp(i: Insn, raw: int) -> None:
    i.op = DP_OPS[(raw >> 21) & 15]
    i.setflags = bool(raw & (1 << 20)) or i.op in TEST_OPS
    i.rn = (raw >> 16) & 15 if i.op not in ("mov", "mvn") else -1
    i.rd = (raw >> 12) & 15 if i.op not in TEST_OPS else -1
    if raw & (1 << 25):
        i.rot = ((raw >> 8) & 15) * 2
        i.imm = ror32(raw & 0xFF, i.rot)
    else:
        _decode_shifter(i, raw)
    if i.rd == PC:
        _finish_pc_write(i)


def _set_lit_addr(i: Insn) -> None:
    if i.rn == PC and i.rm < 0 and i.imm is not None and i.pre:
        base = i.pc_value & ~3 if i.thumb else i.pc_value
        i.lit_addr = (base + (i.imm if i.up else -i.imm)) & 0xFFFFFFFF


def _decode_ldr_str(i: Insn, raw: int) -> None:
    i.load = bool(raw & (1 << 20))
    i.op = "ldr" if i.load else "str"
    i.mem = "b" if raw & (1 << 22) else ""
    i.pre = bool(raw & (1 << 24))
    i.up = bool(raw & (1 << 23))
    i.writeback = bool(raw & (1 << 21)) or not i.pre
    i.user = not i.pre and bool(raw & (1 << 21))  # ldrt / strt
    i.rn = (raw >> 16) & 15
    i.rd = (raw >> 12) & 15
    if raw & (1 << 25):
        _decode_shifter(i, raw)
    else:
        i.imm = raw & 0xFFF
        _set_lit_addr(i)
    if i.load and i.rd == PC:
        _finish_pc_write(i)


def _decode_extra_ldr_str(i: Insn, raw: int) -> None:
    load = bool(raw & (1 << 20))
    sh = (raw >> 5) & 3
    if load:
        i.op = "ldr"
        i.mem = {1: "h", 2: "sb", 3: "sh"}[sh]
    elif sh == 1:
        i.op = "str"
        i.mem = "h"
    else:
        i.op = "ldr" if sh == 2 else "str"  # ldrd / strd
        i.mem = "d"
    i.load = i.op == "ldr"
    i.pre = bool(raw & (1 << 24))
    i.up = bool(raw & (1 << 23))
    i.writeback = bool(raw & (1 << 21)) or not i.pre
    i.rn = (raw >> 16) & 15
    i.rd = (raw >> 12) & 15
    if raw & (1 << 22):
        i.imm = ((raw >> 4) & 0xF0) | (raw & 15)
        _set_lit_addr(i)
    else:
        i.rm = raw & 15
    if i.load and i.rd == PC and i.mem != "d":
        _finish_pc_write(i)


# ---------------------------------------------------------------------------------------------
# Thumb


_THUMB_ALU = ["and", "eor", "lsl", "lsr", "asr", "adc", "sbc", "ror",
              "tst", "neg", "cmp", "cmn", "orr", "mul", "bic", "mvn"]
_THUMB_REG_MEM = [("str", ""), ("str", "h"), ("str", "b"), ("ldr", "sb"),
                  ("ldr", ""), ("ldr", "h"), ("ldr", "b"), ("ldr", "sh")]


def decode_thumb(addr: int, hw: int, next_hw: int | None = None) -> Insn:
    """Decode the halfword at `addr`. `next_hw` lets a bl/blx pair decode as one 4-byte call."""
    i = Insn(addr, hw, 2, True)
    top5 = hw >> 11

    if top5 < 3:  # lsl/lsr/asr rd, rm, #imm
        i.op = "mov"
        i.setflags = True
        i.rd = hw & 7
        i.rm = (hw >> 3) & 7
        i.shift = top5
        amount = (hw >> 6) & 31
        i.shift_imm = 32 if amount == 0 and i.shift in (LSR, ASR) else amount
    elif top5 == 3:  # add/sub rd, rn, rm|#imm3
        i.op = "sub" if hw & (1 << 9) else "add"
        i.setflags = True
        i.rd = hw & 7
        i.rn = (hw >> 3) & 7
        if hw & (1 << 10):
            i.imm = (hw >> 6) & 7
        else:
            i.rm = (hw >> 6) & 7
    elif top5 < 8:  # mov/cmp/add/sub rd, #imm8
        kind = top5 & 3
        rd = (hw >> 8) & 7
        i.imm = hw & 0xFF
        i.setflags = True
        i.op = ["mov", "cmp", "add", "sub"][kind]
        if kind != 1:
            i.rd = rd
        if kind != 0:
            i.rn = rd
    elif (hw & 0xFC00) == 0x4000:  # ALU operations
        name = _THUMB_ALU[(hw >> 6) & 15]
        rs = (hw >> 3) & 7
        rd = hw & 7
        i.setflags = True
        if name in ("lsl", "lsr", "asr", "ror"):
            i.op = "mov"
            i.rd = rd
            i.rm = rd
            i.shift = SHIFT_NAMES.index(name)
            i.shift_reg = rs
        elif name in ("tst", "cmp", "cmn"):
            i.op = name
            i.rn = rd
            i.rm = rs
        elif name == "neg":
            i.op = "rsb"
            i.rd = rd
            i.rn = rs
            i.imm = 0
        elif name == "mul":
            i.op = "mul"
            i.rd = rd
            i.rm = rs
            i.rs = rd
        elif name == "mvn":
            i.op = "mvn"
            i.rd = rd
            i.rm = rs
        else:
            i.op = name
            i.rd = rd
            i.rn = rd
            i.rm = rs
    elif (hw & 0xFC00) == 0x4400:  # high register operations, bx, blx
        kind = (hw >> 8) & 3
        rs = (hw >> 3) & 15
        rd = (hw & 7) | ((hw >> 4) & 8)
        if kind == 0:
            i.op = "add"
            i.rd = rd
            i.rn = rd
            i.rm = rs
        elif kind == 1:
            i.op = "cmp"
            i.setflags = True
            i.rn = rd
            i.rm = rs
        elif kind == 2:
            i.op = "mov"
            i.rd = rd
            i.rm = rs
        else:
            i.rm = rs
            if hw & 0x80:
                i.op = "blx"
                i.flow = Flow.ICALL
            else:
                i.op = "bx"
                i.flow = Flow.RETURN if rs == LR else Flow.IBRANCH
        if i.rd == PC:
            _finish_pc_write(i)
    elif top5 == 9:  # ldr rd, [pc, #imm8*4]
        i.op = "ldr"
        i.load = True
        i.rd = (hw >> 8) & 7
        i.rn = PC
        i.imm = (hw & 0xFF) * 4
        i.pre = i.up = True
        i.pc_value = (addr + 4) & ~3
        _set_lit_addr(i)
    elif (hw & 0xF000) == 0x5000:  # register offset transfers
        i.op, i.mem = _THUMB_REG_MEM[(hw >> 9) & 7]
        i.load = i.op == "ldr"
        i.rm = (hw >> 6) & 7
        i.rn = (hw >> 3) & 7
        i.rd = hw & 7
        i.pre = i.up = True
    elif (hw & 0xE000) == 0x6000:  # ldr/str/ldrb/strb rd, [rb, #imm5]
        byte = bool(hw & (1 << 12))
        i.load = bool(hw & (1 << 11))
        i.op = "ldr" if i.load else "str"
        i.mem = "b" if byte else ""
        i.imm = ((hw >> 6) & 31) * (1 if byte else 4)
        i.rn = (hw >> 3) & 7
        i.rd = hw & 7
        i.pre = i.up = True
    elif (hw & 0xF000) == 0x8000:  # ldrh/strh rd, [rb, #imm5*2]
        i.load = bool(hw & (1 << 11))
        i.op = "ldr" if i.load else "str"
        i.mem = "h"
        i.imm = ((hw >> 6) & 31) * 2
        i.rn = (hw >> 3) & 7
        i.rd = hw & 7
        i.pre = i.up = True
    elif (hw & 0xF000) == 0x9000:  # ldr/str rd, [sp, #imm8*4]
        i.load = bool(hw & (1 << 11))
        i.op = "ldr" if i.load else "str"
        i.rd = (hw >> 8) & 7
        i.rn = SP
        i.imm = (hw & 0xFF) * 4
        i.pre = i.up = True
    elif (hw & 0xF000) == 0xA000:  # add rd, pc|sp, #imm8*4
        i.op = "add"
        i.rd = (hw >> 8) & 7
        i.imm = (hw & 0xFF) * 4
        if hw & (1 << 11):
            i.rn = SP
        else:
            i.rn = PC
            i.pc_value = (addr + 4) & ~3
    elif (hw & 0xFF00) == 0xB000:  # add/sub sp, #imm7*4
        i.op = "sub" if hw & 0x80 else "add"
        i.rd = i.rn = SP
        i.imm = (hw & 0x7F) * 4
    elif (hw & 0xF600) == 0xB400:  # push / pop
        i.rn = SP
        i.writeback = True
        if hw & (1 << 11):
            i.op = "ldm"
            i.load = True
            i.up = True
            i.regs = (hw & 0xFF) | ((hw & 0x100) << 7)
            if i.regs & (1 << PC):
                i.flow = Flow.RETURN
        else:
            i.op = "stm"
            i.pre = True
            i.regs = (hw & 0xFF) | ((hw & 0x100) << 6)
    elif (hw & 0xFF00) == 0xBE00:
        i.op = "bkpt"
        i.imm = hw & 0xFF
        i.flow = Flow.UNDEF
    elif (hw & 0xF000) == 0xC000:  # ldmia/stmia rb!, {rlist}
        i.load = bool(hw & (1 << 11))
        i.op = "ldm" if i.load else "stm"
        i.rn = (hw >> 8) & 7
        i.regs = hw & 0xFF
        i.up = True
        i.writeback = not (i.load and i.regs & (1 << i.rn))
    elif (hw & 0xF000) == 0xD000:  # conditional branch, swi
        cond = (hw >> 8) & 15
        if cond == 15:
            i.op = "swi"
            i.imm = hw & 0xFF
            i.flow = Flow.SWI
        elif cond == 14:
            return _undef(i)
        else:
            i.op = "b"
            i.cond = cond
            i.target = (addr + 4 + sign_extend(hw & 0xFF, 8) * 2) & 0xFFFFFFFF
            i.flow = Flow.BRANCH
    elif top5 == 0x1C:  # b
        i.op = "b"
        i.target = (addr + 4 + sign_extend(hw & 0x7FF, 11) * 2) & 0xFFFFFFFF
        i.flow = Flow.BRANCH
    elif top5 == 0x1E:  # bl/blx prefix
        if next_hw is not None and (next_hw >> 11) in (0x1F, 0x1D):
            lr = addr + 4 + (sign_extend(hw & 0x7FF, 11) << 12)
            i.raw = hw | (next_hw << 16)
            i.size = 4
            i.flow = Flow.CALL
            if (next_hw >> 11) == 0x1F:
                i.op = "bl"
                i.target = (lr + ((next_hw & 0x7FF) << 1)) & 0xFFFFFFFF
            else:
                if next_hw & 1:
                    return _undef(i)
                i.op = "blx"
                i.target = (lr + ((next_hw & 0x7FF) << 1)) & 0xFFFFFFFC
                i.target_thumb = False
        else:
            i.op = "bl_prefix"  # lone first half: lr = pc + (offset << 12)
            i.imm = sign_extend(hw & 0x7FF, 11) << 12
    elif top5 in (0x1F, 0x1D):  # lone second half of bl/blx: call to lr + offset
        i.op = "bl_suffix" if top5 == 0x1F else "blx_suffix"
        i.imm = (hw & 0x7FF) << 1
        i.flow = Flow.ICALL
    else:
        return _undef(i)
    return i


# ---------------------------------------------------------------------------------------------
# Text form, for reports and debugging


def _reglist(regs: int) -> str:
    return "{" + ", ".join(REG_NAMES[r] for r in range(16) if regs & (1 << r)) + "}"


def _operand2(i: Insn) -> str:
    if i.imm is not None:
        return f"#{i.imm:#x}" if i.imm > 9 else f"#{i.imm}"
    text = REG_NAMES[i.rm]
    if i.shift == RRX:
        return text + ", rrx"
    if i.shift_reg >= 0:
        return f"{text}, {SHIFT_NAMES[i.shift]} {REG_NAMES[i.shift_reg]}"
    if i.shift_imm or i.shift != LSL:
        return f"{text}, {SHIFT_NAMES[i.shift]} #{i.shift_imm}"
    return text


def mnemonic(i: Insn) -> str:
    """Base mnemonic without condition or flag suffix: ldrb, push, mul, b..."""
    if i.op in ("ldr", "str"):
        return i.op + i.mem + ("t" if i.user else "")
    if i.op == "swp":
        return "swp" + i.mem
    if i.op in ("ldm", "stm"):
        if i.rn == SP and i.writeback:
            if i.op == "stm" and i.pre and not i.up:
                return "push"
            if i.op == "ldm" and not i.pre and i.up:
                return "pop"
        return i.op + ("i" if i.up else "d") + ("b" if i.pre else "a")
    if i.op in ("smla", "smul"):
        return f"{i.op}{'bt'[i.x]}{'bt'[i.y]}"
    if i.op == "smlalxy":
        return f"smlal{'bt'[i.x]}{'bt'[i.y]}"
    if i.op in ("smlaw", "smulw"):
        return f"{i.op}{'bt'[i.y]}"
    return i.op


def format_insn(i: Insn) -> str:
    m = mnemonic(i)
    cond = COND_NAMES[i.cond] if i.cond < 15 else ""
    s = "s" if i.setflags and i.op in DP_OP_SET and i.op not in TEST_OPS else ""
    s = "s" if i.setflags and i.op in ("mul", "mla", "umull", "umlal", "smull", "smlal") else s
    head = f"{m}{s}{cond}"
    r = REG_NAMES
    op = i.op
    if op in DP_OP_SET:
        if op in TEST_OPS:
            return f"{head} {r[i.rn]}, {_operand2(i)}"
        if op in ("mov", "mvn"):
            return f"{head} {r[i.rd]}, {_operand2(i)}"
        return f"{head} {r[i.rd]}, {r[i.rn]}, {_operand2(i)}"
    if op in ("b", "bl") or (op == "blx" and i.target is not None):
        return f"{head} {i.target:#010x}"
    if op in ("bx", "blx"):
        return f"{head} {r[i.rm]}"
    if op in ("ldr", "str"):
        if i.lit_addr is not None:
            return f"{head} {r[i.rd]}, [{i.lit_addr:#010x}]"
        if i.imm is not None:
            off = f"#{'' if i.up else '-'}{i.imm:#x}"
        else:
            shift = ""
            if i.shift == RRX:
                shift = ", rrx"
            elif i.shift_imm or i.shift != LSL:
                shift = f", {SHIFT_NAMES[i.shift]} #{i.shift_imm}"
            off = f"{'' if i.up else '-'}{r[i.rm]}{shift}"
        if i.pre:
            return f"{head} {r[i.rd]}, [{r[i.rn]}, {off}]{'!' if i.writeback else ''}"
        return f"{head} {r[i.rd]}, [{r[i.rn]}], {off}"
    if op in ("ldm", "stm"):
        if m in ("push", "pop"):
            return f"{head} {_reglist(i.regs)}"
        return f"{head} {r[i.rn]}{'!' if i.writeback else ''}, {_reglist(i.regs)}{'^' if i.user else ''}"
    if op in ("mul",):
        return f"{head} {r[i.rd]}, {r[i.rm]}, {r[i.rs]}"
    if op == "mla":
        return f"{head} {r[i.rd]}, {r[i.rm]}, {r[i.rs]}, {r[i.ra]}"
    if op in ("umull", "umlal", "smull", "smlal"):
        return f"{head} {r[i.rd]}, {r[i.rn]}, {r[i.rm]}, {r[i.rs]}"
    if op in ("smla", "smlaw"):
        return f"{head} {r[i.rd]}, {r[i.rm]}, {r[i.rs]}, {r[i.ra]}"
    if op in ("smul", "smulw"):
        return f"{head} {r[i.rd]}, {r[i.rm]}, {r[i.rs]}"
    if op == "smlalxy":
        return f"{head} {r[i.ra]}, {r[i.rd]}, {r[i.rm]}, {r[i.rs]}"
    if op == "swp":
        return f"{head} {r[i.rd]}, {r[i.rm]}, [{r[i.rn]}]"
    if op == "clz":
        return f"{head} {r[i.rd]}, {r[i.rm]}"
    if op in ("qadd", "qsub", "qdadd", "qdsub"):
        return f"{head} {r[i.rd]}, {r[i.rm]}, {r[i.rn]}"
    if op == "mrs":
        return f"{head} {r[i.rd]}, {'spsr' if i.spsr else 'cpsr'}"
    if op == "msr":
        fields = "".join(c for bit, c in zip(range(4), "cxsf") if i.mask & (1 << bit))
        src = f"#{i.imm:#x}" if i.imm is not None else r[i.rm]
        return f"{head} {'spsr' if i.spsr else 'cpsr'}_{fields}, {src}"
    if op in ("mrc", "mcr"):
        return f"{head} p{i.cp}, {i.cp_opc1}, {r[i.rd]}, c{i.crn}, c{i.crm}, {i.cp_opc2}"
    if op in ("swi", "bkpt"):
        return f"{head} {i.imm:#x}"
    if op in ("bl_prefix", "bl_suffix", "blx_suffix"):
        return f"{head} {i.imm:#x}"
    if op == "undef":
        return f".word {i.raw:#010x}" if not i.thumb else f".hword {i.raw:#06x}"
    return head


# ---------------------------------------------------------------------------------------------
# Decoding from memory


class Memory:
    """Read-only view of a program region (one binary loaded at a base address)."""

    def __init__(self, base: int, data: bytes):
        self.base = base
        self.data = data
        self.end = base + len(data)

    def contains(self, addr: int, size: int = 1) -> bool:
        return self.base <= addr and addr + size <= self.end

    def u16(self, addr: int) -> int:
        o = addr - self.base
        return self.data[o] | (self.data[o + 1] << 8)

    def u32(self, addr: int) -> int:
        o = addr - self.base
        return int.from_bytes(self.data[o:o + 4], "little")

    def decode(self, addr: int, thumb: bool) -> Insn:
        if thumb:
            nxt = self.u16(addr + 2) if self.contains(addr + 2, 2) else None
            return decode_thumb(addr, self.u16(addr), nxt)
        return decode_arm(addr, self.u32(addr))
