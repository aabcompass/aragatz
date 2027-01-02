"""loz operators' commands with a simulated Control 3.16-wdt peer."""
from contextlib import redirect_stderr, redirect_stdout
from io import StringIO
import runpy
import signal
import sys
import unittest
from unittest.mock import patch

import check_hvps as hv
import loz_hvps as loz
from test_check_hvps import initial, pins


DAC = "hvps all configure dac 0,0,0,0,0,0,3800,3800,3800"
ON = "hvps 7,8,9 on"
OFF = "hvps all off"
INIT = "hvps 7,8,9 init"
IRQ = "diag hvps irq"
GPIO = "diag hvps gpio"
SNAP = "diag hvps snapshot"
GROUP = (7, 8, 9)


def ack(job):
    return dict(accepted="1", id=str(job))


def job(number, result):
    return dict(id=str(number), result=result, error="none")


class LozTest(unittest.TestCase):
    def setUp(self):
        self.board = initial()
        self.board["info"].update(firmware="control-3.16-wdt", sd_status="ok", uenv_octet="103",
                                  address_source="uEnv.txt", hvps_init_frames="39",
                                  hvps_init_error="none")
        self.board["devices"].update(hvps_ops="status,config,configure,on,off,init",
                                     hvps_fields="dac,cathode")
        self.board[hv.CONFIG] = job(0, "idle")
        self.dac = dict(job(1, "sent"), dac_known="1", frames="3",
                        **{f"ec{i}_dac": "0" if i <= 6 else "3800" for i in range(1, 10)})
        self.on = dict(self.dac, id="2", result="on", frames="0", cathode_known="1",
                       **{f"ec{i}_cathode": "3" for i in range(1, 10)})
        self.diag = dict(self.board["diag hvps"], cathode_word="0x3ffff", gtu_width="3",
                         divider="9", hvps_irq_chain="pass")
        self.snapshot = dict(frames="27", restored="1")
        for c in range(1, 4):
            for reg in "iodir ipol gpinten defval intcon iocon gppu intf olat".split():
                self.snapshot[f"exp{c}_{reg}"] = {"iodir":"0x2a", "iocon":"0x3c"}.get(reg, "0x00")
        self.dac_steps = [(DAC, ack(1)), (hv.STATUS, pins(1)), (hv.CONFIG, self.dac)]
        self.off_steps = [(OFF, ack(3)), (hv.CONFIG, job(3, "off")), (hv.STATUS, pins(3))]

    def invoke(self, script, steps=(), *, run=False, code=0, abort=False):
        commands, replies, handlers = [], list(steps), {}

        def exchange(board, port, command):
            commands.append(command)
            if script != "off" and len(commands) <= len(self.board):
                self.assertEqual(command, list(self.board)[len(commands)-1])
                return self.board[command]
            expected, reply = replies.pop(0)
            self.assertEqual(command, expected)
            if isinstance(reply, BaseException):
                raise reply
            if abort and command == ON:
                handlers[signal.SIGHUP](signal.SIGHUP, None)
            return reply

        name = "hvps_" + script
        with patch.object(sys, "argv", [name] + (["--run"] if run else [])), \
                patch.object(signal, "signal", handlers.__setitem__), \
                patch.object(loz, "data_port") as lock, patch.object(hv, "exchange", exchange), \
                patch.object(loz, "SETTLE_S", 0), patch.object(hv.time, "sleep"), \
                redirect_stdout(StringIO()) as out, redirect_stderr(StringIO()) as err, \
                self.assertRaises(SystemExit) as caught:
            runpy.run_module(name, run_name="__main__")
        log = out.getvalue() + err.getvalue()
        self.assertEqual(caught.exception.code, code, log)
        self.assertFalse(replies, replies)
        if script == "off":
            lock.assert_not_called()
        else:
            lock.assert_called_once()
        self.assertLessEqual(commands.count(ON), 1)
        return log

    def init_steps(self, after):
        self.board["info"]["hvps_irq_chain"] = "untested"
        self.board["devices"]["hvps_ec_mask"] = "0x000"
        self.board[hv.STATUS].update(valid="0", sample_id="0", hvps_ec_mask="0x000",
                                     error="HVPS_EC_REQUIRED")
        return [(INIT, dict(hvps_ec_mask="0x1c0")), ("devices", dict(hvps_ec_mask="0x1c0")),
                (SNAP, self.snapshot), (GPIO, dict(frames="18",restored="1",hvps_ec_mask="0x1c0")),
                (hv.STATUS, pins(1)), (IRQ, dict(irq="pass", irq_id="61", exp="3", ec="7",
                                                intf="0x02", intcap="0x00", restored="1")),
                (SNAP, after)]

    def test_init_and_verify_irq(self):
        steps = self.init_steps(self.snapshot)
        steps += [("info", dict(self.board["info"], hvps_irq_chain="pass")),
                  ("diag hvps", self.board["diag hvps"])]
        self.assertIn("INIT OK", self.invoke("init", steps))

    def test_restore_failure(self):
        self.invoke("init", self.init_steps(dict(self.snapshot, exp3_gpinten="0x02")), code=1)

    def test_no_writes_without_run(self):
        self.assertIn("READY", self.invoke("on"))
        self.board["info"]["hvps_irq_chain"] = "untested"
        self.invoke("on", run=True, code=1)

    def test_reject_unsafe_start_or_init_before_writes(self):
        for command, key, wrong in (
            ("info", "firmware", "control-3.15-wdt"), ("info", "hvps_irq_chain", "failed"),
            ("info", "boot_wdt", "armed"), ("info", "hvps_init", "failed"),
            ("info", "uenv_octet", "0"), ("diag ps", "pl", "skipped"),
            ("devices", "hvps_ec_mask", "0x1ff"), ("status", "d1_banks", "2/838"),
            ("status", "gen0", "1"), ("diag hvps", "intr_level", "0"),
            (hv.CONFIG, "result", "pending"), (hv.STATUS, "active", "0x040"),
            (hv.STATUS, "unconfirmed", "0x100"), (hv.STATUS, "fault", "HVPS_LINE_LOW")):
            with self.subTest(key=key), patch.dict(self.board[command], {key: wrong}):
                self.invoke("init", code=1)
                self.invoke("on", run=True, code=1)

    def test_on_and_stay_on(self):
        steps = [(DAC, ack(1)), (hv.STATUS, pins(1)), (hv.CONFIG, job(1, "pending")),
                 (hv.STATUS, pins(1)), (hv.CONFIG, self.dac), (ON, ack(2)),
                 (hv.CONFIG, self.on), ("diag hvps", self.diag), (hv.STATUS, pins(2, GROUP))]
        self.assertIn("ON OK", self.invoke("on", steps, run=True))

    def test_bad_dac_or_intervening_off_never_sends_on(self):
        for key, wrong in (("id", "3"), ("ec1_dac", "1"), ("ec8_dac", "2500"),
                           ("frames", "2"), ("result", "off")):
            with self.subTest(key=key), patch.dict(self.dac, {key: wrong}):
                self.invoke("on", self.dac_steps, run=True, code=1)
        self.invoke("on", [(DAC, TimeoutError())], run=True, code=1)
        self.invoke("on", [(DAC, ack(1)), (hv.STATUS, pins(2))], run=True, code=1)

    def test_unconfirmed_start_always_requests_off(self):
        for errors in ([(ON, TimeoutError())], [(ON, ack(4))],
                       [(ON, ack(2)), (hv.CONFIG, job(2, "pending"))],
                       [(ON, ack(2)), (hv.CONFIG, dict(self.on, ec3_cathode="0"))],
                       [(ON, ack(2)), (hv.CONFIG, self.on),
                        ("diag hvps", dict(self.diag, cathode_word="0x00000"))]):
            steps = self.dac_steps + errors + self.off_steps
            self.assertIn("OFF OK", self.invoke("on", steps, run=True, code=2))
        steps = self.dac_steps + [(ON, ack(2))] + self.off_steps
        self.invoke("on", steps, run=True, code=2, abort=True)

    def test_failed_or_stale_status_requests_off(self):
        for reply in (TimeoutError(), pins(1, GROUP), pins(2, GROUP, age_ms="501"),
                      pins(2, GROUP, ec8_protection="hvon_only"), pins(2, GROUP, ec9_code="1"),
                      pins(2, GROUP, ec7_hvok_events="1"), pins(2, GROUP, pending="0x02000")):
            steps = self.dac_steps + [(ON, ack(2)), (hv.CONFIG, self.on),
                                      ("diag hvps", self.diag), (hv.STATUS, reply)]
            self.invoke("on", steps + self.off_steps, run=True, code=2)

    def test_immediate_off_and_unconfirmed_off(self):
        self.assertIn("OFF OK", self.invoke("off", self.off_steps))
        lost = [(OFF, TimeoutError())] * 3
        self.assertIn("OFF UNCONFIRMED", self.invoke("off", lost, code=3))
        self.invoke("off", self.off_steps[:2] + [(hv.STATUS, pins(3, age_ms="501"))], code=3)
        steps = self.dac_steps + [(ON, TimeoutError())] + lost
        self.assertIn("OFF UNCONFIRMED", self.invoke("on", steps, run=True, code=3))


if __name__ == "__main__":
    unittest.main()
