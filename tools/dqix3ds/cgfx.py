"""CGFX files: the 3D models the HOME Menu shows on the top screen for the selected application.

Writes one model made of rigid parts: each node carries one mesh and moves by one looping
animation. Each texture has its own unlit material, with the settings of the flat banners
bannertool makes, which consoles are known to show.

The HOME Menu turns the whole model around the vertical axis, all the time. A node that `faces` the
viewer does not follow: that is how the banners seen on consoles keep their title readable.

The HOME Menu of a real console can crash or freeze, as soon as the application is selected, on a
model that an emulator shows. Our first files did; four changes made together ended it (seen on a
console, 2026-12-30), and which one counted was not looked for: every value an animation can reach
listed for each material, even with no such animation (the likeliest); data aligned to 128 bytes;
interleaved vertices; flags of the nodes that match their place. build() also refuses what is reported to fail elsewhere (3dsDL, 3ds-d2): a node that moves without a
mesh, meshes that do not name their node, names that a dictionary's tree does not find, parts shrunk
to nearly nothing. Its limits are those of the models seen working on consoles (the same two, ClouDS
Music FA, YANBF, Universal-Updater, and ours).

Every pointer of the format is relative to its own position. Objects are laid out one after the
other, each followed by those it points to, then come the names, then the IMAG block (vertices,
indices, pixels). Layout learnt from bannertool's banners and from pycgfx (MIT license,
https://github.com/skyfloogle/pycgfx).
"""

from __future__ import annotations

import math
import struct
import zlib
from dataclasses import dataclass, field

MAX_SIZE = 0x50000    # 320 KiB; the format's own limit is 512
MAX_PIXELS = 0x38000  # 224 KiB, for all the textures
MAX_MESHES = 11
MAX_MOVING = 8
MAX_TRIANGLES = 3000
MIN_SCALE = 0.01
FPS = 60

Vec3 = tuple[float, float, float]


@dataclass
class Mesh:
    """What a node draws with one texture. vertices: (x, y, z, u, v); triangles: counter-clockwise
    seen from the outside."""
    texture: str
    vertices: list[tuple[float, float, float, float, float]] = field(default_factory=list)
    triangles: list[tuple[int, int, int]] = field(default_factory=list)


@dataclass
class Node:
    """A node of the model: where it stands in its parent, what it draws, how it moves.

    motion: channel -> values at regular times over the loop, the last one equal to the first.
    Channels: "sx sy sz" scale, "rx ry rz" rotation in radians (x first, z last), "px py pz"
    position. A channel without motion keeps the node's own value.
    faces: the node always shows its front to the viewer, whatever the HOME Menu turns. Its place
    still turns with the model unless it is on the vertical axis, and its children do not follow."""
    name: str
    parent: str | None = None
    position: Vec3 = (0.0, 0.0, 0.0)
    rotation: Vec3 = (0.0, 0.0, 0.0)
    scale: Vec3 = (1.0, 1.0, 1.0)
    mesh: Mesh | None = None
    motion: dict[str, list[float]] = field(default_factory=dict)
    faces: bool = False


@dataclass
class Texture:
    """RGBA pixels from the top row; sides are powers of two. cut: pixels less than half opaque are
    not drawn (4 bits per color); otherwise the picture is opaque (16-bit color)."""
    width: int
    height: int
    pixels: list[tuple[int, int, int, int]]
    cut: bool = False


CHANNELS = ("sx", "sy", "sz", "rx", "ry", "rz", "px", "py", "pz")


# --- Objects and pointers ---------------------------------------------------------------------

class _Obj:
    """An object of the file: raw bytes and pointers, in order."""

    def __init__(self) -> None:
        self.parts: list[tuple[str, object]] = []
        self.size = 0
        self.at = 0

    def raw(self, data: bytes) -> "_Obj":
        self.parts.append(("raw", data))
        self.size += len(data)
        return self

    def u32(self, *values: int) -> "_Obj":
        return self.raw(struct.pack(f"<{len(values)}I", *(v & 0xFFFFFFFF for v in values)))

    def f32(self, *values: float) -> "_Obj":
        return self.raw(struct.pack(f"<{len(values)}f", *values))

    def _pointer(self, kind: str, target: object) -> "_Obj":
        self.parts.append((kind, target))
        self.size += 4
        return self

    def own(self, target: "_Obj") -> "_Obj":
        """Pointer to an object laid out after this one."""
        return self._pointer("own", target)

    def link(self, target: "_Obj | None") -> "_Obj":
        """Pointer to an object laid out elsewhere."""
        return self.u32(0) if target is None else self._pointer("link", target)

    def text(self, value: str) -> "_Obj":
        return self._pointer("text", value)

    def blob(self, data: bytes) -> "_Obj":
        """Size of the data and pointer to it, in the IMAG block."""
        return self.u32(len(data))._pointer("blob", data)

    def list(self, targets: list["_Obj"]) -> "_Obj":
        """Count, and pointer to a table of pointers."""
        table = _Obj()
        for target in targets:
            table.own(target)
        return self.u32(len(targets)).own(table)

    def ints(self, values: list[int]) -> "_Obj":
        return self.u32(len(values)).own(_Obj().u32(*values))

    def dict(self, entries: dict[str, "_Obj"]) -> "_Obj":
        """Count, and pointer to a dictionary (a Patricia tree over the names)."""
        return self.u32(len(entries)).own(_dictionary(entries)) if entries else self.u32(0, 0)


def patricia(names: list[str]) -> list[tuple[int, int, int]]:
    """The search tree of a dictionary: (tested bit, left, right) per entry, the root first."""
    width = max(map(len, names))
    keys = [""] + names
    bits = [int.from_bytes(k.encode("ascii").ljust(width, b"\0"), "little") for k in keys]
    ref = [width * 8 - 1] + [0] * len(names)
    left, right = [0] * len(keys), [0] * len(keys)

    def descend(key: int, floor: int = -1) -> tuple[int, int]:
        parent, node = 0, left[0]
        while ref[parent] > ref[node] > floor:
            parent, node = node, right[node] if key >> ref[node] & 1 else left[node]
        return node, parent

    for i in sorted(range(1, len(keys)), key=lambda i: -len(keys[i])):
        key = bits[i]
        found, _ = descend(key)
        differing = bits[found] ^ key
        if not differing:
            raise ValueError(f"nom en double : {keys[i]}")
        bit = differing.bit_length() - 1
        node, parent = descend(key, bit)
        ref[i] = bit
        left[i], right[i] = (node, i) if key >> bit & 1 else (i, node)
        if key >> ref[parent] & 1 and parent:
            right[parent] = i
        else:
            left[parent] = i
    ref[0] = 0xFFFFFFFF
    return list(zip(ref, left, right))


def _dictionary(entries: dict[str, _Obj]) -> _Obj:
    tree = patricia(list(entries))
    obj = _Obj().raw(b"DICT").u32(12 + 16 * len(tree), len(entries))
    obj.raw(struct.pack("<IHHII", *tree[0], 0, 0))
    for (bit, left, right), (name, target) in zip(tree[1:], entries.items()):
        obj.raw(struct.pack("<IHH", bit, left, right)).text(name).own(target)
    return obj


_ALIGNED = 128  # vertices, indices and above all pixels, which the GPU reads where they are


def _assemble(root: _Obj) -> bytes:
    """Lays the objects out and resolves the pointers. root: the CGFX and DATA headers."""
    order: list[_Obj] = []
    texts: dict[str, int] = {}
    blobs: dict[bytes, int] = {}
    end = text_size = blob_size = 0

    def place(obj: _Obj) -> None:
        nonlocal end, text_size, blob_size
        obj.at = end
        end += obj.size
        order.append(obj)
        for kind, value in obj.parts:
            if kind == "own":
                place(value)
            elif kind == "text" and value not in texts:
                texts[value] = text_size
                text_size += len(value) + 1
            elif kind == "blob" and value not in blobs:
                blobs[value] = blob_size
                blob_size += len(value) + -len(value) % _ALIGNED

    place(root)
    texts_at = end
    data_end = texts_at + text_size
    data_end += -(data_end + 8) % _ALIGNED  # the IMAG block's contents, after its header
    blobs_at = data_end + 8
    out = bytearray(blobs_at + blob_size)
    for obj in order:
        at = obj.at
        for kind, value in obj.parts:
            if kind == "raw":
                out[at:at + len(value)] = value
                at += len(value)
                continue
            target = (texts_at + texts[value] if kind == "text" else
                      blobs_at + blobs[value] if kind == "blob" else value.at)
            struct.pack_into("<i", out, at, target - at)
            at += 4
    for value, offset in texts.items():
        out[texts_at + offset:texts_at + offset + len(value)] = value.encode("ascii")
    struct.pack_into("<4sI", out, data_end, b"IMAG", blob_size + 8)
    for value, offset in blobs.items():
        out[blobs_at + offset:blobs_at + offset + len(value)] = value
    struct.pack_into("<I", out, 0x0C, len(out))
    struct.pack_into("<I", out, 0x18, data_end - 0x14)
    return bytes(out)


# --- Texture and material ---------------------------------------------------------------------

def _tiled(t: Texture) -> bytes:
    """The pixels in the GPU's order: 8x8 tiles, Z order inside a tile."""
    order = [sum((x >> b & 1) << 2 * b | (y >> b & 1) << 2 * b + 1 for b in range(3)) for y in range(8) for x in range(8)]
    out = [0] * (t.width * t.height)
    for i, (r, g, b, a) in enumerate(t.pixels):
        y, x = divmod(i, t.width)
        at = (y // 8 * (t.width // 8) + x // 8) * 64 + order[(y & 7) * 8 + (x & 7)]
        if t.cut:
            out[at] = (r + 8) // 17 << 12 | (g + 8) // 17 << 8 | (b + 8) // 17 << 4 | (a + 8) // 17
        else:
            out[at] = (r * 31 + 127) // 255 << 11 | (g * 63 + 127) // 255 << 5 | (b * 31 + 127) // 255
    return struct.pack(f"<{len(out)}H", *out)


def _texture(name: str, t: Texture) -> _Obj:
    if len(t.pixels) != t.width * t.height:
        raise ValueError(f"texture {name} : {len(t.pixels)} pixels au lieu de {t.width}x{t.height}")
    kinds, hardware = ((0x6752, 0x8033), 4) if t.cut else ((0x6754, 0x8363), 3)  # RGBA4 or RGB565
    image = _Obj().u32(t.height, t.width).blob(_tiled(t)).u32(0, 16, 0, 0)
    return (_Obj().u32(0x20000011).raw(b"TXOB").u32(0x05000000).text(name).u32(0, 0)
            .u32(t.height, t.width, *kinds, 1, 0, 0, hardware).own(image))


def _material(name: str, texture: str, cut: bool) -> _Obj:
    """The texture as it is, back faces hidden. cut: transparent pixels are not drawn."""
    white, black = (1.0,) * 4, (0.0, 0.0, 0.0, 1.0)
    colors = [(0.0,) * 4, white, white, (1.0, 1.0, 1.0, 0.0), (0.0,) * 4] + [black] * 6
    fragment = _Obj().f32(0, 0, 0, 1).u32(0, 0, 0, 0, 0, 0).own(_Obj().u32(*[0] * 6))
    for i in range(6):
        sources, combine = (0x0E300E30, 0x00010001) if i == 0 else (0x0E1F0E1F, 0)
        register = (0xC0 if i < 4 else 0xD0) + 8 * i
        fragment.u32(0, sources, 0x804F0000 | register, 0, combine, 0xFF000000, 0)
    fragment.u32(0x7F61 if cut else 0x10, 0xF0104, 0xFF000000, 0xF00FD, 0, 0x200E0, 0x400, 0x201C3)

    mapper = _Obj()
    sampler = _Obj().u32(0x80000000).link(mapper).u32(1).f32(0, 0, 0, 1)
    reference = _Obj().u32(0x20000004).raw(b"TXOB").u32(0x05000000).text("").u32(0, 0).text(texture).u32(0)
    (mapper.u32(0x80000000, 0).own(reference).own(sampler)
     .u32(0, 0x1008E, 0xFF000000, 0x809F0081, 0, 0x2206).u32(*[0] * 8).u32(0x38))
    shader = _Obj().u32(0x80000001).raw(b"SHDR").u32(0x05000000).text("").u32(0, 0).text("DefaultShader").u32(0)

    obj = _Obj().u32(0x08000000).raw(b"MTOB").u32(0x06000000).text(name).u32(0, 0, 0, 0, 0)
    for color in colors:
        obj.f32(*color)
    for color in colors:
        obj.raw(bytes(int(c * 255) for c in color))
    obj.u32(0)
    obj.u32(0, 1).f32(0).u32(2, 0x10040)                         # back faces hidden
    obj.u32(3, 0x41, 0x10107, 0x3000000, 0x80126)                # depth tested and written
    obj.u32(1).f32(0, 0, 0, 1).u32(0xE40100, 0x803F0100, 0x01010000, 0, 0xFF000000, 0)  # opaque
    obj.u32(0, 0xD0105, 0, 0xF0106)                              # no stencil
    obj.u32(1)
    for used in (1, 0, 0):
        obj.u32(0, 0, 0, 0).f32(used, used, 0, 0, 0).u32(0).f32(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0)
    obj.own(mapper).u32(0, 0, 0).own(shader).own(fragment).u32(0, 0, 0, 0, 0)
    # Thirteen fingerprints of the settings, compared between materials to skip what is already
    # set (0: worked out by the console).
    obj.u32(*(0 if i in (4, 8) else zlib.crc32(f"{name}{i}".encode()) for i in range(13))).u32(0)
    return obj


# --- Model ------------------------------------------------------------------------------------

def rotation_matrix(rx: float, ry: float, rz: float) -> list[list[float]]:
    """Rotation around x, then y, then z."""
    (sx, cx), (sy, cy), (sz, cz) = ((math.sin(a), math.cos(a)) for a in (rx, ry, rz))
    return [[cz * cy, cz * sy * sx - sz * cx, cz * sy * cx + sz * sx],
            [sz * cy, sz * sy * sx + cz * cx, sz * sy * cx - cz * sx],
            [-sy, cy * sx, cy * cx]]


def local_matrix(position: Vec3, rotation: Vec3, scale: Vec3) -> list[list[float]]:
    return [[r * s for r, s in zip(row, scale)] + [p] for row, p in zip(rotation_matrix(*rotation), position)]


def multiply(a: list[list[float]], b: list[list[float]]) -> list[list[float]]:
    """Product of two 3x4 matrices (their last row is 0 0 0 1)."""
    return [[sum(a[i][k] * b[k][j] for k in range(3)) + (a[i][3] if j == 3 else 0.0) for j in range(4)]
            for i in range(3)]


_FACING = 5  # billboard mode: turned to the viewer around the vertical axis
_IDENTITY = [[1.0, 0.0, 0.0, 0.0], [0.0, 1.0, 0.0, 0.0], [0.0, 0.0, 1.0, 0.0]]


def _skeleton(nodes: list[Node]) -> _Obj:
    bones = {n.name: _Obj() for n in nodes}
    index = {n.name: i for i, n in enumerate(nodes)}
    children: dict[str | None, list[str]] = {}
    for n in nodes:
        children.setdefault(n.parent, []).append(n.name)
    world: dict[str | None, list[list[float]]] = {None: _IDENTITY}
    for n in nodes:
        siblings = children[n.parent]
        rank = siblings.index(n.name)
        local = local_matrix(n.position, n.rotation, n.scale)
        world[n.name] = multiply(world[n.parent], local)
        # What the node's own place lets the console skip; drawn; matrices worked out at each frame.
        still, unturned, unscaled = not any(n.position), not any(n.rotation), n.scale == (1.0, 1.0, 1.0)
        flags = (still and unturned and unscaled) | still << 1 | unturned << 2 | unscaled << 3
        flags |= (len(set(n.scale)) == 1) << 4 | 0x40 | 0x180
        if n.parent is None:
            flags = 0x41  # the root never moves
        bone = bones[n.name].text(n.name).u32(flags, index[n.name], index[n.parent] if n.parent else -1)
        bone.link(bones[n.parent] if n.parent else None)
        bone.link(bones[children[n.name][0]] if n.name in children else None)
        bone.link(bones[siblings[rank - 1]] if rank else None)
        bone.link(bones[siblings[rank + 1]] if rank + 1 < len(siblings) else None)
        bone.f32(*n.scale, *n.rotation, *n.position)
        for matrix in (local, world[n.name], _IDENTITY):
            bone.f32(*(v for row in matrix for v in row))
        bone.u32(_FACING if n.faces else 0, 0, 0)
    return (_Obj().u32(0x02000000).raw(b"SOBJ").u32(0).text("").u32(0, 0)
            .dict(bones).link(bones[nodes[0].name]).u32(0, 0))


def _shape(name: str, mesh: Mesh, bone: int) -> _Obj:
    if len(mesh.vertices) > 0xFFFF:
        raise ValueError(f"{name} : trop de sommets")
    low = [min(v[i] for v in mesh.vertices) for i in range(3)]
    high = [max(v[i] for v in mesh.vertices) for i in range(3)]
    box = (_Obj().u32(0x80000000).f32(*((a + b) / 2 for a, b in zip(low, high)))
           .f32(1, 0, 0, 0, 1, 0, 0, 0, 1).f32(*(b - a for a, b in zip(low, high))))
    indices = struct.pack(f"<{3 * len(mesh.triangles)}H", *(i for t in mesh.triangles for i in t))
    stream = _Obj().u32(0x1403).raw(b"\0\1\0\0").blob(indices).u32(*[0] * 7)
    primitive = _Obj().list([stream]).ints([0]).u32(0, 0)
    primitives = _Obj().ints([bone]).u32(0).list([primitive])  # 0: the whole part follows its node
    parts = [_Obj().u32(0x40000001, usage, *[0] * 7, 0x1406, count).f32(1).u32(4 * first)
             for usage, first, count in ((0, 0, 3), (4, 3, 2))]  # position, texture coordinates
    data = b"".join(struct.pack("<5f", *v) for v in mesh.vertices)
    vertices = _Obj().u32(0x40000002, 21, 2, 0, 0).blob(data).u32(0, 0, 20).list(parts)
    return (_Obj().u32(0x10000001).raw(b"SOBJ").u32(0).text(name).u32(0, 0, 0).own(box).f32(0, 0, 0)
            .list([primitives]).u32(0).list([vertices]).u32(0))


def _member(kind: int, path: str, member: str | None, part: str | None, offset: int, size: int, unknown: int,
            field_type: int, value_index: int, parent: str | None, last: int) -> _Obj:
    """A value animations can reach. parent: None for the values of the model and its meshes."""
    obj = _Obj().u32(kind).text(path)
    for name in (member, part):
        obj.u32(0) if name is None else obj.text(name)
    obj.u32(offset, size, unknown, field_type, value_index, 0)
    return obj.u32(last) if parent is None else obj.text(parent).u32(last)


def _animation_groups(nodes: list[Node], meshes: int, materials: list[str]) -> dict[str, _Obj]:
    def group(name: str, flags: int, kind: int, members: dict[str, _Obj], blend: list[int], timing: int) -> _Obj:
        return _Obj().u32(0x80000000, flags).text(name).u32(kind).dict(members).ints(blend).u32(timing)

    visibility = {"IsVisible": _member(0x10000000, "IsVisible", None, None, 212, 1, 0, 6, 1, None, 0)}
    for i in range(meshes):
        path = f"Meshes[{i}].IsVisible"
        visibility[path] = _member(0x01000000, path, str(i), None, 36, 1, 0, 7, 0, None, i)
    skeletal = {n.name: _member(0x40000000, n.name, n.name, None, 0, 0, 0, 0, 0, n.name, 0) for n in nodes}
    # Every value of every material that an animation could reach, even if none does: the banners
    # consoles show all have them, and ours without them froze the HOME Menu (see the top).
    reach = [(0x08000000, "MaterialColor", name, 16 * i, 16, 0, 1, i, 1) for i, name in enumerate(
        ["Emission", "Ambient", "Diffuse", "Specular0", "Specular1"] + [f"Constant{i}" for i in range(6)])]
    reach += [(0x02000000, "TextureMappers[0].Sampler", "BorderColor", 12, 16, 0, 2, 0, 0),
              (0x20000000, "TextureMappers[0]", "Texture", 8, 4, 1, 3, 0, 0),
              (0x04000000, "FragmentOperation.BlendOperation", "BlendColor", 4, 16, 0, 4, 0, 4),
              (0x80000000, "TextureCoordinators[0]", "Scale", 16, 8, 2, 5, 0, 0),
              (0x80000000, "TextureCoordinators[0]", "Rotate", 24, 4, 3, 5, 1, 0),
              (0x80000000, "TextureCoordinators[0]", "Translate", 28, 8, 2, 5, 2, 0)]
    values = {}
    for m in materials:
        for kind, part, name, offset, size, unknown, field_type, rank, last in reach:
            path = f'Materials["{m}"].{part}.{name}'
            values[path] = _member(kind, path, m, part, offset, size, unknown, field_type, rank, m, last)
    return {"SkeletalAnimation": group("SkeletalAnimation", 1, 1, skeletal, [8], 1),
            "VisibilityAnimation": group("VisibilityAnimation", 0, 3, visibility, [0], 0),
            "MaterialAnimation": group("MaterialAnimation", 0, 2, values, [3, 7, 5, 2], 1)}


def _animation(nodes: list[Node], frames: int) -> _Obj:
    def curve(values: list[float]) -> _Obj:
        step = frames / (len(values) - 1)
        segment = _Obj().f32(0, frames).u32(1 << 2 | 6 << 5, len(values)).f32(1 / frames)  # linear, 64-bit keys
        for i, value in enumerate(values):
            segment.f32(i * step, value)
        return _Obj().f32(0, frames).u32(0, 0, 1).own(segment)

    moves = {}
    for n in nodes:
        if not n.motion:
            continue
        still = dict(zip(CHANNELS, (*n.scale, *n.rotation, *n.position)))
        move = _Obj().u32(0).text(n.name).text("").text("").u32(5)
        for channel in CHANNELS:
            move.own(curve(n.motion.get(channel) or [still[channel]] * 2))
            if channel == "rz":
                move.u32(0)
        moves[n.name] = move
    return (_Obj().raw(b"CANM").u32(0x05000000).text("COMMON").text("SkeletalAnimation").u32(1)
            .f32(frames).dict(moves).u32(0, 0))


def _check(nodes: list[Node], textures: dict[str, Texture]) -> None:
    """Refuses what the HOME Menu of a real console may not stand (see the top of the file)."""
    if [n.name for n in nodes if n.parent is None] != [nodes[0].name]:
        raise ValueError("le modèle doit avoir un seul nœud racine, en premier")
    if empty := [n.name for n in nodes[1:] if not n.mesh or not n.mesh.triangles]:
        raise ValueError(f"nœuds sans maillage : {', '.join(empty)}")
    if nodes[0].motion or nodes[0].mesh:
        raise ValueError("la racine ne porte ni maillage ni mouvement")
    facing = {n.name for n in nodes if n.faces}
    if lost := [n.name for n in nodes if n.parent in facing]:
        raise ValueError(f"nœuds attachés à un nœud toujours de face : {', '.join(lost)}")
    scales = [v for n in nodes for v in (*n.scale, *(s for c in ("sx", "sy", "sz") for s in n.motion.get(c, ())))]
    if any(abs(v) < MIN_SCALE for v in scales):
        raise ValueError("une partie est réduite à presque rien")
    for what, value, most in (("maillages", len(nodes) - 1, MAX_MESHES),
                              ("nœuds animés", sum(bool(n.motion) for n in nodes), MAX_MOVING),
                              ("triangles", sum(len(n.mesh.triangles) for n in nodes[1:]), MAX_TRIANGLES),
                              ("octets de textures", sum(2 * t.width * t.height for t in textures.values()), MAX_PIXELS)):
        if value > most:
            raise ValueError(f"{value} {what}, {most} au plus")


def build(nodes: list[Node], textures: dict[str, Texture], frames: int) -> bytes:
    """The CGFX file. nodes: parents before their children, the first one the only root.
    textures: by the names the nodes use. frames: length of the loop, at 60/s."""
    _check(nodes, textures)
    model = _Obj()
    drawn = [(i, f"{n.name}_{n.mesh.texture}", n.mesh) for i, n in enumerate(nodes) if n.mesh]
    meshes = []
    for rank, (i, name, mesh) in enumerate(drawn):
        obj = _Obj().u32(0x01000000).raw(b"SOBJ").u32(0).text(name).u32(0, 0, rank, list(textures).index(mesh.texture))
        meshes.append(obj.link(model).u32(0xFFFF0001).u32(*[0] * 18).text(nodes[i].name))
    (model.u32(0x40000092).raw(b"CMDL").u32(0x07000000).text("COMMON").u32(0, 0, 1, 1, 0, 0)
     .dict(_animation_groups(nodes, len(meshes), list(textures)))
     .f32(1, 1, 1, 0, 0, 0, 0, 0, 0))
    for _ in range(2):
        model.f32(*(v for row in _IDENTITY for v in row))
    (model.list(meshes).dict({n: _material(n, n, t.cut) for n, t in textures.items()})
     .list([_shape(name, m, i) for i, name, m in drawn]).u32(0, 0, 1, 0, 0).own(_skeleton(nodes)))

    root = _Obj().raw(b"CGFX").raw(struct.pack("<HH", 0xFEFF, 0x14)).u32(0x05000000, 0, 2)
    root.raw(b"DATA").u32(0)
    root.dict({"COMMON": model}).dict({n: _texture(n, t) for n, t in textures.items()})
    root.u32(*[0] * 14)  # tables, materials, shaders, cameras, lights, fogs, scenes
    root.dict({"COMMON": _animation(nodes, frames)}).u32(*[0] * 10)
    data = _assemble(root)
    if len(data) > MAX_SIZE:
        raise ValueError(f"modèle trop gros pour le menu HOME : {len(data)} octets, maximum {MAX_SIZE}")
    return data
