"""The DS's 3D models and textures, as the game stores its places, read from the user's own ROM.

A place is two archives (NARC), whose files are compressed by the DS BIOS's LZ77:
- data/map/<name>.amdj: its models (BMD0): matrices, materials, and the geometry as lists of
  commands for the DS's 3D chip;
- data/map/<name>.ambl: their textures and palettes (BTX0).
The game draws its places without lights: shadows are in the colors of the vertices.

Used to build the HOME Menu banner (banner3d.py). The commands and texture formats of the 3D chip
are described by GBATEK. What a banner does not need is left out: animations, lights, effects.
"""

from __future__ import annotations

import struct
from dataclasses import dataclass, field

from .rom import NdsRom

Vec3 = tuple[float, float, float]
Matrix = list[list[float]]
Rgba = tuple[int, int, int, int]


@dataclass(eq=False)
class Picture:
    """A decoded texture, pixels from the top row, and how it goes on past its edges."""
    name: str
    width: int
    height: int
    pixels: list[Rgba]
    repeat: tuple[bool, bool] = (False, False)
    mirror: tuple[bool, bool] = (False, False)
    cut: bool = False  # some of its pixels are transparent

    def at(self, u: float, v: float) -> Rgba:
        x, y = int(u // 1), int(v // 1)
        w, h = self.width, self.height
        if self.repeat[0]:
            x = 2 * w - 1 - x % (2 * w) if self.mirror[0] and x % (2 * w) >= w else x % w
        if self.repeat[1]:
            y = 2 * h - 1 - y % (2 * h) if self.mirror[1] and y % (2 * h) >= h else y % h
        return self.pixels[min(h - 1, max(0, y)) * w + min(w - 1, max(0, x))]


@dataclass
class Triangle:
    """Counter-clockwise seen from the front. texels: in pixels of the picture, from its top left."""
    points: tuple[Vec3, Vec3, Vec3]
    texels: tuple[tuple[float, float], ...]
    colors: tuple[Vec3, Vec3, Vec3]
    picture: Picture | None
    both_sides: bool


@dataclass
class _Material:
    texture: str = ""
    palette: str = ""
    attributes: int = 0
    wrapping: int = 0


@dataclass
class _Textures:
    """Where each texture and palette is: (file, offset of its TEX0 block, value of its entry)."""
    textures: dict[str, tuple[bytes, int, int]] = field(default_factory=dict)
    palettes: dict[str, tuple[bytes, int, int]] = field(default_factory=dict)


def _u16(d: bytes, at: int) -> int:
    return struct.unpack_from("<H", d, at)[0]


def _u32(d: bytes, at: int) -> int:
    return struct.unpack_from("<I", d, at)[0]


def _fixed(d: bytes, at: int, count: int) -> tuple[float, ...]:
    """Fixed-point numbers on 32 bits, 12 of them after the point."""
    return tuple(v / 4096 for v in struct.unpack_from(f"<{count}i", d, at))


def _signed(value: int, bits: int) -> int:
    value &= (1 << bits) - 1
    return value - (1 << bits) if value >> bits - 1 else value


# --- Archives ---------------------------------------------------------------------------------

def lz77(data: bytes) -> bytes:
    """Decompresses the DS BIOS's LZ77: 0x10, the size on 24 bits, then flags and data."""
    if data[0] != 0x10:
        raise ValueError("pas des données LZ77 de la DS")
    size = int.from_bytes(data[1:4], "little")
    out = bytearray()
    i = 4
    while len(out) < size:
        flags = data[i]
        i += 1
        for bit in range(8):
            if len(out) >= size:
                break
            if flags & 0x80 >> bit:
                count, distance = (data[i] >> 4) + 3, ((data[i] & 0xF) << 8 | data[i + 1]) + 1
                i += 2
                if distance > len(out):
                    raise ValueError("données LZ77 invalides")
                for _ in range(count):
                    out.append(out[-distance])
            else:
                out.append(data[i])
                i += 1
    return bytes(out[:size])


def archive_files(data: bytes) -> list[bytes]:
    """The files of a NARC archive, decompressed when they are compressed."""
    if data[:4] != b"NARC":
        raise ValueError("pas une archive NARC")
    table = _u16(data, 12)
    names = table + _u32(data, table + 4)
    first = names + _u32(data, names + 4) + 8
    out = []
    for k in range(_u32(data, table + 8)):
        start, end = struct.unpack_from("<II", data, table + 12 + 8 * k)
        content = data[first + start:first + end]
        try:
            content = lz77(content) if content[:1] == b"\x10" else content
        except (ValueError, IndexError):
            pass  # a file that only starts like compressed data
        out.append(content)
    return out


def _entries(d: bytes, at: int) -> list[tuple[str, int]]:
    """A dictionary of the format: names, and where the value of each one is."""
    values = at + _u16(d, at + 6)
    unit, names = _u16(d, values), values + _u16(d, values + 2)
    return [(d[names + 16 * i:names + 16 * i + 16].split(b"\0")[0].decode("latin-1"), values + 4 + unit * i)
            for i in range(d[at + 1])]


# --- Textures ---------------------------------------------------------------------------------

def _find_textures(d: bytes, found: _Textures) -> None:
    for k in range(_u16(d, 14)):
        block = _u32(d, 16 + 4 * k)
        if d[block:block + 4] == b"TEX0":
            for name, at in _entries(d, block + _u16(d, block + 0x0E)):
                found.textures[name] = d, block, _u32(d, at)
            for name, at in _entries(d, block + _u16(d, block + 0x34)):
                found.palettes[name] = d, block, _u16(d, at)


def _color(value: int, alpha: int = 255) -> Rgba:
    r, g, b = ((value >> s & 31) << 3 | (value >> s & 31) >> 2 for s in (0, 5, 10))
    return r, g, b, alpha


def _blocks(d: bytes, block: int, start: int, width: int, height: int, color) -> list[Rgba]:
    """The format compressed by squares of 4x4 pixels: 2 bits a pixel, a palette for each square."""
    data, infos = block + _u32(d, block + 0x24) + start, block + _u32(d, block + 0x28) + start // 2
    pixels: list[Rgba] = [(0, 0, 0, 0)] * (width * height)

    def mix(a: Rgba, b: Rgba, k: int) -> Rgba:
        return tuple((x * k + y * (8 - k)) // 8 for x, y in zip(a, b))

    for i in range(width * height // 16):
        bits, info = _u32(d, data + 4 * i), _u16(d, infos + 2 * i)
        first, mode = (info & 0x3FFF) * 2, info >> 14
        a, b = color(first), color(first + 1)
        if mode == 0:
            colors = (a, b, color(first + 2), (0, 0, 0, 0))
        elif mode == 1:
            colors = (a, b, mix(a, b, 4), (0, 0, 0, 0))
        elif mode == 2:
            colors = (a, b, color(first + 2), color(first + 3))
        else:
            colors = (a, b, mix(a, b, 5), mix(a, b, 3))
        y, x = divmod(i, width // 4)
        for j in range(16):
            pixels[(4 * y + j // 4) * width + 4 * x + j % 4] = colors[bits >> 2 * j & 3]
    return pixels


def _picture(found: _Textures, texture: str, palette: str, wrapping: int) -> Picture:
    d, block, entry = found.textures[texture]
    width, height, kind = 8 << (entry >> 20 & 7), 8 << (entry >> 23 & 7), entry >> 26 & 7
    start, count = (entry & 0xFFFF) << 3, width * height
    first_clear = entry >> 29 & 1
    color = None
    if kind != 7:
        pd, pblock, pentry = found.palettes[palette]
        colors = pblock + _u32(pd, pblock + 0x38) + (pentry << 3)

        def color(i: int, alpha: int = 255) -> Rgba:
            at = colors + 2 * i
            return _color(_u16(pd, at), alpha) if at + 2 <= len(pd) else (0, 0, 0, alpha)

    data = block + _u32(d, block + 0x14) + start
    if kind == 5:
        pixels = _blocks(d, block, start, width, height, color)
    elif kind == 7:
        values = struct.unpack_from(f"<{count}H", d, data)
        pixels = [_color(v, 255 * (v >> 15)) for v in values]
    elif kind == 1:
        pixels = [color(v & 31, (v >> 5) * 255 // 7) for v in d[data:data + count]]
    elif kind == 6:
        pixels = [color(v & 7, (v >> 3) * 255 // 31) for v in d[data:data + count]]
    elif kind in (2, 3, 4):
        bits = {2: 2, 3: 4, 4: 8}[kind]
        per_byte = 8 // bits
        pixels = []
        for i in range(count):
            v = d[data + i // per_byte] >> bits * (i % per_byte) & (1 << bits) - 1
            pixels.append(color(v, 0 if first_clear and v == 0 else 255))
    else:
        raise ValueError(f"texture {texture} sans format")
    return Picture(texture, width, height, pixels, (bool(wrapping >> 16 & 1), bool(wrapping >> 17 & 1)),
                   (bool(wrapping >> 18 & 1), bool(wrapping >> 19 & 1)), any(p[3] < 128 for p in pixels))


# --- Models -----------------------------------------------------------------------------------

_IDENTITY: Matrix = [[1.0, 0.0, 0.0, 0.0], [0.0, 1.0, 0.0, 0.0], [0.0, 0.0, 1.0, 0.0]]


def _product(a: Matrix, b: Matrix) -> Matrix:
    return [[sum(a[i][k] * b[k][j] for k in range(3)) + (a[i][3] if j == 3 else 0.0) for j in range(4)]
            for i in range(3)]


def _scaled(m: Matrix, scale: tuple[float, ...]) -> Matrix:
    return [[m[i][0] * scale[0], m[i][1] * scale[1], m[i][2] * scale[2], m[i][3]] for i in range(3)]


def _node_matrix(d: bytes, at: int) -> Matrix:
    """Where a node stands in its parent. What is left at rest is not stored."""
    flags, corner = struct.unpack_from("<Hh", d, at)
    at += 4
    move, turn, scale = (0.0,) * 3, [[1.0, 0.0, 0.0], [0.0, 1.0, 0.0], [0.0, 0.0, 1.0]], (1.0,) * 3
    if not flags & 1:
        move = _fixed(d, at, 3)
        at += 12
    if not flags & 2:
        if flags & 8:  # a turn around one axis: two numbers, and where the axis is
            a, b = (v / 4096 for v in struct.unpack_from("<2h", d, at))
            at += 4
            row, column = divmod(flags >> 4 & 15, 3)
            rows, columns = [i for i in range(3) if i != row], [i for i in range(3) if i != column]
            turn = [[0.0] * 3 for _ in range(3)]
            turn[row][column] = -1.0 if flags & 0x100 else 1.0
            turn[rows[0]][columns[0]], turn[rows[0]][columns[1]] = a, b
            turn[rows[1]][columns[0]] = -b if flags & 0x200 else b
            turn[rows[1]][columns[1]] = -a if flags & 0x400 else a
        else:
            v = [corner / 4096] + [n / 4096 for n in struct.unpack_from("<8h", d, at)]
            at += 16
            turn = [v[0:3], v[3:6], v[6:9]]
    if not flags & 4:
        scale = _fixed(d, at, 3)
    # The DS multiplies row vectors, this module column vectors: rows and columns are swapped.
    return [[turn[j][i] * scale[j] for j in range(3)] + [move[i]] for i in range(3)]


# Numbers of 32-bit parameters of the 3D chip's commands (none for the others).
_PARAMETERS = {0x16: 16, 0x17: 12, 0x18: 16, 0x19: 12, 0x1A: 9, 0x1B: 3, 0x1C: 3, 0x23: 2, 0x34: 32,
               **{c: 1 for c in (0x10, 0x12, 0x13, 0x14, 0x20, 0x21, 0x22, 0x24, 0x25, 0x26, 0x27, 0x28,
                                 0x29, 0x2A, 0x2B, 0x30, 0x31, 0x32, 0x33, 0x40)}}


def _faces(kind: int, count: int) -> list[tuple[int, int, int]]:
    """The triangles of a group of vertices: separate triangles or quads, strips of them."""
    if kind == 0:
        return [(i, i + 1, i + 2) for i in range(0, count - 2, 3)]
    if kind == 1:
        return [t for i in range(0, count - 3, 4) for t in ((i, i + 1, i + 2), (i, i + 2, i + 3))]
    if kind == 2:
        return [(i, i + 1, i + 2) if i % 2 == 0 else (i + 1, i, i + 2) for i in range(count - 2)]
    return [t for i in range(0, count - 3, 2) for t in ((i, i + 1, i + 3), (i, i + 3, i + 2))]


def _run_commands(d: bytes, matrix: Matrix, stack: dict[int, Matrix]) -> list[tuple]:
    """Runs a list of commands: triangles, each vertex as (point, texel, color)."""
    out: list[tuple] = []
    group: list[tuple] = []
    kind = 0
    x = y = z = 0.0
    texel, color = (0.0, 0.0), (1.0, 1.0, 1.0)
    at = 0
    while at + 4 <= len(d):
        commands = d[at:at + 4]
        at += 4
        for command in commands:
            count = _PARAMETERS.get(command, 0)
            p = struct.unpack_from(f"<{count}I", d, at)
            at += 4 * count
            if command == 0x40:
                kind, group = p[0] & 3, []
            elif command == 0x41:
                out += [tuple(group[i] for i in face) for face in _faces(kind, len(group))]
                group = []
            elif command == 0x14:
                matrix = stack.get(p[0] & 31, matrix)
            elif command == 0x1B:
                matrix = _scaled(matrix, tuple(_signed(v, 32) / 4096 for v in p))
            elif command == 0x20:
                color = tuple((p[0] >> s & 31) / 31 for s in (0, 5, 10))
            elif command == 0x22:
                texel = _signed(p[0], 16) / 16, _signed(p[0] >> 16, 16) / 16
            elif 0x23 <= command <= 0x28:
                low, high = _signed(p[0], 16) / 4096, _signed(p[0] >> 16, 16) / 4096
                if command == 0x23:
                    x, y, z = low, high, _signed(p[1], 16) / 4096
                elif command == 0x24:
                    x, y, z = (_signed(p[0] >> s, 10) / 64 for s in (0, 10, 20))
                elif command == 0x25:
                    x, y = low, high
                elif command == 0x26:
                    x, z = low, high
                elif command == 0x27:
                    y, z = low, high
                else:
                    x, y, z = (c + _signed(p[0] >> s, 10) / 4096 for c, s in ((x, 0), (y, 10), (z, 20)))
                group.append((tuple(m[0] * x + m[1] * y + m[2] * z + m[3] for m in matrix), texel, color))
    return out


def _materials(d: bytes, at: int) -> list[_Material]:
    out = []
    for _, entry in _entries(d, at + 4):
        settings = at + _u32(d, entry)
        out.append(_Material(attributes=_u32(d, settings + 12), wrapping=_u32(d, settings + 20)))
    for key, table in (("texture", _u16(d, at)), ("palette", _u16(d, at + 2))):
        for name, entry in _entries(d, at + table) if table else []:
            users = at + _u16(d, entry)
            for k in d[users:users + d[entry + 2]]:
                setattr(out[k], key, name)
    return out


def _model(d: bytes, at: int) -> list[tuple[_Material, list[tuple]]]:
    """Runs the drawing program of a model: which matrix, material and piece of geometry, in order."""
    program, materials_at, shapes_at = (at + _u32(d, at + 4 * k) for k in (1, 2, 3))
    size, shrink = _fixed(d, at + 0x1C, 2)
    nodes = [_node_matrix(d, at + 0x40 + _u32(d, entry)) for _, entry in _entries(d, at + 0x40)]
    materials = _materials(d, materials_at)
    shapes = [shapes_at + _u32(d, entry) for _, entry in _entries(d, shapes_at)]
    stack: dict[int, Matrix] = {}
    matrix, material, visible = _IDENTITY, _Material(), True
    out = []
    i = program
    while True:
        code, flags = d[i] & 31, d[i] >> 5
        i += 1
        if code == 1:
            return out
        if code == 2:
            visible = bool(d[i + 1] & 1)
            i += 2
        elif code == 3:
            matrix = stack.get(d[i], _IDENTITY)
            i += 1
        elif code == 4:
            material = materials[d[i]]
            i += 1
        elif code == 5:
            shape = shapes[d[i]]
            i += 1
            start = shape + _u32(d, shape + 8)
            triangles = _run_commands(d[start:start + _u32(d, shape + 12)], matrix, stack)
            if visible:
                out.append((material, triangles))
        elif code == 6:
            node = d[i]
            i += 3
            to = None
            if flags & 1:
                to = d[i]
                i += 1
            if flags & 2:
                matrix = stack.get(d[i], _IDENTITY)
                i += 1
            matrix = _product(matrix, nodes[node])
            if to is not None:
                stack[to] = matrix
        elif code in (7, 8):
            i += 1 + (flags & 1) + (flags >> 1 & 1)
        elif code == 9:
            i += 2 + 3 * d[i + 1]
        elif code == 10:
            i += 8
        elif code == 11:
            matrix = _scaled(matrix, (shrink if flags & 1 else size,) * 3)
        elif code in (12, 13):
            i += 2
        elif code:
            raise ValueError(f"modèle 3D : commande {code} inconnue")


def place(rom: NdsRom, name: str) -> dict[str, list[Triangle]]:
    """The models of a place of the game, by name (data/map/<name>)."""
    found = _Textures()
    models = archive_files(bytes(rom.file_by_path(f"data/map/{name}.amdj")))
    for content in archive_files(bytes(rom.file_by_path(f"data/map/{name}.ambl"))) + models:
        if content[:4] in (b"BTX0", b"BMD0"):
            _find_textures(content, found)
    pictures: dict[tuple[str, str, int], Picture | None] = {}
    out: dict[str, list[Triangle]] = {}
    for content in models:
        if content[:4] != b"BMD0":
            continue
        for k in range(_u16(content, 14)):
            block = _u32(content, 16 + 4 * k)
            if content[block:block + 4] != b"MDL0":
                continue
            for model, entry in _entries(content, block + 8):
                triangles = out.setdefault(model, [])
                for material, faces in _model(content, block + _u32(content, entry)):
                    key = material.texture, material.palette, material.wrapping
                    if key not in pictures:
                        pictures[key] = _picture(found, *key) if material.texture in found.textures else None
                    both = material.attributes >> 6 & 3 == 3
                    triangles += [Triangle(*zip(*face), pictures[key], both) for face in faces]
    return out
