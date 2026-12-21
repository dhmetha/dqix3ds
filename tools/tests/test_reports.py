"""Receiving the console's reports over the network (tools/dqix3ds/reports.py), with a fake
console speaking the protocol of runtime/src/net_3ds.c."""

import socket
import sys
import tempfile
import time
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from dqix3ds import reports  # noqa: E402

SESSION = "2026-12-20_14h03m22"


def record(op: str, name: str, data: bytes, session: str = SESSION) -> bytes:
    return f"{op} {session}/{name} {len(data)}\n".encode() + data


class ReportsTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dest = Path(self.tmp.name) / "rapports"
        self.events = []
        self.rx = reports.ReportReceiver(self.dest, port=0, events=lambda *e: self.events.append(e),
                                         announce=False, pilot=False)

    def tearDown(self):
        self.rx.close()
        self.tmp.cleanup()

    def send(self, data: bytes, answer: bool = False) -> bytes:
        with socket.create_connection(("127.0.0.1", self.rx.port)) as s:
            s.sendall(data)
            if answer:
                s.settimeout(5)
                return s.recv(8)
            s.shutdown(socket.SHUT_WR)
            s.settimeout(5)
            s.recv(8)          # the PC closes once it has read everything
        return b""

    def test_live_copy(self):
        lines = b"".join(record("A", "vitesse.csv", f"{i},3\n".encode()) for i in range(40))
        self.send(b"DQIX3DS-DIRECT 1\n" + record("A", "journal.log", b"b\n") + record("F", "journal.log", b"a\nb\n")
                  + record("F", "vitesse.csv", b"image\n") + lines + record("A", "journal.log", b"c\n")
                  + record("F", "rapport.txt", b"v1\n") + record("F", "rapport.txt", b"v2\n"))
        d = self.dest / SESSION
        self.assertEqual((d / "journal.log").read_bytes(), b"a\nb\nc\n")
        self.assertEqual((d / "vitesse.csv").read_text().count("\n"), 41)
        self.assertEqual((d / "rapport.txt").read_bytes(), b"v2\n")
        self.assertEqual(list(d.glob("*.part")), [])
        self.assertEqual([e[0] for e in self.events], ["live", "live-end"])

    def test_end_of_game(self):
        old = "2026-12-19_20h00m00"
        answer = self.send(b"DQIX3DS-RAPPORTS 1\n" + record("F", "rapport.txt", b"x\n", old)
                           + record("F", "sauvegarde_debut.sav", bytes(1000), old) + b"FIN\n", answer=True)
        self.assertEqual(answer, b"OK\n")
        self.assertEqual((self.dest / old / "sauvegarde_debut.sav").stat().st_size, 1000)
        self.assertEqual(self.events[-1][0], "received")

    def test_refused(self):
        for bad in [b"F ../../evil/x 3\nabc", b"F %s/../x 3\nabc" % SESSION.encode(),
                    b"F %s/.hidden 3\nabc" % SESSION.encode(), b"F %s/a\\b 3\nabc" % SESSION.encode(),
                    b"F nope/x 3\nabc", b"F %s/x 999999999999\n" % SESSION.encode()]:
            self.send(b"DQIX3DS-DIRECT 1\n" + bad)
        self.send(b"GET / HTTP/1.1\r\n\r\n")
        time.sleep(0.2)
        written = [p for p in Path(self.tmp.name).rglob("*") if p.is_file()]
        self.assertEqual(written, [])
        self.assertTrue(all(e[0] == "error" for e in self.events))

    def test_console_address(self):
        self.rx.add_target("192.168.1.42")
        self.rx.add_target("8.8.8.8")          # not on the local network
        self.rx.add_target("192.168.1.42")
        self.assertEqual(self.rx.targets, ["192.168.1.42"])

    def test_follow_addresses(self):
        from unittest import mock
        self.rx.addresses = ["192.168.1.20"]
        self.rx.targets = reports.broadcast_targets(self.rx.addresses) + ["192.168.1.42"]
        with mock.patch("dqix3ds.netinstall.local_addresses", return_value=["192.168.1.30", "10.0.3.7"]):
            socks = self.rx._follow_addresses([])
        try:
            self.assertEqual(self.rx.addresses, ["192.168.1.30", "10.0.3.7"])
            self.assertEqual(self.rx.targets, ["255.255.255.255", "192.168.1.255", "10.0.3.255", "192.168.1.42"])
        finally:
            for s in socks:
                s.close()
        with mock.patch("dqix3ds.netinstall.local_addresses", return_value=["10.0.3.7", "192.168.1.30"]):
            self.assertEqual(self.rx._follow_addresses([]), [])   # same addresses: nothing changes

    def test_broadcast_targets(self):
        self.assertEqual(reports.broadcast_targets(["192.168.1.20", "8.8.8.8", "10.0.3.7", "127.0.0.1"]),
                         ["255.255.255.255", "192.168.1.255", "10.0.3.255"])


if __name__ == "__main__":
    unittest.main()
