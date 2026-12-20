import re
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from dqix3ds import versions  # noqa: E402
from dqix3ds.recomp import _version_c, original_name  # noqa: E402

CODES = ("YDQP", "YDQE", "YDQJ")


def fake_rom(folder: Path, name: str, code: bytes) -> Path:
    path = folder / name
    path.write_bytes(b"DRAGONQUEST9" + code + bytes(0x200))
    return path


class VersionTableTest(unittest.TestCase):
    def setUp(self):
        self.config = versions.load_config()

    def test_three_versions_with_distinct_places(self):
        vs = versions.all_versions(self.config)
        self.assertEqual(sorted(vs), sorted(CODES))
        for field in ("region", "sha1", "sd_folder", "unique_id"):
            values = [getattr(v, field) for v in vs.values()]
            self.assertEqual(len(set(values)), len(values), field)
        self.assertEqual(len({v.build_dir for v in vs.values()}), 3)
        # The European version keeps the places it had before the others came.
        eur = vs["YDQP"]
        self.assertEqual(eur.sd_folder, "dqix3ds")
        self.assertEqual(eur.unique_id, 0xFD909)
        self.assertEqual(eur.build_dir, versions.BUILD)
        self.assertEqual(eur.sd_cia.as_posix(), "cias/dqix3ds.cia")

    def test_every_version_has_every_address(self):
        for code in CODES:
            cfg = versions.select(self.config, code)
            self.assertEqual(cfg["game"]["game_code"], code)
            self.assertEqual(sorted(cfg["hooks"].values()), sorted(self.config["hooks"]))
            for key in cfg["hooks"]:
                self.assertRegex(key, r"^(main|itcm|ov\d{3}):[0-9A-F]{8}$")
            self.assertEqual(sorted(cfg["addresses"]), sorted(self.config["addresses"]))
            self.assertTrue(all(isinstance(a, int) and 0x01FF8000 <= a < 0x02800000
                                for a in cfg["addresses"].values()))
            extra = cfg["recompiler"]["extra_functions"]
            self.assertEqual(len(extra), len(self.config["recompiler"]["extra_functions"]))
            for spec in extra:
                self.assertRegex(spec, r"^ov\d{3}:[0-9A-F]{8}:(arm|thumb)$")
            self.assertTrue(versions.all_versions(self.config)[code].functions_path.is_file())

    def test_missing_version_in_a_table_is_reported(self):
        broken = dict(self.config)
        broken["addresses"] = {"thread_state": {"YDQP": 1}}
        with self.assertRaises(versions.VersionError):
            versions.select(broken, "YDQJ")

    def test_lookup(self):
        self.assertEqual(versions.lookup("jpn", self.config).code, "YDQJ")
        self.assertEqual(versions.lookup("ydqe", self.config).region, "usa")
        with self.assertRaises(versions.VersionError):
            versions.lookup("kor", self.config)


class RomHeaderTest(unittest.TestCase):
    def test_rom_version_and_find_roms(self):
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            jp = fake_rom(d, "jp.nds", b"YDQJ")
            fake_rom(d, "us.nds", b"YDQE")
            fake_rom(d, "other.nds", b"ABCD")
            self.assertEqual(versions.rom_version(jp).code, "YDQJ")
            self.assertIsNone(versions.rom_version(d / "other.nds"))
            self.assertIsNone(versions.rom_version(d / "absent.nds"))
            found = versions.find_roms([d, d / "absent"])
            self.assertEqual({k: [p.name for p in v] for k, v in found.items()},
                             {"YDQJ": ["jp.nds"], "YDQE": ["us.nds"]})


class GeneratedVersionTest(unittest.TestCase):
    def test_version_c(self):
        cfg = versions.select(versions.load_config(), "YDQJ")
        text = "\n".join(_version_c(cfg))
        self.assertIn('.code = "YDQJ",', text)
        self.assertIn('.sd_folder = "dqix3ds-jpn",', text)
        self.assertIn(".thread_state = 0x2110FA4u,", text)
        # Only ASCII in the C file: the name's accents are escaped (UTF-8 bytes).
        europe = "\n".join(_version_c(versions.select(versions.load_config(), "YDQP")))
        self.assertIn(r'.name = "europ\303\251enne",', europe)
        self.assertTrue(all(ord(c) < 0x80 for c in europe.split("\n", 1)[1]))
        # Every field the runtime reads (struct GameVersion in dispatch.h) is written.
        header = (Path(__file__).resolve().parents[2] / "runtime" / "include" / "dispatch.h").read_text(encoding="utf-8")
        struct = header[header.index("typedef struct GameVersion"):header.index("} GameVersion;")]
        fields = re.findall(r"(?:const char \*|u32 )(\w+(?:, \w+)*);", struct)
        for name in ", ".join(fields).split(", "):
            self.assertIn(f".{name} = ", text)

    def test_original_name(self):
        self.assertEqual(original_name("hook_PopulateContext"), "O_PopulateContext")


if __name__ == "__main__":
    unittest.main()
