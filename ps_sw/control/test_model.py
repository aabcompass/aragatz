"""Run production control, diagnostic and TCP callbacks against a Linux register model."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

APP = Path(__file__).resolve().parent


@unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("cc"), "requires Linux and cc")
class ModelTest(unittest.TestCase):
    def test_controller(self):
        self.run_controller(1)

    def test_controller_dhcp_bsp(self):
        self.run_controller(1, dhcp=True)

    def test_three_channels(self):
        self.run_controller(3)

    def test_hvps_lab(self):
        self.run_controller(1, lab=True, dhcp=True)

    def test_runtime_all_channels(self):
        self.run_controller(1, all_ecs=True)

    def test_boot_watchdog(self):
        self.run_controller(1, wdt=True, dhcp=True)

    def run_controller(self, channels, lab=False, dhcp=False, all_ecs=False, wdt=False):
        with tempfile.TemporaryDirectory() as tmp:
            include = Path(tmp)
            (include / "lwip").mkdir()
            (include / "netif").mkdir()
            # All simulated BSP declarations live in a single guarded header.
            for name in ("board_layout.h", "platform_config.h", "xparameters.h", "xil_io.h",
                         "xscugic.h", "xtime_l.h", "xil_cache.h", "xil_printf.h", "lwip/tcp.h",
                         "lwip/opt.h", "lwip/dhcp.h", "netif/xadapter.h", "lwip/udp.h", "lwip/pbuf.h"):
                (include / name).write_text('#include "model.h"\n')
            exe = include / "model"
            subprocess.run([
                "cc", "-Wall", "-Wextra", "-Werror", "-O2", "-no-pie", "-DARAGATZ_HOST_TEST",
                f"-DLWIP_DHCP={int(dhcp)}", f"-DARAGATZ_BOOT_WDT={int(wdt)}",
                *(["-DARAGATZ_TEST_THREE"] if channels == 3 else []),
                *(["-DARAGATZ_HVPS_LAB=1"] if lab else []),
                "-I", str(include), "-I", str(APP), "-I", str(APP/"tests"),
                "-I", str(APP.parent/"baremetal/include"), str(APP/"tests/model.c"),
                *(str(APP/name) for name in ("banks.c", "commands.c", "diag.c", "hvps.c",
                                             "hvps_service.c", "hvps_power.c", "ps_startup.c", "network.c", "debug.c",
                                             "uenv.c", "sd_reader.c", "identity.c", "reboot.c", "boot_wdt.c",
                                             "tests/identity.c")),
                "-Wl,--wrap=main,--wrap=xemac_add,--wrap=dhcp_start,--defsym,__aragatz_capture_base=0x10000000,"
                f"--defsym,__aragatz_capture_limit={((1 + channels) << 28):#x}",
                "-o", str(exe)], check=True)
            cases = ["exp", "dac", "restore", "cathode"] if lab else ["normal"]
            if lab:
                cases.extend(["reset", "shifters", "divisor", "source", "pll", "strap",
                              "throttle", "width", "layout"])
            elif channels == 3:
                cases.append("width2")
            else:
                cases.extend(["exp", "restore", "shifters",
                              "net103", "net42", "net2", "net_bad", "net_no_file", "net_io",
                              "net_power", "net_chain", "net_size", "reboot"])
            if channels == 1:
                cases.extend(["snapshot_timeout", "snapshot_restore", "gpio", "gpio_timeout", "gpio_restore"])
                cases.extend(["init_cold", "init_mixed", "init_missing", "init_missing3", "init_olat",
                              "init_stuck", "init_skipped", "init_busy", "init_restore"])
            if wdt:
                cases.extend(["wdt_early", "wdt_timeout", "wdt_confirm", "wdt_route", "wdt_busy",
                              "wdt_arm_error", "wdt_stop_error", "wdt_other", "wdt_repeat", "wdt_gpio"])
            if all_ecs:
                cases = ["gpio"]
            if channels == 1 and not lab:
                cases.extend(["ec_status", "cathode", "manual", "dac_skip", "dac_intr", "dac_timeout", "dac_restore"])
                cases.extend(["power_live_dac", "power_live_cath", "power_live_mixed",
                              "power_live_fail", "power_live_cancel", "power_live_trip"])
                cases.extend(["power_wiring", "power_group", "power_cancel", "power_code1", "power_irq", "power_trip",
                              "power_limit", "power_noirq", "power_failed", "power_capture", "power_nolatch",
                              "power_verify", "power_drift", "power_timeout", "power_extend", "power_partial",
                              "power_missing_irq", "power_manual", "power_test_ok",
                              "power_test_missed", "power_test_restore"])
            for case in cases:
                with self.subTest(case=case):
                    subprocess.run([str(exe)], env=dict(os.environ, AR_MODEL_CASE=case,
                                                   AR_MODEL_ECS="all" if all_ecs else "7,8,9"),
                                   check=True, timeout=10)
