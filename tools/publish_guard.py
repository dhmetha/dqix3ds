"""Publication guard: what must never leave this machine through git.

The git hooks in tools/githooks run it (enable them once per clone with
`git config core.hooksPath tools/githooks`):

    pre-commit   staged files and added lines, author and committer
    commit-msg   the commit message
    pre-push     every commit about to be pushed: files, added lines, message, identities

By hand: `python tools/publish_guard.py check` reads every file of the index.

Personal terms (real name, employer, work address, local user name...) are never written in
the repository, this file included: they live in .git/info/publish-denylist, one per line
(`#` starts a comment), which git never sends anywhere.

Exit status 0: nothing found. 1: something found, the commit or the push is refused.
"""

from __future__ import annotations

import re
import subprocess
import sys
from dataclasses import dataclass
from pathlib import PurePosixPath

MAX_SIZE = 2 * 1024 * 1024

# Same families as .gitignore: the game, saves, archives, console firmware and keys, what is
# built from the game. A `git add -f` must not get them through either.
FORBIDDEN_SUFFIXES = {
    ".nds", ".srl", ".dsi", ".sav", ".dsv", ".duc", ".zip", ".7z", ".rar",
    ".bin", ".key", ".cia", ".3dsx", ".3ds", ".cxi", ".cfa", ".elf", ".smdh", ".bnr", ".log",
}
FORBIDDEN_DIRS = ("build/", "roms/", "diag/")
FORBIDDEN_NAMES = {"aes_keys.txt", "seeddb.bin", "settings.local.json", "publish-denylist"}
FORBIDDEN_NAME_RE = re.compile(r"^(shot_.*\.png|vram_.*|capture_.*)$", re.IGNORECASE)

# A home folder gives away the local user name.
HOME_RES = (
    re.compile(r"\b[A-Za-z]:[\\/]{1,2}Users[\\/]{1,2}([^\\/\s\"'`<>%$]+)", re.IGNORECASE),
    re.compile(r"(?<![\w.])/(?:home|Users)/([^/\s\"'`<>$]+)"),
)
HOME_PLACEHOLDERS = {"public", "default", "user", "username", "toi", "moi", "you", "me", "name", "nom"}

EMAIL_RE = re.compile(r"[A-Za-z0-9._%+-]+@[A-Za-z0-9-]+(?:\.[A-Za-z0-9-]+)*\.[A-Za-z]{2,}")
EMAIL_OK_DOMAINS = ("users.noreply.github.com", "example.com", "example.org", "example.net")
EMAIL_OK = {"noreply@anthropic.com", "noreply@github.com", "git@github.com"}

# A console's MAC address identifies it. Allowed: the made-up one the runtime gives
# (runtime/src/boot.c).
MAC_RE = re.compile(r"\b(?:[0-9A-Fa-f]{2}[:-]){5}[0-9A-Fa-f]{2}\b")
MAC_OK = {"00:09:BF:5A:3C:71"}

# Where to get games, or how to get them for free: never named here.
SENSITIVE_RES = [re.compile(p, re.IGNORECASE) for p in (
    r"\bhshop\b", r"\bfreeshop\b", r"\btinfoil\b", r"\bnopaystation\b", r"\bvimm\b",
    r"\bcdromance\b", r"\bmyrient\b", r"\bromsfun\b", r"\bromspure\b", r"\bcoolrom\b",
    r"\bemuparadise\b", r"\bwowroms\b", r"\btorrents?\b", r"\bwarez\b", r"\bkeygen\b",
    r"\bcrack(?:ed|er|é|ée|és|ées)?\b",
    r"\b(?:t[ée]l[ée]charg\w*|download\w*)\W+(?:\w+\W+){0,3}roms?\b",
)]


@dataclass
class Finding:
    where: str
    what: str


def git(*args: str, data: bytes | None = None, check: bool = True) -> bytes:
    proc = subprocess.run(["git", "-c", "core.quotepath=off", *args], input=data,
                          capture_output=True, check=False)
    if check and proc.returncode != 0:
        raise RuntimeError(f"git {' '.join(args)} : {proc.stderr.decode(errors='replace').strip()}")
    return proc.stdout


def git_text(*args: str, check: bool = True) -> str:
    return git(*args, check=check).decode("utf-8", errors="replace")


def git_ok(*args: str) -> bool:
    return subprocess.run(["git", *args], capture_output=True, check=False).returncode == 0


def load_denylist() -> list[str]:
    path = git_text("rev-parse", "--git-path", "info/publish-denylist").strip()
    try:
        with open(path, encoding="utf-8") as f:
            lines = [line.split("#", 1)[0].strip() for line in f]
    except FileNotFoundError:
        print("publish-guard : pas de .git/info/publish-denylist, aucun terme personnel "
              "n'est vérifié sur ce clone.", file=sys.stderr)
        return []
    return [t.lower() for t in lines if t]


def own_email() -> str:
    return git_text("config", "--get", "user.email", check=False).strip().lower()


class Guard:
    def __init__(self, denylist: list[str], email: str):
        self.denylist = denylist
        self.email = email
        self.findings: list[Finding] = []

    def add(self, where: str, what: str) -> None:
        self.findings.append(Finding(where, what))

    # Text: a line of a file, a commit message, an identity.
    def text(self, where: str, line: str) -> None:
        low = line.lower()
        for term in self.denylist:
            if term in low:
                self.add(where, f"terme personnel « {term} »")
        for rx in HOME_RES:
            for m in rx.finditer(line):
                if m.group(1).lower() not in HOME_PLACEHOLDERS:
                    self.add(where, f"chemin de dossier personnel « {m.group(0)} »")
        for m in EMAIL_RE.finditer(line):
            mail = m.group(0).lower()
            if mail != self.email and mail not in EMAIL_OK and not mail.endswith(EMAIL_OK_DOMAINS):
                self.add(where, f"adresse e-mail « {m.group(0)} »")
        for m in MAC_RE.finditer(line):
            if m.group(0).upper().replace("-", ":") not in MAC_OK:
                self.add(where, f"adresse MAC « {m.group(0)} »")
        for rx in SENSITIVE_RES:
            m = rx.search(line)
            if m:
                self.add(where, f"formulation à proscrire « {m.group(0)} »")

    def identity(self, where: str, ident: str) -> None:
        low = ident.lower()
        for term in self.denylist:
            if term in low:
                self.add(where, f"identité git avec un terme personnel « {term} »")

    def message(self, where: str, msg: str) -> None:
        for n, line in enumerate(msg.splitlines(), 1):
            if not line.startswith("#"):
                self.text(f"{where}:{n}", line)

    # A file: its path, then its content, read through `spec` (":path" or "<commit>:path").
    def path(self, path: str, spec: str) -> bool:
        """Checks a file's path and size; True when its lines should be read too."""
        p = PurePosixPath(path)
        low = path.lower()
        if p.suffix.lower() in FORBIDDEN_SUFFIXES:
            self.add(path, f"type de fichier interdit ({p.suffix})")
        if low.startswith(FORBIDDEN_DIRS):
            self.add(path, "dossier qui ne se publie pas (build, roms ou diag)")
        if p.name.lower() in FORBIDDEN_NAMES or FORBIDDEN_NAME_RE.match(p.name):
            self.add(path, "fichier local qui ne se publie pas")
        self.text(f"{path} (nom)", path)
        size = int(git_text("cat-file", "-s", spec).strip())
        if size > MAX_SIZE:
            self.add(path, f"fichier de {size / 1048576:.1f} Mio (plus de 2 Mio)")
            return False
        if b"\0" in git("cat-file", "blob", spec)[:8000]:
            self.add(path, "fichier binaire")
            return False
        return True

    def blob_lines(self, path: str, spec: str) -> None:
        content = git("cat-file", "blob", spec).decode("utf-8", errors="replace")
        for n, line in enumerate(content.splitlines(), 1):
            self.text(f"{path}:{n}", line)

    def diff(self, diff_args: list[str], spec_of) -> None:
        """Files and added lines of a diff (`git diff <diff_args>`)."""
        names = git("diff", "--name-only", "-z", "--diff-filter=ACMRT", "--no-renames", *diff_args)
        readable = {name for name in names.decode("utf-8", errors="replace").split("\0")
                    if name and self.path(name, spec_of(name))}
        patch = git_text("diff", "-U0", "--no-color", "--no-ext-diff", "--no-renames",
                         "--diff-filter=ACMRT", *diff_args)
        current, lineno = None, 0
        for line in patch.splitlines():
            if line.startswith("+++ "):
                name = line[4:]
                current = name[2:] if name.startswith("b/") else None
            elif line.startswith("@@"):
                m = re.search(r"\+(\d+)", line)
                lineno = int(m.group(1)) if m else 0
            elif line.startswith("+") and current in readable:
                self.text(f"{current}:{lineno}", line[1:])
                lineno += 1

    def report(self, action: str) -> int:
        if not self.findings:
            return 0
        print(f"publish-guard : {action} refusé.", file=sys.stderr)
        seen = set()
        for f in self.findings:
            if (f.where, f.what) not in seen:
                seen.add((f.where, f.what))
                print(f"  {f.where} : {f.what}", file=sys.stderr)
        print("Retire ou reformule ces éléments (voir CLAUDE.md, « Ce qui ne se publie jamais »). Un faux "
              "positif se lève par toi seul, après relecture, avec --no-verify : jamais par un "
              "agent.", file=sys.stderr)
        return 1


def empty_tree() -> str:
    return git("hash-object", "-t", "tree", "--stdin", data=b"").decode().strip()


def pre_commit(guard: Guard) -> int:
    for var in ("GIT_AUTHOR_IDENT", "GIT_COMMITTER_IDENT"):
        guard.identity(var, git_text("var", var, check=False))
    guard.diff(["--cached"], lambda name: f":{name}")
    return guard.report("commit")


def commit_msg(guard: Guard, msg_file: str) -> int:
    with open(msg_file, encoding="utf-8", errors="replace") as f:
        guard.message("message du commit", f.read())
    return guard.report("commit")


def commits_to_push(lines: list[str]) -> list[str]:
    zero = re.compile(r"^0+$")
    shas: list[str] = []
    for line in lines:
        parts = line.split()
        if len(parts) != 4 or zero.match(parts[1]):
            continue                                    # a branch being deleted
        local, remote = parts[1], parts[3]
        # A remote commit we know: what comes after it. Otherwise (new branch, or a remote
        # history we have not fetched): everything no remote branch has yet.
        known = not zero.match(remote) and git_ok("cat-file", "-e", f"{remote}^{{commit}}")
        span = [f"{remote}..{local}"] if known else [local, "--not", "--remotes"]
        shas += [s for s in git_text("rev-list", *span).split() if s not in shas]
    return shas


def pre_push(guard: Guard, stdin_lines: list[str]) -> int:
    tree0 = empty_tree()
    for sha in commits_to_push(stdin_lines):
        short = sha[:9]
        guard.identity(f"commit {short} (auteur)", git_text("log", "-1", "--format=%an <%ae>", sha))
        guard.identity(f"commit {short} (committer)", git_text("log", "-1", "--format=%cn <%ce>", sha))
        guard.message(f"commit {short}, message", git_text("log", "-1", "--format=%B", sha))
        parents = git_text("log", "-1", "--format=%P", sha).split()
        base = parents[0] if parents else tree0
        guard.diff([base, sha], lambda name, sha=sha: f"{sha}:{name}")
    return guard.report("push")


def check_index(guard: Guard) -> int:
    names = git("ls-files", "-z").decode("utf-8", errors="replace").split("\0")
    for name in filter(None, names):
        if guard.path(name, f":{name}"):
            guard.blob_lines(name, f":{name}")
    return guard.report("contrôle")


def main(argv: list[str]) -> int:
    if hasattr(sys.stderr, "reconfigure"):
        sys.stderr.reconfigure(encoding="utf-8", errors="replace")
    if not argv or argv[0] not in {"pre-commit", "commit-msg", "pre-push", "check"}:
        print(__doc__, file=sys.stderr)
        return 2
    guard = Guard(load_denylist(), own_email())
    mode = argv[0]
    if mode == "pre-commit":
        return pre_commit(guard)
    if mode == "commit-msg":
        return commit_msg(guard, argv[1])
    if mode == "pre-push":
        return pre_push(guard, sys.stdin.read().splitlines())
    status = check_index(guard)
    if status == 0:
        print("publish-guard : rien à signaler.", file=sys.stderr)
    return status


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
