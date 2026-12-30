"""python dqix3ds.py replay <session>: replays on PC a session recorded on the console (or on PC).

A session folder (diag/<date>_<time>/, made by runtime/src/diag.c) holds what the run depends
on: the save at the start, the clock, the language and name of the console, and every change of
the buttons and of the stylus, frame by frame. The PC runtime runs the same code from the same
start with the same inputs, so it goes through the same frames: the screens at the console's
captures can be looked at on PC, with the debugging tools of the PC (logs, VRAM dumps,
profiler). The fingerprints of main RAM, taken every 600 frames on both sides, show whether the
two runs stayed identical and, if not, from where they differ.

The session names the version of the game it ran (jeu= in session.txt; the European one for
sessions older than that line): replay takes a ROM of that version and the PC program built
from it, which it builds first if there is none yet.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

from . import versions

REPO_ROOT = Path(__file__).resolve().parents[2]
REPLAY_DIR = REPO_ROOT / "build" / "replay"


class ReplayError(Exception):
    pass


def read_session(folder: Path) -> dict[str, str]:
    info: dict[str, str] = {}
    path = folder / "session.txt"
    if not path.exists():
        raise ReplayError(f"{folder} n'est pas un dossier de session (pas de session.txt)")
    for line in path.read_text(encoding="utf-8").splitlines():
        if line.startswith("#") or "=" not in line:
            continue
        key, _, value = line.partition("=")
        info[key.strip()] = value.strip()
    return info


def read_fingerprints(path: Path) -> dict[int, str]:
    out: dict[int, str] = {}
    if path.exists():
        for line in path.read_text(encoding="utf-8").splitlines():
            parts = line.split()
            if len(parts) == 2 and parts[0].isdigit():
                out[int(parts[0])] = parts[1]
    return out


def read_captures(keys: Path) -> list[tuple[int, int]]:
    """(number, frame) of the captures noted in touches.txt."""
    caps = []
    for line in keys.read_text(encoding="utf-8").splitlines():
        m = re.match(r"# capture (\d+) image (\d+)", line)
        if m:
            caps.append((int(m.group(1)), int(m.group(2))))
    return caps


def last_input_frame(keys: Path) -> int:
    last = 0
    for line in keys.read_text(encoding="utf-8").splitlines():
        m = re.match(r"(\d+):", line)
        if m:
            last = max(last, int(m.group(1)))
    return last


def find_rom(code: str) -> Path | None:
    """The ROM of this version at the root of the repository or in roms/, if there is one."""
    for folder in (REPO_ROOT, REPO_ROOT / "roms"):
        roms = versions.find_roms([folder]).get(code, [])
        if len(roms) == 1:
            return roms[0]
    return None


def replay(session: Path, rom: Path | None, until: int | None, extra_frames: list[int], window: bool) -> int:
    session = session.resolve()
    info = read_session(session)
    keys = session / "touches.txt"
    if not keys.exists():
        raise ReplayError(f"pas de touches.txt dans {session}")
    all_versions = versions.all_versions()
    code = info.get("jeu", versions.DEFAULT_CODE)   # sessions made before the line existed: European only
    version = all_versions.get(code)
    if version is None:
        raise ReplayError(f"session d'une version du jeu inconnue : {code}")
    rom = rom or find_rom(code)
    if not rom or not rom.exists():
        raise ReplayError(f"ROM de la {version.label} introuvable : donne-la avec --rom")
    rom_code = versions.header_code(rom)
    if rom_code != code:
        raise ReplayError(f"{rom} n'est pas la {version.label} de la session (c'est {rom_code})")
    from .build import BuildError, build, program_path
    exe = program_path(version, "pc")
    if not exe.exists():
        print(f"Pas encore de version PC pour la {version.label} : fabrication.")
        try:
            build(rom, target="pc")
        except BuildError as e:
            raise ReplayError(str(e)) from e

    console_prints = read_fingerprints(session / "empreintes.txt")
    captures = read_captures(keys)
    if until is None:
        candidates = [last_input_frame(keys) + 60] + [f + 1 for _, f in captures] + [max(console_prints, default=0) + 1]
        until = max(candidates)
    shots = sorted({f for _, f in captures} | set(extra_frames))

    out = REPLAY_DIR / session.name
    out.mkdir(parents=True, exist_ok=True)
    for old in out.iterdir():   # the folder itself may be in use (a shell inside it)
        if old.is_dir():
            shutil.rmtree(old)
        else:
            old.unlink()
    save = out / "dqix.sav"
    if info.get("sauvegarde"):
        shutil.copyfile(session / info["sauvegarde"], save)

    env = dict(os.environ)
    env["DQIX_KEYS"] = "@" + str(keys)
    env["DQIX_MAX_FRAMES"] = str(until)
    if info.get("horloge"):
        env["DQIX_RTC"] = info["horloge"]
    if "son" not in info:   # recorded before the sequences played out their length
        env["DQIX_SND_INSTANT"] = "1"
    if info.get("empreintes") != "morceaux":   # recorded before the RAM was hashed in 16 pieces
        env["DQIX_HASH_WHOLE"] = "1"
    if shots:
        env["DQIX_SHOTS"] = ",".join(str(f) for f in shots)
    cmd = [str(exe), str(rom), "--save", str(save), "--lang", info.get("langue", "2")]
    if info.get("nom"):
        cmd += ["--name-utf16", info["nom"]]
    if not window:
        cmd.append("--headless")

    print(f"Session {session.name} ({info.get('plateforme', '?')}, {version.label}), horloge {info.get('horloge', '?')}, "
          f"{len(captures)} capture(s) ; rejeu jusqu'à l'image {until}")
    with open(out / "stderr.txt", "w", encoding="utf-8", errors="replace") as err:
        proc = subprocess.run(cmd, cwd=out, env=env, stderr=err)
    if proc.returncode != 0:
        print(f"Le runtime s'est arrêté avec le code {proc.returncode} : voir {out / 'dqix3ds.log'}")

    pc_sessions = sorted((out / "diag").glob("*/empreintes.txt"))
    pc_prints = read_fingerprints(pc_sessions[-1]) if pc_sessions else {}
    common = sorted(set(console_prints) & set(pc_prints))
    diverged = next((f for f in common if console_prints[f] != pc_prints[f]), None)
    if not common:
        print("Empreintes : rien à comparer.")
    elif diverged is None:
        print(f"Empreintes : identiques sur {len(common)} points (jusqu'à l'image {common[-1]}) : rejeu exact.")
    else:
        good = [f for f in common if f < diverged]
        print(f"Empreintes : différentes à partir de l'image {diverged}"
              + (f" (identiques jusqu'à l'image {good[-1]})" if good else " (dès le premier point)") + ".")
        if info.get("son") != "canaux":
            print("  (Session d'avant le son : l'état sonore du jeu a changé depuis. Compare plutôt les images.)")
    for n, f in captures:
        shot = out / f"shot_{f:06d}.png"
        if shot.exists():
            shot.rename(out / f"capture_{n:02d}_{f:06d}_pc.png")
    print(f"Résultats : {out}")
    return 0 if diverged is None and proc.returncode == 0 else 1


def cmd_replay(args) -> int:
    try:
        frames = [int(x) for x in args.images.split(",")] if args.images else []
        return replay(Path(args.session), Path(args.rom) if args.rom else None, args.jusqua, frames, args.fenetre)
    except ReplayError as e:
        print(f"Erreur : {e}")
        return 2
