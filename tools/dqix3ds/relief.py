"""Geometry for the 3D banners (banner3d.py): from what the game or a picture gives to parts the
HOME Menu can show with one plain texture each.

- bake: triangles with repeated pictures and shaded vertices become triangles on a single texture
  that holds the shaded result (an atlas);
- outline, simplified: the edge of a cut-out picture, for the sides that give it thickness.
"""

from __future__ import annotations

import math
from collections import defaultdict
from dataclasses import dataclass, field

from .nds3d import Rgba, Triangle

Point = tuple[float, float]
Vertex = tuple[float, float, float, float, float]
Face = tuple[int, int, int]

_FLAT = 0.9    # triangles of a chart face the same way, within 25 degrees
_BORDER = 1    # texels kept around a chart: filtering reads them


def _minus(a, b):
    return a[0] - b[0], a[1] - b[1], a[2] - b[2]


def dot(a, b) -> float:
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]


def cross(a, b):
    return a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]


def normal(triangle: Triangle) -> tuple[tuple[float, float, float], float]:
    """Which way a triangle faces, and its area."""
    a, b, c = triangle.points
    n = cross(_minus(b, a), _minus(c, a))
    length = math.sqrt(dot(n, n))
    return ((n[0] / length, n[1] / length, n[2] / length), length / 2) if length > 1e-9 else ((0.0, 0.0, 0.0), 0.0)


@dataclass
class _Chart:
    """Neighboring triangles of the same picture, laid flat. flat: their corners, in units times
    the detail wanted there. same: the chart that looks the same, whose place it shares."""
    members: list[int]
    flat: list[tuple[Point, Point, Point]]
    width: float
    height: float
    detail: float
    same: "_Chart | None" = None
    x: int = 0
    y: int = 0


def _tightest(flat: list[tuple[Point, ...]]) -> tuple[list[tuple[Point, ...]], float, float]:
    """The same corners turned to fit in the smallest rectangle, lying down: (corners, width, height)."""
    best = None
    for angle in {round(math.atan2(f[(e + 1) % 3][1] - f[e][1], f[(e + 1) % 3][0] - f[e][0]) % (math.pi / 2), 3)
                  for f in flat for e in range(3)}:
        c, s = math.cos(angle), math.sin(angle)
        turned = [tuple((x * c + y * s, y * c - x * s) for x, y in f) for f in flat]
        left, low = (min(q[k] for f in turned for q in f) for k in (0, 1))
        width, height = max(q[0] for f in turned for q in f) - left, max(q[1] for f in turned for q in f) - low
        if best is None or width * height < best[0] - 1e-6:
            best = width * height, [tuple((x - left, y - low) for x, y in f) for f in turned], width, height
    _, flat, width, height = best
    if height > width:
        return [tuple((y, width - x) for x, y in f) for f in flat], height, width
    return flat, width, height


def _charts(triangles: list[Triangle], detail) -> list[_Chart]:
    facing = [normal(t) for t in triangles]

    def key(p):
        return round(p[0], 2), round(p[1], 2), round(p[2], 2)

    sides = defaultdict(list)
    for i, t in enumerate(triangles):
        k = [key(p) for p in t.points]
        for e in range(3):
            sides[id(t.picture), frozenset((k[e], k[(e + 1) % 3]))].append(i)
    free = {i for i in range(len(triangles)) if facing[i][1] > 0}
    out = []
    for seed in sorted(free, key=lambda i: -facing[i][1]):
        if seed not in free:
            continue
        free.discard(seed)
        members, queue, n = [seed], [seed], facing[seed][0]
        while queue:
            t = triangles[queue.pop()]
            k = [key(p) for p in t.points]
            for e in range(3):
                for other in sides[id(t.picture), frozenset((k[e], k[(e + 1) % 3]))]:
                    if other in free and dot(facing[other][0], n) > _FLAT:
                        free.discard(other)
                        members.append(other)
                        queue.append(other)
        p = triangles[seed].points
        along = _minus(p[1], p[0])
        size = math.sqrt(dot(along, along))
        along = along[0] / size, along[1] / size, along[2] / size
        across = cross(n, along)
        k = detail(n)
        members.sort()
        flat, width, height = _tightest([tuple((k * dot(q, along), k * dot(q, across)) for q in triangles[m].points)
                                         for m in members])
        out.append(_Chart(members, flat, width, height, k))
    looks: dict[tuple, _Chart] = {}
    for c in out:
        look = tuple((id(triangles[m].picture), tuple((round(x, 1), round(y, 1)) for x, y in f), triangles[m].texels,
                      tuple(round(v * 12) for color in triangles[m].colors for v in color))
                     for m, f in zip(c.members, c.flat))
        first = looks.setdefault(look, c)
        c.same = first if first is not c else None
    return out


def _placed(charts: list[_Chart], width: int, height: int, density: float) -> bool:
    """Lays the charts in rows, the highest first. False when they do not fit."""
    x = y = row = 0
    for c in sorted((c for c in charts if not c.same), key=lambda c: (-math.ceil(c.height * density), -c.width)):
        w, h = (max(1, math.ceil(size * density)) + 2 * _BORDER for size in (c.width, c.height))
        if x + w > width:
            x, y, row = 0, y + row, 0
        if w > width or y + h > height:
            return False
        c.x, c.y = x, y
        x, row = x + w, max(row, h)
    return True


@dataclass
class Baked:
    vertices: list[Vertex] = field(default_factory=list)
    faces: dict[int, Face] = field(default_factory=dict)  # by index of the triangle given
    pixels: list[Rgba] = field(default_factory=list)      # from the top row
    density: float = 0.0                                  # texels per unit


def _paint(t: Triangle, corners: list[Point], sums: list[list[float]], width: int, zoom: float) -> None:
    """Adds the shaded picture of a triangle to the texels it covers: red, green, blue, opaque, seen."""
    (ax, ay), (bx, by), (cx, cy) = corners
    area = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay)
    if abs(area) < 1e-9:
        return
    n = min(4, max(2, math.ceil(zoom)))
    (ua, va), (ub, vb), (uc, vc) = t.texels
    ca, cb, cc = t.colors
    at = t.picture.at if t.picture else lambda u, v: (255, 255, 255, 255)
    for y in range(int(min(ay, by, cy)), int(max(ay, by, cy)) + 1):
        for x in range(int(min(ax, bx, cx)), int(max(ax, bx, cx)) + 1):
            for j in range(n):
                py = y + (j + 0.5) / n
                for i in range(n):
                    px = x + (i + 0.5) / n
                    a = ((bx - px) * (cy - py) - (cx - px) * (by - py)) / area
                    b = ((cx - px) * (ay - py) - (ax - px) * (cy - py)) / area
                    c = 1 - a - b
                    if a < 0 or b < 0 or c < 0:
                        continue
                    total = sums[y * width + x]
                    total[4] += 1
                    r, g, bl, alpha = at(a * ua + b * ub + c * uc, a * va + b * vb + c * vc)
                    if alpha >= 128:
                        total[0] += r * (a * ca[0] + b * cb[0] + c * cc[0])
                        total[1] += g * (a * ca[1] + b * cb[1] + c * cc[1])
                        total[2] += bl * (a * ca[2] + b * cb[2] + c * cc[2])
                        total[3] += 1


def bake(triangles: list[Triangle], width: int, height: int, detail=lambda facing: 1.0) -> Baked:
    """One texture for all the triangles, as sharp as its size allows. detail: how sharp what faces
    a direction must be, compared with the rest."""
    charts = _charts(triangles, detail)
    low, high = 0.0, 64.0
    for _ in range(24):
        middle = (low + high) / 2
        low, high = (middle, high) if _placed(charts, width, height, middle) else (low, middle)
    if not _placed(charts, width, height, low):
        raise ValueError("texture trop petite pour le décor")
    out = Baked(density=low)
    sums = [[0.0] * 5 for _ in range(width * height)]
    for chart in charts:
        known: dict[tuple, int] = {}
        for m, flat in zip(chart.members, chart.flat):
            t = triangles[m]
            shown = chart.same or chart
            corners = [(shown.x + _BORDER + x * low, shown.y + _BORDER + y * low) for x, y in flat]
            if not chart.same:
                (ua, va), (ub, vb), (uc, vc) = t.texels
                drawn = abs((ub - ua) * (vc - va) - (uc - ua) * (vb - va)) / 2
                _paint(t, corners, sums, width, math.sqrt(drawn / max(1e-9, normal(t)[1])) / (low * chart.detail))
            face = []
            for p, (x, y) in zip(t.points, corners):
                vertex = (*p, x / width, 1 - y / height)
                face.append(known.setdefault(tuple(round(v, 4) for v in vertex), len(out.vertices)))
                if face[-1] == len(out.vertices):
                    out.vertices.append(vertex)
            out.faces[m] = tuple(face)
    colors: list[tuple | None] = [None] * (width * height)
    for i, (r, g, b, opaque, _) in enumerate(sums):
        if opaque:
            colors[i] = tuple(min(255, round(v / opaque)) for v in (r, g, b))
    for _ in range(3):  # around what is drawn: the colors next to it
        grown = list(colors)
        for i, c in enumerate(colors):
            if c is None:
                x = i % width
                near = [colors[k] for k, ok in ((i - 1, x), (i + 1, x + 1 < width), (i - width, i >= width),
                                                (i + width, i + width < len(colors))) if ok and colors[k]]
                if near:
                    grown[i] = tuple(sum(v) // len(near) for v in zip(*near))
        colors = grown
    out.pixels = [(*(c or (0, 0, 0)), round(255 * s[3] / s[4]) if s[4] else 0) for c, s in zip(colors, sums)]
    return out


# --- Cut-out pictures -------------------------------------------------------------------------

def outline(cover: list[list[float]]) -> list[list[Point]]:
    """The closed lines where a picture's opacity goes through one half, by marching squares.
    cover: 0 to 1, by row then column. Points are in pixels, y downwards, what is opaque is on the
    right of the way the lines run."""
    height, width = len(cover), len(cover[0])

    def value(x: int, y: int) -> float:
        return cover[y][x] if 0 <= x < width and 0 <= y < height else 0.0

    following: dict[tuple, tuple] = {}
    where: dict[tuple, Point] = {}
    for y in range(-1, height):
        for x in range(-1, width):
            corners = ((x, y), (x + 1, y), (x + 1, y + 1), (x, y + 1))
            values = [value(*c) for c in corners]
            inside = [v >= 0.5 for v in values]
            if all(inside) or not any(inside):
                continue
            entries, exits = {}, {}
            for e in range(4):
                f = (e + 1) % 4
                if inside[e] == inside[f]:
                    continue
                name = min(corners[e], corners[f]), max(corners[e], corners[f])
                k = (0.5 - values[e]) / (values[f] - values[e])
                where[name] = tuple(a + k * (b - a) + 0.5 for a, b in zip(corners[e], corners[f]))
                (exits if inside[e] else entries)[e] = name
            for e, name in exits.items():
                before = next(entries[(e - k) % 4] for k in range(1, 5) if (e - k) % 4 in entries)
                following[name] = before
    lines = []
    while following:
        start, current = next(iter(following.items()))
        line = [where[start]]
        del following[start]
        while current != start:
            line.append(where[current])
            current = following.pop(current)
        lines.append(line)
    return lines


def simplified(line: list[Point], error: float) -> list[Point]:
    """A closed line with fewer points, at most `error` away from the first one (Douglas-Peucker)."""
    def kept(first: int, last: int) -> list[int]:
        (ax, ay), (bx, by) = line[first % len(line)], line[last % len(line)]
        length = math.hypot(bx - ax, by - ay) or 1e-9
        worst, at = 0.0, 0
        for i in range(first + 1, last):
            x, y = line[i]
            away = abs((bx - ax) * (y - ay) - (by - ay) * (x - ax)) / length
            if away > worst:
                worst, at = away, i
        return kept(first, at) + kept(at, last) if worst > error else [first]

    far = max(range(len(line)), key=lambda i: math.dist(line[0], line[i]))
    return [line[i] for i in kept(0, far) + kept(far, len(line))]
