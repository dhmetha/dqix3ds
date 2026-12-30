"""Driving the console from the PC (pilotage), over the live link of the reports.

While the console's live copy is linked to the PC (reports.py), the PC can send it commands:
keys to press, captures, a restart, a new build to install. `python dqix3ds.py console ...`
puts a command in a queue (build/pilotage/file/); the receiver of the reports (the window's
Wi-Fi mode, or `python dqix3ds.py serve`) sends it to the linked console and writes where things
stand in build/pilotage/etat.txt. What the console does comes back in its log (journal.log of
the live session, lines "pilotage").

Each command is signed (HMAC-SHA256) with the key of build/pilotage.key, made at the first 3DS
build and built into the .cia: a console only obeys the PC that built its application. The
signature covers the link's nonce (in the console's hello) and a counter, so a command seen on
the network cannot be played again. See runtime/src/net_3ds.c for the console's side.
"""

from __future__ import annotations

import hashlib
import hmac
import os
import re
import secrets
import threading
import time
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
KEY_PATH = REPO_ROOT / "build" / "pilotage.key"
PILOT_DIR = REPO_ROOT / "build" / "pilotage"
QUEUE_DIR = PILOT_DIR / "file"
STATE_PATH = PILOT_DIR / "etat.txt"
DEFAULT_CIA = REPO_ROOT / "build" / "3ds-debug" / "dqix3ds.cia"

KEYS = ("A", "B", "X", "Y", "L", "R", "START", "SELECT", "UP", "DOWN", "LEFT", "RIGHT", "ZL", "ZR")
_TOKEN = r"(?:%s|T\d{1,3},\d{1,3}|S\d{1,3})" % "|".join(KEYS)   # S<0-255>: circle pad direction (stick.c)
STEP_RE = re.compile(r"(_|%s(?:\+%s)*):(\d{1,4})" % (_TOKEN, _TOKEN))
NONCE_RE = re.compile(rb"DQIX3DS-DIRECT 2 ([0-9a-f]{32})\n")


class PilotError(Exception):
    pass


def ensure_key(path: Path = KEY_PATH) -> str:
    """The key, made the first time (64 hex digits). It stays in build/, never versioned."""
    if path.exists():
        key = path.read_text(encoding="ascii").strip()
        if re.fullmatch(r"[0-9a-f]{64}", key):
            return key
    path.parent.mkdir(parents=True, exist_ok=True)
    key = secrets.token_hex(32)
    path.write_text(key + "\n", encoding="ascii")
    try:
        os.chmod(path, 0o600)
    except OSError:
        pass
    return key


def load_key(path: Path = KEY_PATH) -> bytes | None:
    try:
        key = path.read_text(encoding="ascii").strip()
    except OSError:
        return None
    return bytes.fromhex(key) if re.fullmatch(r"[0-9a-f]{64}", key) else None


def nonce_of(hello: bytes) -> str | None:
    """The nonce of a live link's hello ("DQIX3DS-DIRECT 2 <nonce>\\n"), if it has one."""
    m = NONCE_RE.fullmatch(hello)
    return m.group(1).decode("ascii") if m else None


def sign(key: bytes, nonce: str, counter: int, command: bytes) -> str:
    return hmac.new(key, nonce.encode("ascii") + b"\n" + str(counter).encode("ascii") + b"\n" + command,
                    hashlib.sha256).hexdigest()


def command_record(key: bytes, nonce: str, counter: int, command: str) -> bytes:
    data = command.encode("utf-8")
    if len(data) > 2048:
        raise PilotError("commande trop longue")
    return b"C %d %d %s\n" % (counter, len(data), sign(key, nonce, counter, data).encode("ascii")) + data


def check_keys(spec: str) -> str:
    """'A:5 _:30 DOWN+B:4 T128,96:3 S64:30' checked as the console reads it; returns it tidied."""
    steps = spec.split()
    if not steps or len(steps) > 64:
        raise PilotError("de 1 à 64 étapes : touches:images (ex. A:5 _:30 DOWN+B:4 T128,96:3)")
    for s in steps:
        m = STEP_RE.fullmatch(s)
        if not m or not 1 <= int(m.group(2)) <= 6000:
            raise PilotError(f"étape illisible : {s!r} (touches {'/'.join(KEYS)}, _ aucune, "
                             "Tx,y toucher l'écran du bas, Sd stick dans la direction d de 0 à 255 ; "
                             "1 à 6000 images)")
        for t in re.findall(r"T(\d+),(\d+)", m.group(1)):
            if int(t[0]) > 255 or int(t[1]) > 191:
                raise PilotError(f"point hors de l'écran du bas (256x192) : {s!r}")
        if any(int(d) > 255 for d in re.findall(r"(?:^|\+)S(\d+)", m.group(1))):
            raise PilotError(f"direction du stick hors de 0-255 : {s!r}")
    return " ".join(steps)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


# ---------------------------------------------------------------------------------------------
# The queue (CLI side)

def queue(command: str, queue_dir: Path = QUEUE_DIR) -> Path:
    """Puts a command in the queue; the receiver sends it to the console."""
    queue_dir.mkdir(parents=True, exist_ok=True)
    name = f"{time.time_ns():020d}.cmd"
    part = queue_dir / (name + ".part")
    part.write_text(command, encoding="utf-8")
    final = queue_dir / name
    os.replace(part, final)
    return final


def read_state(path: Path = STATE_PATH) -> str:
    try:
        return path.read_text(encoding="utf-8").strip()
    except OSError:
        return ""


# ---------------------------------------------------------------------------------------------
# The sender (receiver side): one per ReportReceiver

class Pilot:
    """Sends the queued commands to the console linked live. `link(conn, nonce, client)` when a
    console starts its live copy, `unlink(conn)` when it goes away. `events` as ReportReceiver's:
    ("pilot", client, text)."""

    def __init__(self, events=None, key_path: Path = KEY_PATH, queue_dir: Path = QUEUE_DIR,
                 state_path: Path = STATE_PATH):
        self.events = events or (lambda *a: None)
        self.key_path = key_path
        self.queue_dir = queue_dir
        self.state_path = state_path
        self._lock = threading.Lock()
        self._conn = None
        self._nonce = ""
        self._client = ""
        self._counter = 0
        self._stop = threading.Event()
        self._write_state("en attente d'une console reliée")
        threading.Thread(target=self._run, daemon=True).start()

    def link(self, conn, nonce: str, client: str) -> None:
        with self._lock:
            self._conn, self._nonce, self._client, self._counter = conn, nonce, client, 0
        self._write_state(f"console {client} reliée, prête pour le pilotage")

    def unlink(self, conn) -> None:
        with self._lock:
            if self._conn is conn:
                self._conn = None
                self._write_state("en attente d'une console reliée")

    def close(self) -> None:
        self._stop.set()

    def _write_state(self, text: str) -> None:
        try:
            self.state_path.parent.mkdir(parents=True, exist_ok=True)
            self.state_path.write_text(f"{time.strftime('%Y-%m-%d %H:%M:%S')} {text}\n", encoding="utf-8")
        except OSError:
            pass

    def _run(self) -> None:
        while not self._stop.wait(0.3):
            with self._lock:
                conn, nonce, client = self._conn, self._nonce, self._client
            if conn is None:
                continue
            try:
                pending = sorted(self.queue_dir.glob("*.cmd"))
            except OSError:
                continue
            for path in pending:
                try:
                    command = path.read_text(encoding="utf-8").strip()
                except OSError:
                    continue
                try:
                    path.unlink()
                except OSError:
                    continue
                try:
                    self._send(conn, nonce, client, command)
                except (OSError, PilotError) as e:
                    self.events("pilot", client, f"commande « {command[:60]} » non envoyée : {e}")
                    self._write_state(f"échec de « {command[:60]} » : {e}")
                    break

    def _send(self, conn, nonce: str, client: str, command: str) -> None:
        key = load_key(self.key_path)
        if key is None:
            raise PilotError(f"pas de clé de pilotage ({self.key_path}) : refais la version 3DS")
        with self._lock:
            self._counter += 1
            counter = self._counter
        cia = None
        if command.startswith("installer "):
            cia = Path(command[len("installer "):])
            if not cia.is_file():
                raise PilotError(f"{cia} introuvable")
            size = cia.stat().st_size
            command = f"installer {size} {sha256_file(cia)}"
        record = command_record(key, nonce, counter, command)
        conn.sendall(record)
        if cia is not None:
            # the request alone first: consoles before this fix wrote the bytes that came with it
            # as one small write, which AM may refuse
            time.sleep(0.5)
            self._write_state(f"envoi de {cia.name} à la console {client}...")
            with open(cia, "rb") as f:
                for chunk in iter(lambda: f.read(1 << 16), b""):
                    conn.sendall(chunk)
        self.events("pilot", client, f"commande envoyée : {command[:80]}")
        self._write_state(f"commande {counter} envoyée à la console {client} : {command[:80]}")


# ---------------------------------------------------------------------------------------------
# `python dqix3ds.py console ...`

def latest_session(received: Path = REPO_ROOT / "build" / "rapports") -> Path | None:
    sessions = [p for p in received.iterdir() if p.is_dir()] if received.exists() else []
    return max(sessions, key=lambda p: p.stat().st_mtime, default=None)


def _journal_lines(session: Path | None) -> list[str]:
    if session is None:
        return []
    try:
        return (session / "journal.log").read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError:
        return []


def _built_normal(session: Path | None) -> bool:
    """The latest build of the linked console's version is the normal one (no live link)."""
    from . import versions
    from .build import last_build_is_debug
    try:
        return last_build_is_debug(versions.lookup(_session_code(session))) is False
    except versions.VersionError:
        return False


def _session_code(session: Path | None) -> str:
    from . import versions
    try:
        for line in (session / "session.txt").read_text(encoding="utf-8").splitlines():
            if line.startswith("jeu="):
                return line[4:].strip()
    except (OSError, TypeError):
        pass
    return versions.DEFAULT_CODE


def cia_for_session(session: Path | None) -> Path:
    """The .cia of the version the linked console runs (session.txt: jeu=<code>): installing
    another version's would leave the console restarting its old one. The European one if the
    session does not say."""
    from . import netinstall, versions
    try:
        return netinstall.cia_for(versions.lookup(_session_code(session)))
    except versions.VersionError:
        return DEFAULT_CIA


def cmd_console(args) -> int:
    action = args.action
    try:
        if action == "etat":
            print(read_state() or "Aucun récepteur lancé : ouvre le mode Wi-Fi de la fenêtre, ou python dqix3ds.py serve.")
            session = latest_session()
            if session:
                print(f"Dernière session reçue : {session.name}")
                for line in _journal_lines(session)[-args.lignes:]:
                    print("  " + line)
            return 0
        if action == "touches":
            if not args.valeur:
                raise PilotError("donne les touches, ex. : console touches \"A:5 _:30 DOWN:4\"")
            command = "touches " + check_keys(" ".join(args.valeur))
        elif action == "installer":
            cia = Path(args.valeur[0]) if args.valeur else cia_for_session(latest_session())
            if not cia.is_file():
                raise PilotError(f"{cia} introuvable : fabrique d'abord la version 3DS (python dqix3ds.py build --debug ...)")
            if not args.valeur and _built_normal(latest_session()):
                raise PilotError("la dernière version fabriquée est la version normale : une fois installée, la console "
                                 "n'aurait plus la liaison avec le PC. Fabrique la version debug (python dqix3ds.py "
                                 "build --debug ..., ou la case « Mode debug » de la fenêtre), ou donne le .cia voulu")
            command = f"installer {cia.resolve()}"
        else:
            command = action
        if load_key() is None:
            raise PilotError("pas de clé de pilotage : fabrique la version 3DS debug (python dqix3ds.py build --debug "
                             "...) et installe-la une fois à la main")
    except PilotError as e:
        print(f"Erreur : {e}")
        return 1

    session = latest_session()
    seen = len(_journal_lines(session))
    path = queue(command)
    state = read_state()
    print(f"Commande en file : {command if not command.startswith('installer ') else 'installer ' + Path(command[10:]).name}")
    if "reliée" not in state and "envoyée" not in state:
        print("Attention : aucune console reliée pour l'instant (" + (state or "récepteur non lancé") + ").")
    if not args.attendre:
        return 0
    deadline = time.monotonic() + args.attendre
    sent = False
    while time.monotonic() < deadline:
        if not sent and not path.exists():
            sent = True
            print("Envoyée à la console.")
        now = latest_session()
        if now != session:   # a restart: a new session
            session, seen = now, 0
            print(f"Nouvelle session : {session.name if session else '?'}")
        lines = _journal_lines(session)
        for line in lines[seen:]:
            if "pilotage" in line or "erreur" in line.lower():
                print("  " + line)
        seen = len(lines)
        time.sleep(0.5)
    if not sent:
        print("Pas encore envoyée : la console est-elle reliée (ligne verte en bas de l'écran du haut) ?")
    return 0
