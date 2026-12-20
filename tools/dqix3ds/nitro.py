"""NitroSDK program layout: module params, the decompressed ARM9/ARM7 images, autoload blocks
(code and data the startup code copies to ITCM, DTCM or WRAM) and decompressed overlays."""

from __future__ import annotations

import struct
from dataclasses import dataclass, field

from . import blz
from .rom import NdsRom, OverlayEntry

NITROCODE_BE = 0xDEC00621
NITROCODE_LE = 0x2106C0DE
# Both magic words, as stored at module params + 0x1C.
_PARAMS_TAIL = struct.pack("<II", NITROCODE_BE, NITROCODE_LE)


@dataclass(frozen=True)
class ModuleParams:
    offset: int  # offset of the structure in the image
    autoload_list: int
    autoload_list_end: int
    autoload_start: int
    static_bss_start: int
    static_bss_end: int
    compressed_static_end: int
    sdk_version: int

    @property
    def sdk_version_str(self) -> str:
        v = self.sdk_version
        return f"{v >> 24}.{(v >> 16) & 0xFF}.{v & 0xFFFF}"


@dataclass(frozen=True)
class AutoloadBlock:
    ram_addr: int
    data: bytes
    bss_size: int

    @property
    def region(self) -> str:
        a = self.ram_addr
        if a < 0x02000000:
            return "itcm"
        if 0x02000000 <= a < 0x03000000:
            return "dtcm" if a >= 0x027C0000 else "main"
        if 0x03000000 <= a < 0x03800000:
            return "shared_wram"
        if 0x03800000 <= a < 0x04000000:
            return "arm7_wram"
        return "other"


@dataclass
class ProgramImage:
    """An ARM9 or ARM7 program as it sits in RAM once its startup code has run."""
    cpu: str
    load_addr: int
    entry: int
    image: bytes  # decompressed, before the autoload blocks are moved out
    params: ModuleParams | None
    was_compressed: bool
    autoload: list[AutoloadBlock] = field(default_factory=list)

    @property
    def static_end(self) -> int:
        """End address of the code that stays at the load address (the autoload blocks follow it)."""
        if self.params and self.params.autoload_start:
            return self.params.autoload_start
        return self.load_addr + len(self.image)

    @property
    def static_data(self) -> bytes:
        return self.image[:self.static_end - self.load_addr]


def _find_params(image: bytes, hint: int | None) -> int | None:
    if hint is not None and 0 <= hint and hint + 0x24 <= len(image):
        if image[hint + 0x1C:hint + 0x24] == _PARAMS_TAIL:
            return hint
    pos = image.find(_PARAMS_TAIL)
    return pos - 0x1C if pos >= 0x1C else None


def _parse_params(image: bytes, offset: int) -> ModuleParams:
    fields = struct.unpack_from("<7I", image, offset)
    return ModuleParams(offset, *fields)


def _autoload_blocks(image: bytes, load: int, params: ModuleParams) -> list[AutoloadBlock]:
    blocks = []
    if not params.autoload_list or params.autoload_list_end <= params.autoload_list:
        return blocks
    data_pos = params.autoload_start - load
    for addr in range(params.autoload_list, params.autoload_list_end, 12):
        ram, size, bss = struct.unpack_from("<3I", image, addr - load)
        blocks.append(AutoloadBlock(ram, image[data_pos:data_pos + size], bss))
        data_pos += size
    return blocks


def _load_program(cpu: str, raw: bytes, load: int, entry: int, params_hint: int | None) -> ProgramImage:
    params_off = _find_params(raw, params_hint)
    params = _parse_params(raw, params_off) if params_off is not None else None
    image = raw
    compressed = False
    if params and params.compressed_static_end:
        comp_len = params.compressed_static_end - load
        if not 0 < comp_len <= len(raw):
            raise blz.BlzError(f"{cpu}: compressed end 0x{params.compressed_static_end:08X} is outside the binary")
        image = blz.decompress(raw[:comp_len]) + raw[comp_len:]
        compressed = True
        # Do what the startup code does after decompressing: clear the compressed-end field.
        patched = bytearray(image)
        struct.pack_into("<I", patched, params.offset + 0x14, 0)
        image = bytes(patched)
        params = _parse_params(image, params.offset)
    prog = ProgramImage(cpu, load, entry, image, params, compressed)
    if params:
        prog.autoload = _autoload_blocks(image, load, params)
    return prog


def load_arm9(rom: NdsRom) -> ProgramImage:
    footer = rom.arm9_footer()
    hint = footer[1] if footer and footer[0] == NITROCODE_BE else None
    return _load_program("arm9", rom.arm9_binary(), rom.arm9.ram_addr, rom.arm9.entry, hint)


def load_arm7(rom: NdsRom) -> ProgramImage:
    return _load_program("arm7", rom.arm7_binary(), rom.arm7.ram_addr, rom.arm7.entry, None)


def load_overlay(rom: NdsRom, entry: OverlayEntry) -> bytes:
    data = rom.file_data(entry.file_id)
    if entry.is_compressed:
        data = blz.decompress(data[:entry.compressed_size] if entry.compressed_size else data)
    if len(data) != entry.ram_size:
        raise blz.BlzError(f"overlay {entry.id}: {len(data)} bytes after loading, table says {entry.ram_size}")
    return data
