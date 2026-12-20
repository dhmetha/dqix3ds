import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from dqix3ds.arm import LR, PC, SP, Flow, decode_arm, decode_thumb, format_insn  # noqa: E402


class ArmTest(unittest.TestCase):
    def test_data_processing_immediate(self):
        i = decode_arm(0x02000800, 0xE3A0C301)
        self.assertEqual((i.op, i.rd, i.imm), ("mov", 12, 0x04000000))
        self.assertEqual(format_insn(i), "mov r12, #0x4000000")

    def test_call_and_return(self):
        bl = decode_arm(0x02000814, 0xEB0000A5)
        self.assertEqual((bl.op, bl.flow, bl.target), ("bl", Flow.CALL, 0x02000AB0))
        self.assertEqual(decode_arm(0, 0xE12FFF1E).flow, Flow.RETURN)  # bx lr
        pop = decode_arm(0, 0xE8BD8010)  # pop {r4, pc}
        self.assertEqual((pop.op, pop.rn, pop.regs, pop.flow), ("ldm", SP, (1 << 4) | (1 << PC), Flow.RETURN))
        self.assertEqual(format_insn(decode_arm(0, 0xE92D4010)), "push {r4, lr}")

    def test_exception_return(self):
        i = decode_arm(0, 0xE25EF004)  # subs pc, lr, #4
        self.assertEqual((i.op, i.rn, i.flow), ("sub", LR, Flow.RETURN))

    def test_literal_load_and_jump_table(self):
        i = decode_arm(0x02009598, 0xE59FC000)  # ldr r12, [pc, #0]
        self.assertEqual((i.rd, i.lit_addr), (12, 0x020095A0))
        jt = decode_arm(0x02001F20, 0x508FF100)  # addpl pc, pc, r0, lsl #2
        self.assertEqual((jt.op, jt.cond, jt.flow), ("add", 5, Flow.IBRANCH))

    def test_blx_immediate_switches_to_thumb(self):
        i = decode_arm(0x1000, 0xFB000000)  # H bit set: +2
        self.assertEqual((i.op, i.target, i.target_thumb), ("blx", 0x100A, True))

    def test_v5te_multiply(self):
        self.assertEqual(format_insn(decode_arm(0, 0xE1600080)), "smulbb r0, r0, r0")
        self.assertEqual(format_insn(decode_arm(0, 0xE16F1F12)), "clz r1, r2")


class ThumbTest(unittest.TestCase):
    def test_push_pop_bx(self):
        self.assertEqual(format_insn(decode_thumb(0, 0xB500)), "push {lr}")
        self.assertEqual(decode_thumb(0, 0xBD00).flow, Flow.RETURN)
        self.assertEqual(decode_thumb(0, 0x4770).flow, Flow.RETURN)

    def test_bl_pair(self):
        i = decode_thumb(0x02000B3C, 0xF000, 0xF802)
        self.assertEqual((i.op, i.size, i.target, i.target_thumb), ("bl", 4, 0x02000B44, True))
        blx = decode_thumb(0x02000B3C, 0xF000, 0xE802)
        self.assertEqual((blx.op, blx.target, blx.target_thumb), ("blx", 0x02000B44, False))

    def test_normalized_to_arm_operations(self):
        lsl = decode_thumb(0, 0x0108)  # lsls r0, r1, #4
        self.assertEqual((lsl.op, lsl.rd, lsl.rm, lsl.shift_imm, lsl.setflags), ("mov", 0, 1, 4, True))
        neg = decode_thumb(0, 0x4248)  # negs r0, r1
        self.assertEqual((neg.op, neg.rd, neg.rn, neg.imm), ("rsb", 0, 1, 0))

    def test_pc_relative_load_is_word_aligned(self):
        i = decode_thumb(0x02000002, 0x4800)  # ldr r0, [pc, #0]
        self.assertEqual(i.lit_addr, 0x02000004)

    def test_swi(self):
        i = decode_thumb(0, 0xDF05)
        self.assertEqual((i.op, i.imm, i.flow), ("swi", 5, Flow.SWI))


if __name__ == "__main__":
    unittest.main()
