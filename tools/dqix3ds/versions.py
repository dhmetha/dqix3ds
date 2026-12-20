"""The versions of the game the project builds from (European, American, Japanese), as
config/game.toml lists them.

Each version is one exact dump, told apart by the game code in the ROM header (YDQP, YDQE,
YDQJ) and checked by its SHA-1. Everything tied to an address in the config (hooks, extra
functions, addresses the runtime uses) is given for each version; `select` gives the config of
one version in the shape the recompiler reads.

What is built from a ROM goes to the build folder of its version (Version.build_dir): build/ for
the European one, which had it to itself before the others came, build/usa/ and build/jpn/ for
the others. Each holds extract/, gen/, analysis/, pc/ and 3ds/, so that building one version
never undoes another's. build/sd holds the files of every version side by side, named apart.
"""

from __future__ import annotations

import tomllib
from dataclasses import dataclass
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
CONFIG_PATH = REPO_ROOT / "config" / "game.toml"
FUNCTIONS_DIR = REPO_ROOT / "config" / "functions"
BUILD = REPO_ROOT / "build"
DEFAULT_CODE = "YDQP"   # the European version: the first supported, the default of the dev commands


class VersionError(Exception):
    pass


@dataclass(frozen=True)
class Version:
    code: str          # game code in the ROM header: YDQP
    name: str          # "européenne", for messages
    region: str        # eur, usa, jpn: dqix-decomp's name, and the function list's
    sha1: str
    sd_folder: str     # /3ds/<sd_folder>/ on the SD card, and <sd_folder>.cia
    unique_id: int

    @property
    def label(self) -> str:
        return f"version {self.name} ({self.code})"

    @property
    def functions_path(self) -> Path:
        return FUNCTIONS_DIR / f"{self.region}.tsv"

    @property
    def build_dir(self) -> Path:
        """Where what is built from this version's ROM goes: extract/, gen/, pc/, 3ds/..."""
        return BUILD if self.code == DEFAULT_CODE else BUILD / self.region

    @property
    def sd_dir(self) -> Path:
        """The game's folder on the SD card, from its root."""
        return Path("3ds") / self.sd_folder

    @property
    def sd_cia(self) -> Path:
        """The .cia on the SD card, from its root (cias/ is where FBI and others look first)."""
        return Path("cias") / f"{self.sd_folder}.cia"


def load_config(path: Path = CONFIG_PATH) -> dict:
    return tomllib.loads(path.read_text(encoding="utf-8"))


def all_versions(config: dict | None = None) -> dict[str, Version]:
    config = config if config is not None else load_config()
    return {code: Version(code, v["name"], v["region"], v["sha1"].lower(), v["sd_folder"], v["unique_id"])
            for code, v in config["versions"].items()}


def names(config: dict | None = None) -> str:
    """"européenne, américaine ou japonaise", for messages."""
    found = [v.name for v in all_versions(config).values()]
    return ", ".join(found[:-1]) + " ou " + found[-1] if len(found) > 1 else found[0]


def header_code(path: Path) -> str | None:
    """The game code in a ROM's header, or None if the file cannot be read."""
    try:
        with open(path, "rb") as f:
            header = f.read(0x10)
    except OSError:
        return None
    return header[0x0C:0x10].decode("ascii", "replace") if len(header) == 0x10 else None


def rom_version(path: Path, config: dict | None = None) -> Version | None:
    """The version a ROM claims to be by its header (its SHA-1 is checked by the build)."""
    code = header_code(path)
    return all_versions(config).get(code) if code else None


def find_roms(folders: list[Path], config: dict | None = None) -> dict[str, list[Path]]:
    """The ROMs of each version found in these folders, by game code."""
    found: dict[str, list[Path]] = {}
    for folder in folders:
        for p in sorted(folder.glob("*.nds")) if folder.is_dir() else []:
            v = rom_version(p, config)
            if v:
                found.setdefault(v.code, []).append(p)
    return found


def lookup(name: str, config: dict | None = None) -> Version:
    """A version by its game code or its region (YDQJ, jpn...), case ignored."""
    for v in all_versions(config).values():
        if name.lower() in (v.code.lower(), v.region):
            return v
    known = ", ".join(f"{v.region} ({v.code})" for v in all_versions(config).values())
    raise VersionError(f"version inconnue : {name} (au choix : {known})")


def _per_version(table: dict, code: str, what: str):
    if code not in table:
        raise VersionError(f"config/game.toml : {what} n'a pas de valeur pour {code}")
    return table[code]


def select(config: dict, code: str) -> dict:
    """The config of one version: game (with game_code, name, region, sha1, sd_folder,
    unique_id), recompiler (extra_functions as a list of "module:address:mode"), hooks
    ("module:address" -> runtime function) and addresses (name -> int)."""
    versions = all_versions(config)
    if code not in versions:
        raise VersionError(f"version inconnue : {code}")
    v = versions[code]
    rc = dict(config.get("recompiler", {}))
    rc["extra_functions"] = [_per_version(t, code, f"recompiler.extra_functions.{k}")
                             for k, t in config.get("recompiler", {}).get("extra_functions", {}).items()]
    return {
        **config,
        "game": {**config["game"], "game_code": v.code, "name": v.name, "region": v.region, "sha1": v.sha1,
                 "sd_folder": v.sd_folder, "unique_id": v.unique_id},
        "recompiler": rc,
        "hooks": {_per_version(t, code, f"hooks.{hook}"): hook for hook, t in config.get("hooks", {}).items()},
        "addresses": {k: _per_version(t, code, f"addresses.{k}") for k, t in config.get("addresses", {}).items()},
    }
