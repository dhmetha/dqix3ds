"""The CIA: the application installed on the HOME Menu, next to the user's other games.

makerom packs the ELF with the icon (SMDH), a banner and the rights listed in
config/dqix3ds.rsf; each version of the game gets its own title ID (unique_id in
config/game.toml), so that they can be installed side by side. The banner is what the top screen
shows and plays when the application is selected on the HOME Menu, always made on the user's PC:
by default a 3D scene made of the game's own models and title, from their ROM (banner3d.py), or the
title screen as a flat picture. A 3D scene is large: the file holds only one, its title in the
language of the PC. Flat pictures, European and American versions: one per language of the game (the
console shows the one of its own language, English otherwise); the Japanese version has one.
bannertool makes each, merge_banners puts them together. The sound is silence.
Both tools are installed apart from devkitPro (README).
"""

from __future__ import annotations

import ctypes
import locale
import os
import struct
import subprocess
import zlib
from pathlib import Path

from .banner3d import TITLE_PICTURES, rom_banner, title_picture
from .rom import NdsRom

BANNER_W, BANNER_H = 256, 128
# The choices of --banner: what is shown, and at what time of day.
BANNERS = {
    "jeu": ("rom3d", "jour"), "jeu-soir": ("rom3d", "soir"), "jeu-nuit": ("rom3d", "nuit"),
    "jour": ("flat", "jour"), "soir": ("flat", "soir"), "nuit": ("flat", "nuit"),
}
DEFAULT_BANNER = "jeu"
# Picture slots of the banner (CBMD) for each language of the game, numbered as in bannertool's
# enum CBMDCGFX: 0 common (used when the console's language has no picture of its own),
# 2-5 Europe French, German, Italian, Spanish, 11-12 America French, Spanish. The Japanese
# picture goes in the common slot: it is the only one.
CBMD_SLOTS = {"en": (0,), "fr": (2, 11), "de": (3,), "it": (4,), "es": (5, 12)}
CBMD_SLOTS_JA = {"ja": (0,)}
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


def banner_slots(rom: NdsRom) -> dict[str, tuple[int, ...]]:
    """The languages of the title screen pictures in this ROM, and their banner slots."""
    try:
        rom.file_by_path(f"data/menu/{TITLE_PICTURES['jour']}.gp2")
    except KeyError:
        return CBMD_SLOTS_JA
    return CBMD_SLOTS


def pc_language() -> str:
    """The language of the PC's user, in two letters ("" if unknown). On Windows, the one of the
    regional settings: many use Windows itself in English."""
    if os.name == "nt":
        return locale.windows_locale.get(ctypes.windll.kernel32.GetUserDefaultLCID(), "")[:2]
    return (os.environ.get("LC_ALL") or os.environ.get("LC_MESSAGES") or os.environ.get("LANG") or "")[:2].lower()


def banner_image(rom: NdsRom, lang: str, variant: str = "jour") -> bytes:
    """The banner picture (PNG, 256x128): the top 128 rows of the title screen's top screen,
    where the logo and its subtitle are; the copyright lines below them are left out."""
    width, height, rgb = title_picture(rom, lang, variant)
    if width != BANNER_W or height < BANNER_H:
        raise ValueError(f"écran titre de taille inattendue : {width}x{height}")
    rgb = rgb[:BANNER_W * BANNER_H * 3]
    rgba = bytearray(BANNER_W * BANNER_H * 4)
    rgba[0::4], rgba[1::4], rgba[2::4] = rgb[0::3], rgb[1::3], rgb[2::3]
    rgba[3::4] = b"\xff" * (BANNER_W * BANNER_H)
    return png_rgba(BANNER_W, BANNER_H, bytes(rgba))


def merge_banners(banners: dict[str, bytes], slots: dict[str, tuple[int, ...]] = CBMD_SLOTS) -> bytes:
    """One banner (CBMD and its sound) from bannertool's banners, one per language: the picture
    of each language goes in its slots, the sound is taken from the first."""
    header = bytearray(_CBMD_HEADER)
    header[:4] = b"CBMD"
    body = bytearray()
    sound = b""
    for lang, bnr in banners.items():
        if bnr[:4] != b"CBMD":
            raise ValueError(f"bannière {lang} : pas un fichier CBMD")
        picture, sound_at = struct.unpack_from("<I", bnr, 8)[0], struct.unpack_from("<I", bnr, 0x84)[0]
        for slot in slots[lang]:
            struct.pack_into("<I", header, 8 + 4 * slot, _CBMD_HEADER + len(body))
        body += bnr[picture:sound_at]  # the compressed picture (LZ11), with bannertool's padding
        body += bytes(-(_CBMD_HEADER + len(body)) % 0x10)
        sound = sound or bnr[sound_at:]
    struct.pack_into("<I", header, 0x84, _CBMD_HEADER + len(body))
    return bytes(header + body + sound)


def silent_wav(seconds: float = 0.5, rate: int = 44100) -> bytes:
    """A WAV of silence: the banner's sound is required, the game's has none. In stereo (16-bit), as
    the HOME Menu expects."""
    data = b"\0\0" * 2 * int(seconds * rate)
    fmt = struct.pack("<HHIIHH", 1, 2, rate, rate * 4, 4, 16)
    return (b"RIFF" + struct.pack("<I", 4 + 8 + len(fmt) + 8 + len(data)) + b"WAVE"
            + b"fmt " + struct.pack("<I", len(fmt)) + fmt
            + b"data" + struct.pack("<I", len(data)) + data)


def _run(cmd: list[str]) -> None:
    result = subprocess.run(cmd, capture_output=True, text=True, errors="replace")
    if result.returncode != 0:
        output = (result.stdout + result.stderr).strip()
        raise RuntimeError(f"échec de : {' '.join(cmd)}\n{output}")


def make_cia(rom: NdsRom, elf: Path, smdh: Path, rsf: Path, out_dir: Path,
             makerom: str, bannertool: str, banner: str = DEFAULT_BANNER,
             unique_id: int = 0xFD909, lang: str = "") -> tuple[Path, list[str]]:
    """Builds out_dir/dqix3ds.cia; returns its path and the languages of the title on its banner.
    banner: one of BANNERS. unique_id: of the title ID (one per version of the game).
    lang: of the title in the 3D scene, that of the PC by default."""
    wav, bnr = out_dir / "banner.wav", out_dir / "dqix3ds.bnr"
    wav.write_bytes(silent_wav())
    for old in out_dir.glob("banner_*.*"):   # another version's languages
        old.unlink()
    kind, when = BANNERS[banner]

    def make(source: str, picture: Path, out: Path) -> None:
        _run([bannertool, "makebanner", source, str(picture), "-a", str(wav), "-o", str(out)])

    if kind == "flat":
        slots = banner_slots(rom)
        shown = list(slots)
        banners = {}
        for lang in slots:
            picture, part = out_dir / f"banner_{lang}.png", out_dir / f"banner_{lang}.bnr"
            picture.write_bytes(banner_image(rom, lang, when))
            make("-i", picture, part)
            banners[lang] = part.read_bytes()
        bnr.write_bytes(merge_banners(banners, slots))
    else:
        model = out_dir / "banner_3d.cgfx"
        languages = tuple(banner_slots(rom))
        shown = [next((l for l in (lang, pc_language()) if l in languages), languages[0])]
        model.write_bytes(rom_banner(rom, shown[0], when, languages))
        make("-ci", model, bnr)
    cia = out_dir / "dqix3ds.cia"
    _run([makerom, "-f", "cia", "-target", "t", "-o", str(cia), "-rsf", str(rsf), f"-DUNIQUE_ID=0x{unique_id:05X}",
          "-elf", str(elf), "-icon", str(smdh), "-banner", str(bnr)])
    return cia, shown
