"""Verify the actual CLI and ASCII envelope on a loopback connection."""
import json
from pathlib import Path
import socket
import subprocess
import sys
import unittest

CLI = Path(__file__).with_name("aragatz")


class HvpsTest(unittest.TestCase):
    def exchange(self, flags, request, reply, group=("diag", "hvps"), *, as_json=True):
        with socket.socket() as listener:
            listener.bind(("127.0.0.1", 0))
            listener.listen()
            listener.settimeout(4)
            output = ["--json"] if as_json else []
            args = [sys.executable, str(CLI), *output, "--board", "127.0.0.1", "--port",
                    str(listener.getsockname()[1]), "--timeout", "3", *group, *flags]
            with subprocess.Popen(args, text=True, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE) as client:
                with listener.accept()[0] as peer:
                    peer.settimeout(3)
                    with peer.makefile("rb") as stream:
                        self.assertEqual(stream.readline(512), request)
                        peer.sendall(reply)
                out, err = client.communicate(timeout=4)
                return client.returncode, out, err

    def test_init(self):
        for ec, mask in (("7,8,9", "0x1c0"), ("5", "0x010"), ("all", "0x1ff")):
            code, out, err = self.exchange(["init", "--ec", ec], f"hvps {ec} init\n".encode(),
                f"OK hvps_ec_mask={mask}\n".encode(), ("hvps",))
            self.assertEqual(code, 0, err)
            self.assertEqual(json.loads(out), {"hvps_ec_mask": mask})
        for args in ("init", "init --ec 0", "init --ec 7,7", "init --ec 7 --ec 8",
                     "init --ec all --dac 0", "config", "config -s --ec 10"):
            result = subprocess.run([sys.executable, str(CLI), "--board", "127.0.0.1",
                                     "hvps", *args.split()], capture_output=True, timeout=4)
            self.assertEqual(result.returncode, 2, args)

    def test_config_short(self):
        reply = ("OK result=pending dac_known=1 cathode_known=1 error=none" +
                 "".join(f" ec{i}_dac=4095 ec{i}_cathode=3" for i in range(1, 10)) + "\n")
        code, out, err = self.exchange(["config", "-s"], b"hvps all config\n",
                                      reply.encode(), ("hvps",), as_json=False)
        self.assertEqual(code, 0, err)
        self.assertEqual(out, "DAC=" + ",".join(["4095"] * 9) + " CATH=3,3,3,3,3,3,3,3,3 BUSY\n")
        self.assertLess(len(out), 80)
        for data, expected in (
                ("result=written dac_known=1 cathode_known=1 ec7_dac=2500 ec9_dac=0 "
                 "ec7_cathode=2 ec9_cathode=1", "DAC=0,2500 CATH=1,2"),
                ("result=sent dac_known=1 cathode_known=0 ec7_dac=2 ec9_dac=1", "DAC=1,2 CATH=U,U"),
                ("result=failed dac_known=0 cathode_known=0 error=READBACK", "DAC=U,U CATH=U,U !"),
                ("result=sent dac_known=1 cathode_known=0 ec7_dac=4096 ec9_dac=1", None)):
            code, out, err = self.exchange(["config", "--short", "--ec", "9,7"],
                b"hvps 9,7 config\n", f"OK {data}\n".encode(), ("hvps",), as_json=False)
            if expected is None:
                self.assertNotEqual(code, 0)
                self.assertFalse(out)
            else:
                self.assertEqual(code, 0, err)
                self.assertEqual(out, expected + "\n")
        result = subprocess.run([sys.executable, str(CLI), "--board", "127.0.0.1",
                                "--json", "hvps", "config", "-s"], capture_output=True, timeout=4)
        self.assertEqual(result.returncode, 2)

    def test_irq(self):
        code, out, err = self.exchange(["--irq"], b"diag hvps irq\n",
            b"OK irq=pass irq_id=61 exp=3 ec=7 intf=0x02 intcap=0x00 restored=1\n")
        self.assertEqual(code, 0, err)
        self.assertEqual(json.loads(out)["irq"], "pass")

    def test_power_jobs(self):
        for op, ec in (("on", "9,7"), ("off", "all")):
            code, out, err = self.exchange([op, "--ec", ec], f"hvps {ec} {op}\n".encode(),
                                           b"OK accepted=1 id=13\n", ("hvps",))
            self.assertEqual(code, 0, err)
            self.assertEqual(json.loads(out), {"accepted": "1", "id": "13"})
        for error in ("HVPS_NOT_CONNECTED", "HVPS_IRQ_REQUIRED", "HVPS_ALREADY_ON",
                      "HVPS_OFF_REQUIRED", "HVPS_NEED_ALL_DAC", "HVPS_WDT_REQUIRED"):
            code, out, err = self.exchange(["on", "--ec", "7"], b"hvps 7 on\n",
                                           f"ERR {error}\n".encode(), ("hvps",))
            self.assertNotEqual(code, 0)
            self.assertIn(error, err)
            self.assertFalse(out)

    def test_ps_startup_snapshot(self):
        for state in ("ok pl=ready reason=none", "mismatch pl=skipped reason=HP_WIDTH"):
            reply = f"OK ps={state} stage=pre_main ps_writes=0 fclk0_hz=200000000\n"
            code, out, err = self.exchange([], b"diag ps\n", reply.encode(), ("diag", "ps"))
            self.assertEqual(code, 0, err)
            self.assertEqual(json.loads(out)["reason"], state.split("=")[-1])

    def test_expander_init_report(self):
        for report in ("hvps_init=ok hvps_init_frames=39 hvps_init_error=none",
                       "hvps_init=failed hvps_init_frames=13 hvps_init_error=READBACK "
                       "hvps_init_exp=1 hvps_init_reg=iodir hvps_init_read=0x00 hvps_init_expected=0x2a"):
            for words in (("info",), ("diag", "hvps")):
                with self.subTest(report=report, words=words):
                    code, out, err = self.exchange([], (" ".join(words)+"\n").encode(),
                                                  ("OK "+report+"\n").encode(), words)
                    self.assertEqual(code, 0, err)
                    self.assertEqual(json.loads(out), dict(item.split("=") for item in report.split()))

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
        for invalid in (["--axi","--spi"], ["--spi","--expanders"], ["--axi","--expanders"],
                        ["--snapshot","--axi"], ["--snapshot","--spi"], ["--snapshot","--expanders"],
                        ["--gpio","--axi"], ["--gpio","--spi"], ["--gpio","--expanders"],
                        ["--gpio","--snapshot"], ["--gpio","0x09"], ["--gp"],
                        ["--snapshot","0x09"], ["--sp"], ["--exp"], ["--snap"]):
            result = subprocess.run([sys.executable, str(CLI), "--board", "127.0.0.1",
                                     "diag", "hvps", *invalid], capture_output=True, timeout=4)
            self.assertEqual(result.returncode, 2)

    def test_expanders(self):
        code, out, err = self.exchange(["--expanders"], b"diag hvps expanders\n",
                                       b"OK frames=6 restored=1 exp1_iodir=0xff exp1_iocon=0x00 "
                                       b"exp2_iodir=0x2a exp2_iocon=0x3c exp3_iodir=0x00 "
                                       b"exp3_iocon=0x00 hvon=unknown hvok=unknown\n")
        self.assertEqual(code, 0, err)
        self.assertEqual(json.loads(out), {
            "frames": "6", "restored": "1", "exp1_iodir": "0xff", "exp1_iocon": "0x00",
            "exp2_iodir": "0x2a", "exp2_iocon": "0x3c", "exp3_iodir": "0x00",
            "exp3_iocon": "0x00", "hvon": "unknown", "hvok": "unknown",
        })
        code, out, err = self.exchange(["--expanders"], b"diag hvps expanders\n",
                                       b"ERR HVPS_EXP_TIMEOUT\n")
        self.assertNotEqual(code, 0)
        self.assertFalse(out)
        self.assertIn("HVPS_EXP_TIMEOUT", err)

    def test_snapshot(self):
        expected = {"frames": "27", "restored": "1", "hvon": "unknown", "hvok": "unknown"}
        registers = ("iodir", "iocon", "ipol", "gpinten", "defval", "intcon", "gppu", "intf", "olat")
        for chip in range(1, 4):
            for index, name in enumerate(registers):
                expected[f"exp{chip}_{name}"] = f"0x{chip * 16 + index:02x}"
        reply = "OK " + " ".join(f"{key}={value}" for key, value in expected.items()) + "\n"
        request = b"diag hvps snapshot\n"
        code, out, err = self.exchange(["--snapshot"], request, reply.encode())
        self.assertEqual(code, 0, err)
        self.assertEqual(json.loads(out), expected)
        for error in ("SYNTAX", "BUSY", "HVPS_EXP_TIMEOUT", "HVPS_SPI_RESTORE"):
            code, out, err = self.exchange(["--snapshot"], request, f"ERR {error}\n".encode())
            self.assertNotEqual(code, 0)
            self.assertFalse(out)
            self.assertIn(error, err)

    def test_gpio(self):
        request = b"diag hvps gpio\n"
        reply = (b"OK frames=18 restored=1 hvps_ec_mask=0x1c0"
                 b" exp1_gpio=0x2a exp1_iodir=0x2a exp1_ipol=0x00"
                 b" exp2_gpio=0x00 exp2_iodir=0x2a exp2_ipol=0x00"
                 b" exp3_gpio=0x22 exp3_iodir=0x2a exp3_ipol=0x00"
                 b" ec1=not_connected ec2=not_connected ec3=not_connected"
                 b" ec4=not_connected ec5=not_connected ec6=not_connected"
                 b" ec7_hvon_pin=out0 ec7_hvok_pin=in1 ec8_hvon_pin=out0 ec8_hvok_pin=in0"
                 b" ec9_hvon_pin=out0 ec9_hvok_pin=in1\n")
        code, out, err = self.exchange(["--gpio"], request, reply)
        self.assertEqual(code, 0, err)
        self.assertEqual(json.loads(out), dict(field.split("=") for field in reply.decode().split()[1:]))
        for error in ("SYNTAX", "HVPS_INTR_ACTIVE", "HVPS_GPIO_IOCON", "HVPS_GPIO_IRQ_ENABLED",
                      "HVPS_GPIO_PENDING", "HVPS_EXP_UNCONFIRMED", "HVPS_SPI_RESTORE"):
            code, out, err = self.exchange(["--gpio"], request, f"ERR {error}\n".encode())
            self.assertNotEqual(code, 0)
            self.assertFalse(out)
            self.assertIn(error, err)

    def test_hvps_status_selection(self):
        cases = [
            ("all", "ec1=not_connected ec2=not_connected ec3=not_connected ec4=not_connected "
                    "ec5=not_connected ec6=not_connected ec7=off ec7_code=0 ec8=on_not_ok ec8_code=1 "
                    "ec9=on_ok ec9_code=3"),
            ("9,4,7", "ec9=on_ok ec9_code=3 ec4=not_connected ec7=off ec7_code=0"),
            ("8", "ec8=unexpected ec8_code=2"),
        ]
        for selection, fields in cases:
            with self.subTest(selection=selection):
                reply = "hvps_ec_mask=0x1c0 " + fields
                code, out, err = self.exchange(["status", "--ec", selection],
                    f"hvps {selection} status\n".encode(), f"OK {reply}\n".encode(), ("hvps",))
                self.assertEqual(code, 0, err)
                self.assertEqual(json.loads(out), dict(item.split("=") for item in reply.split()))

    def short_status(self, flags, ec, fields, expected):
        code, out, err = self.exchange(["status", *flags.split()], f"hvps {ec} status\n".encode(),
            f"OK source=gpio_cache {fields}\n".encode(), ("hvps",), as_json=False)
        self.assertEqual(code, 0, err)
        self.assertEqual(out, expected + "\n")
        self.assertLess(len(out), 80)

    def test_short_status_all(self):
        unwired = " ".join(f"ec{i}=not_connected" for i in range(1, 7))
        unknown = "ec7=unknown ec8=unknown ec9=unknown"
        self.short_status("--short", "all",
            f"valid=0 age_ms=unknown error=none {unwired} {unknown}",
            "EC1-3=--- EC4-6=--- EC7-9=UUU age=?")
        self.short_status("--ec all -s", "all",
            f"valid=1 age_ms=8 error=none active=0x080 {unwired} ec7=off ec7_code=0 "
            "ec8=on_ok ec8_code=3 ec8_protection=hvon_hvok ec9=off ec9_code=0",
            "EC1-3=--- EC4-6=--- EC7-9=030 age=8ms")
        self.short_status("-s", "all", f"valid=0 error=HVPS_SPI_BUSY {unwired} {unknown}",
            "EC1-3=--- EC4-6=--- EC7-9=UUU age=? !")

    def test_short_status_preserves_order_and_flags(self):
        self.short_status("--short --ec 9,4,7", "9,4,7",
            "valid=1 age_ms=20 error=none ec7=unexpected ec7_code=2 ec4=not_connected "
            "ec9=on_not_ok ec9_code=1 active=0x100", "EC9=1 EC4=- EC7=2 age=20ms !")
        live = "valid=1 error=none active=0x040 ec7=on_ok ec7_code=3 "
        self.short_status("--ec 7 -s", "7", live + "age_ms=7 ec7_protection=hvon_only",
                          "EC7=3 age=7ms !")
        self.short_status("-s --ec 7", "7", live + "age_ms=501 ec7_protection=hvon_hvok",
                          "EC7=3 age=501ms !")
        off = "valid=1 error=none active=0x000 ec7=off ec7_code=0 age_ms=1958076 "
        self.short_status("--ec 7 -s", "7", off, "EC7=0 age=1958s")
        for field in ("unconfirmed=0x040", "pending=0x01000", "tripped=0x040", "fault=HVPS_INTR_STUCK"):
            with self.subTest(field=field):
                symbol = "U" if field.startswith("unconfirmed") else "0"
                self.short_status("--ec 7 -s", "7", off + field, f"EC7={symbol} age=1958s !")

    def test_short_status_never_invents_levels(self):
        for reply in ("OK id=1 result=sent", "ERR PL_UNAVAILABLE",
                      "OK source=gpio_cache valid=1 age_ms=10 error=none ec7=on_ok ec7_code=0"):
            code, out, err = self.exchange(["status", "-s", "--ec", "7"], b"hvps 7 status\n",
                                          (reply+"\n").encode(), ("hvps",), as_json=False)
            self.assertNotEqual(code, 0)
            self.assertEqual(out, "")
            self.assertTrue(err)

    def test_short_status_option_scope(self):
        for args in ("--json hvps status -s", "hvps status -s --ec 8,8", "hvps status --sho",
                     "hvps status -s --ec 7 --ec 8", "hvps on --ec all -s", "hvps off -s"):
            with self.subTest(args=args):
                result = subprocess.run([sys.executable, str(CLI), "--board", "127.0.0.1",
                                         *args.split()], capture_output=True, timeout=4)
                self.assertEqual(result.returncode, 2, result.stderr)

    def test_hvps_status_rejects_bad_selection(self):
        for flags in ("", "--ec 0", "--ec 10", "--ec 7,7", "--ec 7,", "--ec 07",
                      "--ec 7,,8", "--ec all,9", "--ec 7 --ec 8", "--ec 7 --dac 0"):
            with self.subTest(flags=flags):
                result = subprocess.run([sys.executable, str(CLI), "--board", "127.0.0.1",
                                         "hvps", "status", *flags.split()], capture_output=True, timeout=4)
                self.assertEqual(result.returncode, 2, result.stderr)

    def test_hvps_jobs(self):
        for args, wire, reply, key, value in (
            ("status --ec all", "all status", "id=1 result=sent frames=3", "result", "sent"),
            ("config --ec all", "all config", "id=3 result=sent frames=3 dac_known=1 error=none "
             "ec1_dac=0 ec2_dac=0 ec3_dac=0 ec4_dac=0 ec5_dac=0 ec6_dac=0 ec7_dac=0 ec8_dac=0 ec9_dac=0",
             "ec9_dac", "0"),
            ("configure --ec all --dac 0,0,0,0,0,0,1,2,3", "all configure dac 0,0,0,0,0,0,1,2,3",
             "accepted=1 id=4", "id", "4"),
            ("config --ec 4,1", "4,1 config", "ec4_dac=1 ec1_dac=2", "ec1_dac", "2"),
            ("configure --ec all --dac 0", "all configure dac 0", "accepted=1 id=1", "id", "1"),
            ("configure --dac 4095,0 --ec 4,1", "4,1 configure dac 4095,0", "accepted=1 id=2", "id", "2"),
            ("configure --ec all --cathode 0", "all configure cathode 0", "accepted=1 id=3", "id", "3"),
            ("configure --ec 9,4,1,2 --cathode 0,1,2,3", "9,4,1,2 configure cathode 0,1,2,3",
             "accepted=1 id=4", "id", "4"),
            ("configure --cathode 3 --ec 4,1 --dac 100,200", "4,1 configure dac 100,200 cathode 3",
             "accepted=1 id=5", "id", "5"),
            ("config --ec 9", "9 config", "ec9_cathode=2 cathode_known=1", "ec9_cathode", "2"),
        ):
            with self.subTest(args=args):
                code, out, err = self.exchange(args.split(), f"hvps {wire}\n".encode(),
                                               f"OK {reply}\n".encode(), ("hvps",))
                self.assertEqual(code, 0, err)
                self.assertEqual(json.loads(out)[key], value)
        code, _, err = self.exchange(["configure","--ec","1","--dac","0"], b"hvps 1 configure dac 0\n",
                                     b"ERR HVPS_NEED_ALL_DAC\n", ("hvps",))
        self.assertNotEqual(code, 0)
        self.assertIn("HVPS_NEED_ALL_DAC", err)

    def test_manual_cathode_job(self):
        args = ["configure", "--ec", "all", "--cathode", "3"]
        wire = b"hvps all configure cathode 3\n"
        code, out, err = self.exchange(args, wire, b"OK accepted=1 id=1\n", ("hvps",))
        self.assertEqual(code, 0, err)
        self.assertEqual(json.loads(out), {"accepted": "1", "id": "1"})
        reply = (b"OK id=1 result=written frames=0 dac_known=0 cathode_known=1 error=none "
                 b"ec9_dac=unknown ec7_dac=unknown ec9_cathode=3 ec7_cathode=3\n")
        code, out, err = self.exchange(["config", "--ec", "9,7"], b"hvps 9,7 config\n", reply, ("hvps",))
        self.assertEqual(code, 0, err)
        config = json.loads(out)
        self.assertEqual((config["result"], config["frames"], config["ec7_cathode"]), ("written", "0", "3"))
        for error in ("HVPS_INIT_REQUIRED", "HVPS_INTR_ACTIVE", "HVPS_ADCV_ACTIVE", "HVPS_CATHODE_TIMING"):
            code, out, err = self.exchange(args, wire, f"ERR {error}\n".encode(), ("hvps",))
            self.assertNotEqual(code, 0)
            self.assertFalse(out)
            self.assertIn(error, err)

    def test_dac_rejected_by_controller(self):
        for error in ("HVPS_INIT_REQUIRED", "HVPS_INTR_ACTIVE", "BUSY", "HVPS_SPI_LOCKED"):
            code, out, err = self.exchange(["configure", "--ec", "all", "--dac", "0"],
                                           b"hvps all configure dac 0\n", f"ERR {error}\n".encode(), ("hvps",))
            self.assertNotEqual(code, 0)
            self.assertFalse(out)
            self.assertIn(error, err)

    def test_reject_invalid_jobs_before_connect(self):
        invalid = ["--ec 0 --dac 0", "--ec 10 --dac 1", "--ec 1,1 --dac 0",
                   "--ec 1,,2 --dac 1", "--ec all --dac 1,2", "--ec 1,2 --dac 1,2,3",
                   "--ec 1,2 --dac 0,4096", "--ec 1 --dac 0xff", "--ec 1 --dac -1",
                   "--ec 1 --dac 2,", "--ec 4,1 --dac 1,,2", "--ec 1 --dac ²",
                   "--ec 1 --dac 1 --dac 2", "--ec 1 --ec 2 --dac 3",
                   "--ec 1 --da 1", "--ec 1", "--dac 0", "--ec all --cathode 4",
                   "--ec 1,2 --cathode 3,2,1", "--ec 1 --cathode -1", "--ec all --cathode 00",
                   "--ec all --cathode 0 --cathode 1", "--ec all --dac 5 --cathode 1,",
                   "--ec 9 --cathode 2 --dac 4096", "--ec all --ca 1"]
        for flags in invalid:
            with self.subTest(flags=flags):
                result = subprocess.run([sys.executable, str(CLI), "--board", "127.0.0.1",
                                         "hvps", "configure", *flags.split()], capture_output=True, timeout=4)
                self.assertEqual(result.returncode, 2, result.stderr)
