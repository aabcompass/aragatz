"""Verify the actual CLI and ASCII envelope on a loopback connection."""
import json
from pathlib import Path
import socket
import subprocess
import sys
import unittest

CLI = Path(__file__).with_name("aragatz")


class HvpsTest(unittest.TestCase):
    def exchange(self, flags, request, reply):
        with socket.socket() as listener:
            listener.bind(("127.0.0.1", 0))
            listener.listen()
            listener.settimeout(4)
            args = [sys.executable, str(CLI), "--json", "--board", "127.0.0.1", "--port",
                    str(listener.getsockname()[1]), "--timeout", "3", "diag", "hvps", *flags]
            with subprocess.Popen(args, text=True, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE) as client:
                with listener.accept()[0] as peer:
                    peer.settimeout(3)
                    with peer.makefile("rb") as stream:
                        self.assertEqual(stream.readline(512), request)
                        peer.sendall(reply)
                out, err = client.communicate(timeout=4)
                return client.returncode, out, err

    def test_default_reads_only(self):
        code, out, err = self.exchange([], b"diag hvps\n", b"OK ready=1 hvon=unknown\n")
        self.assertEqual(code, 0, err)
        self.assertEqual(json.loads(out), {"ready":"1", "hvon":"unknown"})

    def test_axi_and_restore_failure(self):
        code, out, err = self.exchange(["--axi"], b"diag hvps axi\n", b"OK axi=pass restored=1\n")
        self.assertEqual(code, 0, err)
        self.assertEqual(json.loads(out)["restored"], "1")
        code, out, err = self.exchange(["--axi"], b"diag hvps axi\n", b"ERR HVPS_RESTORE\n")
        self.assertNotEqual(code, 0)
        self.assertIn("HVPS_RESTORE", err)

    def test_spi(self):
        code, out, err = self.exchange(["--spi"], b"diag hvps spi\n",
                                       b"OK spi=pass exp_ready=1-0-1 dac_ready=1-0-1 restored=1\n")
        self.assertEqual(code, 0, err)
        self.assertEqual(json.loads(out)["spi"], "pass")
        code, out, err = self.exchange(["--spi"], b"diag hvps spi\n", b"ERR HVPS_EXP_UNCONFIRMED\n")
        self.assertNotEqual(code, 0)
        self.assertIn("HVPS_EXP_UNCONFIRMED", err)

    def test_explicit_mode_only(self):
        for invalid in (["--axi","--spi"], ["--sp"]):
            result = subprocess.run([sys.executable, str(CLI), "--board", "127.0.0.1",
                                     "diag", "hvps", *invalid], capture_output=True, timeout=4)
            self.assertEqual(result.returncode, 2)
