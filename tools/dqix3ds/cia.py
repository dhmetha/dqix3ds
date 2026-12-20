"""The CIA: the application installed on the HOME Menu, next to the user's other games.

makerom packs the ELF with the icon (SMDH), a banner and the rights listed in
config/dqix3ds.rsf. The banner is the picture and sound of the top screen when the application
is selected on the HOME Menu. Its picture is the top of the game's title screen (logo and sky),
taken from the user's ROM at build time like the icon, in each of the game's five languages:
the console shows the one of its own language, English otherwise. bannertool makes one banner
per language, merge_banners puts their pictures together. The sound is silence. Both tools are
installed apart from devkitPro (README).
"""

from __future__ import annotations

import struct
import subprocess
import zlib
from pathlib import Path

from .level5 import gpc_file, pac_picture
from .rom import NdsRom

BANNER_W, BANNER_H = 256, 128
# Top screen of the title screen, logo included: one archive per time of day (the game picks
# by the console's clock), one picture per language in each.
TITLE_PICTURES = {"jour": "bg_up", "soir": "bg_up1", "nuit": "bg_up2"}
DEFAULT_BANNER = "jour"
# Picture slots of the banner (CBMD) for each language of the game, numbered as in bannertool's
# enum CBMDCGFX: 0 common (used when the console's language has no picture of its own),
# 2-5 Europe French, German, Italian, Spanish, 11-12 America French, Spanish.
CBMD_SLOTS = {"en": (0,), "fr": (2, 11), "de": (3,), "it": (4,), "es": (5, 12)}
_CBMD_HEADER = 0x88  # magic, zero, 14 picture offsets, padding, sound offset at 0x84


def png_rgba(width: int, height: int, rgba: bytes) -> bytes:
    """A PNG file from 8-bit RGBA pixels, row after row."""
    def chunk(kind: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

    stride = width * 4
    raw = b"".join(b"\0" + rgba[y * stride:(y + 1) * stride] for y in range(height))
    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw, 9))
            + chunk(b"IEND", b""))


def banner_image(rom: NdsRom, lang: str, variant: str = DEFAULT_BANNER) -> bytes:
    """The banner picture (PNG, 256x128): the top 128 rows of the title screen's top screen,
    where the logo and its subtitle are; the copyright lines below them are left out."""
    name = TITLE_PICTURES[variant]
    archive = rom.file_by_path(f"data/menu/{name}.gp2")
    width, height, rgb = pac_picture(gpc_file(archive, f"{name}_{lang}.pac"))
    if width != BANNER_W or height < BANNER_H:
        raise ValueError(f"écran titre de taille inattendue : {width}x{height}")
    rgb = rgb[:BANNER_W * BANNER_H * 3]
    rgba = bytearray(BANNER_W * BANNER_H * 4)
    rgba[0::4], rgba[1::4], rgba[2::4] = rgb[0::3], rgb[1::3], rgb[2::3]
    rgba[3::4] = b"\xff" * (BANNER_W * BANNER_H)
    return png_rgba(BANNER_W, BANNER_H, bytes(rgba))


def merge_banners(banners: dict[str, bytes]) -> bytes:
    """One banner (CBMD and its sound) from bannertool's banners, one per language: the picture
    of each language goes in its slots (CBMD_SLOTS), the sound is taken from the first."""
    header = bytearray(_CBMD_HEADER)
    header[:4] = b"CBMD"
    body = bytearray()
    sound = b""
    for lang, bnr in banners.items():
        if bnr[:4] != b"CBMD":
            raise ValueError(f"bannière {lang} : pas un fichier CBMD")
        picture, sound_at = struct.unpack_from("<I", bnr, 8)[0], struct.unpack_from("<I", bnr, 0x84)[0]
        for slot in CBMD_SLOTS[lang]:
            struct.pack_into("<I", header, 8 + 4 * slot, _CBMD_HEADER + len(body))
        body += bnr[picture:sound_at]  # the compressed picture (LZ11), with bannertool's padding
        body += bytes(-(_CBMD_HEADER + len(body)) % 0x10)
        sound = sound or bnr[sound_at:]
    struct.pack_into("<I", header, 0x84, _CBMD_HEADER + len(body))
    return bytes(header + body + sound)


def silent_wav(seconds: float = 0.5, rate: int = 22050) -> bytes:
    """A WAV of silence (16-bit mono): the banner's sound is required, the game's has none."""
    data = b"\0\0" * int(seconds * rate)
    fmt = struct.pack("<HHIIHH", 1, 1, rate, rate * 2, 2, 16)
    return (b"RIFF" + struct.pack("<I", 4 + 8 + len(fmt) + 8 + len(data)) + b"WAVE"
            + b"fmt " + struct.pack("<I", len(fmt)) + fmt
            + b"data" + struct.pack("<I", len(data)) + data)


def _run(cmd: list[str]) -> None:
    result = subprocess.run(cmd, capture_output=True, text=True, errors="replace")
    if result.returncode != 0:
        output = (result.stdout + result.stderr).strip()
        raise RuntimeError(f"échec de : {' '.join(cmd)}\n{output}")


def make_cia(rom: NdsRom, elf: Path, smdh: Path, rsf: Path, out_dir: Path,
             makerom: str, bannertool: str, banner: str = DEFAULT_BANNER) -> Path:
    """Builds out_dir/dqix3ds.cia; returns its path. banner: jour, soir or nuit."""
    wav, bnr = out_dir / "banner.wav", out_dir / "dqix3ds.bnr"
    wav.write_bytes(silent_wav())
    banners = {}
    for lang in CBMD_SLOTS:
        png, part = out_dir / f"banner_{lang}.png", out_dir / f"banner_{lang}.bnr"
        png.write_bytes(banner_image(rom, lang, banner))
        _run([bannertool, "makebanner", "-i", str(png), "-a", str(wav), "-o", str(part)])
        banners[lang] = part.read_bytes()
    bnr.write_bytes(merge_banners(banners))
    cia = out_dir / "dqix3ds.cia"
    _run([makerom, "-f", "cia", "-target", "t", "-o", str(cia), "-rsf", str(rsf),
          "-elf", str(elf), "-icon", str(smdh), "-banner", str(bnr)])
    return cia
