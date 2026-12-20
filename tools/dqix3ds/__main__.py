"""Command line: python dqix3ds.py <command> ..."""

from __future__ import annotations

import argparse
from collections import Counter
import subprocess
import sys
from pathlib import Path

from . import extract as extract_mod
from . import functions as functions_mod
from .rom import NdsRom

REPO_ROOT = Path(__file__).resolve().parents[2]
CONFIG_PATH = REPO_ROOT / "config" / "game.toml"
FUNCTIONS_PATH = REPO_ROOT / "config" / "functions.tsv"
EXTRACT_DIR = REPO_ROOT / "build" / "extract"
DECOMP_DEFAULT = REPO_ROOT / "build" / "ext" / "dqix-decomp"


def cmd_info(args: argparse.Namespace) -> int:
    with NdsRom(args.rom) as rom:
        print(f"Titre : {rom.title}  code : {rom.game_code}  version : {rom.rom_version}")
        print(f"SHA-1 : {rom.sha1()}")
        print(f"ARM9 : ROM 0x{rom.arm9.rom_offset:X}, RAM 0x{rom.arm9.ram_addr:08X}, entrée 0x{rom.arm9.entry:08X}, "
              f"{rom.arm9.size} octets")
        print(f"ARM7 : ROM 0x{rom.arm7.rom_offset:X}, RAM 0x{rom.arm7.ram_addr:08X}, entrée 0x{rom.arm7.entry:08X}, "
              f"{rom.arm7.size} octets")
        print(f"Overlays : {len(rom.overlays9())} ARM9, {len(rom.overlays7())} ARM7")
        for lang, title in rom.banner_titles().items():
            print(f"  [{lang}] {title.replace(chr(10), ' / ')}")
    return 0


def cmd_extract(args: argparse.Namespace) -> int:
    out = Path(args.out) if args.out else EXTRACT_DIR
    info = extract_mod.extract(Path(args.rom), out, extract_mod.load_config(CONFIG_PATH))
    print("\n".join(extract_mod.summarize(info)))
    print(f"Écrit dans {out}")
    return 0


def cmd_import_functions(args: argparse.Namespace) -> int:
    decomp = Path(args.decomp)
    funcs = functions_mod.read_decomp_config(decomp / "config" / "eur" / "arm9")
    commit = None
    try:
        commit = subprocess.run(["git", "-C", str(decomp), "rev-parse", "HEAD"], capture_output=True,
                                text=True, check=True).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        pass
    functions_mod.write_tsv(funcs, FUNCTIONS_PATH, commit)
    thumb = sum(f.thumb for f in funcs)
    print(f"{len(funcs)} fonctions ({thumb} en Thumb) écrites dans {FUNCTIONS_PATH}")
    return 0


def _run_analysis():
    from .analysis import analyze
    from .modules import load_modules

    config = extract_mod.load_config(CONFIG_PATH)
    rc = config.get("recompiler", {})
    interpreted = set(rc.get("interpreted_modules", []))
    extra: dict[str, dict[int, bool]] = {}
    for spec in rc.get("extra_functions", []):
        module, addr, mode = spec.split(":")
        extra.setdefault(module, {})[int(addr, 16)] = mode == "thumb"
    return analyze(load_modules(EXTRACT_DIR), functions_mod.read_tsv(FUNCTIONS_PATH), interpreted,
                   extra=extra)


def cmd_check_decoder(args: argparse.Namespace) -> int:
    from .check_decoder import check

    an = _run_analysis()
    stats = check(an.prog.modules, an.infos)
    return 0 if stats["mismatch"] == 0 else 1


def cmd_analyze(args: argparse.Namespace) -> int:
    from .analysis import report
    from .arm import format_insn

    an = _run_analysis()
    rep = report(an)
    s = rep.stats
    lines = [
        f"Fonctions analysées : {s['functions']} (dont {s['functions_added']} ajoutées à la liste de dqix-decomp)",
        f"Instructions atteintes : {s['instructions']} ({s['code_bytes']} octets de code"
        f" sur {s['function_bytes']} octets de fonctions ; données identifiées : {s['data_bytes']} octets)",
        f"Appels directs : {s['calls']}, sauts vers d'autres fonctions : {s['tail_calls']}",
        f"Tables de sauts reconnues : {s['jump_tables']}",
        f"Appels vers une zone partagée par plusieurs overlays (choix à l'exécution) : {rep.shared_slot_calls}",
        f"Appels vers le code interprété ({', '.join(sorted(an.interpreted))}) : {s['calls_to_interpreted']}",
        f"Sauts et appels indirects laissés au runtime : {s['dynamic']}",
        f"Cibles inconnues : {s['unknown_targets']}",
        f"Erreurs : {s['errors']}",
        "",
        "Appels système (swi) : " + ", ".join(f"{k:#x}×{v}" for k, v in sorted(rep.swi.items())),
        "Accès CP15 : " + ", ".join(f"{k} ×{v}" for k, v in rep.cp15.most_common()),
        "",
        "Fonctions ajoutées :",
    ]
    lines += [f"  {f.module} {f.addr:08X} {'thumb' if f.thumb else 'arm'} {f.size:#x} {f.name}" for f in an.added]
    shapes = Counter(" ".join(format_insn(i).split(" ")[:2]) for _, i in rep.dynamic)
    lines += ["", "Sauts et appels indirects laissés au runtime, par forme :"]
    lines += [f"  {n:5d}  {shape}" for shape, n in shapes.most_common(20)]
    lines += ["", "Cibles inconnues :"]
    lines += [f"  {fn.module} {fn.name} {site:08X} -> {t:08X}" for fn, site, t in rep.unknown_targets[:60]]
    lines += ["", "Erreurs :"]
    lines += [f"  {fn.module} {fn.name}: {e}" for fn, e in rep.errors[:60]]
    lines += ["", "Instructions les plus fréquentes :"]
    lines += [f"  {n:7d}  {op}" for op, n in rep.ops.most_common(40)]

    out = REPO_ROOT / "build" / "analysis"
    out.mkdir(parents=True, exist_ok=True)
    (out / "report.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
    print("\n".join(lines[:13]))
    print(f"Rapport complet : {out / 'report.txt'}")
    return 0


def cmd_recomp(args: argparse.Namespace) -> int:
    from .recomp import generate

    an = _run_analysis()
    out = REPO_ROOT / "build" / "gen"
    stats = generate(an, extract_mod.load_config(CONFIG_PATH), out)
    print(f"{stats['functions']} fonctions, {stats['instructions']} instructions traduites en C"
          f" ({stats['files']} fichiers, {stats.get('hooks', 0)} remplacées par le runtime)")
    if stats.get("unimplemented"):
        print(f"Instructions non traduites (confiées au runtime) : {stats['unimplemented']}")
    print(f"Écrit dans {out}")
    return 0


def cmd_disasm(args: argparse.Namespace) -> int:
    from .analysis import analyze_function
    from .arm import format_insn

    prog = _run_analysis().prog   # the dqix-decomp list plus the functions the analysis added
    found = False
    for wanted in args.functions:
        module, _, key = wanted.rpartition(":")
        for f in prog.functions:
            if module and f.module != module:
                continue
            plain = f.name.startswith(f"_Z{len(key)}{key}")  # C++ name given without its mangling
            if f.name != key and not plain and f"{f.addr:08X}" != key.upper().removeprefix("0X").zfill(8):
                continue
            found = True
            fi = analyze_function(prog, f)
            mem = prog.modules[f.module].mem
            print(f"{f.name} ({f.module} {f.addr:08X}, {'thumb' if f.thumb else 'arm'}, {f.size:#x})")
            for a in sorted(fi.insns):
                i = fi.insns[a]
                lit = ""
                if i.lit_addr is not None and mem.contains(i.lit_addr, 4):
                    lit = f"   ; ={mem.u32(i.lit_addr):#010x}"
                print(f"{'>' if a in fi.labels else ' '} {a:08X}: {format_insn(i)}{lit}")
            print()
    if not found:
        print("Aucune fonction trouvée (nom ou adresse, éventuellement préfixé par le module : ov016:0219001C)")
        return 1
    return 0


def _cmd_build(args: argparse.Namespace) -> int:
    from .build import cmd_build

    return cmd_build(args)


def _cmd_gui(args: argparse.Namespace) -> int:
    from .gui import cmd_gui

    return cmd_gui(args)


def _cmd_serve(args: argparse.Namespace) -> int:
    from .netinstall import cmd_serve

    return cmd_serve(args)


def _cmd_replay(args: argparse.Namespace) -> int:
    from .replay import cmd_replay

    return cmd_replay(args)


def main(argv: list[str] | None = None) -> int:
    if hasattr(sys.stdout, "reconfigure") and sys.stdout is not None:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    if argv is None:
        argv = sys.argv[1:]
    if not argv:   # double-clicked, or run without a command: the window
        argv = ["gui"]
    parser = argparse.ArgumentParser(prog="dqix3ds", description="Outils du portage 3DS de Dragon Quest IX")
    sub = parser.add_subparsers(dest="command", required=True)

    p = sub.add_parser("build", help="de ta ROM à l'application 3DS (tout le chemin, une seule commande)")
    p.add_argument("rom", help="ta copie de Dragon Quest IX (européenne, .nds)")
    p.add_argument("--target", choices=["3ds", "pc"], default="3ds", help="3ds (par défaut) ou pc (mise au point)")
    p.add_argument("--jobs", "-j", type=int, help="compilations en parallèle")
    p.add_argument("--no-rom", action="store_true", help="ne pas copier la ROM dans le dossier pour la carte SD")
    p.add_argument("--banner", choices=["jour", "soir", "nuit"], default="jour",
                   help="ciel de la bannière du menu HOME, tirée de l'écran titre (défaut : jour)")
    p.set_defaults(func=_cmd_build)

    p = sub.add_parser("gui", help="fenêtre : choisir sa ROM, fabriquer, installer par QR code (FBI)")
    p.set_defaults(func=_cmd_gui)

    p = sub.add_parser("serve", help="sert la dernière application fabriquée sur le réseau local, avec son QR code")
    p.add_argument("--port", type=int, default=8642, help="port HTTP (défaut : 8642)")
    p.add_argument("--address", help="adresse de ce PC à mettre dans le QR code (défaut : la plus probable)")
    p.add_argument("--send", metavar="IP", help="envoie aussi l'adresse à FBI (Receive URLs over the network)")
    p.set_defaults(func=_cmd_serve)

    p = sub.add_parser("replay", help="rejoue sur PC une session enregistrée sur la console (dossier diag/...)")
    p.add_argument("session", help="dossier de la session, par exemple D:/3ds/dqix3ds/diag/2026-12-20_14h03m22")
    p.add_argument("--rom", help="ta ROM (défaut : le seul .nds à la racine du dépôt ou dans roms/)")
    p.add_argument("--jusqua", type=int, help="dernière image à jouer (défaut : un peu après la dernière touche)")
    p.add_argument("--images", help="images à capturer en plus des captures de la session, séparées par des virgules")
    p.add_argument("--fenetre", action="store_true", help="dans une fenêtre, pour regarder (sinon sans fenêtre)")
    p.set_defaults(func=_cmd_replay)

    p = sub.add_parser("info", help="affiche l'en-tête d'une ROM")
    p.add_argument("rom")
    p.set_defaults(func=cmd_info)

    p = sub.add_parser("extract", help="extrait et décompresse le code du jeu")
    p.add_argument("rom")
    p.add_argument("-o", "--out", help="dossier de sortie (défaut : build/extract)")
    p.set_defaults(func=cmd_extract)

    p = sub.add_parser("import-functions", help="importe la liste des fonctions de dqix-decomp")
    p.add_argument("--decomp", default=str(DECOMP_DEFAULT), help="clone de github.com/DQIX/dqix-decomp")
    p.set_defaults(func=cmd_import_functions)

    p = sub.add_parser("check-decoder", help="compare le décodeur avec objdump de devkitARM")
    p.set_defaults(func=cmd_check_decoder)

    p = sub.add_parser("analyze", help="analyse le flot de chaque fonction")
    p.set_defaults(func=cmd_analyze)

    p = sub.add_parser("recomp", help="traduit les fonctions du jeu en C (build/gen)")
    p.set_defaults(func=cmd_recomp)

    p = sub.add_parser("disasm", help="désassemble des fonctions (nom ou adresse)")
    p.add_argument("functions", nargs="+")
    p.set_defaults(func=cmd_disasm)

    args = parser.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
