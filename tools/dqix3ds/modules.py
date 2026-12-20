"""The game's code modules as `extract` wrote them: main (static ARM9), itcm, dtcm and the
ARM9 overlays, each with its load address."""

from __future__ import annotations

import json
from dataclasses import dataclass
from pathlib import Path

from .arm import Memory


@dataclass
class Module:
    name: str           # main, itcm, dtcm, ov000 ... ov034
    path: Path
    mem: Memory
    overlay_id: int | None = None

    @property
    def base(self) -> int:
        return self.mem.base


def load_modules(extract_dir: Path) -> dict[str, Module]:
    info = json.loads((extract_dir / "info.json").read_text(encoding="utf-8"))
    modules: dict[str, Module] = {}

    def add(name: str, rel: str, addr: int, overlay_id: int | None = None) -> None:
        path = extract_dir / rel
        modules[name] = Module(name, path, Memory(addr, path.read_bytes()), overlay_id)

    static = info["arm9"]["static"]
    add("main", static["file"], static["addr"])
    for block in info["arm9"]["autoload"]:
        if block["region"] in ("itcm", "dtcm"):
            add(block["region"], block["file"], block["addr"])
    for ov in info["overlays9"]:
        add(f"ov{ov['id']:03d}", ov["file"], ov["addr"], ov["id"])
    return modules
