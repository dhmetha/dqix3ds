"""python dqix3ds.py build <rom.nds>: from the user's own copy of the game to the 3DS application.

Everything that comes from the game is produced here, on the user's machine, from their ROM:
the extracted code, the C translated from it, the icon and titles, the application. None of
it is in the repository, and none of it should be shared: the application holds the game.

Each version of the game is built in its own folder (versions.Version.build_dir: build/ for the
European one, build/usa/ and build/jpn/), and gets its own files in build/sd.
"""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

from . import extract as extract_mod
from . import versions
from .rom import NdsRom

REPO_ROOT = Path(__file__).resolve().parents[2]
BUILD = REPO_ROOT / "build"

# The name the 3DS runtime looks for in the game's folder on the SD card (main_3ds.c). The folder
# and the .cia are named after the version (Version.sd_dir, Version.sd_cia): /3ds/dqix3ds/ and
# cias/dqix3ds.cia for the European one.
SD_ROM_NAME = "dqix.nds"


def build_subdir(target: str, debug: bool = False) -> str:
    """The folder of a build, in the version's: the 3DS debug build has its own, so that going
    from one to the other recompiles nothing."""
    return "3ds-debug" if target == "3ds" and debug else target


def program_path(version: versions.Version, target: str, debug: bool = False) -> Path:
    """The program a build makes: the PC one, or the 3DS ELF that goes into the .cia."""
    if target == "3ds":
        return version.build_dir / build_subdir(target, debug) / "dqix3ds.elf"
    return version.build_dir / "pc" / ("dqix3ds.exe" if os.name == "nt" else "dqix3ds")


def last_build_is_debug(version: versions.Version) -> bool | None:
    """Whether the version's latest 3DS build (the .cia in build/sd) is the debug one; None if
    neither was made."""
    times = {}
    for debug in (False, True):
        cia = version.build_dir / build_subdir("3ds", debug) / "dqix3ds.cia"
        if cia.is_file():
            times[debug] = cia.stat().st_mtime
    return max(times, key=times.get) if times else None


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
          banner: str = "jeu", debug: bool = False, banner_lang: str = "") -> Path:
    """`debug`: the 3DS application with the developers' tools (reports, captures, live link
    with the PC, remote control, profiler); without it, the game alone. The PC build always has
    its tools (replay, profiler): it is for development."""
    all_config = versions.load_config()
    tools = check_tools(target)

    t = _step("Vérification de la ROM")
    if not rom_path.is_file():
        raise BuildError(f"ROM introuvable : {rom_path}")
    with NdsRom(rom_path) as rom:
        version = versions.all_versions(all_config).get(rom.game_code)
        if version is None:
            raise BuildError(
                f"Cette ROM n'est pas Dragon Quest IX ({rom.title}, code {rom.game_code}). Versions prises en charge : "
                + ", ".join(v.label for v in versions.all_versions(all_config).values()) + ".")
        sha1 = rom.sha1()
        if sha1 != version.sha1:
            raise BuildError(
                f"Cette ROM n'est pas celle que le projet prend en charge (SHA-1 {sha1}, attendu {version.sha1} "
                f"pour la {version.label}). Le code recompilé dépend des octets exacts du jeu : il faut une copie "
                "intacte de la cartouche.")
        print(f"   {all_config['game']['title']}, {version.label}, SHA-1 conforme")
    config = versions.select(all_config, version.code)
    _done(t)

    root = version.build_dir
    extract_dir = root / "extract"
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
    gen_dir = root / "gen"
    stats = generate(_run_analysis(config), config, gen_dir)
    print(f"   {stats['functions']} fonctions, {stats['instructions']} instructions, {stats['files']} fichiers")
    _done(t)

    out_dir = root / build_subdir(target, debug)
    out_dir.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ)
    cmake_args = [tools["cmake"], "-S", str(REPO_ROOT), "-B", str(out_dir), "-G", "Ninja",
                  f"-DCMAKE_MAKE_PROGRAM={tools['ninja']}", f"-DDQIX_GEN_DIR={gen_dir.as_posix()}"]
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
        cmake_args += [f"-DCMAKE_TOOLCHAIN_FILE={REPO_ROOT / 'cmake' / '3ds.cmake'}",
                       f"-DDQIX3DS_DEBUG={'ON' if debug else 'OFF'}"]
        if debug:
            # The key the console checks the PC's commands with (pilot.py): made once, kept in build/.
            from .pilot import KEY_PATH, ensure_key
            ensure_key()
            cmake_args += [f"-DDQIX3DS_PILOT_KEY_FILE={KEY_PATH.as_posix()}"]
        else:
            cmake_args += ["-DDQIX3DS_PILOT_KEY_FILE="]
    else:
        cmake_args += ["-DCMAKE_BUILD_TYPE=Release"]
        env["PATH"] = str(Path(tools["gcc"]).parent) + os.pathsep + env.get("PATH", "")
    # Tools found outside PATH (MSYS2) need their own folder on it for their DLLs.
    env["PATH"] = str(Path(tools["cmake"]).parent) + os.pathsep + env.get("PATH", "")

    if target == "3ds":
        print("   version debug : rapports, captures, liaison Wi-Fi avec le PC, profileur" if debug else
              "   version normale : le jeu seul (--debug pour les outils de mise au point)")
    t = _step(f"Compilation ({'3DS, version debug' if target == '3ds' and debug else '3DS' if target == '3ds' else 'PC'})")
    _run(cmake_args, env)
    build_cmd = [tools["cmake"], "--build", str(out_dir)]
    if jobs:
        build_cmd += ["-j", str(jobs)]
    _run(build_cmd, env)
    _done(t)

    if target != "3ds":
        exe = program_path(version, target)
        print(f"\nPrêt, {version.label} : {exe}")
        return exe

    t = _step("Application à installer sur le menu HOME (.cia)")
    from .cia import make_cia
    try:
        with NdsRom(rom_path) as rom:
            cia, langs = make_cia(rom, program_path(version, "3ds", debug), smdh_path, REPO_ROOT / "config" / "dqix3ds.rsf",
                                  out_dir, tools["makerom"], tools["bannertool"], banner, version.unique_id,
                                  banner_lang)
    except (RuntimeError, ValueError, KeyError) as e:
        raise BuildError(str(e)) from e
    print(f"   bannière : décor et titre de ta ROM en 3D ({banner}), langue du titre : {langs[0]}"
          if banner.startswith("jeu") else
          f"   bannière : écran titre de ta ROM à plat ({banner}), langues : {', '.join(langs)}")
    print(f"   {cia.stat().st_size / 2**20:.0f} Mio")
    _done(t)

    t = _step("Dossier à copier sur la carte SD")
    sd = BUILD / "sd"
    sd_dir, sd_cia = version.sd_dir, version.sd_cia
    game_dir = sd / sd_dir
    game_dir.mkdir(parents=True, exist_ok=True)
    old_3dsx = game_dir / "dqix3ds.3dsx"  # made by earlier versions of this tool
    if old_3dsx.exists():
        old_3dsx.unlink()
    cia_copy = sd / sd_cia
    cia_copy.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(cia, cia_copy)
    rom_copy = game_dir / SD_ROM_NAME
    if copy_rom:
        if (not rom_copy.exists() or rom_copy.stat().st_size != rom_path.stat().st_size
                or versions.header_code(rom_copy) != version.code):
            shutil.copy2(rom_path, rom_copy)
    elif rom_copy.exists():
        rom_copy.unlink()
    _done(t)

    width = max(len(sd_cia.as_posix()), len(f"{sd_dir.as_posix()}/{SD_ROM_NAME}")) + 3
    saves = ("La sauvegarde (dqix.sav) s'écrit dans le dossier du jeu, le journal et le rapport de chaque\n"
             "lancement dans son sous-dossier diag/ (voir « Signaler un problème » dans le README)."
             if debug else "La sauvegarde (dqix.sav) s'écrit dans le dossier du jeu.")
    print(f"""
Prêt, {version.label}{', version debug' if debug else ''}. Copie le contenu de {sd} à la racine de la carte SD de la console :
  {sd_cia.as_posix():{width}}l'application à installer sur le menu HOME
  {f"{sd_dir.as_posix()}/{SD_ROM_NAME}":{width}}ta ROM (le jeu lit ses données dedans){'' if copy_rom else ' : à copier toi-même'}
Puis installe {sd_cia.as_posix()} avec FBI (SD > cias > {sd_cia.name} > Install CIA), ou par le Wi-Fi
(python dqix3ds.py serve) : le jeu a alors son icône sur le menu HOME. Une fois installé, le .cia
peut être effacé de la carte ; la ROM, elle, doit rester dans le dossier du jeu.
{saves}
Ces fichiers contiennent le jeu : ils sont pour ta console, ne les partage pas.""")
    return cia


def cmd_build(args) -> int:
    try:
        build(Path(args.rom), target=args.target, jobs=args.jobs, copy_rom=not args.no_rom,
              banner=args.banner, debug=args.debug, banner_lang=args.banner_lang)
    except BuildError as e:
        print(f"\nErreur : {e}", file=sys.stderr)
        return 1
    return 0
