import struct
import sys
import unittest
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from dqix3ds.level5 import decompress, gpc_file, pac_picture  # noqa: E402


def stored(data: bytes) -> bytes:
    """Level-5 compression of kind 0: the prefix, then the bytes as they are."""
    return struct.pack("<I", len(data) << 3) + data


def gpc2(files: dict[str, bytes]) -> bytes:
    """A GPC2 archive holding files (each already compressed), with its file list stored."""
    blobs, entries, offset = b"", [], 0
    for name, data in files.items():
        data += bytes(-len(data) % 4)
        entries.append((zlib.crc32(name.encode()), offset // 4, len(data)))
        blobs += data
        offset += len(data)
    info = stored(b"".join(struct.pack("<III", *e) for e in sorted(entries)))
    info += bytes(-len(info) % 4)
    info_words = (0x14 + len(info)) // 4
    header = b"GPC2" + struct.pack("<HHHHHHI", len(files), 5, info_words, info_words, len(entries) * 3, 0, 0)
    return header + info + blobs


class Level5Test(unittest.TestCase):
    def test_lz_copies_back_references(self):
        # 3 literals, a copy of 6 bytes from 3 back, 1 literal (flags read from the high bit).
        data = struct.pack("<I", 10 << 3 | 1) + b"\x10abc\x30\x02d"
        self.assertEqual(decompress(data), b"abcabcabcd")

    def test_stored_data_is_returned_as_is(self):
        self.assertEqual(decompress(stored(b"hello")), b"hello")

    def test_unknown_kind_is_refused(self):
        with self.assertRaises(ValueError):
            decompress(struct.pack("<I", 4 << 3 | 2) + bytes(8))

    def test_gpc_finds_files_by_name(self):
        lz = struct.pack("<I", 6 << 3 | 1) + b"\x20xy\x10\x01"  # "xy" then "xyxy" (count 4, distance 2)
        archive = gpc2({"one.pac": stored(b"first"), "two.pac": lz})
        self.assertEqual(gpc_file(archive, "one.pac"), b"first")
        self.assertEqual(gpc_file(archive, "two.pac"), b"xyxyxy")
        with self.assertRaises(KeyError):
            gpc_file(archive, "three.pac")

    def test_pac_picture_follows_map_and_palette(self):
        tile = bytes(range(64))
        char = b"CHAR" + struct.pack("<HHHHI", 0x300, 1, 1, 0, len(tile)) + tile
        colors = [0] * 256
        colors[1] = 0x001F  # red
        colors[7] = 0x7C00  # blue
        palt = b"PALT" + struct.pack("<HHI", 1, 1, 0x200) + struct.pack("<256H", *colors)
        scrn = b"SCRN" + struct.pack("<HHHHI", 2, 1, 0, 0, 4) + struct.pack("<HH", 0, 1 << 10)  # tile 0, then mirrored
        width, height, rgb = pac_picture(b"pic.bncg\0" + char + b"pic.bncl\0" + palt + b"pic.bnsc\0" + scrn)
        self.assertEqual((width, height), (16, 8))
        pixel = lambda x, y: rgb[(y * width + x) * 3:(y * width + x) * 3 + 3]  # noqa: E731
        self.assertEqual(pixel(1, 0), b"\xff\x00\x00")   # index 1
        self.assertEqual(pixel(7, 0), b"\x00\x00\xff")   # index 7
        self.assertEqual(pixel(14, 0), b"\xff\x00\x00")  # mirrored tile: x 14 shows tile x 1
        self.assertEqual(pixel(0, 0), b"\x00\x00\x00")


if __name__ == "__main__":
    unittest.main()
