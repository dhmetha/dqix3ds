import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from dqix3ds.qr import format_bits, qr_matrix, rs_remainder, version_bits  # noqa: E402


class QrTest(unittest.TestCase):
    def test_reed_solomon_matches_the_standard_example(self):
        # "HELLO WORLD", version 1-M (ISO/IEC 18004 worked example)
        data = [32, 91, 11, 120, 209, 114, 220, 77, 67, 64, 236, 17, 236, 17, 236, 17]
        self.assertEqual(rs_remainder(data, 10), [196, 35, 39, 119, 235, 215, 231, 226, 93, 23])

    def test_format_and_version_bits(self):
        self.assertEqual(format_bits("L", 0), 0b111011111000100)
        self.assertEqual(format_bits("M", 0), 0b101010000010010)
        self.assertEqual(version_bits(7), 0b000111110010010100)

    def test_size_grows_with_the_text(self):
        self.assertEqual(len(qr_matrix("http://192.168.1.20:8642/dqix3ds.cia")), 29)   # version 3
        self.assertEqual(len(qr_matrix("x" * 200)), 57)                                 # version 10


if __name__ == "__main__":
    unittest.main()
