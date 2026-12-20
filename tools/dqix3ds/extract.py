"""`extract`: pulls the game's code out of the ROM into a build folder, decompressed and split
the way it sits in RAM, plus an index of the data files. Every later stage (analysis,
recompilation) starts from these files."""

from __future__ import annotations

import json
from pathlib import Path

from . import nitro, versions
from .rom import NdsRom


def _program_info(prog: nitro.ProgramImage, out_dir: Path, rel: Path) -> dict:
    out_dir.mkdir(parents=True, exist_ok=True)
    (out_dir / "static.bin").write_bytes(prog.static_data)
    info = {
        "load_addr": prog.load_addr,
        "entry": prog.entry,
        "was_compressed": prog.was_compressed,
        "image_size": len(prog.image),
        "static": {"file": str(rel / "static.bin"), "addr": prog.load_addr, "size": len(prog.static_data)},
        "autoload": [],
    }
    if prog.params:
        p = prog.params
        info["module_params"] = {
            "offset": p.offset,
            "sdk_version": p.sdk_version_str,
            "static_bss_start": p.static_bss_start,
            "static_bss_end": p.static_bss_end,
            "autoload_start": p.autoload_start,
        }
    for i, block in enumerate(prog.autoload):
        name = f"autoload_{i}_{block.region}_{block.ram_addr:08X}.bin"
        (out_dir / name).write_bytes(block.data)
        info["autoload"].append({"file": str(rel / name), "addr": block.ram_addr, "size": len(block.data),
                                 "bss_size": block.bss_size, "region": block.region})
    return info


def extract(rom_path: Path, out_dir: Path, config: dict, log=print) -> dict:
    with NdsRom(rom_path) as rom:
        sha1 = rom.sha1()
        version = versions.all_versions(config).get(rom.game_code)
        expected = version.sha1 if version else None
        if sha1 == expected:
            log(f"ROM reconnue : {config['game']['title']}, {version.label}")
        elif version:
            log(f"Attention : ce n'est pas la ROM visée par le portage (SHA-1 {sha1}, attendu {expected} pour la "
                f"{version.label}). Extraction quand même.")
        else:
            log(f"Attention : jeu inconnu du portage ({rom.game_code}). Extraction quand même.")

        out_dir.mkdir(parents=True, exist_ok=True)
        arm9 = nitro.load_arm9(rom)
        arm7 = nitro.load_arm7(rom)
        info = {
            "game_code": rom.game_code,
            "title": rom.title,
            "rom_version": rom.rom_version,
            "sha1": sha1,
            "rom_matches": sha1 == expected,
            "banner_titles": rom.banner_titles(),
            "arm9": _program_info(arm9, out_dir / "arm9", Path("arm9")),
            "arm7": _program_info(arm7, out_dir / "arm7", Path("arm7")),
            "overlays9": [],
        }

        ov_dir = out_dir / "overlays9"
        ov_dir.mkdir(exist_ok=True)
        for old in ov_dir.glob("ov_*.bin"):   # from another version: other load addresses, other names
            old.unlink()
        for ov in rom.overlays9():
            data = nitro.load_overlay(rom, ov)
            name = f"ov_{ov.id:03d}_{ov.ram_addr:08X}.bin"
            (ov_dir / name).write_bytes(data)
            info["overlays9"].append({
                "id": ov.id, "file": f"overlays9/{name}", "addr": ov.ram_addr, "size": ov.ram_size,
                "bss_size": ov.bss_size, "sinit_start": ov.sinit_start, "sinit_end": ov.sinit_end,
                "file_id": ov.file_id, "compressed": ov.is_compressed,
            })
        if rom.overlays7():
            log("Attention : ce jeu a des overlays ARM7, pas encore gérés.")

        files = rom.files()
        with open(out_dir / "files.tsv", "w", encoding="utf-8") as f:
            f.write("id\trom_offset\tsize\tpath\n")
            for fe in files:
                f.write(f"{fe.id}\t0x{fe.start:08X}\t{fe.size}\t{fe.path or ''}\n")
        info["file_count"] = len(files)

        (out_dir / "info.json").write_text(json.dumps(info, indent=2, ensure_ascii=False), encoding="utf-8")
        return info


def summarize(info: dict) -> list[str]:
    def kib(n: int) -> str:
        return f"{n / 1024:,.0f} Kio".replace(",", " ")

    lines = [f"{info['title']} ({info['game_code']}), SHA-1 {info['sha1']}"]
    for cpu in ("arm9", "arm7"):
        p = info[cpu]
        mp = p.get("module_params", {})
        lines.append(
            f"{cpu.upper()} : chargé à 0x{p['load_addr']:08X}, point d'entrée 0x{p['entry']:08X}, "
            f"{kib(p['image_size'])}{' (décompressé)' if p['was_compressed'] else ''}, SDK {mp.get('sdk_version', '?')}")
        lines.append(f"  partie fixe : {kib(p['static']['size'])}")
        for b in p["autoload"]:
            lines.append(f"  bloc copié au démarrage vers 0x{b['addr']:08X} ({b['region']}) : {kib(b['size'])}, "
                         f"bss {kib(b['bss_size'])}")
    ovs = info["overlays9"]
    total_ov = sum(o["size"] for o in ovs)
    slots = sorted({o["addr"] for o in ovs})
    lines.append(f"Overlays ARM9 : {len(ovs)}, {kib(total_ov)} au total, {len(slots)} adresses de chargement distinctes")
    arm9_total = info["arm9"]["static"]["size"] + sum(b["size"] for b in info["arm9"]["autoload"]) + total_ov
    lines.append(f"Code + données ARM9 à traiter : {kib(arm9_total)}")
    lines.append(f"Fichiers de données : {info['file_count']}")
    return lines
