import math
import random
import struct
import sys
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from dqix3ds import banner3d  # noqa: E402
from dqix3ds.cgfx import (MAX_MESHES, MAX_MOVING, MAX_SIZE, MAX_TRIANGLES, Mesh, Node, Texture, build,
                          patricia)  # noqa: E402
from dqix3ds.nds3d import Picture, Triangle  # noqa: E402

BLANK = {"t": Texture(8, 8, [(0, 0, 0, 255)] * 64)}


def find(tree, names, name):
    """Looks a name up the way the console does."""
    width = max(map(len, names))
    key = int.from_bytes(name.encode().ljust(width, b"\0"), "little")
    parent, node = 0, tree[0][1]
    bit = lambda i: width * 8 if i == 0 else tree[i][0]  # noqa: E731
    while bit(parent) > bit(node):
        parent, node = node, tree[node][2] if key >> tree[node][0] & 1 else tree[node][1]
    return names[node - 1] if node else None


def names_in(data):
    """The names of the meshes' nodes, read back from the file by following its pointers."""
    u32 = lambda at: struct.unpack_from("<I", data, at)[0]  # noqa: E731
    to = lambda at: at + u32(at)  # noqa: E731
    models = to(0x20)
    model = to(models + 12 + 16 + 12)
    table = model + 0x30 + 36 + 96
    out = []
    for k in range(u32(table)):
        at = to(to(table + 4) + 4 * k) + 0x28 + 72
        name = to(at)
        out.append(data[name:data.index(b"\0", name)].decode())
    return out


class CgfxTest(unittest.TestCase):
    def mesh(self, count=1):
        return Mesh("t", [(0, 0, 0, 0, 0), (1, 0, 0, 1, 0), (0, 1, 0, 0, 1)], [(0, 1, 2)] * count)

    def model(self, *nodes, textures=None):
        return build([Node("root"), *nodes], textures or BLANK, 60)

    def test_dictionary_finds_every_name(self):
        for names in (["COMMON"], ["root", "scenery", "title"], [f"Meshes[{i}].IsVisible" for i in range(40)],
                      ["root", "sky", "observatory", "clouds", "title"], ["sky", "walls", "grounds", "leaves", "title"]):
            tree = patricia(names)
            self.assertEqual([find(tree, names, n) for n in names], names)

    def test_dictionary_refuses_a_name_twice(self):
        with self.assertRaises(ValueError):
            patricia(["a", "a"])

    def test_model_needs_a_single_root(self):
        with self.assertRaises(ValueError):
            build([Node("a"), Node("b", mesh=self.mesh())], BLANK, 60)

    def test_each_mesh_names_its_node(self):
        data = self.model(Node("one", "root", mesh=self.mesh()), Node("two", "root", mesh=self.mesh()))
        self.assertEqual(names_in(data), ["one", "two"])

    def test_a_node_can_always_face_the_viewer(self):
        turning, facing = (self.model(Node("one", "root", mesh=self.mesh(), faces=f)) for f in (False, True))
        self.assertEqual([(a, b) for a, b in zip(turning, facing) if a != b], [(0, 5)])

    def test_every_value_of_a_material_is_listed(self):
        """The likeliest reason why the HOME Menu crashed on our first files."""
        data = self.model(Node("one", "root", mesh=self.mesh()))
        for value in ("MaterialColor.Constant5", "TextureMappers[0].Sampler.BorderColor", "TextureMappers[0].Texture",
                      "FragmentOperation.BlendOperation.BlendColor", "TextureCoordinators[0].Scale",
                      "TextureCoordinators[0].Rotate", "TextureCoordinators[0].Translate"):
            self.assertIn(f'Materials["t"].{value}\0'.encode(), data)

    def test_what_the_home_menu_may_not_stand_is_refused(self):
        turn = {"ry": [0.0, 1.0, 0.0]}
        moving = [Node(f"n{i}", "root", mesh=self.mesh(), motion=turn) for i in range(MAX_MOVING + 1)]
        self.model(*moving[:-1])
        for bad in ([Node("empty", "root", motion=turn)], [Node("empty", "root")], moving,
                    [Node(f"n{i}", "root", mesh=self.mesh()) for i in range(MAX_MESHES + 1)],
                    [Node("many", "root", mesh=self.mesh(MAX_TRIANGLES + 1))],
                    [Node("facing", "root", mesh=self.mesh(), faces=True), Node("lost", "facing", mesh=self.mesh())],
                    [Node("tiny", "root", scale=(1.0, 0.001, 1.0), mesh=self.mesh())],
                    [Node("shrinks", "root", mesh=self.mesh(), motion={"sx": [1.0, 0.0, 1.0]})]):
            with self.assertRaises(ValueError):
                self.model(*bad)

    def test_heavy_textures_are_refused(self):
        node = Node("a", "root", mesh=self.mesh())
        sheet = Texture(256, 128, [(0, 0, 0, 255)] * 256 * 128)
        most = {"t": sheet, "u": sheet, "v": sheet, "w": Texture(128, 128, [(0, 0, 0, 255)] * 128 * 128)}  # 224 KiB
        self.model(node, textures=most)
        with self.assertRaises(ValueError):
            self.model(node, textures={**most, "x": Texture(8, 8, [(0, 0, 0, 255)] * 64)})

    def test_texture_of_the_wrong_size_is_refused(self):
        with self.assertRaises(ValueError):
            self.model(Node("a", "root", mesh=self.mesh()), textures={"t": Texture(8, 8, [(0, 0, 0, 255)] * 63)})

    def test_too_large_model_is_refused(self):
        with self.assertRaises(ValueError):
            self.model(Node("a", "root", mesh=self.mesh()),
                       textures={"t": Texture(512, 512, [(0, 0, 0, 255)] * 512 * 512)})

    def test_colors_and_transparency_reach_the_texture(self):
        for cut, white, clear in ((True, 0xFFFF, 0xFFF0), (False, 0xFFFF, 0xFFFF)):
            pixels = [(255, 255, 255, 255)] * 64
            pixels[1] = (255, 255, 255, 0)  # second pixel of the top row: second in the tile
            data = self.model(Node("a", "root", mesh=self.mesh()), textures={"t": Texture(8, 8, pixels, cut)})
            tile = struct.pack("<64H", *(clear if i == 1 else white for i in range(64)))
            self.assertIn(tile, data)


def whole(test, data):
    test.assertLessEqual(len(data), MAX_SIZE)
    test.assertEqual(data[:4], b"CGFX")
    test.assertEqual(struct.unpack_from("<I", data, 12)[0], len(data))
    size = struct.unpack_from("<I", data, 0x18)[0]
    test.assertEqual((data[0x14:0x18], data[0x14 + size:0x18 + size]), (b"DATA", b"IMAG"))
    test.assertEqual((0x14 + size + 8) % 128, 0)


def solid(pixels=(200, 150, 60, 255), cut=False, name="stone"):
    return Picture(name, 8, 8, [pixels] * 64, (True, True), cut=cut)


def wall(a, b, low, high, picture, both=False):
    """A standing rectangle from a to b (x, z), that faces the right of someone going from b to a."""
    p = [(a[0], low, a[1]), (b[0], low, b[1]), (b[0], high, b[1]), (a[0], high, a[1])]
    uv = [(0, 8), (8, 8), (8, 0), (0, 0)]
    return [Triangle(tuple(p[i] for i in f), tuple(uv[i] for i in f), ((1.0, 1.0, 1.0),) * 3, picture, both)
            for f in ((0, 1, 2), (0, 2, 3))]


class RomBannerTest(unittest.TestCase):
    """On made-up pictures and models: a plain block for the title, noise that changes with the hour
    around it, a tower of three walls."""

    def picture(self, seed, subtitle=0):
        rng = random.Random(seed)
        rgb = bytearray(rng.randrange(256) for _ in range(256 * 192 * 3))
        for y in range(30, 110):
            for x in range(40, 200):
                if y < 80 or y >= 90:  # the letters above, the subtitle below
                    color = (200, 120, 40) if y < 80 else (40, 90 + subtitle, 200)
                    rgb[(y * 256 + x) * 3:(y * 256 + x) * 3 + 3] = bytes(color)
        return bytes(rgb)

    def test_letters_and_emblem_are_cut_out(self):
        letters, emblem = banner3d.title_masks([self.picture(i) for i in range(3)], self.picture(0, subtitle=30))
        self.assertAlmostEqual(sum(m.bit_count() for m in letters), 50 * 160, delta=250)
        self.assertTrue(letters[50] >> 100 & 1 and emblem[100] >> 100 & 1)
        self.assertFalse(letters[50] >> 20 & 1 or letters[100] >> 100 & 1 or emblem[50] >> 100 & 1)

    def test_title_in_one_piece_without_another_language(self):
        letters, emblem = banner3d.title_masks([self.picture(i) for i in range(3)], None)
        self.assertTrue(letters[50] >> 100 & 1)
        self.assertFalse(any(emblem))

    def test_holes_are_filled_and_the_outside_is_not(self):
        ring = [0] * 20
        for y in range(5, 15):
            ring[y] = 0b1111111111 << 10 if y in (5, 14) else 1 << 10 | 1 << 19
        filled = banner3d._without_holes(ring)
        self.assertEqual(filled[9], 0b1111111111 << 10)
        self.assertEqual(filled[2], 0)

    def tower(self):
        stone = solid()
        return (wall((-5, 5), (5, 5), 20, 30, stone) + wall((5, 5), (5, -5), 20, 30, stone)
                + wall((-5, -5), (-5, 5), 20, 30, stone) + wall((-2, 6), (2, 6), 20, 23, solid(cut=True), both=True))

    def test_only_the_missing_side_is_closed(self):
        tower = self.tower()
        self.assertEqual(banner3d._closing(tower), [0, 1, 6, 7])

    def test_faces_whose_back_shows_are_found(self):
        stone = solid()
        closed = (wall((-5, 5), (5, 5), 20, 30, stone) + wall((5, 5), (5, -5), 20, 30, stone)
                  + wall((5, -5), (-5, -5), 20, 30, stone) + wall((-5, -5), (-5, 5), 20, 30, stone))

        def hollow(triangles):
            points = [p for t in triangles for p in t.points]
            return banner3d._hollow(points, [(i, i + 1, i + 2) for i in range(0, len(points), 3)])
        self.assertEqual(hollow(closed), [])
        self.assertEqual(hollow(closed[:4] + closed[6:]), [0, 1])  # the wall across the missing one

    def test_only_the_small_clouds_go_around(self):
        """The HOME Menu turns the model: the rest faces the viewer, on the axis."""
        with self.rom(), mock.patch.object(banner3d, "build", lambda nodes, textures, frames: nodes):
            root, *nodes = banner3d.rom_banner(mock.Mock(), "ja")
        self.assertTrue(all(n.faces and n.parent == root.name for n in nodes))
        self.assertEqual({n.name for n in nodes if n.position != (0.0, 0.0, 0.0)},
                         {f"puff{k}" for k in range(len(banner3d._PUFFS))})
        self.assertFalse(next(n for n in nodes if n.name == "title").motion)

    def rom(self):
        """What the banner reads in the ROM, made up."""
        hours = {w: (256, 192, self.picture(i)) for i, w in enumerate(banner3d.TITLE_PICTURES)}
        floor = Triangle(((-5, 30, 5), (5, 30, 5), (0, 30, -5)), ((0, 0), (8, 0), (4, 8)), ((1.0,) * 3,) * 3,
                         solid(), False)
        puffs = [Picture(n, 128, 128, [(255, 255, 255, 2 * y) for y in range(128) for _ in range(128)])
                 for n in ("x01m01sky02", "x01m01sky04")]
        places = {"X01": {"building": self.tower() + [floor]},
                  "X01M03": {"sky": [t for p in puffs for t in wall((0, 0), (1, 0), 0, 1, p)]}}
        return mock.patch.multiple(banner3d, title_picture=lambda rom, lang, when: hours[when],
                                   place=lambda rom, name: places[name])

    def test_banner_is_whole(self):
        with self.rom():
            for when in banner3d.TITLE_PICTURES:
                whole(self, banner3d.rom_banner(mock.Mock(), "ja", when))

    def test_sway_loops_without_a_jump(self):
        wave = banner3d._wave(0.3, 0.2, 1.0)
        self.assertAlmostEqual(wave[0], wave[-1])
        self.assertLess(max(wave), 1.0 + 0.3 + 1e-9)
        self.assertTrue(all(math.isfinite(v) for v in wave))


if __name__ == "__main__":
    unittest.main()
