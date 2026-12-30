import math
import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from dqix3ds import nds3d, relief  # noqa: E402
from dqix3ds.nds3d import Picture, Triangle  # noqa: E402

WHITE = ((1.0, 1.0, 1.0),) * 3


def commands(*list_of):
    """A list for the 3D chip: four commands packed in a word, then their parameters."""
    out = b""
    for k in range(0, len(list_of), 4):
        group = list_of[k:k + 4]
        out += bytes(c for c, *_ in group).ljust(4, b"\0")
        out += b"".join(struct.pack("<I", p & 0xFFFFFFFF) for _, *ps in group for p in ps)
    return out


def point(x, y, z):
    x, y, z = (round(v * 4096) & 0xFFFF for v in (x, y, z))
    return 0x23, x | y << 16, z


class ReaderTest(unittest.TestCase):
    def test_lz77(self):
        # 3 literals, then a copy of 6 bytes, 3 back
        self.assertEqual(nds3d.lz77(bytes([0x10, 9, 0, 0, 0x10]) + b"abc" + bytes([0x30, 2])), b"abcabcabc")

    def test_lz77_refuses_a_copy_from_before_the_start(self):
        with self.assertRaises(ValueError):
            nds3d.lz77(bytes([0x10, 9, 0, 0, 0x80, 0x30, 2]))

    def test_archive(self):
        packed = bytes([0x10, 3, 0, 0, 0]) + b"xyz"
        files = [b"plain", packed]
        table = b"BTAF" + struct.pack("<II", 12 + 16, 2) + struct.pack("<4I", 0, 5, 8, 8 + len(packed))
        names = b"BTNF" + struct.pack("<I", 8)
        data = files[0].ljust(8, b"\0") + files[1]
        narc = (b"NARC" + struct.pack("<HHIHH", 0xFFFE, 1, 0, 16, 3) + table + names
                + b"GMIF" + struct.pack("<I", 8 + len(data)) + data)
        self.assertEqual(nds3d.archive_files(narc), [b"plain", b"xyz"])

    def test_quad_becomes_two_triangles_that_face_the_same_way(self):
        square = [point(0, 0, 0), point(1, 0, 0), point(1, 1, 0), point(0, 1, 0)]
        texel = 0x22, (16 * 8) | (16 * 4) << 16
        out = nds3d._run_commands(commands((0x40, 1), (0x20, 31), texel, *square, (0x41,)), nds3d._IDENTITY, {})
        self.assertEqual(len(out), 2)
        for face in out:
            points, texels, colors = zip(*face)
            self.assertEqual(relief.normal(Triangle(points, texels, colors, None, False))[0], (0.0, 0.0, 1.0))
            self.assertEqual((texels[0], colors[0]), ((8.0, 4.0), (1.0, 0.0, 0.0)))

    def test_node_at_rest_and_moved(self):
        self.assertEqual(nds3d._node_matrix(struct.pack("<Hh", 7, 0), 0), nds3d._IDENTITY)
        moved = nds3d._node_matrix(struct.pack("<Hh3i", 6, 0, 4096, 8192, -4096), 0)
        self.assertEqual([row[3] for row in moved], [1.0, 2.0, -1.0])

    def test_picture_goes_on_past_its_edges(self):
        pixels = [(x, 0, 0, 255) for x in range(8)] * 8
        self.assertEqual(Picture("", 8, 8, pixels).at(9, 0)[0], 7)
        self.assertEqual(Picture("", 8, 8, pixels, (True, True)).at(9, 0)[0], 1)
        self.assertEqual(Picture("", 8, 8, pixels, (True, True), (True, True)).at(9, 0)[0], 6)
        self.assertEqual(Picture("", 8, 8, pixels, (True, True)).at(-1, 0)[0], 7)


class BakeTest(unittest.TestCase):
    def square(self, z, picture, colors=WHITE):
        p, uv = [(0, 0, z), (4, 0, z), (4, 4, z), (0, 4, z)], [(0, 8), (8, 8), (8, 0), (0, 0)]
        return [Triangle(tuple(p[i] for i in f), tuple(uv[i] for i in f), colors, picture, False)
                for f in ((0, 1, 2), (0, 2, 3))]

    def test_each_corner_shows_its_part_of_the_picture(self):
        corners = [(255, 0, 0, 255), (0, 255, 0, 255), (0, 0, 255, 255), (255, 255, 0, 255)]
        picture = Picture("", 8, 8, [corners[y // 4 * 2 + x // 4] for y in range(8) for x in range(8)])
        faces = self.square(0, picture)
        baked = relief.bake(faces, 32, 32)
        self.assertEqual(len(baked.vertices), 4)
        for (x, y), color in (((0.5, 3.5), corners[0]), ((3.5, 3.5), corners[1]), ((0.5, 0.5), corners[2]),
                              ((3.5, 0.5), corners[3])):
            # Texture coordinates are linear on the square: found from three of its corners.
            v = {p[:2]: p[3:] for p in baked.vertices}
            u, w = (v[0, 0][k] + (v[4, 0][k] - v[0, 0][k]) * x / 4 + (v[0, 4][k] - v[0, 0][k]) * y / 4 for k in (0, 1))
            self.assertEqual(baked.pixels[int((1 - w) * 32) * 32 + int(u * 32)], color)

    def test_shade_of_the_vertices_is_in_the_texture(self):
        picture = Picture("", 8, 8, [(200, 200, 200, 255)] * 64)
        baked = relief.bake(self.square(0, picture, ((0.5, 0.5, 0.5),) * 3), 16, 16)
        self.assertEqual({p[:3] for p in baked.pixels if p[3] == 255}, {(100, 100, 100)})

    def test_same_looking_parts_share_their_place(self):
        picture = Picture("", 8, 8, [(9, 9, 9, 255)] * 64)
        one, two = relief.bake(self.square(0, picture), 32, 32), relief.bake(
            self.square(0, picture) + self.square(9, picture), 32, 32)
        self.assertAlmostEqual(one.density, two.density, places=3)
        self.assertEqual(len(two.vertices), 8)


class OutlineTest(unittest.TestCase):
    def cover(self, inside):
        return [[1.0 if inside(x, y) else 0.0 for x in range(20)] for y in range(20)]

    @staticmethod
    def area(line):
        return sum(a[0] * b[1] - b[0] * a[1] for a, b in zip(line, line[1:] + line[:1])) / 2

    def test_square_with_a_hole(self):
        lines = relief.outline(self.cover(
            lambda x, y: 4 <= x < 16 and 4 <= y < 16 and not (8 <= x < 12 and 8 <= y < 12)))
        self.assertEqual(len(lines), 2)
        outside, hole = sorted((self.area(line) for line in lines), key=abs, reverse=True)
        self.assertAlmostEqual(abs(outside), 144, delta=2)
        self.assertAlmostEqual(abs(hole), 16, delta=2)
        self.assertLess(outside * hole, 0)  # they turn opposite ways: what is opaque stays on the right

    def test_simplified_stays_close(self):
        line, = relief.outline(self.cover(lambda x, y: (x - 10) ** 2 + (y - 9) ** 2 < 50))
        short = relief.simplified(line, 0.6)
        self.assertLess(len(short), len(line) / 2)

        def away(p, a, b):
            dx, dy = b[0] - a[0], b[1] - a[1]
            t = min(1, max(0, ((p[0] - a[0]) * dx + (p[1] - a[1]) * dy) / (dx * dx + dy * dy)))
            return math.dist(p, (a[0] + t * dx, a[1] + t * dy))

        for p in line:
            self.assertLessEqual(min(away(p, a, b) for a, b in zip(short, short[1:] + short[:1])), 0.6 + 1e-9)


if __name__ == "__main__":
    unittest.main()
