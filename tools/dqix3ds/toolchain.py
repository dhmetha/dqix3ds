"""Where the external tools live: devkitPro (devkitARM for the 3DS build) and the PC compiler."""

from __future__ import annotations

import os
from pathlib import Path

_DEFAULT_DEVKITPRO = [Path("C:/devkitPro/msys2/opt/devkitpro"), Path("C:/devkitPro"), Path("/opt/devkitpro")]


def devkitpro() -> Path:
    env = os.environ.get("DEVKITPRO")
    candidates = ([Path(env)] if env else []) + _DEFAULT_DEVKITPRO
    for c in candidates:
        if (c / "devkitARM").is_dir():
            return c
    raise FileNotFoundError("devkitPro introuvable : installe devkitARM ou définis DEVKITPRO")


def devkitarm_tool(name: str) -> Path:
    exe = devkitpro() / "devkitARM" / "bin" / f"arm-none-eabi-{name}"
    if os.name == "nt":
        exe = exe.with_suffix(".exe")
    if not exe.exists():
        raise FileNotFoundError(f"{exe} introuvable")
    return exe
