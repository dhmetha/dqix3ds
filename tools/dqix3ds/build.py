"""python dqix3ds.py build <rom.nds>: from the user's own copy of the game to the 3DS application.

Everything that comes from the game is produced here, on the user's machine, from their ROM:
the extracted code, the C translated from it, the icon and titles, the application. None of
it is in the repository, and none of it should be shared: the application holds the game.
"""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

from . import extract as extract_mod
from .rom import NdsRom

REPO_ROOT = Path(__file__).resolve().parents[2]
BUILD = REPO_ROOT / "build"
CONFIG_PATH = REPO_ROOT / "config" / "game.toml"

# Folder of the game on the SD card, and the names the 3DS runtime looks for (main_3ds.c).
SD_DIR = Path("3ds") / "dqix3ds"
SD_ROM_NAME = "dqix.nds"
# Where FBI and other CIA installers look first.
SD_CIA = Path("cias") / "dqix3ds.cia"


class BuildError(Exception):
    pass


def _devkitpro() -> Path | None:
    candidates = []
    env = os.environ.get("DEVKITPRO")
    if env:
        candidates.append(Path(env))
        if os.name == "nt" and env.startswith("/"):
            # MSYS2 path (/opt/devkitpro) seen from Windows
            candidates += [Path("C:/devkitPro/msys2") / env.lstrip("/"), Path("C:/msys64") / env.lstrip("/")]
    candidates += [Path("/opt/devkitpro"), Path("C:/devkitPro"), Path("C:/devkitPro/msys2/opt/devkitpro")]
    for c in candidates:
        if (c / "devkitARM" / "bin").is_dir() and (c / "libctru" / "lib").is_dir() and (c / "tools" / "bin").is_dir():
            return c
    return None


def _tool(name: str) -> str | None:
    found = shutil.which(name)
    if found:
        return found
    for d in ["C:/devkitPro/msys2/ucrt64/bin", "C:/msys64/ucrt64/bin", "C:/Program Files/CMake/bin"]:
        for ext in ("", ".exe"):
            p = Path(d) / (name + ext)
            if p.is_file():
                return str(p)
    return None


def check_tools(target: str) -> dict[str, str]:
    """Paths of the tools the build needs, or a message saying what to install."""
    tools = {}
    missing = []
    for name in ("cmake", "ninja"):
        path = _tool(name)
        if path:
            tools[name] = path
        else:
            missing.append(name)
    if target == "3ds":
        dkp = _devkitpro()
        if dkp:
            tools["devkitpro"] = str(dkp)
        else:
            missing.append("devkitPro (devkitARM et libctru : paquet 3ds-dev)")
        # The application is a .cia: makerom packs it, bannertool makes its banner.
        tool_dirs = [dkp / "tools" / "bin"] if dkp else []
        for name in ("makerom", "bannertool"):
            path = _tool(name) or next((str(d / n) for d in tool_dirs for n in (name, name + ".exe")
                                        if (d / n).is_file()), None)
            if path:
                tools[name] = path
            else:
                missing.append(name)
    else:
        gcc = _tool("gcc")
        if gcc:
            tools["gcc"] = gcc
        else:
            missing.append("gcc")
    if missing:
        raise BuildError("Outils manquants : " + ", ".join(missing) + ". Voir README.md, section « Outils ».")
    return tools


def _step(title: str) -> float:
    print(f"\n== {title}", flush=True)
    return time.monotonic()


def _done(start: float) -> None:
    print(f"   ({time.monotonic() - start:.0f} s)", flush=True)


def _run(cmd: list[str], env: dict[str, str]) -> None:
    result = subprocess.run(cmd, env=env, cwd=REPO_ROOT)
    if result.returncode != 0:
        raise BuildError(f"échec de : {' '.join(cmd)}")


def build(rom_path: Path, target: str = "3ds", jobs: int | None = None, copy_rom: bool = True,
          banner: str = "jour") -> Path:
    config = extract_mod.load_config(CONFIG_PATH)
    tools = check_tools(target)

    t = _step("Vérification de la ROM")
    if not rom_path.is_file():
        raise BuildError(f"ROM introuvable : {rom_path}")
    with NdsRom(rom_path) as rom:
        sha1 = rom.sha1()
        expected = config["game"]["sha1"].lower()
        if sha1 != expected:
            raise BuildError(
                f"Cette ROM n'est pas celle que le projet prend en charge (SHA-1 {sha1}, attendu {expected} : "
                f"{config['game']['title']}, version européenne {config['game']['game_code']}). "
                "Le code recompilé dépend des octets exacts du jeu.")
        print(f"   {config['game']['title']} ({rom.game_code}), SHA-1 conforme")
    _done(t)

    extract_dir = BUILD / "extract"
    info_path = extract_dir / "info.json"
    t = _step("Extraction du code du jeu")
    import json
    if info_path.exists() and json.loads(info_path.read_text(encoding="utf-8")).get("sha1") == sha1:
        print("   déjà fait pour cette ROM")
    else:
        extract_mod.extract(rom_path, extract_dir, config, log=lambda m: print("   " + m))
    _done(t)

    t = _step("Traduction du code en C")
    from .__main__ import _run_analysis
    from .recomp import generate
    stats = generate(_run_analysis(), config, BUILD / "gen")
    print(f"   {stats['functions']} fonctions, {stats['instructions']} instructions, {stats['files']} fichiers")
    _done(t)

    out_dir = BUILD / target
    out_dir.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ)
    cmake_args = [tools["cmake"], "-S", str(REPO_ROOT), "-B", str(out_dir), "-G", "Ninja",
                  f"-DCMAKE_MAKE_PROGRAM={tools['ninja']}"]
    if target == "3ds":
        t = _step("Icône et titres (depuis la bannière de la ROM)")
        from .smdh import build_smdh
        with NdsRom(rom_path) as rom:
            smdh = build_smdh(rom)
        smdh_path = out_dir / "dqix3ds.smdh"
        if not smdh_path.exists() or smdh_path.read_bytes() != smdh:
            smdh_path.write_bytes(smdh)
        _done(t)
        env["DEVKITPRO"] = tools["devkitpro"]
        cmake_args += [f"-DCMAKE_TOOLCHAIN_FILE={REPO_ROOT / 'cmake' / '3ds.cmake'}"]
    else:
        cmake_args += ["-DCMAKE_BUILD_TYPE=Release"]
        env["PATH"] = str(Path(tools["gcc"]).parent) + os.pathsep + env.get("PATH", "")
    # Tools found outside PATH (MSYS2) need their own folder on it for their DLLs.
    env["PATH"] = str(Path(tools["cmake"]).parent) + os.pathsep + env.get("PATH", "")

    t = _step(f"Compilation ({'3DS' if target == '3ds' else 'PC'})")
    _run(cmake_args, env)
    build_cmd = [tools["cmake"], "--build", str(out_dir)]
    if jobs:
        build_cmd += ["-j", str(jobs)]
    _run(build_cmd, env)
    _done(t)

    if target != "3ds":
        exe = out_dir / ("dqix3ds.exe" if os.name == "nt" else "dqix3ds")
        print(f"\nPrêt : {exe}")
        return exe

    t = _step("Application à installer sur le menu HOME (.cia)")
    from .cia import make_cia
    try:
        with NdsRom(rom_path) as rom:
            cia = make_cia(rom, out_dir / "dqix3ds.elf", smdh_path, REPO_ROOT / "config" / "dqix3ds.rsf",
                           out_dir, tools["makerom"], tools["bannertool"], banner)
    except RuntimeError as e:
        raise BuildError(str(e)) from e
    print(f"   bannière : écran titre de ta ROM ({banner}), en 5 langues")
    print(f"   {cia.stat().st_size / 2**20:.0f} Mio")
    _done(t)

    t = _step("Dossier à copier sur la carte SD")
    sd = BUILD / "sd"
    game_dir = sd / SD_DIR
    game_dir.mkdir(parents=True, exist_ok=True)
    old_3dsx = game_dir / "dqix3ds.3dsx"  # made by earlier versions of this tool
    if old_3dsx.exists():
        old_3dsx.unlink()
    cia_copy = sd / SD_CIA
    cia_copy.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(cia, cia_copy)
    rom_copy = game_dir / SD_ROM_NAME
    if copy_rom:
        if not rom_copy.exists() or rom_copy.stat().st_size != rom_path.stat().st_size:
            shutil.copy2(rom_path, rom_copy)
    elif rom_copy.exists():
        rom_copy.unlink()
    _done(t)

    print(f"""
Prêt. Copie le contenu de {sd} à la racine de la carte SD de la console :
  {SD_CIA.as_posix()}           l'application à installer sur le menu HOME
  {SD_DIR.as_posix()}/{SD_ROM_NAME}       ta ROM (le jeu lit ses données dedans){'' if copy_rom else ' : à copier toi-même'}
Puis installe {SD_CIA.as_posix()} avec FBI (SD > cias > dqix3ds.cia > Install CIA), ou par le Wi-Fi
(python dqix3ds.py serve) : le jeu a alors son icône sur le menu HOME. Une fois installé, le .cia
peut être effacé de la carte ; la ROM, elle, doit rester dans le dossier du jeu.
La sauvegarde (dqix.sav) s'écrit dans le dossier du jeu, le journal et le rapport de chaque
lancement dans son sous-dossier diag/ (voir « Signaler un problème » dans le README).
Ces fichiers contiennent le jeu : ils sont pour ta console, ne les partage pas.""")
    return cia


def cmd_build(args) -> int:
    try:
        build(Path(args.rom), target=args.target, jobs=args.jobs, copy_rom=not args.no_rom,
              banner=args.banner)
    except BuildError as e:
        print(f"\nErreur : {e}", file=sys.stderr)
        return 1
    return 0
