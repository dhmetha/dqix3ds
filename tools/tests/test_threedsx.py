import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from dqix3ds.threedsx import check_3dsx  # noqa: E402


def _make_3dsx(code_words: list[int], abs_relocs: list[tuple[int, int]]) -> bytes:
    """A 3DSX with a code segment only and one table of absolute relocations (skip, patch)."""
    code = struct.pack(f"<{len(code_words)}I", *code_words)
    header = struct.pack("<4sHHIIIIII", b"3DSX", 32, 8, 0, 0, len(code), 0, 0, 0)
    reloc_headers = struct.pack("<II", len(abs_relocs), 0) + struct.pack("<II", 0, 0) * 2
    relocs = b"".join(struct.pack("<HH", s, p) for s, p in abs_relocs)
    return header + reloc_headers + code + relocs


class Check3dsxTest(unittest.TestCase):
    def test_accepts_relocations_inside_the_program(self):
        self.assertEqual(check_3dsx(_make_3dsx([0, 0x1234, 0x0FFFFFFF], [(1, 2)])), [])

    def test_refuses_address_below_the_program(self):
        # array - 0x04000000 folded by GCC: wraps to 0xFxxxxxxx, top nibble read as a subtype.
        problems = check_3dsx(_make_3dsx([0, 0xFDF55E50], [(1, 1)]))
        self.assertEqual(len(problems), 1)
        self.assertIn("0x00100004", problems[0])

    def test_unrelocated_words_are_not_checked(self):
        self.assertEqual(check_3dsx(_make_3dsx([0xFDF55E50, 0], [(1, 1)])), [])

    def test_truncated_file(self):
        self.assertTrue(check_3dsx(_make_3dsx([0, 0], [(0, 1)])[:40]))


if __name__ == "__main__":
    unittest.main()
