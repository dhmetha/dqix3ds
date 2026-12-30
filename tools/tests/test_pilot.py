"""Remote control of the console (pilot.py): the commands' form, their signature, and the way
they reach a console linked live (a fake console here)."""

import hashlib
import hmac
import socket
import sys
import tempfile
import time
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from dqix3ds import pilot, reports  # noqa: E402


class KeysTest(unittest.TestCase):
    def test_keys_accepted(self):
        self.assertEqual(pilot.check_keys("A:5  _:30 DOWN+B:4 T128,96:3 START+T0,191:1 S0:9 S255+B:2 ZR:3 L+ZL:1"),
                         "A:5 _:30 DOWN+B:4 T128,96:3 START+T0,191:1 S0:9 S255+B:2 ZR:3 L+ZL:1")

    def test_keys_refused(self):
        for bad in ["", "A", "A:0", "A:6001", "Z:3", "a:3", "T256,10:2", "T10,192:2", "A+:3", "A:5;rm",
                    "S256:3", "S:3", "S-1:3", "S1,2:3"]:
            with self.assertRaises(pilot.PilotError, msg=bad):
                pilot.check_keys(bad)

    def test_nonce(self):
        self.assertEqual(pilot.nonce_of(b"DQIX3DS-DIRECT 2 " + b"0123456789abcdef" * 2 + b"\n"), "0123456789abcdef" * 2)
        self.assertIsNone(pilot.nonce_of(b"DQIX3DS-DIRECT 1\n"))
        self.assertIsNone(pilot.nonce_of(b"DQIX3DS-DIRECT 2 xyz\n"))

    def test_record(self):
        key = bytes(range(32))
        rec = pilot.command_record(key, "ab" * 16, 7, "capture")
        head, _, body = rec.partition(b"\n")
        c, counter, size, mac = head.split(b" ")
        self.assertEqual((c, counter, size, body), (b"C", b"7", b"7", b"capture"))
        expect = hmac.new(key, b"ab" * 16 + b"\n7\ncapture", hashlib.sha256).hexdigest().encode()
        self.assertEqual(mac, expect)


class LinkTest(unittest.TestCase):
    """A fake console linked live: what the PC sends it when a command is queued."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        base = Path(self.tmp.name)
        self.key_path = base / "pilotage.key"
        self.key = bytes.fromhex(pilot.ensure_key(self.key_path))
        self.queue_dir = base / "file"
        self.events = []
        self.pilot = pilot.Pilot(lambda *e: self.events.append(e), key_path=self.key_path,
                                 queue_dir=self.queue_dir, state_path=base / "etat.txt")
        self.rx = reports.ReportReceiver(base / "rapports", port=0, events=lambda *e: self.events.append(e),
                                         announce=False, pilot=self.pilot)
        self.nonce = "0f" * 16
        self.console = socket.create_connection(("127.0.0.1", self.rx.port))
        self.console.sendall(b"DQIX3DS-DIRECT 2 %s\n" % self.nonce.encode())
        self.console.settimeout(5)
        for _ in range(50):
            if "reliée" in pilot.read_state(base / "etat.txt"):
                break
            time.sleep(0.05)

    def tearDown(self):
        self.console.close()
        self.rx.close()
        self.tmp.cleanup()

    def read_record(self, f):
        head = f.readline()
        c, counter, size, mac = head.rstrip(b"\n").split(b" ")
        body = f.read(int(size))
        msg = self.nonce.encode() + b"\n" + counter + b"\n" + body
        self.assertEqual(mac.decode(), hmac.new(self.key, msg, hashlib.sha256).hexdigest())
        return int(counter), body.decode()

    def test_commands_in_order(self):
        pilot.queue("touches A:5 _:3", self.queue_dir)
        time.sleep(0.01)
        pilot.queue("capture", self.queue_dir)
        f = self.console.makefile("rb")
        self.assertEqual(self.read_record(f), (1, "touches A:5 _:3"))
        self.assertEqual(self.read_record(f), (2, "capture"))

    def test_install(self):
        cia = Path(self.tmp.name) / "essai.cia"
        data = bytes(range(256)) * 1000
        cia.write_bytes(data)
        pilot.queue(f"installer {cia}", self.queue_dir)
        f = self.console.makefile("rb")
        counter, body = self.read_record(f)
        self.assertEqual(body, f"installer {len(data)} {hashlib.sha256(data).hexdigest()}")
        self.assertEqual(f.read(len(data)), data)


if __name__ == "__main__":
    unittest.main()
