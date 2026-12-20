"""Reads the samples of the PC build's profiler (DQIX_PROFILE=<file>, runtime/src/sampler_win.c)
and lists the functions where the time goes.

    python tools/profile.py build/pc/dqix3ds.exe build/pc/profile.bin [-n 40] [--frames 1700-3400]

Needs nm and objdump (MSYS2, mingw-w64-ucrt-x86_64-binutils) in the PATH. Inlined functions
count in the function they were inlined into; generated functions (F_main_xxxxxxxx...) are the
game's own, named after the address of their DS code.
"""

import argparse
import bisect
import collections
import struct
import subprocess


def image_base(exe):
    out = subprocess.run(["objdump", "-p", exe], capture_output=True, text=True, check=True).stdout
    for line in out.splitlines():
        if line.startswith("ImageBase"):
            return int(line.split()[1], 16)
    raise SystemExit("ImageBase introuvable dans " + exe)


def text_symbols(exe):
    out = subprocess.run(["nm", "-n", "--defined-only", exe], capture_output=True, text=True, check=True).stdout
    addrs, names = [], []
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[1] in "tT":
            addrs.append(int(parts[0], 16))
            names.append(parts[2])
    return addrs, names


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("exe")
    ap.add_argument("samples")
    ap.add_argument("-n", type=int, default=40, help="lignes affichées")
    ap.add_argument("--frames", help="seulement ces images du DS, début-fin")
    args = ap.parse_args()

    data = open(args.samples, "rb").read()
    base = struct.unpack_from("<Q", data)[0]
    words = struct.unpack_from("<%dQ" % (len(data) // 8 - 1), data, 8)
    first, last = (int(x) for x in args.frames.split("-")) if args.frames else (0, 1 << 63)
    pcs = [pc for frame, pc in zip(words[0::2], words[1::2]) if first <= frame <= last]
    pref = image_base(args.exe)
    addrs, names = text_symbols(args.exe)

    counts = collections.Counter()
    for pc in pcs:
        a = pc - base + pref
        i = bisect.bisect_right(addrs, a) - 1
        counts[names[i] if 0 <= i and a - addrs[i] < 1 << 20 else "(hors du programme)"] += 1

    total = len(pcs)
    print("%d échantillons" % total)
    game = sum(n for name, n in counts.items() if name.startswith("F_"))
    print("code du jeu (F_*) : %.1f %%" % (100.0 * game / total if total else 0))
    for name, n in counts.most_common(args.n):
        print("%6.2f %%  %s" % (100.0 * n / total, name))


if __name__ == "__main__":
    main()
