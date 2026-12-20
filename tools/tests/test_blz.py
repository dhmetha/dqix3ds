import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from dqix3ds import blz  # noqa: E402


def _with_footer(prefix: bytes, stream: bytes, output_len: int) -> bytes:
    """Append a BLZ footer to a hand-encoded stream (8-byte header, no padding)."""
    region = len(stream) + 8
    total_in = len(prefix) + region
    return prefix + stream + struct.pack("<II", (8 << 24) | region, len(prefix) + output_len - total_in)


class BlzTest(unittest.TestCase):
    def test_overlapping_back_references(self):
        # Read from the end: flag 0x0C = 4 literals then 2 references (length 18, distance 4).
        stream = bytes([0x01, 0xF0, 0x01, 0xF0]) + b"ABCD" + bytes([0x0C])
        packed = _with_footer(b"XYZ", stream, 40)
        self.assertEqual(blz.decompress(packed), b"XYZ" + b"ABCD" * 10)
        self.assertEqual(blz.decompressed_size(packed), 43)

    def test_non_overlapping_back_references(self):
        # 10 literals over two flag bytes, then 4 references (length 10, distance 10).
        tok = bytes([0x07, 0x70])
        stream = tok * 4 + b"01" + bytes([0x3C]) + b"23456789" + bytes([0x00])
        self.assertEqual(blz.decompress(_with_footer(b"", stream, 50)), b"0123456789" * 5)

    def test_rejects_bad_footer(self):
        with self.assertRaises(blz.BlzError):
            blz.decompress(b"\x00" * 4)
        with self.assertRaises(blz.BlzError):
            blz.decompress(b"\x00" * 8 + struct.pack("<II", (8 << 24) | 0x100, 0))

    def test_detects_truncated_stream(self):
        stream = bytes([0x01, 0xF0, 0x01, 0xF0]) + b"ABCD" + bytes([0x0C])
        packed = bytearray(_with_footer(b"", stream, 40))
        struct.pack_into("<I", packed, len(packed) - 4, 40)  # claims more output than the stream holds
        with self.assertRaises(blz.BlzError):
            blz.decompress(bytes(packed))


if __name__ == "__main__":
    unittest.main()
