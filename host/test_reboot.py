"""Exercise the CLI on a loopback socket. Never contact a board."""
import json
from pathlib import Path
import socket
import subprocess
import sys
import unittest

CLI = Path(__file__).with_name("aragatz")


class RebootTest(unittest.TestCase):
    def exchange(self, case):
        with socket.socket() as listener:
            listener.bind(("127.0.0.1", 0))
            listener.listen()
            listener.settimeout(4)
            args = [sys.executable, str(CLI), "--json", "--board", "127.0.0.1", "--port",
                    str(listener.getsockname()[1]), "--timeout", "2", "reboot"]
            with subprocess.Popen(args, text=True, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE) as client:
                with listener.accept()[0] as peer, peer.makefile("rb") as stream:
                    peer.settimeout(3)
                    prepare = stream.readline(512)
                    self.assertRegex(prepare, rb"^reboot prepare [0-9a-f]{16}\n$")
                    ticket = prepare.split()[2] + b"89abcdef"
                    if case == "peer":
                        peer.sendall(b"ERR REBOOT_PEER\n")
                        self.assertEqual(stream.read(1), b"")
                    elif case == "challenge":
                        peer.sendall(b"OK challenge=" + ticket[:-1] + b"g\n")
                        self.assertEqual(stream.read(1), b"")
                    else:
                        peer.sendall(b"OK challenge=" + ticket + b"\n")
                        self.assertEqual(stream.readline(512), b"reboot confirm " + ticket + b"\n")
                        if case == "busy":
                            peer.sendall(b"ERR BUSY\n")
                        elif case != "lost":
                            if case == "ticket":
                                ticket = ticket[:-1] + b"0"
                            peer.sendall(b"OK accepted=1 reboot=1 ticket=" + ticket + b"\n")
                out, err = client.communicate(timeout=4)
                listener.setblocking(False)
                with self.assertRaises(BlockingIOError):
                    listener.accept()
                return client.returncode, out, err

    def test_confirm(self):
        code, out, err = self.exchange("ok")
        self.assertEqual(code, 0, err)
        self.assertEqual(json.loads(out), {"accepted": "1", "reboot": "1"})

    def test_refused_or_uncertain(self):
        for case, msg in (("peer", "ERR REBOOT_PEER"), ("challenge", "Invalid reboot challenge"),
                          ("busy", "ERR BUSY"), ("lost", "Reboot unconfirmed"),
                          ("ticket", "Reboot unconfirmed")):
            with self.subTest(case=case):
                code, out, err = self.exchange(case)
                self.assertNotEqual(code, 0)
                self.assertFalse(out)
                self.assertIn(msg, err)
