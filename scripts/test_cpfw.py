"""Run cpfw offline. Execute its actual remote commands on a temporary TFTP tree."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


BIT, ELF = "design_1_wrapper.bit", "lwip_proj.elf"
OLD = (b"old BIT", b"\0firmware=control-3.11-wdt channels=%u\0")
NEW = (b"new BIT", b"\0firmware=control-3.12-wdt channels=%u\0")


class CopyFirmwareTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="cpfw test ")
        self.addCleanup(temp.cleanup)
        root = Path(temp.name)
        self.server = root / "tftpboot"
        self.home = root / "home"
        self.bin = root / "bin"
        for path in (self.server, self.home, self.bin, root / "scripts"):
            path.mkdir()
        self.backups = self.home / "aragatz-backups"
        self.log = root / "calls"
        self.script = root / "scripts/cpfw.sh"
        shutil.copy2(Path(__file__).with_name("cpfw.sh"), self.script)
        (root / "scripts/cpfw.conf").write_text(
            "LOGIN=test\nIP=board.invalid\nPORT=2222\nJUMP=jump.invalid\n")
        for path, data in (
            ("vitis_workspace/design_1_wrapper_1/export/design_1_wrapper_1/hw/" + BIT, NEW[0]),
            ("build/control_wdt/aragatz_control.elf", NEW[1]),
            ("build/control/aragatz_control.elf", b"regular ELF"),
        ):
            target = root / path
            target.parent.mkdir(parents=True)
            target.write_bytes(data)
            target.chmod(0o600)
        for name, data in zip((BIT, ELF), OLD):
            (self.server / name).write_bytes(data)
        self.tool("ssh", r"""
[ "$1 $2 $3 $4 $5 $6 $7" = "-nT -p 2222 -J jump.invalid -- test@board.invalid" ]
echo ssh >> "$LOG"
case "$8" in
  *mktemp*)
    [ "$FAULT" != empty ] || exit 0
    [ "$FAULT" != ssh ] || exit 255 ;;
esac
[[ "$8" == *'cd /tftpboot'* ]]
cmd=${8//'cd /tftpboot'/'cd "$SERVER"'}
exec "$REMOTE_SHELL" -c "$cmd"
""")
        self.tool("scp", r"""
[ "$1 $2 $3 $4 $5 $6 $9" = "-p -P 2222 -J jump.invalid -- test@board.invalid:/tftpboot/" ]
echo scp >> "$LOG"
[ "$FAULT" != scp ] || exit 31
cp -p "$7" "$8" "$SERVER/"
if [ "$FAULT" = transfer ]; then echo bad > "$SERVER/lwip_proj.elf"; fi
""")

    def tool(self, name, body):
        path = self.bin / name
        path.write_text("#!/usr/bin/env bash\nset -eu\n" + body)
        path.chmod(0o755)

    def invoke(self, *args, shell="sh", fault="", ok=True):
        self.log.write_text("")
        env = dict(os.environ, HOME=str(self.home), SERVER=str(self.server),
                   LOG=str(self.log), REMOTE_SHELL=shell, FAULT=fault,
                   PATH=str(self.bin) + os.pathsep + os.environ["PATH"])
        result = subprocess.run([self.script, *args], env=env, text=True,
                                capture_output=True, timeout=10)
        self.assertEqual(result.returncode == 0, ok, result)
        self.assertEqual("BIT and ELF verified" in result.stdout, ok, result)
        return result.stdout

    def pair(self, folder):
        return tuple((folder / name).read_bytes() for name in (BIT, ELF))

    def test_backup_on_each_upload(self):
        for shell in ("sh", "bash", "zsh"):
            if not shutil.which(shell):
                continue
            with self.subTest(shell=shell):
                for name, data in zip((BIT, ELF), OLD):
                    (self.server / name).write_bytes(data)
                out = self.invoke("--control-wdt", shell=shell)
                backup = Path(out.splitlines()[0].removeprefix("BACKUP OK "))
                self.assertEqual(backup.parent, self.backups)
                self.assertIn("control-3.11-wdt", backup.name)
                self.assertEqual(self.pair(backup), OLD)
                subprocess.run(["sha256sum", "--check", "--status", "SHA256SUMS"],
                               cwd=backup, check=True)
                self.assertEqual(self.log.read_text().split(), ["ssh", "scp", "ssh"])
                self.assertEqual(self.pair(self.server), NEW)
                out = self.invoke(shell=shell)
                second = Path(out.splitlines()[0].removeprefix("BACKUP OK "))
                self.assertNotEqual(second, backup)
                self.assertEqual(self.pair(second), NEW)
                self.assertEqual(self.pair(backup), OLD)
                self.assertEqual(self.pair(self.server)[1], b"regular ELF")

    def test_check_does_not_back_up(self):
        self.invoke("--check", "--control-wdt", ok=False)
        self.assertEqual(self.pair(self.server), OLD)
        self.assertFalse(self.backups.exists())
        self.invoke("--control-wdt")
        saved = list(self.backups.iterdir())
        self.invoke("--control-wdt", "--check")
        self.assertEqual(list(self.backups.iterdir()), saved)
        self.assertEqual(self.log.read_text().split(), ["ssh"])

    def test_unusable_pair_and_first_upload(self):
        (self.server / BIT).unlink()
        self.invoke(ok=False)
        (self.server / BIT).touch()
        self.invoke(ok=False)
        (self.server / BIT).unlink()
        (self.server / BIT).symlink_to(self.server / ELF)
        self.invoke(ok=False)
        self.assertEqual((self.server / ELF).read_bytes(), OLD[1])
        (self.server / BIT).unlink()
        (self.server / ELF).unlink()
        self.assertIn("First upload", self.invoke())
        self.assertFalse(self.backups.exists())
        self.assertIn("-unknown.", self.invoke("--control-wdt"))

    def test_backup_must_be_outside_tftp(self):
        self.backups.symlink_to(self.server, target_is_directory=True)
        self.invoke(ok=False)
        self.assertEqual(self.log.read_text().split(), ["ssh"])
        self.assertEqual(self.pair(self.server), OLD)

    def test_backup_failure_prevents_scp(self):
        self.tool("cp", r"""
[ "$FAULT" != full ] || exit 1
/usr/bin/cp "$@"
if [ "$FAULT" = corrupt ]; then echo bad > "${!#}/lwip_proj.elf"; fi
""")
        for fault in ("empty", "ssh", "full", "corrupt"):
            with self.subTest(fault=fault):
                self.invoke(fault=fault, ok=False)
                self.assertEqual(self.log.read_text().split(), ["ssh"])
                self.assertEqual(self.pair(self.server), OLD)
                self.assertFalse(list(self.backups.glob("*/SHA256SUMS")))

    def test_verified_copy_survives_transfer_error(self):
        for fault in ("scp", "transfer"):
            out = self.invoke("--control-wdt", fault=fault, ok=False)
            folder = Path(out.splitlines()[0].removeprefix("BACKUP OK "))
            self.assertEqual(self.pair(folder), OLD)


if __name__ == "__main__":
    unittest.main()
