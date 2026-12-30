import struct
import sys
import unittest
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from dqix3ds.cia import CBMD_SLOTS, merge_banners, png_rgba, silent_wav  # noqa: E402


def fake_bnr(picture: bytes, sound: bytes) -> bytes:
    """A banner laid out like bannertool's: header, picture in the common slot, sound 16-aligned."""
    header = bytearray(0x88)
    header[:4] = b"CBMD"
    struct.pack_into("<I", header, 8, 0x88)
    body = picture + bytes(-(0x88 + len(picture)) % 0x10)
    struct.pack_into("<I", header, 0x84, 0x88 + len(body))
    return bytes(header) + body + sound


class CiaTest(unittest.TestCase):
    def test_merged_banner_points_each_language_to_its_picture(self):
        sound = b"CWAV" + bytes(12)
        pictures = {lang: lang.encode() * (5 + i) for i, lang in enumerate(CBMD_SLOTS)}
        merged = merge_banners({lang: fake_bnr(p, sound) for lang, p in pictures.items()})
        self.assertEqual(merged[:4], b"CBMD")
        offsets = struct.unpack_from("<14I", merged, 8)
        for lang, picture in pictures.items():
            for slot in CBMD_SLOTS[lang]:
                self.assertEqual(merged[offsets[slot]:offsets[slot] + len(picture)], picture)
                self.assertTrue(offsets[slot] == 0x88 or offsets[slot] % 0x10 == 0)
        used = {slot for slots in CBMD_SLOTS.values() for slot in slots}
        self.assertTrue(all(offsets[s] == 0 for s in range(14) if s not in used))
        sound_at = struct.unpack_from("<I", merged, 0x84)[0]
        self.assertEqual(sound_at % 0x10, 0)
        self.assertEqual(merged[sound_at:], sound)

    def test_png_holds_the_pixels(self):
        rgba = bytes(range(2 * 3 * 4))
        png = png_rgba(2, 3, rgba)
        self.assertEqual(png[:8], b"\x89PNG\r\n\x1a\n")
        width, height, depth, color = struct.unpack_from(">IIBB", png, 16)
        self.assertEqual((width, height, depth, color), (2, 3, 8, 6))
        idat_len = struct.unpack_from(">I", png, 33)[0]
        self.assertEqual(png[37:41], b"IDAT")
        raw = zlib.decompress(png[41:41 + idat_len])
        self.assertEqual(raw, b"".join(b"\0" + rgba[y * 8:(y + 1) * 8] for y in range(3)))
        self.assertEqual(png[-8:-4], b"IEND")

    def test_wav_header_matches_data(self):
        wav = silent_wav(0.1, 8000)
        self.assertEqual((wav[:4], wav[8:12]), (b"RIFF", b"WAVE"))
        self.assertEqual(struct.unpack_from("<I", wav, 4)[0], len(wav) - 8)
        self.assertEqual(struct.unpack_from("<H", wav, 22)[0], 2)  # stereo
        self.assertEqual(struct.unpack_from("<I", wav, 40)[0], 3200)
        self.assertEqual(len(wav), 44 + 3200)


if __name__ == "__main__":
    unittest.main()
