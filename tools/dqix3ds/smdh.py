"""Icon and titles of the 3DS application (SMDH), made from the banner of the user's ROM.

The DS banner holds a 32x32 icon (16 colors) and the title in six languages; the SMDH wants a
48x48 and a 24x24 icon (RGB565, in 8x8 tiles) and titles in sixteen languages. Nothing of the
game is in the repository: the icon is taken from the ROM at build time.
"""

from __future__ import annotations

import struct

from .rom import NdsRom

SMDH_SIZE = 0x36C0
# SMDH title slots: ja en fr de it es zh ko nl pt ru tw, then 4 unused. DS banner: ja en fr de it es.
_DS_LANG_FOR_SLOT = [0, 1, 2, 3, 4, 5] + [1] * 10


def _ds_icon_rgb(banner: bytes) -> list[list[tuple[float, float, float]]]:
    """The 32x32 banner icon as RGB in 0..1, transparent pixels on white."""
    return [[p or (1.0, 1.0, 1.0) for p in row] for row in ds_icon_pixels(banner)]


def ds_icon_pixels(banner: bytes) -> list[list[tuple[float, float, float] | None]]:
    """The 32x32 banner icon as RGB in 0..1, None where it is transparent."""
    bitmap = banner[0x20:0x220]
    palette = []
    for i in range(16):
        c = struct.unpack_from("<H", banner, 0x220 + 2 * i)[0]
        palette.append(((c & 31) / 31, ((c >> 5) & 31) / 31, ((c >> 10) & 31) / 31))
    pixels: list[list[tuple[float, float, float] | None]] = [[None] * 32 for _ in range(32)]
    for tile in range(16):
        tx, ty = tile % 4, tile // 4
        for i in range(64):
            byte = bitmap[tile * 32 + i // 2]
            index = (byte >> 4) if i & 1 else (byte & 15)
            if index:
                pixels[ty * 8 + i // 8][tx * 8 + i % 8] = palette[index]
    return pixels


def _resample(src: list[list[tuple[float, float, float]]], size: int) -> list[list[tuple[float, float, float]]]:
    """Scales a square image by area averaging (each output pixel is the mean of what it covers)."""
    n = len(src)
    scale = n / size
    out = []
    for oy in range(size):
        row = []
        y0, y1 = oy * scale, (oy + 1) * scale
        for ox in range(size):
            x0, x1 = ox * scale, (ox + 1) * scale
            acc = [0.0, 0.0, 0.0]
            total = 0.0
            for sy in range(int(y0), min(n, int(y1 + 0.9999))):
                wy = min(y1, sy + 1) - max(y0, sy)
                for sx in range(int(x0), min(n, int(x1 + 0.9999))):
                    w = wy * (min(x1, sx + 1) - max(x0, sx))
                    if w <= 0:
                        continue
                    p = src[sy][sx]
                    acc[0] += p[0] * w
                    acc[1] += p[1] * w
                    acc[2] += p[2] * w
                    total += w
            row.append(tuple(a / total for a in acc))
        out.append(row)
    return out


def _tiled_rgb565(img: list[list[tuple[float, float, float]]]) -> bytes:
    """RGB565 in 8x8 tiles, pixels in Z order inside each tile (the 3DS GPU's layout)."""
    size = len(img)
    out = bytearray()
    for ty in range(0, size, 8):
        for tx in range(0, size, 8):
            for i in range(64):
                x = (i & 1) | ((i >> 1) & 2) | ((i >> 2) & 4)
                y = ((i >> 1) & 1) | ((i >> 2) & 2) | ((i >> 3) & 4)
                r, g, b = img[ty + y][tx + x]
                v = (round(r * 31) << 11) | (round(g * 63) << 5) | round(b * 31)
                out += struct.pack("<H", v)
    return bytes(out)


def _utf16(text: str, size: int) -> bytes:
    data = text.encode("utf-16-le")[: size - 2]
    return data + b"\0" * (size - len(data))


def build_smdh(rom: NdsRom) -> bytes:
    banner = rom.read(rom.banner_offset, 0x840)
    titles = rom.banner_titles()
    langs = ["ja", "en", "fr", "de", "it", "es"]
    smdh = bytearray(SMDH_SIZE)
    smdh[0:4] = b"SMDH"
    for slot in range(16):
        lines = [line.strip() for line in titles.get(langs[_DS_LANG_FOR_SLOT[slot]], "").split("\n") if line.strip()]
        if not lines:
            lines = ["Dragon Quest IX"]
        short = lines[0]
        long = " - ".join(lines[:2]) if len(lines) >= 3 else lines[0]
        publisher = lines[-1] if len(lines) >= 2 else ""
        base = 8 + slot * 0x200
        smdh[base:base + 0x80] = _utf16(short, 0x80)
        smdh[base + 0x80:base + 0x180] = _utf16(long, 0x100)
        smdh[base + 0x180:base + 0x200] = _utf16(publisher, 0x80)
    # Settings: no age ratings, all regions, visible on the HOME menu.
    struct.pack_into("<I", smdh, 0x2018, 0x7FFFFFFF)
    struct.pack_into("<I", smdh, 0x2028, 0x0001)
    icon = _ds_icon_rgb(banner)
    smdh[0x2040:0x24C0] = _tiled_rgb565(_resample(icon, 24))
    smdh[0x24C0:0x36C0] = _tiled_rgb565(_resample(icon, 48))
    return bytes(smdh)
