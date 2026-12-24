"""Run the actual ARM image against a small SDHCI/GEM model. No board required."""

from pathlib import Path
import socket
import json
import tempfile
from contextlib import redirect_stdout
from io import StringIO
from unittest.mock import patch
import struct
import sys
import unittest

from elftools.elf.elffile import ELFFile
import unicorn as u
from unicorn import arm_const as arm

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "host"))
import ps_diag

GEM, SD, PS = 0xE000B000, 0xE0100000, 0xF8000000
PC_MAC = bytes.fromhex("02 01 02 03 04 05")
PC = socket.inet_aton(ps_diag.PC)
TOKEN = b"\x99\x93\x12\x10"


def medium(contents, fat32):
    disk = {k: bytearray(512) for k in (0, 1, 2, 602, 603, 604, 605)}
    mbr, boot = disk[0], disk[1]
    mbr[450] = 12 if fat32 else 6
    mbr[454] = 1
    mbr[510:] = boot[510:] = b"\x55\xaa"
    struct.pack_into("<HBHBH", boot, 11, 512, 1, 1, 1, 0 if fat32 else 16)
    struct.pack_into("<I", boot, 32, 70000 if fat32 else 50000)
    if fat32:
        struct.pack_into("<I", boot, 36, 600)
        boot[44] = 2
    else:
        struct.pack_into("<H", boot, 22, 600)
    if contents is not None:
        disk[602][:11] = b"UENV    TXT"
        c = 3 if fat32 else 2
        struct.pack_into("<HI", disk[602], 26, c, len(contents))
        disk[2][c * (4 if fat32 else 2)] = c + 2
        disk[603][: min(len(contents), 512)] = contents[:512]
        disk[605][: len(contents[512:1024])] = contents[512:1024]
    return disk


def check(p):
    if len(p) % 2:
        p += b"\0"
    x = sum(struct.unpack(f"!{len(p)//2}H", p))
    while x > 65535:
        x = (x & 65535) + (x >> 16)
    return 65535 - x


def message(ip, proto, payload, source=PC):
    h = struct.pack("!BBHHHBBH", 0x45, 0, 20 + len(payload), 1, 0x4000, 64, proto, 0)
    h += source + ip
    return b"\x08\0" + h[:10] + struct.pack("!H", check(h)) + h[12:] + payload


def datagram(ip, query=b"PS?1", source=PC):
    d = struct.pack("!HHHH", 51112, ps_diag.PORT, 16, 0) + query + TOKEN
    c = check(source + ip + b"\0\x11\0\x10" + d)
    return message(ip, 17, d[:6] + struct.pack("!H", c) + d[8:], source)


class Boot:
    def __init__(self, contents, ip, fat32, reset, sd_on, sdhc=True, fail_sd=False):
        self.fail_sd = fail_sd
        self.ip = socket.inet_aton("192.168.7." + str(ip))
        self.mac = b"\x00\x0a\x35\x00\x01" + bytes([(ip - 8) & 255])
        self.frames, self.cmds, self.reads = [], [], []
        self.disk = medium(contents, fat32)
        self.sdhc = sdhc
        self.gem, self.sd = {4: 0x100402}, {0x29: 15}
        self.status = self.rxi = self.txi = 0
        self.regs = {
            0x100: 48 << 12,
            0x104: 32 << 12,
            0x108: 30 << 12,
            0x10C: 0x3F,
            0x120: 0x1F000200,
            0x124: 0x0C200003,
            0x12C: 0x15C044D,
            0x140: 0x00100801,
            0x150: 0xA01 if sd_on else 0,
            0x170: 0x100500,
            0x240: reset,
            0x900: 15,
            0x8014: 0xF01,
        }
        a = self.cpu = u.Uc(u.UC_ARCH_ARM, u.UC_MODE_ARM)
        a.ctl_set_cpu_model(arm.UC_CPU_ARM_CORTEX_A9)
        a.mem_map(0x100000, 0x100000)
        a.hook_add(u.UC_HOOK_MEM_READ | u.UC_HOOK_MEM_WRITE, self.alignment, begin=0x100000, end=0x1FFFFF)
        a.mem_map(0xF8F02000, 4096, u.UC_PROT_READ)
        a.mmio_map(PS, 0xC000, self.read_ps, None, None, None)
        a.hook_add(u.UC_HOOK_MEM_WRITE, self.forbidden, begin=PS, end=PS + 0xBFFF)
        a.mmio_map(SD, 4096, self.read_sd, None, self.write_sd, None)
        a.mmio_map(GEM, 4096, self.read_gem, None, self.write_gem, None)
        with (ROOT / "build/ps_diag/lwip_proj.elf").open("rb") as f:
            elf = ELFFile(f)
            assert elf["e_entry"] == 0x100000 and elf["e_machine"] == "EM_ARM"
            for seg in elf.iter_segments():
                if seg["p_type"] == "PT_LOAD":
                    assert 0x100000 <= seg["p_paddr"] <= 0x200000 - seg["p_memsz"]
                    if seg["p_filesz"]:
                        a.mem_write(seg["p_paddr"], seg.data())
        a.emu_start(0x100000, 0, count=8000000)
        assert len(self.frames) == 22, (len(self.frames), hex(a.reg_read(arm.UC_ARM_REG_PC)), self.cmds)

    def alignment(self, a, access, addr, size, value, data):
        assert addr % min(size, 4) == 0, (hex(a.reg_read(arm.UC_ARM_REG_PC)), hex(addr), size)

    def forbidden(self, *args):
        raise AssertionError("PS configuration write")

    def read_ps(self, a, off, size, data):
        assert off in ps_diag.REG and size == 4, hex(off)
        self.reads.append(off)
        return self.regs.get(off, 0)

    def read_sd(self, a, off, size, data):
        if off == 0x20:
            value = struct.unpack_from("<I", self.sector, self.pos)[0]
            self.pos += 4
            if self.pos == 512:
                self.status |= 2
            return value
        if off == 0x30:
            return self.status
        if off == 0x2F:
            return 0
        return self.sd.get(off, 0) | (2 if off == 0x2C else 0)

    def write_sd(self, a, off, size, v, data):
        assert 0x6000 in self.reads and 0x900 in self.reads
        self.sd[off] = v
        if off == 0x30:
            self.status &= ~v
        if off != 14:
            return
        cmd, arg = v >> 8, self.sd[8]
        assert cmd in (0, 8, 55, 41, 2, 3, 7, 16, 17), cmd
        self.cmds.append(cmd)
        self.sd[16] = {8: 0x1AA, 41: 0xC0FF8000 if self.sdhc else 0x80FF8000, 3: 1 << 16}.get(cmd, 0)
        self.status = 3 if cmd == 7 else 1
        if cmd == 17:
            if self.fail_sd:
                self.status = 0x108000
                return
            assert self.sd[12] == 16 and self.sd[4] == 512 and v & 32
            assert self.sdhc or not arg % 512
            self.sector = self.disk[arg if self.sdhc else arg // 512]
            self.pos = 0
            self.status |= 32

    def read_gem(self, a, off, size, data):
        return 0 if off == 0x20 else self.gem.get(off, 0)

    def write_gem(self, a, off, size, v, data):
        self.gem[off] = v
        if off or not v & 512:
            return
        assert struct.pack("<IH", self.gem[0x88], self.gem[0x8C]) == self.mac
        desc = self.gem[0x1C] + 8 * self.txi
        addr, flags = struct.unpack("<II", a.mem_read(desc, 8))
        assert not flags >> 31 and flags & 0x8000 and flags & 0x3FFF >= 60
        self.frames.append(bytes(a.mem_read(addr, flags & 0x3FFF)))
        a.mem_write(desc + 4, struct.pack("<I", flags | 0x80000000))
        self.txi = 0 if flags & 0x40000000 else self.txi + 1
        if len(self.frames) == 1:
            self.inject(b"\x08\x06\0\1\x08\0\x06\x04\0\1" + PC_MAC + PC + bytes(6) + self.ip, True)
        elif len(self.frames) == 2:
            echo = b"\x08\0\0\0abcd12345"
            self.inject(message(self.ip, 1, echo[:2] + struct.pack("!H", check(echo)) + echo[4:]))
        elif len(self.frames) == 22:
            a.emu_stop()
        else:
            if len(self.frames) == 3:
                self.inject(datagram(self.ip, b"NOPE"))
                self.inject(datagram(self.ip, source=PC[:3] + b"\x07"))
                self.inject(datagram(self.ip)[:-1] + b"\x00")
                self.inject(datagram(self.ip)[:19])
            self.inject(datagram(self.ip))

    def inject(self, p, broadcast=False):
        a = self.cpu
        desc = self.gem[0x18] + 8 * self.rxi
        (addr,) = struct.unpack("<I", a.mem_read(desc, 4))
        assert not addr & 1
        frame = (b"\xff" * 6 if broadcast else self.mac) + PC_MAC + p
        a.mem_write(addr & ~3, frame)
        a.mem_write(desc, struct.pack("<II", addr | 1, 0xC000 | len(frame)))
        self.rxi = 0 if addr & 2 else self.rxi + 1


class Diagnostic(unittest.TestCase):
    def run_image(self, contents, ip=10, fat32=True, reset=0, sd_on=True, sdhc=True):
        boot = Boot(contents, ip, fat32, reset, sd_on, sdhc)
        arp, reply, ping, *frames = boot.frames
        self.assertEqual(arp[28:32], boot.ip)
        self.assertEqual(reply[20:32], b"\0\2" + boot.mac + boot.ip)
        self.assertEqual(ping[34:36], b"\0\0")
        self.assertEqual(check(ping[34:47]), 0)
        self.assertEqual(len(set(frames)), 1)
        p = frames[0]
        self.assertEqual(p[:12], PC_MAC + boot.mac)
        self.assertEqual(p[26:34], boot.ip + PC)
        self.assertEqual(p[34:38], struct.pack("!HH", ps_diag.PORT, 51112))
        self.assertEqual(check(p[14:34]), 0)
        self.assertEqual(check(p[26:34] + b"\0\x11" + p[38:40] + p[34:]), 0)
        self.assertLessEqual(len(p), 1514)
        for bad in (p[42:-4], p[42:] + bytes(4), p[42:43], p[42:46] + b"1234" + p[50:]):
            with self.assertRaises(ValueError):
                ps_diag.decode(bad, TOKEN)
        result = ps_diag.decode(p[42:], TOKEN)
        self.assertEqual(len(result["registers"]), 240 if reset else 264)
        self.assertEqual(result["clock_mhz"]["CPU"], 800)
        self.assertEqual(result["clock_mhz"]["FCLK0"], 200)
        self.assertEqual(result["clock_mhz"]["GEM0"], 125)
        self.assertAlmostEqual(result["clock_mhz"]["DDR_3x"], 533.333333)
        if reset:
            self.assertFalse(any(i >= 0x8000 for i in boot.reads))
        else:
            self.assertEqual(result["afi"]["HP0"]["write_bits"], 32)
            self.assertEqual(result["afi"]["HP0"]["read_bits"], 64)
        self.assertEqual(result["mac"], boot.mac.hex(":"))
        return result

    def test_sd_error(self):
        boot = Boot(b"ipaddr=192.168.7.11", 10, True, 0, True, fail_sd=True)
        result = ps_diag.decode(boot.frames[-1][42:], TOKEN)
        self.assertEqual(result["address_source"], "fallback: SD read failed")
        self.assertEqual(result["sd_error"], "0x11000010")

    def test_clock_sources(self):
        values = {k: 0 for k in ps_diag.REG}
        values.update(
            {
                0x100: 48 << 12,
                0x104: 32 << 12,
                0x108: 30 << 12,
                0x10C: 7,
                0x120: 0x1F000200,
                0x170: 0x00100500,
                0x180: 0x00100820,
                0x190: 0x00100830,
                0x140: 0x00100841,
            }
        )
        mhz = ps_diag.clocks(values, 100 / 3)
        self.assertEqual([mhz[f"FCLK{i}"] for i in range(4)], [200, 200, 133.333333, None])
        self.assertIsNone(mhz["GEM0"])
        values[0x108] |= 8
        values[0x25C] |= 16
        values[0x10C] &= ~1
        mhz = ps_diag.clocks(values, 100 / 3)
        self.assertIsNone(mhz["CPU"])
        self.assertEqual(mhz["FCLK0"], 6.666667)

    def test_cli(self):
        reply = Boot(b"ipaddr=192.168.7.10", 10, True, 0, True).frames[-1][42:]
        with tempfile.TemporaryDirectory() as d, patch.object(socket, "socket") as factory, patch.object(
            ps_diag.secrets, "token_bytes", return_value=TOKEN
        ):
            sock = factory.return_value.__enter__.return_value
            sock.getpeername.return_value = ("192.168.7.10", 5004)
            sock.recv.side_effect = [socket.timeout(), b"PS01old!", reply]
            path = Path(d) / "snapshot.json"
            with patch.object(sys, "argv", ["ps_diag.py", "--out", str(path)]), redirect_stdout(
                StringIO()
            ):
                ps_diag.main()
            sock.bind.assert_called_once_with(("192.168.7.2", 0))
            sock.connect.assert_called_once_with(("192.168.7.10", 5004))
            sock.send.assert_called_with(b"PS?1" + TOKEN)
            self.assertEqual(sock.send.call_count, 3)
            self.assertEqual(len(json.loads(path.read_text())["registers"]), 264)

    def test_legacy(self):
        snap = self.run_image(b"serverip=192.168.7.2\r\nipaddr=192.168.7.103\r\n")
        self.assertEqual(snap["uenv_octet"], 103)
        self.assertEqual(snap["ip"], "192.168.7.10")

    def test_fat16(self):
        snap = self.run_image(b"ipaddr=192.168.7.10", fat32=False, sdhc=False)
        self.assertEqual(snap["address_source"], "uEnv.txt")

    def test_fragmented(self):
        snap = self.run_image(b"#" * 501 + b"\nipaddr=192.168.7.11\n", 11)
        self.assertEqual(snap["mac"], "00:0a:35:00:01:03")

    def test_fallback(self):
        for config in (None, b"ipaddr=192.168.7.257", b"x" * 4097, b"myipaddr=192.168.7.11"):
            self.assertTrue(self.run_image(config)["address_source"].startswith("fallback"))
        self.assertFalse(self.run_image(None, reset=1, sd_on=False)["afi"])


if __name__ == "__main__":
    unittest.main()
