"""Checks a 3DSX the way the console's loader will read it, before it goes on the SD card.

Luma3DS loads a 3DSX in its `loader` sysmodule (Ldr_CodesetFrom3dsx in
sysmodules/loader/source/3dsx.c). When that fails, `loader` itself stops on a trap: the
console freezes on launch and leaves only a crash dump of `loader`, which says nothing of
the cause. The checks here are the ones that function makes on the file.

The one a C change can break: an absolute relocation stores its target as an offset from the
start of the program, and the loader reads the top 4 bits of that word as a subtype that must
be 0. A constant address below the program (GCC folds `array - 0x04000000` out of
`array[addr - 0x04000000]`) wraps around to 0xFxxxxxxx and makes the whole file unloadable.
"""

from __future__ import annotations

import struct
from pathlib import Path

_HEADER = struct.Struct("<4sHHIIIIII")
_PAGE = 0x1000


def _pages(size: int) -> int:
    return (size + _PAGE - 1) & ~(_PAGE - 1)


def check_3dsx(data: bytes, elf_base: int = 0x00100000) -> list[str]:
    """What Luma's loader would refuse in this 3DSX, as messages; empty if it loads."""
    if len(data) < _HEADER.size:
        return ["fichier trop court pour un en-tête 3DSX"]
    magic, header_size, reloc_hdr_size, _ver, _flags, code, rodata, data_size, bss = _HEADER.unpack_from(data)
    if magic != b"3DSX":
        return ["ce n'est pas un 3DSX (magic)"]
    n_tables = reloc_hdr_size // 4
    if 3 * 4 * n_tables > _PAGE:
        return [f"en-têtes de relocations trop grands ({reloc_hdr_size} octets)"]
    if bss > data_size:
        return [f"bss ({bss:#x}) plus grand que le segment data ({data_size:#x})"]

    seg_sizes = [_pages(code), _pages(rodata), _pages(data_size)]
    file_sizes = [code, rodata, data_size - bss]
    off = header_size
    tables = []
    for _ in range(3):
        if off + reloc_hdr_size > len(data):
            return ["en-têtes de relocations tronqués"]
        tables.append(struct.unpack_from(f"<{n_tables}I", data, off))
        off += reloc_hdr_size
    seg_file_offsets = []
    for size in file_sizes:
        seg_file_offsets.append(off)
        off += size
    if off > len(data):
        return [f"segments tronqués (le fichier fait {len(data):#x} octets, il en faut {off:#x})"]

    problems: list[str] = []
    for seg in range(3):
        for table in range(n_tables):
            count = tables[seg][table]
            if table >= 2:  # tables the loader does not know: skipped
                off += count
                continue
            if off + 4 * count > len(data):
                problems.append(f"table de relocations {seg},{table} tronquée")
                return problems
            pos, end = 0, seg_sizes[seg] // 4
            for k in range(count):
                skip, patch = struct.unpack_from("<HH", data, off + 4 * k)
                if pos >= end:
                    break
                pos += skip
                for _ in range(patch):
                    if pos >= end:
                        break
                    word_off = 4 * pos
                    word = (struct.unpack_from("<I", data, seg_file_offsets[seg] + word_off)[0]
                            if word_off + 4 <= file_sizes[seg] else 0)
                    subtype = word >> 28
                    if (table == 0 and subtype != 0) or (table == 1 and subtype > 1):
                        kind = "absolue" if table == 0 else "relative"
                        problems.append(
                            f"relocation {kind} refusée dans le segment {('code', 'rodata', 'data')[seg]} "
                            f"à {elf_base + sum(seg_sizes[:seg]) + word_off:#010x} (valeur {word:#010x}) : "
                            "adresse constante hors du programme")
                    pos += 1
            off += 4 * count
    return problems


def check_3dsx_file(path: Path) -> list[str]:
    return check_3dsx(path.read_bytes())
