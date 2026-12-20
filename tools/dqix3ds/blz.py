"""Backward LZ ("BLZ") decompression, the format NitroSDK uses for ARM9 binaries and overlays.

The compressed stream is read from its end towards its start and the output is written the
same way, in place: bytes before the compressed region are left untouched. The last 8 bytes
of the input are a footer:

    u32 top_and_header: bits 0-23 = length of the compressed region, counted from the end of
                        the input; bits 24-31 = length of the footer (8, plus any padding)
    u32 extra:          how many bytes the data grows by when decompressed
"""

from __future__ import annotations

import struct


class BlzError(ValueError):
    pass


def decompressed_size(data: bytes) -> int:
    if len(data) < 8:
        raise BlzError("input shorter than the BLZ footer")
    return len(data) + struct.unpack_from("<I", data, len(data) - 4)[0]


def decompress(data: bytes) -> bytes:
    n = len(data)
    if n < 8:
        raise BlzError("input shorter than the BLZ footer")
    top_and_header, extra = struct.unpack_from("<II", data, n - 8)
    header_len = top_and_header >> 24
    region_len = top_and_header & 0xFFFFFF
    if header_len < 8 or header_len > region_len or region_len > n:
        raise BlzError(f"bad footer: header {header_len}, region {region_len}, input {n}")

    out = bytearray(data)
    out.extend(bytes(extra))
    top = n - region_len
    src = n - header_len
    dst = n + extra

    while src > top:
        src -= 1
        flags = out[src]
        for _ in range(8):
            if src <= top:
                break
            if flags & 0x80:
                src -= 2
                token = out[src] | (out[src + 1] << 8)
                length = (token >> 12) + 3
                disp = (token & 0xFFF) + 3
                if dst - length < top:
                    raise BlzError("back-reference writes below the compressed region")
                if disp >= length:
                    out[dst - length:dst] = out[dst - length + disp:dst + disp]
                    dst -= length
                else:
                    # Overlapping copy: must go one byte at a time, from the end.
                    for _ in range(length):
                        dst -= 1
                        out[dst] = out[dst + disp]
            else:
                src -= 1
                dst -= 1
                out[dst] = out[src]
            flags = (flags << 1) & 0xFF

    if dst != top:
        raise BlzError(f"stream ended with {dst - top} bytes left to write")
    return bytes(out)
