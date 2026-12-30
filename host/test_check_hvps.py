"""Exercise single and grouped EC checks without connecting to a board."""
from contextlib import redirect_stderr, redirect_stdout
from io import StringIO
import os
import runpy
import signal
import socket
import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import patch

import check_hvps as hv


def pins(sample, live=(), **changes):
    masks = {7: 0x040, 8: 0x080, 9: 0x100}
    active = sum(masks[n] for n in live)
    values = dict(source="gpio_cache", valid="1", sample_id=str(sample), age_ms="12",
                  error="none", hvps_ec_mask="0x1c0", active=f"0x{active:03x}",
                  pending="0x00000", tripped="0x000", unconfirmed="0x000", fault="none")
    for n in (7, 8, 9):
        high = n in live
        values[f"ec{n}_hvon_events"] = values[f"ec{n}_hvok_events"] = "0"
        values[f"ec{n}"] = "on_ok" if high else "off"
        values[f"ec{n}_code"] = "3" if high else "0"
        values[f"ec{n}_hvon_pin"] = "in1" if high else "out0"
        values[f"ec{n}_hvok_pin"] = "in1" if high else "in0"
        values[f"ec{n}_protection"] = "hvon_hvok" if high else "none"
    values.update(changes)
    return values


def initial():
    return {
        "info": dict(board="1", protocol="2", firmware="control-3.15-wdt", channels="1",
                     boot_wdt="confirmed", hvps_init="ok", hvps_irq="61",
                     hvps_irq_test="pass", hvps_irq_chain="pass"),
        "diag ps": dict(ps="ok", pl="ready"),
        "devices": dict(hvps_ec_mask="0x1c0", hvps_ops="status,config,configure,on,off"),
        "status": dict(gen0="0", d1="512", d1_error="0", d1_banks="0/838"),
        "diag hvps": dict(ready="1", intr_level="1", adcv="0", transmit="0"),
        hv.STATUS: pins(1),
        hv.CONFIG: dict(id="2", result="sent", error="none", dac_known="1",
                         **{f"ec{i}_dac": "2500" if i >= 7 else "0" for i in range(1, 10)}),
    }


ON = "hvps 7 on"
OFF = "hvps all off"
ACK = dict(accepted="1", id="3")
OFF_ACK = dict(accepted="1", id="4")
DONE = dict(id="4", result="off", error="none")


class HvpsTest(unittest.TestCase):
    def invoke(self, *answers, selected=(7,), interrupt=False):
        trial = hv.Trial("127.0.0.1", 5002)
        commands = []
        answers = iter(answers)

        def fake(board, port, cmd):
            commands.append(cmd)
            reply = next(answers)
            if isinstance(reply, BaseException):
                raise reply
            return reply

        def abort(_):
            trial.interrupt(signal.SIGINT, None)

        with patch.object(hv, "exchange", fake), patch.object(hv, "SETTLE_S", 3 if interrupt else 0), \
                patch.object(hv.time, "sleep", abort if interrupt else lambda _: None), \
                redirect_stdout(StringIO()) as out, redirect_stderr(StringIO()) as err:
            code = trial.run(1, selected)
        self.assertEqual(sum(cmd.endswith(" on") for cmd in commands), 1)
        self.assertIn(OFF, commands)
        return code, commands, out.getvalue() + err.getvalue()

    def test_require_one_valid_selection_before_connecting(self):
        for args in ([], ["--ec", "7", "--ec", "9"], ["--ec", "9,9"],
                     ["--ec", "8,"], ["--ec", "7,6"], ["--ec", "07"],
                     ["--ec", "all,9"], ["--ec", ""]):
            with self.subTest(args=args), patch.object(sys, "argv", ["check_hvps.py", "--run", *args]), \
                    redirect_stderr(StringIO()), patch.object(hv, "exchange") as exchange, \
                    self.assertRaises(SystemExit) as caught:
                hv.main()
            self.assertEqual(caught.exception.code, 2)
            exchange.assert_not_called()

    def test_one_request_for_each_selection(self):
        for value, target in (("7", (7,)), ("8", (8,)), ("9", (9,)), ("9,7", (7, 9)),
                              ("7,8,9", (7, 8, 9)), ("all", (7, 8, 9))):
            with self.subTest(value=value):
                selected = hv.parse_ec(value)
                self.assertEqual(selected, target)
                code, commands, log = self.invoke(ACK, pins(2, target), OFF_ACK, DONE,
                                                   pins(3), selected=selected)
                on = "hvps " + ",".join(map(str, target)) + " on"
                self.assertEqual(commands, [on, hv.STATUS, OFF, hv.CONFIG, hv.STATUS])
                self.assertEqual(code, 0, log)
                self.assertIn("PASS " + ", ".join(f"EC{n}" for n in target), log)

    def test_group_requires_every_channel_and_both_protection_lines(self):
        group = (7, 8, 9)
        for status in (pins(2, (7, 8)), pins(2, group, ec8_protection="hvon_only"),
                       pins(2, group, ec9_code="1"), pins(2, group, ec9_hvok_pin="in0"),
                       pins(2, group, ec7_hvon_events="1"), pins(2, group, ec8_hvok_events="1")):
            code, commands, log = self.invoke(ACK, status, OFF_ACK, DONE, pins(3), selected=group)
            self.assertEqual(code, 2, log)
            self.assertEqual(commands[:3], ["hvps 7,8,9 on", hv.STATUS, OFF])
            self.assertIn("OFF verified", log)

    def test_unselected_ec_must_stay_off(self):
        for bad in (pins(2, (8, 9)), pins(2, (8,), ec7_hvon_pin="in1")):
            code, cmds, log = self.invoke(ACK, bad, OFF_ACK, DONE, pins(3), selected=(8,))
            self.assertEqual(code, 2, log)
            self.assertEqual(cmds[:3], ["hvps 8 on", hv.STATUS, OFF])

    def test_runtime_wiring(self):
        replies = initial()
        replies["info"]["firmware"] = "control-3.16-wdt"
        replies["devices"]["hvps_ops"] += ",init"
        self.assertEqual(hv.preflight(replies.__getitem__), 1)
        for mask in ("0x000", "0x1ff", "0x040"):
            replies["devices"]["hvps_ec_mask"] = mask
            with self.assertRaises(ValueError):
                hv.preflight(replies.__getitem__)

    def test_preflight(self):
        self.assertEqual(hv.preflight(initial().__getitem__), 1)
        for cmd, field, wrong in (
            ("info", "hvps_irq_chain", "untested"), ("info", "boot_wdt", "armed"),
            ("info", "firmware", "control-3.15-lab"), ("info", "hvps_init", "failed"),
            ("devices", "hvps_ec_mask", "0x1ff"), ("diag ps", "pl", "skipped"),
            ("status", "d1_banks", "1/838"), ("status", "gen0", "1"),
            ("diag hvps", "intr_level", "0"), ("diag hvps", "adcv", "1"),
            (hv.CONFIG, "ec7_dac", "3800"), (hv.CONFIG, "ec8_dac", "0"),
            (hv.CONFIG, "ec9_dac", "0"), (hv.CONFIG, "ec1_dac", "2500"),
            (hv.CONFIG, "dac_known", "0"), (hv.CONFIG, "result", "pending"),
            (hv.STATUS, "ec9", "on_ok"), (hv.STATUS, "unconfirmed", "0x040"),
        ):
            with self.subTest(field=field), self.assertRaises(ValueError):
                replies = initial()
                replies[cmd][field] = wrong
                hv.preflight(replies.__getitem__)

    def test_original_ec7_launcher_requires_original_dac_codes(self):
        for original in (True, False):
            replies = initial()
            if original:
                replies[hv.CONFIG].update(ec8_dac="0", ec9_dac="0")
            with self.subTest(original=original), patch.object(sys, "argv", ["check_ec7.py"]), \
                    patch.object(hv, "data_port"), patch.object(signal, "signal"), \
                    patch.object(hv, "exchange", lambda board, port, cmd: replies[cmd]), \
                    redirect_stderr(StringIO()), redirect_stdout(StringIO()), \
                    self.assertRaises(SystemExit) as caught:
                runpy.run_module("check_ec7", run_name="__main__")
            self.assertEqual(caught.exception.code, 0 if original else 1)

    def test_normal_and_pending_off(self):
        pending = dict(DONE, result="pending")
        code, commands, log = self.invoke(ACK, pins(2, (7,)), OFF_ACK, pending, DONE, pins(3))
        self.assertEqual(commands, [ON, hv.STATUS, OFF, hv.CONFIG, hv.CONFIG, hv.STATUS])
        self.assertEqual(code, 0)
        self.assertIn("OFF verified", log)

    def test_lost_on_or_interrupted_wait_skips_measurement(self):
        for result, interrupt in ((TimeoutError(), False), (EOFError(), False),
                                  ({"accepted": "1"}, False), (ACK, True)):
            code, commands, _ = self.invoke(result, OFF_ACK, DONE, pins(3), interrupt=interrupt)
            self.assertEqual(code, 2)
            self.assertEqual(commands, [ON, OFF, hv.CONFIG, hv.STATUS])

    def test_bad_status_still_turns_off(self):
        for result in (TimeoutError("status"), ValueError("bad reply"), pins(1, (7,)),
                       pins(2, (7,), age_ms="10000"), pins(2, (7,), ec7_protection="hvon_only"),
                       pins(2, (7,), pending="0x02000"), pins(2, (7,), ec8_code="1")):
            code, commands, log = self.invoke(ACK, result, OFF_ACK, DONE, pins(3))
            self.assertEqual(commands[:3], [ON, hv.STATUS, OFF])
            self.assertEqual(code, 2)
            self.assertIn("OFF verified", log)

    def test_reconnect_only_for_off(self):
        code, commands, _ = self.invoke(ACK, pins(2, (7,)), TimeoutError(), OFF_ACK, DONE, pins(3))
        self.assertEqual(commands.count(OFF), 2)
        self.assertEqual(code, 0)

    def test_never_report_unverified_off(self):
        for replies in ([TimeoutError()] * 3, [OFF_ACK, dict(DONE, id="2")],
                        [OFF_ACK, dict(DONE, result="failed")], [OFF_ACK, DONE, pins(2)],
                        [OFF_ACK, DONE, TimeoutError()], [OFF_ACK, DONE, pins(3, (7,))]):
            code, _, log = self.invoke(ACK, pins(2, (7,)), *replies)
            self.assertEqual(code, 3)
            self.assertIn("OFF UNCONFIRMED", log)
            self.assertNotIn("OFF verified", log)

    def test_script_on_loopback(self):
        # Keep the first status connection after ON open with a partial line.
        # OFF must use a new connection without waiting for this peer to close.
        for run in (False, True):
            with socket.socket() as server:
                server.bind(("127.0.0.1", 0))
                server.listen()
                server.settimeout(6)
                args = [sys.executable, hv.__file__, "--ec", "all", "--board", "127.0.0.1",
                        "--port", str(server.getsockname()[1])]
                if run:
                    args.append("--run")
                # This fake board must not conflict with a concurrent loopback test.
                tmp = tempfile.TemporaryDirectory()
                self.addCleanup(tmp.cleanup)
                with subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                      env=dict(os.environ, TMPDIR=tmp.name), text=True) as proc:
                    def receive(expected, reply):
                        peer = server.accept()[0]
                        peer.settimeout(2)
                        self.addCleanup(peer.close)
                        with peer.makefile("rb") as stream:
                            self.assertEqual(stream.readline(), (expected + "\n").encode())
                        if reply is None:
                            peer.sendall(b"OK valid=")
                            return
                        wire = "OK " + " ".join(f"{k}={v}" for k, v in reply.items())
                        peer.sendall((wire + "\n").encode())
                        peer.close()

                    for command, response in initial().items():
                        receive(command, response)
                    if run:
                        receive("hvps 7,8,9 on", ACK)
                        start = time.monotonic()
                        receive(hv.STATUS, None)
                        self.assertGreaterEqual(time.monotonic() - start, 2.9)
                        receive(OFF, OFF_ACK)
                        self.assertLess(time.monotonic() - start, 5.5)
                        receive(hv.CONFIG, DONE)
                        receive(hv.STATUS, pins(3))
                    stdout, stderr = proc.communicate(timeout=3)
                    self.assertEqual(proc.returncode, 2 if run else 0, stderr)
                    self.assertIn("OFF verified" if run else "Preflight OK", stdout)
                    if run:
                        self.assertRegex(stdout.lower(), r"timeout|timed out|control deadline")


if __name__ == "__main__":
    unittest.main()
