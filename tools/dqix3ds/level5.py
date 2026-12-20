"""Level-5's own file formats in the game's data, as far as the build needs them.

- the compression: a 32-bit prefix (3-bit kind, 29-bit decompressed size), then the data;
  kind 1 is LZ77 in the style of the DS BIOS (CompressionPrefix and Decompressor in dqix-decomp);
- the GPC2 archive (.gp2): compressed files found by the CRC-32 of their name
  (src/Filesystem/GPC.cpp in dqix-decomp);
- the .pac picture: 8x8 tiles in 256 colors (CHAR), the palette (PALT), the tile map (SCRN).

Used to take the title screen picture from the user's ROM at build time (cia.py).
"""

from __future__ import annotations

import struct
import zlib


def decompress(data: bytes) -> bytes:
    """Decompresses data that starts with a Level-5 compression prefix."""
    prefix = struct.unpack_from("<I", data)[0]
    kind, size = prefix & 7, prefix >> 3
    if kind == 0:
        return bytes(data[4:4 + size])
    if kind != 1:
        raise ValueError(f"compression Level-5 de type {kind} non prise en charge")
    out = bytearray()
    i = 4
    while len(out) < size:
        flags = data[i]
        i += 1
        for bit in range(8):
            if len(out) >= size:
                break
            if flags & (0x80 >> bit):
                b0, b1 = data[i], data[i + 1]
                i += 2
                count, distance = (b0 >> 4) + 3, ((b0 & 0xF) << 8 | b1) + 1
                if distance > len(out):
                    raise ValueError("données LZ77 invalides")
                for _ in range(count):
                    out.append(out[-distance])
            else:
                out.append(data[i])
                i += 1
    return bytes(out[:size])


def gpc_file(archive: bytes, name: str) -> bytes:
    """The file called name inside a GPC2 archive, decompressed."""
    if archive[:4] != b"GPC2":
        raise ValueError("pas une archive GPC2")
    count = struct.unpack_from("<H", archive, 4)[0] & 0xFFF
    first_file = struct.unpack_from("<H", archive, 0xA)[0] * 4
    uncompressed = struct.unpack_from("<I", archive, 0x10)[0] >> 28 & 1
    entries = decompress(archive[0x14:])
    crc = zlib.crc32(name.encode("ascii"))
    for k in range(count):
        entry_crc, offset, size = struct.unpack_from("<III", entries, 12 * k)
        if entry_crc == crc:
            start = first_file + (offset & 0xFFFFFF) * 4
            data = archive[start:start + (size & 0xFFFFFF)]
            return bytes(data) if uncompressed else decompress(data)
    raise KeyError(f"{name} absent de l'archive")


def _chunk(pac: bytes, tag: bytes, start: int) -> int:
    offset = pac.find(tag, start)
    if offset < 0:
        raise ValueError(f"bloc {tag.decode()} absent de l'image")
    return offset


def pac_picture(pac: bytes) -> tuple[int, int, bytes]:
    """The first picture of a .pac file: (width, height, 8-bit RGB pixels row after row).
    Each block is a name, then the block: CHAR (tile bytes at 0x10, their size at 0xC),
    PALT (BGR555 colors at 0xC, their size at 8), SCRN (columns, rows at 4, entries at 0x10)."""
    char = _chunk(pac, b"CHAR", 0)
    palt = _chunk(pac, b"PALT", char + 0x10 + struct.unpack_from("<I", pac, char + 0xC)[0])
    scrn = _chunk(pac, b"SCRN", palt + 0xC + struct.unpack_from("<I", pac, palt + 8)[0])
    tiles = pac[char + 0x10:]
    palette = []
    for k in range(256):
        c = struct.unpack_from("<H", pac, palt + 0xC + 2 * k)[0]
        palette.append(bytes(v << 3 | v >> 2 for v in (c & 31, c >> 5 & 31, c >> 10 & 31)))
    cols, rows = struct.unpack_from("<HH", pac, scrn + 4)
    width, height = cols * 8, rows * 8
    pixels = bytearray(width * height * 3)
    for ty in range(rows):
        for tx in range(cols):
            entry = struct.unpack_from("<H", pac, scrn + 0x10 + 2 * (ty * cols + tx))[0]
            tile, hflip, vflip = entry & 0x3FF, entry >> 10 & 1, entry >> 11 & 1
            for y in range(8):
                src = tile * 64 + (7 - y if vflip else y) * 8
                for x in range(8):
                    o = ((ty * 8 + y) * width + tx * 8 + x) * 3
                    pixels[o:o + 3] = palette[tiles[src + (7 - x if hflip else x)]]
    return width, height, bytes(pixels)
