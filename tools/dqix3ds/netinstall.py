"""Installing the application on the console over the local network, with FBI's Remote Install.

The PC serves the .cia over HTTP on the local network, and only that file. FBI then fetches it,
either from a QR code holding its address (Remote Install > Scan QR Code) or from an address
this module sends it (Remote Install > Receive URLs over the network). The file goes from the
user's PC to the user's console and nowhere else: like copying it to the SD card.

In the same mode, the PC also receives the console's diagnostic sessions (reports.py).
"""

from __future__ import annotations

import ipaddress
import os
import socket
import struct
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Callable

from . import versions

DEFAULT_PORT = 8642
FBI_PORT = 5000                  # FBI's "Receive URLs over the network"
SD_BUILD = Path(__file__).resolve().parents[2] / "build" / "sd"


def local_addresses() -> list[str]:
    """IPv4 addresses of this PC on its local networks, the most likely first."""
    found: list[str] = []
    try:
        # Asks the system which interface it would use; a UDP socket sends nothing when connecting.
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.connect(("10.255.255.255", 1))
            found.append(s.getsockname()[0])
    except OSError:
        pass
    try:
        for info in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
            found.append(info[4][0])
    except OSError:
        pass
    result = []
    for a in found:
        try:
            ip = ipaddress.ip_address(a)
        except ValueError:
            continue
        if ip.is_loopback or ip.is_link_local or a in result:
            continue
        result.append(a)
    result.sort(key=lambda a: not ipaddress.ip_address(a).is_private)
    return result or ["127.0.0.1"]


class _HttpServer(ThreadingHTTPServer):
    # On Windows, this setting would let two programs listen on the same port, each getting some of the downloads.
    allow_reuse_address = os.name != "nt"


class CiaServer:
    """Serves one file, under its own name (/dqix3ds.cia), while it runs; cia_path may change
    between downloads (another version of the game). `events` receives what happens, for the
    interface: ("start", client, size), ("progress", client, sent, size), ("done", client, size),
    ("error", client, message)."""

    def __init__(self, cia_path: Path, port: int = DEFAULT_PORT,
                 events: Callable[..., None] | None = None):
        self.cia_path = Path(cia_path)
        self.events = events or (lambda *a: None)
        self.paused = False            # while a build rewrites the file
        server = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, fmt, *args):   # quiet: events say what matters
                pass

            def _head(self) -> int | None:
                name = server.cia_path.name
                if self.path.split("?")[0] != "/" + name:
                    self.send_error(404)
                    return None
                if server.paused or not server.cia_path.is_file():
                    self.send_error(503, "application en cours de fabrication")
                    return None
                size = server.cia_path.stat().st_size
                self.send_response(200)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Length", str(size))
                self.send_header("Content-Disposition", f'attachment; filename="{name}"')
                self.end_headers()
                return size

            def do_HEAD(self):
                self._head()

            def do_GET(self):
                size = self._head()
                if size is None:
                    return
                client = self.client_address[0]
                server.events("start", client, size)
                sent, last = 0, 0.0
                try:
                    with open(server.cia_path, "rb") as f:
                        while chunk := f.read(256 * 1024):
                            self.wfile.write(chunk)
                            sent += len(chunk)
                            now = time.monotonic()
                            if now - last > 0.25:
                                server.events("progress", client, sent, size)
                                last = now
                    server.events("done", client, size)
                except OSError as e:
                    server.events("error", client, str(e))

        self.httpd = None
        for p in (port, 0):            # the usual port, or any free one
            try:
                self.httpd = _HttpServer(("0.0.0.0", p), Handler)
                break
            except OSError:
                continue
        if self.httpd is None:
            raise OSError("impossible d'ouvrir un port réseau")
        self.httpd.daemon_threads = True
        self.port = self.httpd.server_address[1]
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()

    def url(self, address: str) -> str:
        return f"http://{address}:{self.port}/{self.cia_path.name}"

    def close(self) -> None:
        self.httpd.shutdown()
        self.httpd.server_close()


def send_to_fbi(console_ip: str, url: str, timeout: float = 10.0) -> None:
    """Hands `url` to FBI waiting in "Receive URLs over the network" (the protocol of FBI's own
    servefiles.py): a big-endian length, the URLs one per line, then FBI answers one byte
    once it has them."""
    payload = url.encode("ascii")
    with socket.create_connection((console_ip, FBI_PORT), timeout=timeout) as s:
        s.sendall(struct.pack("!L", len(payload)) + payload)
        s.settimeout(None)            # FBI answers when the user has confirmed the install
        s.recv(1)


def cia_for(version: versions.Version) -> Path:
    """Where build puts the .cia of this version (build/sd, laid out like the SD card)."""
    return SD_BUILD / version.sd_cia


def default_cia() -> Path:
    """The .cia built last, whatever its version (the European one's place if none is built)."""
    built = [p for p in (cia_for(v) for v in versions.all_versions().values()) if p.is_file()]
    if not built:
        return cia_for(versions.all_versions()[versions.DEFAULT_CODE])
    return max(built, key=lambda p: p.stat().st_mtime)


def version_of_cia(cia: Path) -> versions.Version | None:
    return next((v for v in versions.all_versions().values() if v.sd_cia.name == cia.name), None)


def cmd_serve(args) -> int:
    """python dqix3ds.py serve [--send IP]: serves the last application built, shows the QR code,
    and receives the console's reports."""
    from .qr import qr_matrix, terminal_lines
    from .reports import RECEIVED_DIR, ReportReceiver, describe

    if args.jeu:
        wanted = [v for v in versions.all_versions().values() if args.jeu.lower() in (v.code.lower(), v.region)]
        if not wanted:
            print(f"Version inconnue : {args.jeu} (YDQP ou eur, YDQE ou usa, YDQJ ou jpn)")
            return 2
        cia = cia_for(wanted[0])
    else:
        cia = default_cia()
    if not cia.is_file():
        print(f"Pas d'application à installer ({cia}) : seulement la réception des rapports. "
              "Pour installer, lance d'abord `python dqix3ds.py build <rom.nds>`.")
    else:
        v = version_of_cia(cia)
        print(f"Application servie : {cia.name}" + (f" ({v.label})" if v else ""))

    receivers = []

    def events(kind, client, *rest):
        for r in receivers:   # the console's address: the PC announces itself to it straight
            r.add_target(client)
        if kind == "start":
            print(f"La console {client} télécharge l'application ({rest[0] / 2**20:.0f} Mio)…", flush=True)
        elif kind == "done":
            print(f"Envoyée à {client}. FBI l'installe.", flush=True)
        elif kind == "error":
            print(f"Envoi interrompu ({client}) : {rest[0]}", flush=True)

    def report_events(kind, client, info):
        if kind == "received":
            print(describe(info), flush=True)
        elif kind == "live":
            print(f"Console {client} en direct : session {info}, copiée dans {RECEIVED_DIR / info}", flush=True)
        elif kind == "live-file":
            print(f"Capture reçue : {info}", flush=True)
        elif kind == "live-end":
            print(f"Console {client} déconnectée (session {info})", flush=True)
        elif kind == "pilot":
            print(f"Pilotage de {client} : {info}", flush=True)
        else:
            print(f"Réception des rapports de {client} interrompue : {info}", flush=True)

    server = CiaServer(cia, args.port, events)
    addresses = local_addresses()
    receiver = ReportReceiver(RECEIVED_DIR, events=report_events, addresses=addresses)
    receivers.append(receiver)
    if args.send:
        receiver.add_target(args.send)
    url = server.url(args.address or addresses[0])
    if os.name == "nt":
        os.system("")                 # turns on ANSI colours in the Windows console
    print("\n".join(terminal_lines(qr_matrix(url))))
    print(f"\n{url}\n")
    if len(addresses) > 1 and not args.address:
        print("Autres adresses de ce PC : " + ", ".join(addresses[1:]) + " (--address pour en choisir une)")
    print("Sur la console, dans FBI : Remote Install > Scan QR Code, puis vise ce code.")
    if args.send:
        print(f"Envoi de l'adresse à FBI sur {args.send} (Remote Install > Receive URLs over the network)…")
        try:
            send_to_fbi(args.send, url)
        except OSError as e:
            print(f"La console ne répond pas ({e}) : FBI attend-il dans « Receive URLs over the network » ?")
    print("Rapports de la console : copiés en direct pendant la partie dès que la console entend ce PC, "
          f"dans {RECEIVED_DIR}. Les sessions plus anciennes : « A : envoyer les rapports au PC » en fin de partie.")
    print("Ctrl+C pour arrêter.")
    try:
        while True:
            time.sleep(1)
    except KeyboardInterrupt:
        pass
    receiver.close()
    server.close()
    return 0
