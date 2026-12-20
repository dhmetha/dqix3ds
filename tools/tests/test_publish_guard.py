"""The publication guard (tools/publish_guard.py) through the real git hooks (tools/githooks),
in a throwaway repository with a bare remote."""

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

HOOKS = Path(__file__).resolve().parents[1] / "githooks"
TERM = "zorglub"                          # stands for a personal term of the denylist

# What the guard refuses, put together at run time: written out, this file would be refused too.
HOME = "C:" + "\\Users\\quelquun\\dev"
EMAIL = "someone" + "@corp.fr"
MAC = ":".join(["40", "F4", "07", "12", "34", "56"])
SITE, VERB = "hs" + "hop", "Télé" + "charge"


class PublishGuardTest(unittest.TestCase):
    def setUp(self):
        if shutil.which("git") is None:
            self.skipTest("git introuvable")
        self.tmp = tempfile.TemporaryDirectory()
        base = Path(self.tmp.name)
        self.repo, self.remote = base / "repo", base / "remote.git"
        self.run_git(base, "init", "-q", "--bare", str(self.remote))
        self.repo.mkdir()
        self.git("init", "-q", "-b", "main")
        for key, value in (("user.name", "dev"), ("user.email", "dev@example.org"),
                           ("commit.gpgsign", "false"), ("core.autocrlf", "false"),
                           ("core.hooksPath", HOOKS.as_posix())):
            self.git("config", key, value)
        self.git("remote", "add", "origin", str(self.remote))
        (self.repo / ".git" / "info" / "publish-denylist").write_text(
            f"# test\n{TERM}\n", encoding="utf-8")

    def tearDown(self):
        self.tmp.cleanup()

    @staticmethod
    def run_git(cwd, *args):
        env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
        return subprocess.run(["git", *args], cwd=cwd, env=env, capture_output=True,
                              text=True, encoding="utf-8", errors="replace")

    def git(self, *args):
        return self.run_git(self.repo, *args)

    def write(self, name, content):
        path = self.repo / name
        path.parent.mkdir(parents=True, exist_ok=True)
        if isinstance(content, bytes):
            path.write_bytes(content)
        else:
            path.write_text(content, encoding="utf-8")

    def commit(self, name, content, message="change", *extra):
        self.write(name, content)
        self.git("add", "-f", name)
        return self.git("commit", "-q", "-m", message, *extra)

    def assertRefused(self, proc, reason):
        self.assertNotEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn(reason, proc.stderr)

    def test_clean_commit_and_push(self):
        self.assertEqual(self.commit("src/a.c", "int a; /* dev@example.org */\n").returncode, 0)
        push = self.git("push", "-q", "origin", "main")
        self.assertEqual(push.returncode, 0, push.stderr)

    def test_game_files_refused_even_forced(self):
        self.assertRefused(self.commit("game.nds", b"\0" * 64), "type de fichier interdit")
        self.git("reset", "-q")
        self.assertRefused(self.commit("build/gen/x.c", "int x;\n"), "dossier qui ne se publie pas")

    def test_binary_refused(self):
        self.assertRefused(self.commit("data/blob.dat", b"ab\0cd"), "fichier binaire")

    def test_personal_term_in_file_name_or_message(self):
        self.assertRefused(self.commit("notes.md", f"Par {TERM.title()}\n"), "terme personnel")
        self.git("reset", "-q")
        self.assertRefused(self.commit(f"{TERM}.txt", "x\n"), "terme personnel")
        self.git("reset", "-q")
        self.assertRefused(self.commit("ok.txt", "x\n", f"merci {TERM}"), "terme personnel")

    def test_home_folder_email_mac(self):
        self.assertRefused(self.commit("a.txt", f"voir {HOME}\n"), "chemin de dossier personnel")
        self.git("reset", "-q")
        self.assertRefused(self.commit("b.txt", f"contact: {EMAIL}\n"), "adresse e-mail")
        self.git("reset", "-q")
        self.assertRefused(self.commit("c.txt", f"mac {MAC}\n"), "adresse MAC")
        self.git("reset", "-q")
        self.assertEqual(self.commit("d.txt", "C:\\Users\\<toi>\\dev, 00:09:BF:5A:3C:71\n")
                         .returncode, 0)

    def test_rom_sources_refused(self):
        self.assertRefused(self.commit("README.md", f"{SITE} : tout le catalogue\n"),
                           "formulation à proscrire")
        self.git("reset", "-q")
        self.assertRefused(self.commit("README.md", f"{VERB} la ROM ici\n"),
                           "formulation à proscrire")

    def test_push_checks_commits_made_without_hooks(self):
        self.assertEqual(self.commit("a.txt", "ok\n").returncode, 0)
        self.assertEqual(self.commit("b.txt", f"{TERM}\n", "x", "--no-verify").returncode, 0)
        self.assertRefused(self.git("push", "-q", "origin", "main"), "terme personnel")


if __name__ == "__main__":
    unittest.main()
