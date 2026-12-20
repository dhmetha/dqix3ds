"""Nintendo DS ROM (.nds) reader: header, ARM9/ARM7 binaries, overlay tables and the NitroROM
file system (FNT names, FAT offsets)."""

from __future__ import annotations

import hashlib
import mmap
import struct
from dataclasses import dataclass
from pathlib import Path


@dataclass(frozen=True)
class BinaryInfo:
    rom_offset: int
    entry: int
    ram_addr: int
    size: int


@dataclass(frozen=True)
class OverlayEntry:
    id: int
    ram_addr: int
    ram_size: int
    bss_size: int
    sinit_start: int
    sinit_end: int
    file_id: int
    compressed_size: int
    flags: int

    @property
    def is_compressed(self) -> bool:
        return bool(self.flags & 1)


@dataclass(frozen=True)
class FileEntry:
    id: int
    path: str | None  # None for unnamed files (overlays)
    start: int
    end: int

    @property
    def size(self) -> int:
        return self.end - self.start


class NdsRom:
    def __init__(self, path: str | Path):
        self.path = Path(path)
        self._file = open(self.path, "rb")
        self.buf = mmap.mmap(self._file.fileno(), 0, access=mmap.ACCESS_READ)
        h = self.buf[:0x200]

        def u32(off: int) -> int:
            return struct.unpack_from("<I", h, off)[0]

        self.title = h[0:12].rstrip(b"\0").decode("ascii", "replace")
        self.game_code = h[12:16].decode("ascii", "replace")
        self.maker_code = h[16:18].decode("ascii", "replace")
        self.unit_code = h[0x12]
        self.rom_version = h[0x1E]
        self.arm9 = BinaryInfo(*struct.unpack_from("<4I", h, 0x20))
        self.arm7 = BinaryInfo(*struct.unpack_from("<4I", h, 0x30))
        self.fnt_offset, self.fnt_size, self.fat_offset, self.fat_size = struct.unpack_from("<4I", h, 0x40)
        self.ovt9_offset, self.ovt9_size, self.ovt7_offset, self.ovt7_size = struct.unpack_from("<4I", h, 0x50)
        self.banner_offset = u32(0x68)
        self.used_size = u32(0x80)

    def close(self) -> None:
        self.buf.close()
        self._file.close()

    def __enter__(self) -> "NdsRom":
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    def read(self, offset: int, size: int) -> bytes:
        if offset < 0 or offset + size > len(self.buf):
            raise ValueError(f"read 0x{offset:X}+0x{size:X} is outside the ROM")
        return self.buf[offset:offset + size]

    def sha1(self) -> str:
        digest = hashlib.sha1()
        chunk = 8 << 20
        for off in range(0, len(self.buf), chunk):
            digest.update(self.buf[off:off + chunk])
        return digest.hexdigest()

    def arm9_binary(self) -> bytes:
        return self.read(self.arm9.rom_offset, self.arm9.size)

    def arm7_binary(self) -> bytes:
        return self.read(self.arm7.rom_offset, self.arm7.size)

    def arm9_footer(self) -> tuple[int, int, int] | None:
        """The 12 bytes after the ARM9 binary: nitrocode, module params offset, and a third word."""
        raw = self.read(self.arm9.rom_offset + self.arm9.size, 12)
        return struct.unpack("<3I", raw) if len(raw) == 12 else None

    def fat(self) -> list[tuple[int, int]]:
        raw = self.read(self.fat_offset, self.fat_size)
        return [struct.unpack_from("<II", raw, i) for i in range(0, len(raw) - 7, 8)]

    def file_data(self, file_id: int) -> bytes:
        start, end = self.fat()[file_id]
        return self.read(start, end - start)

    def file_by_path(self, path: str) -> bytes:
        """A file of the ROM's file system, by its path (e.g. data/menu/bg_up.gp2)."""
        for entry in self.files():
            if entry.path == path:
                return self.file_data(entry.id)
        raise KeyError(f"{path} absent de la ROM")

    def _overlay_table(self, offset: int, size: int) -> list[OverlayEntry]:
        raw = self.read(offset, size)
        entries = []
        for i in range(0, len(raw) - 31, 32):
            ov_id, ram, ram_size, bss, sinit_s, sinit_e, file_id, size_flags = struct.unpack_from("<8I", raw, i)
            entries.append(OverlayEntry(ov_id, ram, ram_size, bss, sinit_s, sinit_e, file_id,
                                        size_flags & 0xFFFFFF, size_flags >> 24))
        return entries

    def overlays9(self) -> list[OverlayEntry]:
        return self._overlay_table(self.ovt9_offset, self.ovt9_size)

    def overlays7(self) -> list[OverlayEntry]:
        return self._overlay_table(self.ovt7_offset, self.ovt7_size)

    def files(self) -> list[FileEntry]:
        fat = self.fat()
        fnt = self.read(self.fnt_offset, self.fnt_size)
        names: dict[int, str] = {}

        def walk(dir_index: int, prefix: str, depth: int) -> None:
            if depth > 64:
                raise ValueError("FNT directory tree is too deep (corrupt ROM?)")
            sub_offset, file_id, _ = struct.unpack_from("<IHH", fnt, dir_index * 8)
            pos = sub_offset
            while True:
                kind = fnt[pos]
                pos += 1
                if kind == 0:
                    break
                name = fnt[pos:pos + (kind & 0x7F)].decode("shift_jis", "backslashreplace")
                pos += kind & 0x7F
                if kind & 0x80:
                    sub_dir = struct.unpack_from("<H", fnt, pos)[0]
                    pos += 2
                    walk(sub_dir & 0xFFF, f"{prefix}{name}/", depth + 1)
                else:
                    names[file_id] = prefix + name
                    file_id += 1

        walk(0, "", 0)
        return [FileEntry(i, names.get(i), start, end) for i, (start, end) in enumerate(fat)]

    def banner_titles(self) -> dict[str, str]:
        """Game titles from the banner, per language (each title is UTF-16, 0x100 bytes)."""
        if not self.banner_offset:
            return {}
        raw = self.read(self.banner_offset, 0x840)
        langs = ["ja", "en", "fr", "de", "it", "es"]
        titles = {}
        for i, lang in enumerate(langs):
            text = raw[0x240 + i * 0x100:0x340 + i * 0x100].decode("utf-16-le", "replace")
            titles[lang] = text.split("\0", 1)[0]
        return titles
