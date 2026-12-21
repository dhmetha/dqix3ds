"""Receiving the console's diagnostic sessions over the local network, without touching the SD card.

While the PC's Wi-Fi mode is open (the window's "Installer par le Wi-Fi", or `python dqix3ds.py
serve`), this module:
- announces the PC on the local network: a UDP broadcast "DQIX3DS-PC <port>" every second, on
  port 8644, which the console listens for (runtime/src/net_3ds.c); and the same message sent
  straight to the console's address once it is known (FBI downloading the .cia, or the address
  typed for FBI), for the routers that do not pass broadcasts between cable and Wi-Fi;
- receives on that TCP port what the console sends, into build/rapports/<session>/:
  - live, while the game runs: the console connects as soon as it hears the PC, sends its
    whole session folder, then every addition as it is written. The PC's copy is up to date
    while the user plays ("DQIX3DS-DIRECT 1\\n", then records until the console goes away);
  - the sessions not sent yet, when asked on the console's end screen ("A : envoyer les
    rapports au PC": "DQIX3DS-RAPPORTS 1\\n", the files, then "FIN\\n"; the PC answers "OK\\n").
- sends the console linked live the commands queued by `python dqix3ds.py console` (pilot.py):
  the live hello of a console that can be driven carries a nonce ("DQIX3DS-DIRECT 2 <nonce>\\n").

A record is "F <session>/<name> <size>\\n" and the bytes of the whole file, or, live only,
"A <session>/<name> <size>\\n" and bytes added at its end. Only clients on a private network are
accepted, only session and file names of the expected shape, and sizes are capped. The files
hold the user's save and console name: build/ is never versioned (.gitignore).
"""

from __future__ import annotations

import ipaddress
import os
import re
import socket
import socketserver
import threading
import time
from pathlib import Path
from typing import Callable

REPO_ROOT = Path(__file__).resolve().parents[2]
RECEIVED_DIR = REPO_ROOT / "build" / "rapports"
DEFAULT_PORT = 8643
ANNOUNCE_PORT = 8644
HELLO = b"DQIX3DS-RAPPORTS 1\n"
HELLO_LIVE = b"DQIX3DS-DIRECT 1\n"
HELLO_LIVE_PREFIX = b"DQIX3DS-DIRECT "

SESSION_RE = re.compile(r"\d{4}-\d\d-\d\d_\d\dh\d\dm\d\d(_\d{1,2})?")
NAME_RE = re.compile(r"[A-Za-z0-9_][A-Za-z0-9_.-]{0,63}")
MAX_FILE = 64 << 20
MAX_GROWN = 512 << 20             # a file the live copy keeps adding to
MAX_TOTAL = 1 << 30
MAX_FILES = 2000


class ProtocolError(Exception):
    pass


ADDRESS_CHECK = 10.0   # seconds between two looks at the PC's addresses


def announce_message(port: int) -> bytes:
    return b"DQIX3DS-PC %d" % port


def broadcast_targets(addresses: list[str]) -> list[str]:
    """Where to send the announcement: the limited broadcast, and the /24 broadcast of each
    private address of the PC (a machine with several networks sends the first only on one)."""
    targets = ["255.255.255.255"]
    for a in addresses:
        try:
            ip = ipaddress.ip_address(a)
        except ValueError:
            continue
        if ip.version == 4 and ip.is_private and not ip.is_loopback:
            b = str(ipaddress.ip_network(f"{a}/24", strict=False).broadcast_address)
            if b not in targets:
                targets.append(b)
    return targets


def announce_sockets(addresses: list[str]) -> list[socket.socket]:
    """The sockets the announcement leaves by: one bound to each private address of the PC, and
    one left to the system. With cable and Wi-Fi on the same network, the system sends a
    broadcast by one of them only, and a box may not pass it on to the Wi-Fi."""
    socks = []
    for a in [None] + [a for a in addresses if a]:
        if a is not None:
            try:
                ip = ipaddress.ip_address(a)
            except ValueError:
                continue
            if ip.version != 4 or not ip.is_private or ip.is_loopback:
                continue
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
            if a is not None:
                s.bind((a, 0))
        except OSError:
            s.close()
            continue
        socks.append(s)
    return socks


def announce(socks: list[socket.socket], targets: list[str], msg: bytes) -> None:
    """Sends the announcement once, by each socket to each target."""
    for s in socks:
        for t in targets:
            try:
                s.sendto(msg, (t, ANNOUNCE_PORT))
            except OSError:
                pass


def parse_file_line(line: bytes, ops: str = "F") -> tuple[str, str, int]:
    """'F <session>/<name> <size>' -> (session, name, size), checked."""
    return parse_record(line, ops)[1:]


def parse_record(line: bytes, ops: str = "FA") -> tuple[str, str, str, int]:
    """'F|A <session>/<name> <size>' -> (op, session, name, size), checked."""
    try:
        text = line.decode("ascii").rstrip("\n")
    except UnicodeDecodeError:
        raise ProtocolError("ligne illisible") from None
    parts = text.split(" ")
    if len(parts) != 3 or parts[0] not in ops or "/" not in parts[1] or not parts[2].isdigit():
        raise ProtocolError(f"ligne inattendue : {text[:80]!r}")
    session, _, name = parts[1].partition("/")
    if not SESSION_RE.fullmatch(session) or not NAME_RE.fullmatch(name):
        raise ProtocolError(f"nom refusé : {parts[1][:80]!r}")
    size = int(parts[2])
    if size > MAX_FILE:
        raise ProtocolError(f"fichier trop gros : {parts[1]} ({size} octets)")
    return parts[0], session, name, size


def _read_exactly(rfile, size: int, out, what: str) -> None:
    left = size
    while left:
        chunk = rfile.read(min(left, 1 << 16))
        if not chunk:
            raise ProtocolError(f"connexion coupée pendant {what}")
        out.write(chunk)
        left -= len(chunk)


def apply_record(rfile, dest: Path, op: str, session: str, name: str, size: int) -> None:
    """Writes one record: a whole file (F, through a temporary file) or bytes added (A)."""
    folder = dest / session
    folder.mkdir(parents=True, exist_ok=True)
    target = folder / name
    if op == "F":
        part = folder / (name + ".part")
        with open(part, "wb") as f:
            _read_exactly(rfile, size, f, f"{session}/{name}")
        os.replace(part, target)
    else:
        if target.exists() and target.stat().st_size + size > MAX_GROWN:
            raise ProtocolError(f"fichier trop gros : {session}/{name}")
        with open(target, "ab") as f:
            _read_exactly(rfile, size, f, f"{session}/{name}")


def receive_live(rfile, dest: Path, on_record: Callable[[str, str, str], None]) -> None:
    """The live copy, after its greeting: records until the console goes away."""
    while True:
        line = rfile.readline(256)
        if not line:
            return
        op, session, name, size = parse_record(line)
        apply_record(rfile, dest, op, session, name, size)
        on_record(op, session, name)


def receive_stream(rfile, dest: Path, hello: bytes | None = None) -> dict[str, list[str]]:
    """Reads one transfer from `rfile` into `dest`; returns {session: [files]}."""
    if (hello if hello is not None else rfile.readline(64)) != HELLO:
        raise ProtocolError("ce n'est pas la console (début inattendu)")
    received: dict[str, list[str]] = {}
    total = 0
    for _ in range(MAX_FILES + 1):
        line = rfile.readline(256)
        if line == b"FIN\n":
            return received
        if not line:
            raise ProtocolError("connexion coupée avant la fin")
        session, name, size = parse_file_line(line)
        total += size
        if total > MAX_TOTAL:
            raise ProtocolError("envoi trop gros")
        apply_record(rfile, dest, "F", session, name, size)
        received.setdefault(session, []).append(name)
    raise ProtocolError("trop de fichiers")


class ReportReceiver:
    """Announces the PC and receives sessions while it runs. `events` gets, from background
    threads: ("received", client, {session: [files]}) for sessions sent at the end;
    ("live", client, session) when a console starts its live copy, ("live-file", client,
    "session/name") for each file it writes whole (report every 10 s, captures), ("live-end",
    client, session) when it goes away; ("pilot", client, text) for the commands sent to it
    (pilot.py); ("error", client, message)."""

    def __init__(self, dest: Path = RECEIVED_DIR, port: int = DEFAULT_PORT,
                 events: Callable[..., None] | None = None, addresses: list[str] | None = None,
                 announce: bool = True, pilot=True):
        """`pilot`: True for the commands of build/pilotage/, False for none, or a Pilot."""
        self.dest = Path(dest)
        self.events = events or (lambda *a: None)
        from .pilot import Pilot, nonce_of
        self.pilot = pilot if isinstance(pilot, Pilot) else Pilot(self.events) if pilot else None
        receiver = self

        class Handler(socketserver.StreamRequestHandler):
            timeout = 60

            def handle(self):
                client = self.client_address[0]
                ip = ipaddress.ip_address(client)
                if not (ip.is_private or ip.is_loopback):
                    return
                hello = self.rfile.readline(64)
                nonce = nonce_of(hello)
                if hello == HELLO_LIVE or nonce:
                    self.connection.settimeout(600)     # a game paused in the HOME menu sends nothing
                    if nonce and receiver.pilot:
                        receiver.pilot.link(self.connection, nonce, client)
                    sessions: list[str] = []

                    def on_record(op, session, name):
                        if not sessions or sessions[-1] != session:
                            sessions.append(session)
                            receiver.events("live", client, session)
                        if op == "F" and name.startswith("capture_") and name.endswith(".png"):
                            receiver.events("live-file", client, f"{session}/{name}")
                    try:
                        receive_live(self.rfile, receiver.dest, on_record)
                    except (ProtocolError, OSError) as e:
                        receiver.events("error", client, str(e))
                    if receiver.pilot:
                        receiver.pilot.unlink(self.connection)
                    if sessions:
                        receiver.events("live-end", client, sessions[-1])
                    return
                try:
                    received = receive_stream(self.rfile, receiver.dest, hello)
                    self.wfile.write(b"OK\n")
                    receiver.events("received", client, received)
                except (ProtocolError, OSError) as e:
                    receiver.events("error", client, str(e))

        self.server = None
        for p in (port, 0):
            try:
                self.server = socketserver.ThreadingTCPServer(("0.0.0.0", p), Handler)
                break
            except OSError:
                continue
        if self.server is None:
            raise OSError("impossible d'ouvrir un port réseau pour recevoir les rapports")
        self.server.daemon_threads = True
        self.port = self.server.server_address[1]
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

        self._stop = threading.Event()
        self.targets: list[str] = []
        self.addresses: list[str] = []
        if announce:
            if addresses is None:
                from .netinstall import local_addresses
                addresses = local_addresses()
            self.addresses = list(addresses)
            self.targets = broadcast_targets(addresses)
            threading.Thread(target=self._announce, daemon=True).start()

    def add_target(self, ip: str) -> None:
        """Also announces the PC straight to this address (the console's), if it is private."""
        try:
            a = ipaddress.ip_address(ip)
        except ValueError:
            return
        if a.version == 4 and a.is_private and not a.is_loopback and ip not in self.targets:
            self.targets = self.targets + [ip]

    def _announce(self) -> None:
        msg = announce_message(self.port)
        socks = announce_sockets(self.addresses)
        checked = time.monotonic()
        try:
            while not self._stop.is_set():
                announce(socks, self.targets, msg)
                self._stop.wait(1.0)
                if time.monotonic() - checked >= ADDRESS_CHECK:
                    checked = time.monotonic()
                    socks = self._follow_addresses(socks)
        finally:
            for s in socks:
                s.close()

    def _follow_addresses(self, socks: list[socket.socket]) -> list[socket.socket]:
        """The PC's addresses change while the mode stays open (cable plugged in, Wi-Fi back):
        announcing from an address that is gone, or not from a new one, left the console trying
        a cable that reached nothing."""
        from .netinstall import local_addresses
        addresses = local_addresses()
        if sorted(addresses) == sorted(self.addresses):
            return socks
        consoles = [t for t in self.targets if t not in broadcast_targets(self.addresses)]
        for s in socks:
            s.close()
        self.addresses = list(addresses)
        self.targets = broadcast_targets(addresses) + [t for t in consoles if t not in broadcast_targets(addresses)]
        return announce_sockets(addresses)

    def close(self) -> None:
        self._stop.set()
        if self.pilot:
            self.pilot.close()
        self.server.shutdown()
        self.server.server_close()


def describe(received: dict[str, list[str]], dest: Path = RECEIVED_DIR) -> str:
    parts = [f"{s} ({len(files)} fichiers)" for s, files in sorted(received.items())]
    return f"Rapports reçus de la console : {', '.join(parts) or 'aucun'} -> {dest}"
