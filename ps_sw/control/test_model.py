"""Run production control, diagnostic and TCP callbacks against a Linux register model."""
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

    def test_three_channels(self):
        self.run_controller(3)

    def test_hvps_lab(self):
        self.run_controller(1, lab=True)

    def run_controller(self, channels, lab=False):
        with tempfile.TemporaryDirectory() as tmp:
            include = Path(tmp)
            (include / "lwip").mkdir()
            # All simulated BSP declarations live in a single guarded header.
            for name in ("board_layout.h", "platform_config.h", "xparameters.h", "xil_io.h",
                         "xtime_l.h", "xil_cache.h", "xil_printf.h", "lwip/tcp.h",
                         "lwip/udp.h", "lwip/pbuf.h"):
                (include / name).write_text('#include "model.h"\n')
            exe = include / "model"
            subprocess.run([
                "cc", "-Wall", "-Wextra", "-Werror", "-O2", "-no-pie", "-DARAGATZ_HOST_TEST",
                *(["-DARAGATZ_TEST_THREE"] if channels == 3 else []),
                *(["-DARAGATZ_HVPS_LAB=1"] if lab else []),
                "-I", str(include), "-I", str(APP), "-I", str(APP/"tests"),
                "-I", str(APP.parent/"baremetal/include"), str(APP/"tests/model.c"),
                *(str(APP/name) for name in ("banks.c", "commands.c", "diag.c", "hvps.c",
                                             "hvps_service.c", "network.c", "debug.c")),
                "-Wl,--defsym,__aragatz_capture_base=0x10000000,"
                f"--defsym,__aragatz_capture_limit={((1 + channels) << 28):#x}",
                "-o", str(exe)], check=True)
            for args in ([["exp"], ["dac"], ["restore"], ["cathode"]] if lab else [[]]):
                subprocess.run([str(exe), *args], check=True, timeout=10)
