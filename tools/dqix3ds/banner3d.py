"""The 3D banner: what the top screen shows when the application is selected on the HOME Menu.

rom_banner makes the scene at build time from the user's own ROM. The game's observatory, from its 3D
model, stands among the clouds, and small ones go around it; in front of it, the title of the title
screen, cut out of its picture and given a thickness. Nothing is drawn or stored here, and the result
stays in build/ like everything else that comes from the ROM.

The HOME Menu's camera stands at (0, 1, 44.8), looking towards -z with a 30 degree field of view:
40 x 24 units are visible at z = 0. What has z > 0 comes out of the screen in 3D.

The HOME Menu turns the model around the vertical axis x = z = 0. What must not turn faces the viewer
(Node.faces) and has its place in its vertices. The small clouds face the viewer too, but stand away
from the axis: the menu takes them around the observatory.
On photos taken with an application suspended behind the menu, only an ellipse of the screen shows the
model: 194 x 104 pixels from its center (200, 131). The title stays inside.
"""

from __future__ import annotations

import math

from .cgfx import Mesh, Node, Texture, build
from .level5 import gpc_file, pac_picture
from .nds3d import Picture, Triangle, place
from .relief import Point, bake, cross, dot, normal, outline, simplified
from .rom import NdsRom

FRAMES = 720  # 12 seconds
_KEYS = 24    # positions per loop of a moving part

Rgb = tuple[int, int, int]


def _wave(size: float, phase: float = 0.0, middle: float = 0.0) -> list[float]:
    """A regular sway over the loop."""
    return [middle + size * math.sin(math.tau * (i / _KEYS + phase)) for i in range(_KEYS + 1)]


def _sheet(mesh: Mesh, columns: int, rows: int, place, texture) -> None:
    """A curved sheet. place(u, v), texture(u, v): position and texture coordinates of a point,
    u from the left, v from the top."""
    for j in range(rows + 1):
        for i in range(columns + 1):
            u, v = i / columns, j / rows
            mesh.vertices.append((*place(u, v), *texture(u, v)))
    for j in range(rows):
        for i in range(columns):
            a = j * (columns + 1) + i
            mesh.triangles += [(a, a + columns + 1, a + columns + 2), (a, a + columns + 2, a + 1)]


def _placed(mesh: Mesh, scale: float, x: float, y: float, z: float) -> Mesh:
    """The mesh with its place in its vertices."""
    return Mesh(mesh.texture, [(scale * a + x, scale * b + y, scale * c + z, u, v) for a, b, c, u, v in mesh.vertices],
                mesh.triangles)


def _join(mesh: Mesh, part: Mesh) -> None:
    base = len(mesh.vertices)
    mesh.vertices += part.vertices
    mesh.triangles += [(a + base, b + base, c + base) for a, b, c in part.triangles]


# Pictures of the title screen by time of day (the game picks by the console's clock). Top screen:
# European and American versions, an archive per time of day, one picture per language in each
# (data/menu/bg_up.gp2: bg_up_en.pac...); Japanese version, one picture (bg_title_upper.pac).
TITLE_PICTURES = {"jour": "bg_up", "soir": "bg_up1", "nuit": "bg_up2"}
TITLE_PICTURES_JA = {"jour": "bg_title_upper", "soir": "bg_title_upper1", "nuit": "bg_title_upper2"}
_W, _H = 256, 192
_TITLE_ROWS = 132  # the copyright lines are below
# Change of a color over the day that still counts as the title: its letters do not change, its
# emblem is translucent.
_STILL, _EMBLEM_STILL = 14, 40

# The places of the game that are used: the observatory seen from afar, the clouds around its roof.
_OBSERVATORY, _CLOUDS = "X01", "X01M03"
_HIDDEN = 12.0  # of the observatory's 66 units of height: what is below is always behind the title
_TOWER = 256, 128  # size of the texture of its walls and grounds
_LEAVES = 80    # rows of the leaves in their texture, the clouds have the others
_LIGHTS = {"jour": (1.18, 1.18, 1.18), "soir": (1.12, 0.90, 0.72), "nuit": (0.56, 0.64, 0.92)}
_STARS = "x01m00sta01"  # a picture of the observatory's sky, at night


def title_picture(rom: NdsRom, lang: str, when: str) -> tuple[int, int, bytes]:
    """The title screen's top screen: width, height, RGB pixels."""
    if lang == "ja":
        return pac_picture(rom.file_by_path(f"data/menu/{TITLE_PICTURES_JA[when]}.pac"))
    name = TITLE_PICTURES[when]
    return pac_picture(gpc_file(rom.file_by_path(f"data/menu/{name}.gp2"), f"{name}_{lang}.pac"))


# Masks: one integer per row, bit x set where the pixel x is in the mask.

def _grown(mask: list[int], times: int = 1) -> list[int]:
    full = (1 << _W) - 1
    for _ in range(times):
        above, below = [0, *mask[:-1]], [*mask[1:], 0]
        mask = [(m | m << 1 | m >> 1 | a | b) & full for m, a, b in zip(mask, above, below)]
    return mask


def _inverse(mask: list[int]) -> list[int]:
    return [~m & (1 << _W) - 1 for m in mask]


def _closed(mask: list[int], size: int) -> list[int]:
    """Gaps up to twice the size filled, the outline unchanged."""
    return _inverse(_grown(_inverse(_grown(mask, size)), size))


def _without_holes(mask: list[int]) -> list[int]:
    free = _inverse(mask)
    edge = 1 | 1 << _W - 1
    outside = [f if y in (0, len(mask) - 1) else f & edge for y, f in enumerate(free)]
    while True:
        spread = [a & b for a, b in zip(_grown(outside), free)]
        if spread == outside:
            return _inverse(outside)
        outside = spread


def _smooth(mask: list[int]) -> list[int]:
    """The outline without its teeth: each pixel follows most of its 5x5 neighbors."""
    rows = [[m >> x & 1 for x in range(_W)] for m in mask]
    across = [[sum(r[max(0, x - 2):x + 3]) for x in range(_W)] for r in rows]
    return [sum(1 << x for x in range(_W) if sum(row[x] for row in across[max(0, y - 2):y + 3]) > 12)
            for y in range(len(mask))]


def _largest(mask: list[int]) -> list[int]:
    """The largest piece of the mask alone."""
    left, best, size = list(mask), [0] * len(mask), 0
    for y in range(len(mask)):
        while left[y]:
            piece = [0] * len(mask)
            piece[y] = left[y] & -left[y]
            while True:
                spread = [a & b for a, b in zip(_grown(piece), left)]
                if spread == piece:
                    break
                piece = spread
            left = [a & ~b for a, b in zip(left, piece)]
            area = sum(m.bit_count() for m in piece)
            if area > size:
                best, size = piece, area
    return best


def title_masks(pictures: list[bytes], other_language: bytes | None) -> tuple[list[int], list[int]]:
    """Where the title is in the top screen's picture: its letters, and the emblem with the subtitle.
    pictures: the same one at each time of day, the one to cut out first; only the scenery changes.
    other_language: only the subtitle changes. Without it (Japanese version, where the drawing is in
    one piece) everything is in the first mask."""
    first = pictures[0]
    sharp, still, words = ([0] * _TITLE_ROWS for _ in range(3))
    for y in range(_TITLE_ROWS):
        for x in range(_W):
            i = (y * _W + x) * 3
            change = max(sum(abs(p[i + k] - first[i + k]) for p in pictures[1:]) for k in range(3))
            sharp[y] |= (change <= _STILL) << x
            still[y] |= (change <= _EMBLEM_STILL) << x
            words[y] |= (other_language is not None and other_language[i:i + 3] != first[i:i + 3]) << x
    whole = _without_holes([a | b for a, b in zip(_closed(still, 4), _closed(words, 4))])
    if other_language is None:
        return _smooth(_largest(whole)), [0] * _TITLE_ROWS
    # Thin links to the emblem are cut before the largest piece is kept.
    solid = _without_holes(_closed(sharp, 1))
    core = _largest(_inverse(_grown(_inverse(solid), 3)))
    letters = _smooth([a & b for a, b in zip(_grown(core, 4), solid)])
    return letters, _smooth(_largest([a & ~b for a, b in zip(whole, _grown(letters))]))


def _cover(mask: list[int]) -> list[list[float]]:
    """The mask with a soft edge: how much of each pixel is covered."""
    rows = [[float(m >> x & 1) for x in range(_W)] for m in mask]
    for _ in range(2):
        rows = [[(r[max(0, x - 1)] + r[x] + r[min(_W - 1, x + 1)]) / 3 for x in range(_W)] for r in rows]
        rows = [[(a + b + c) / 3 for a, b, c in zip(rows[max(0, y - 1)], rows[y], rows[min(len(rows) - 1, y + 1)])]
                for y in range(len(rows))]
    return rows


class _Title:
    """The title's parts: pieces cut out of one picture, each a front with sides that go back."""
    WIDTH, HEIGHT = 24.4, 9.3  # the most for the whole picture and for its pieces, in units
    SIDES = 128   # colors kept along the sides of a piece
    BAND = 4      # rows of the sides' texture for each piece, from front to back

    def __init__(self, picture: list[Rgb], first: int, last: int) -> None:
        """first, last: rows of the picture that the pieces cover."""
        self.picture, self.middle = picture, (first + last) / 2
        self.unit = min(self.WIDTH / _W, self.HEIGHT / (last - first))
        self.height = (last - first) * self.unit
        self.front, self.sides = Mesh("title"), Mesh("title")
        self.pixels: list[tuple[int, int, int, int]] = []
        self.side_pixels: list[tuple[int, int, int, int]] = []

    def _at(self, x: float, y: float, z: float) -> tuple[float, float, float]:
        """A point of the picture on the title, which is curved: its middle comes forward."""
        return (x - _W / 2) * self.unit, (self.middle - y) * self.unit, z + 1.3 * (1 - (2 * x / _W - 1) ** 2)

    def add(self, mask: list[int], z: float, depth: float, colors: list[Rgb] | None = None) -> None:
        """Adds the piece of the picture that the mask covers, its front at z."""
        colors = colors or self.picture
        cover = _cover(mask)
        used = [y for y, row in enumerate(cover) if max(row) > 0]
        first, last = used[0], used[-1] + 1
        start = len(self.pixels) // _W
        for y in range(first, last):
            self.pixels += [(*colors[y * _W + x], round(255 * cover[y][x])) for x in range(_W)]
        sheet = Mesh("")
        _sheet(sheet, 24, 1, lambda u, v: self._at(u * _W, first + v * (last - first), z),
               lambda u, v: (u, start + v * (last - first)))
        _join(self.front, sheet)
        lines = [simplified(line, 0.4) for line in outline(cover) if len(line) > 12]
        self._add_sides(lines, colors, z, depth)

    def _add_sides(self, lines: list[list[Point]], colors: list[Rgb], z: float, depth: float) -> None:
        band = len(self.side_pixels) // self.SIDES
        total = sum(math.dist(a, b) for line in lines for a, b in zip(line, line[1:] + line[:1]))
        lights: list[list[float]] = [[] for _ in range(self.SIDES)]
        rim: dict[bool, list[Rgb]] = {True: [], False: []}  # warm and cold colors just inside the edge
        done = 0.0
        for line in lines:
            base = len(self.sides.vertices)
            for k, a in enumerate(line + line[:1]):
                for back in (0, 1):
                    self.sides.vertices.append((*self._at(*a, z - back * depth), (0.5 + done / total * (self.SIDES - 1))
                                                / self.SIDES, band + 0.5 + back * (self.BAND - 1)))
                if k == len(line):
                    break
                b = line[(k + 1) % len(line)]
                length = math.dist(a, b)
                out = (b[1] - a[1]) / length, (a[0] - b[0]) / length  # towards the outside, y downwards
                steps = max(1, round(length / total * self.SIDES * 2))
                for i in range(steps):
                    t = (i + 0.5) / steps
                    x, y = (int(p + t * (q - p) - 3.5 * o) for p, q, o in zip(a, b, out))
                    color = colors[min(_H - 1, max(0, y)) * _W + min(_W - 1, max(0, x))]
                    if min(color) < 170:  # not the white line around the title
                        rim[color[0] > color[2]].append(color)
                    lights[min(self.SIDES - 1, int((done + t * length) / total * self.SIDES))].append(
                        0.80 - 0.28 * out[1] - 0.12 * out[0])
                done += length
                f = base + 2 * k
                self.sides.triangles += [(f, f + 2, f + 3), (f, f + 3, f + 1)]
        most = max(rim.values(), key=len) or [(128, 128, 128)]
        metal = [sum(c[k] for c in most) / len(most) for k in range(3)]
        row, last = [], 0.8
        for light in lights:
            last = sum(light) / len(light) if light else last
            row.append(last)
        for k in range(self.BAND):
            fade = 1.2 - 0.7 * k / (self.BAND - 1)
            self.side_pixels += [(*(min(255, round(v * fade * light)) for v in metal), 255) for light in row]

    def finish(self) -> tuple[Mesh, Texture]:
        """The whole title and its texture: the fronts, and under them the sides."""
        clear = (0, 0, 0, 0)
        first = len(self.pixels) // _W + 2
        pixels = self.pixels + [clear] * (2 * _W)
        for i in range(0, len(self.side_pixels), self.SIDES):
            pixels += self.side_pixels[i:i + self.SIDES] + [clear] * (_W - self.SIDES)
        height = 1 << (len(pixels) // _W - 1).bit_length()
        pixels += [clear] * (_W * height - len(pixels))
        mesh = Mesh("title", [(x, y, z, u * self.SIDES / _W, 1 - (first + v) / height) for x, y, z, u, v in self.sides.vertices],
                    list(self.sides.triangles))
        _join(mesh, Mesh("title", [(x, y, z, u, 1 - v / height) for x, y, z, u, v in self.front.vertices],
                         self.front.triangles))
        return mesh, Texture(_W, height, pixels, cut=True)


def _spread_colors(picture: list[Rgb], known: list[int], wanted: list[int]) -> list[Rgb]:
    """The picture where `wanted` but not `known` takes the colors next to it."""
    colors = list(picture)
    while True:
        edge = [a & b & ~c for a, b, c in zip(_grown(known), wanted, known)]
        if not any(edge):
            return colors
        for y, m in enumerate(edge):
            while m:
                x = (m & -m).bit_length() - 1
                m &= m - 1
                near = [colors[b * _W + a] for a, b in ((x - 1, y), (x + 1, y), (x, y - 1), (x, y + 1))
                        if 0 <= a < _W and 0 <= b < len(known) and known[b] >> a & 1]
                colors[y * _W + x] = tuple(sum(v) // len(near) for v in zip(*near))
        known = [a | b for a, b in zip(known, edge)]


def _without_scenery(picture: list[Rgb], others: list[bytes], mask: list[int]) -> list[Rgb]:
    """The emblem is translucent: where the scenery changes behind it over the day, its own color
    replaces it."""
    inside = [y * _W + x for y, m in enumerate(mask) for x in range(_W) if m >> x & 1]
    change = {i: max(sum(abs(p[3 * i + k] - picture[i][k]) for p in others) for k in range(3)) for i in inside}
    own = [picture[i] for i in inside if change[i] <= _EMBLEM_STILL and picture[i][2] > picture[i][0] + 40]
    if not own:
        return picture
    plain = tuple(sum(c[k] for c in own) // len(own) for k in range(3))
    colors = list(picture)
    for i in inside:
        k = min(1.0, change[i] / (2 * _EMBLEM_STILL))
        colors[i] = tuple(round(a + (b - a) * k) for a, b in zip(picture[i], plain))
    return colors


def _rom_title(rom: NdsRom, lang: str, languages: tuple[str, ...]) -> _Title:
    tops = [title_picture(rom, lang, w) for w in TITLE_PICTURES]
    if any(t[:2] != (_W, _H) for t in tops):
        raise ValueError("écran titre de taille inattendue")
    other = next((l for l in languages if l != lang), None)
    letters, emblem = title_masks([t[2] for t in tops], title_picture(rom, other, "jour")[2] if other else None)
    if not any(letters):
        raise ValueError("titre introuvable dans l'écran titre")
    rgb = tops[0][2]
    picture = list(zip(rgb[0::3], rgb[1::3], rgb[2::3]))
    used = [y for y, m in enumerate(letters) if m] + [y for y, m in enumerate(emblem) if m]
    title = _Title(picture, min(used), max(used) + 1)
    title.add(letters, 0.0, 2.4)
    if any(emblem):  # goes on a little behind the letters
        behind = [e | a & b for e, a, b in zip(emblem, _grown(emblem, 7), letters)]
        clean = _without_scenery(picture, [t[2] for t in tops[1:]], emblem)
        title.add(behind, -1.4, 0.9, _spread_colors(clean, emblem, behind))
    return title


def _on(p, t: Triangle, n) -> bool:
    """Is the point on this triangle, that faces n?"""
    if abs(dot([a - b for a, b in zip(p, t.points[0])], n)) > 0.3:
        return False
    for a, b in zip(t.points, t.points[1:] + t.points[:1]):
        side, to = [y - x for x, y in zip(a, b)], [y - x for x, y in zip(a, p)]
        if dot(cross(side, to), n) < -1e-3:
            return False
    return True


def _closing(triangles: list[Triangle]) -> list[int]:
    """The game never shows the back of the observatory: it has none. Which triangles to repeat half a
    turn away to close it: the walls whose place there is empty."""
    walls = [(i, t, normal(t)[0]) for i, t in enumerate(triangles) if abs(normal(t)[0][1]) < 0.9]
    out = []
    for i, t, n in walls:
        x, y, z = (sum(p[k] for p in t.points) / 3 for k in range(3))
        if not any(n[0] * m[0] + n[2] * m[2] < -0.9 and _on((-x, y, -z), other, m) for _, other, m in walls):
            out.append(i)
    return out


def _hollow(points: list[tuple[float, float, float]], faces: list[tuple[int, int, int]]) -> list[int]:
    """Which faces show their back to somebody who walks around: straight behind them, one does not
    come out through another face. The game leaves out sides of the pillars that it never shows."""
    solid = []
    for face in faces:
        a, b, c = (points[i] for i in face)
        ab, ac = [q - p for p, q in zip(a, b)], [q - p for p, q in zip(a, c)]
        n = cross(ab, ac)
        length = math.sqrt(dot(n, n)) or 1.0
        solid.append((a, ab, ac, [v / length for v in n], min(a[1], b[1], c[1]), max(a[1], b[1], c[1])))
    out = []
    for i, (a, ab, ac, n, _, _) in enumerate(solid):
        start = [p + (q + r) / 3 for p, q, r in zip(a, ab, ac)]
        way = [-n[0], -n[1], -n[2]] if abs(n[1]) > 0.9 else [-n[0], 0.0, -n[2]]
        nearest, leaves = 1e9, False
        for j, (b, bc, bd, m, low, high) in enumerate(solid):
            if j == i or not way[1] and not low <= start[1] <= high:
                continue
            across = cross(way, bd)
            det = dot(bc, across)
            if abs(det) < 1e-9:
                continue
            to = [p - q for p, q in zip(start, b)]
            u = dot(to, across) / det
            if not -1e-6 <= u <= 1 + 1e-6:
                continue
            side = cross(to, bc)
            v = dot(way, side) / det
            far = dot(bd, side) / det
            if v >= -1e-6 and u + v <= 1 + 1e-6 and 1e-4 < far < nearest:
                nearest, leaves = far, dot(m, way) > 0
        if not leaves:
            out.append(i)
    return out


def _observatory(name: str, triangles: list[Triangle], width: int, height: int) -> tuple[Mesh, list]:
    """A part of the observatory, closed all around, and the pixels of its texture."""
    def both_sides(t: Triangle) -> bool:
        return t.both_sides or bool(t.picture and t.picture.cut)  # leaves are seen through each other
    # Ceilings are hardly seen, grounds are seen from the side: they need fewer details than walls.
    baked = bake(triangles, width, height, lambda n: 0.4 if n[1] < -0.8 else 0.6 if n[1] > 0.8 else 1.0)
    mesh = Mesh(name, list(baked.vertices))
    turned: dict[int, int] = {}

    def half_turn(i: int) -> int:
        if i not in turned:
            x, y, z, u, v = baked.vertices[i]
            turned[i] = len(mesh.vertices)
            mesh.vertices.append((-x, y, -z, u, v))
        return turned[i]

    faces = [(i, f) for i, f in baked.faces.items()]
    faces += [(i, tuple(map(half_turn, baked.faces[i]))) for i in _closing(triangles) if i in baked.faces]
    for i, (a, b, c) in faces:
        mesh.triangles.append((a, b, c))
        if both_sides(triangles[i]):
            mesh.triangles.append((c, b, a))
    one_sided = [f for i, f in faces if not both_sides(triangles[i])]
    mesh.triangles += [one_sided[i][::-1] for i in _hollow([v[:3] for v in mesh.vertices], one_sided)]
    return mesh, baked.pixels


def _over(back: Rgb, front: tuple[int, int, int, int], strength: float = 1.0) -> Rgb:
    k = front[3] / 255 * strength
    return tuple(round(b + (f - b) * k) for b, f in zip(back, front))


def _tinted(p, light) -> tuple[int, int, int, int]:
    return (*(min(255, round(v * k)) for v, k in zip(p, light)), p[3])


def _sky_colors(rom: NdsRom, lang: str, when: str) -> tuple[Rgb, Rgb]:
    """The colors of the title screen's sky at this time of day, low and high: on its right half, the
    observatory is on the left."""
    rgb = title_picture(rom, lang, when)[2]
    out = []
    for first in (_TITLE_ROWS - 8, 0):
        rows = [rgb[(y * _W + _W // 2) * 3:(y + 1) * _W * 3] for y in range(first, first + 6)]
        out.append(tuple(sum(sum(r[k::3]) for r in rows) // (6 * _W // 2) for k in range(3)))
    return out[0], out[1]


def _cloud_bank(clouds: Picture, behind: Rgb, light) -> list[tuple[int, int, int, int]]:
    """The heaped clouds at the bottom of the picture as a solid bank, 48 rows. What was
    translucent takes the color of the sky, which shades them."""
    top, rows, width = 78, 48, clouds.width
    solid = [[0.0] * width for _ in range(rows)]
    for y in range(rows):
        for x in range(width):
            around = [clouds.pixels[min(clouds.height - 1, top + y + j) * width + (x + i) % width][3]
                      for j in (-1, 0, 1) for i in (-2, -1, 0, 1, 2)]
            solid[y][x] = 1.4 * sum(around) / len(around)
    # From the bottom up to the first gap: the streaks above are left out.
    cover = [255.0] * width
    covers = [cover] * rows
    for y in range(rows - 9, -1, -1):
        cover = [min(c, max(solid[k][x] for k in range(max(0, y - 1), y + 3))) for x, c in enumerate(cover)]
        cover = [min(255.0, sum(cover[(x + k) % width] for k in range(-3, 4)) / 7) for x in range(width)]
        covers[y] = cover if y > 1 else [0.0] * width
    # Its outline in round heaps: no cliff, no notch.
    bump = 14
    tops = [sum(row[x] > 127 for row in covers) for x in range(width)]
    tops = [max(tops[(x + d) % width] - bump + math.sqrt(bump ** 2 - d ** 2) for d in range(-bump, bump + 1))
            for x in range(width)]
    out = []
    for y in range(rows):
        white = 0.75 - 0.45 * y / rows  # lit from above
        for x in range(width):
            shade = _over(behind, _tinted(clouds.pixels[(top + y) * width + x], light))
            color = (round(v + (255 * min(1.0, k) - v) * white) for v, k in zip(shade, light))
            out.append((*color, round(255 * min(1.0, max(0.0, (tops[x] - (rows - y) + 2) / 3)))))
    return out


def _cloud_place(u: float, v: float) -> tuple[float, float]:
    """A point of the bank of clouds in the leaves' texture."""
    return (0.5 + 127 * u) / 128, 1 - (_LEAVES + 0.5 + 47 * v) / 128


def _bank(tile: float, height: float, y: float, z: float) -> Mesh:
    """A bank of clouds wider than the screen, made of the same tile."""
    bank = Mesh("leaves")
    for k in range(-3, 4):
        part = Mesh("")
        _sheet(part, 1, 1, lambda u, v: ((k + u - 0.5) * tile, y + (0.5 - v) * height, z), _cloud_place)
        _join(bank, part)
    return bank


def _puff(clouds: Picture, behind: Rgb, light) -> Texture:
    """A small cloud on its own: the heap of the game's picture, cut into an oval."""
    width, height, left, top = 128, 64, 34, 80
    pixels = []
    for y in range(height):
        for x in range(width):
            a, b = 2 * (x + 0.5) / width - 1, 2 * (y + 0.5) / height - 1
            p = clouds.pixels[int(top + y * 40 / height) * clouds.width + int(left + x * 94 / width) % clouds.width]
            # Flat below, heaped above; the picture's own light and shade make the edge uneven.
            far = a * a + (b - 0.25) ** 2 * (2.6 if b > 0.25 else 1.0)
            cover = min(1.0, max(0.0, 1.55 - 1.7 * far + 0.9 * (p[3] / 255 - 0.6)))
            white = 0.55 - 0.35 * (b + 1) / 2
            color = (round(v + (255 * min(1.0, k) - v) * white) for v, k in zip(_over(behind, _tinted(p, light)), light))
            pixels.append((*color, round(255 * cover)))
    return Texture(width, height, pixels, cut=True)


def _sky(stars: Picture | None, clouds: dict[str, Picture], colors: tuple[Rgb, Rgb], light) -> Texture:
    """The sky: its colors, the game's stars at night, its clouds down to the horizon and below."""
    low, high = colors
    width, height, horizon = 128, 128, 84
    far, sea = clouds["x01m01sky02"], clouds["x01m01sky04"]
    pixels = []
    for y in range(height):
        k = min(1.0, max(0.0, (horizon - y) / horizon)) ** 0.8
        plain = tuple(round(a + (b - a) * k) for a, b in zip(low, high))
        for x in range(width):
            c = _over(plain, stars.at(x, y), k) if stars else plain
            for picture, row, strength in ((far, y - horizon + far.height - 2, 0.9), (sea, y - horizon + 8, 0.95)):
                if 0 <= row < picture.height:
                    c = _over(c, _tinted(picture.pixels[row * picture.width + x % picture.width], light), strength)
            pixels.append((*c, 255))
    return Texture(width, height, pixels)


# Small clouds around the tower, above the title: angle (turns), distance, height, width.
_PUFFS = [(0.02, 11.0, 5.2, 4.6), (0.21, 12.5, 3.2, 5.8), (0.44, 10.5, 4.6, 4.2), (0.63, 12.0, 5.4, 5.0), (0.82, 11.5, 2.9, 4.6)]


def rom_banner(rom: NdsRom, lang: str, when: str = "jour", languages: tuple[str, ...] = ()) -> bytes:
    """The observatory and the title of the game, from the ROM (CGFX). languages: of the ROM's title
    screen."""
    light = _LIGHTS[when]
    models = place(rom, _OBSERVATORY)
    building = [t for t in next(iter(models.values())) if max(p[1] for p in t.points) > _HIDDEN]
    stars = next((t.picture for ts in models.values() for t in ts if t.picture and t.picture.name == _STARS), None)
    clouds = {t.picture.name: t.picture for ts in place(rom, _CLOUDS).values() for t in ts if t.picture}

    def lit(pixels) -> list[tuple[int, int, int, int]]:
        return [_tinted(p, light) for p in pixels]

    def cut(t: Triangle) -> bool:
        return bool(t.picture and t.picture.cut)

    # Each texture is shared by all it can serve: cgfx.py limits their weight.
    tower, stone = _observatory("tower", [t for t in building if not cut(t)], *_TOWER)
    leaves, green = _observatory("leaves", [t for t in building if cut(t)], 128, _LEAVES)
    leaves.vertices = [(x, y, z, u, 1 - (1 - v) * _LEAVES / 128) for x, y, z, u, v in leaves.vertices]
    colors = _sky_colors(rom, lang, when)
    green = lit(green) + _cloud_bank(clouds["x01m01sky02"], colors[0], light)
    title = _rom_title(rom, lang, languages)
    whole, letters = title.finish()

    tower, leaves = (_placed(m, 0.32, 0.0, -9.2, 0.0) for m in (tower, leaves))
    whole = _placed(whole, 1.0, 0.0, -8.0 + title.height / 2, 9.2)
    sky = Mesh("sky")
    _sheet(sky, 1, 1, lambda u, v: ((u - 0.5) * 84, (0.5 - v) * 46, -34.0), lambda u, v: (u, 1 - v))
    floating = {"py": _wave(0.22)}  # the observatory is in the sky
    textures = {"sky": _sky(stars if when == "nuit" else None, clouds, colors, light),
                "tower": Texture(*_TOWER, lit(stone)), "leaves": Texture(128, 128, green, cut=True), "title": letters,
                "puff": _puff(clouds["x01m01sky02"], colors[0], light)}
    nodes = [
        Node("root"),
        Node("sky", "root", mesh=sky, faces=True),
        Node("far", "root", mesh=_bank(24.0, 13.0, -10.5, -25.0), faces=True),
        Node("observatory", "root", mesh=tower, motion=floating, faces=True),
        Node("leaves", "root", mesh=leaves, motion=floating, faces=True),
        Node("near", "root", mesh=_bank(24.0, 6.6, -9.0, 6.8), motion={"py": _wave(0.15, 0.4)}, faces=True),
    ]
    for k, (angle, away, y, width) in enumerate(_PUFFS):
        puff = Mesh("puff")
        _sheet(puff, 1, 1, lambda u, v: ((u - 0.5) * width, (0.5 - v) * width / 2, 0.0), lambda u, v: (u, 1 - v))
        spot = away * math.sin(math.tau * angle), y, away * math.cos(math.tau * angle)
        nodes.append(Node(f"puff{k}", "root", spot, mesh=puff, faces=True))
    nodes.append(Node("title", "root", mesh=whole, faces=True))
    return build(nodes, textures, FRAMES)
