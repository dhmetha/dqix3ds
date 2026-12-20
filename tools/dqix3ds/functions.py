"""The game's function list: address, instruction set (ARM or Thumb), size and name of each
function, per module.

The list comes from the DQIX decompilation project (github.com/DQIX/dqix-decomp, public
domain), whose EUR configuration targets exactly our ROM. `import-functions` converts it to
`config/functions.tsv`, which is versioned here so the build does not depend on that project.
"""

from __future__ import annotations

import re
from dataclasses import dataclass
from pathlib import Path

_SYMBOL_RE = re.compile(
    r"^(?P<name>\S+) kind:function\((?P<mode>arm|thumb),size=0x(?P<size>[0-9a-fA-F]+)\)"
    r" addr:0x(?P<addr>[0-9a-fA-F]+)")


@dataclass(frozen=True)
class Function:
    module: str
    addr: int
    thumb: bool
    size: int
    name: str

    @property
    def end(self) -> int:
        return self.addr + self.size


def read_decomp_config(arm9_config_dir: Path) -> list[Function]:
    """Read every symbols.txt under dqix-decomp's config/<version>/arm9 directory."""
    sources = [("main", arm9_config_dir / "symbols.txt"),
               ("itcm", arm9_config_dir / "itcm" / "symbols.txt"),
               ("dtcm", arm9_config_dir / "dtcm" / "symbols.txt")]
    for ov_dir in sorted((arm9_config_dir / "overlays").iterdir()):
        sources.append((ov_dir.name, ov_dir / "symbols.txt"))

    functions = []
    for module, path in sources:
        if not path.exists():
            continue
        for line in path.read_text(encoding="utf-8").splitlines():
            m = _SYMBOL_RE.match(line)
            if m:
                functions.append(Function(module, int(m["addr"], 16), m["mode"] == "thumb",
                                          int(m["size"], 16), m["name"]))
    functions.sort(key=lambda f: (f.module, f.addr))
    return functions


HEADER = ("# Functions of Dragon Quest IX (EUR, YDQP), from github.com/DQIX/dqix-decomp\n"
          "# (config/eur/arm9, public domain / Unlicense), converted by `dqix3ds.py import-functions`.\n"
          "# module\taddress\tmode\tsize\tname\n")


def write_tsv(functions: list[Function], path: Path, source_commit: str | None = None) -> None:
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(HEADER)
        if source_commit:
            f.write(f"# source commit: {source_commit}\n")
        for fn in functions:
            f.write(f"{fn.module}\t{fn.addr:08X}\t{'thumb' if fn.thumb else 'arm'}\t{fn.size:X}\t{fn.name}\n")


def read_tsv(path: Path) -> list[Function]:
    functions = []
    for line in path.read_text(encoding="utf-8").splitlines():
        if not line or line.startswith("#"):
            continue
        module, addr, mode, size, name = line.split("\t")
        functions.append(Function(module, int(addr, 16), mode == "thumb", int(size, 16), name))
    return functions
