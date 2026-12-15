"""Loopback tests for the bank reader, durable ACKs and file rotation."""
import io
import json
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import unittest
import zlib

from bank_toc import bank_toc, format_toc
from science import Archive, NetworkError, parse_header, receive


def bank(channel=1, seq=1, events=3, clock="posix", frames=4):
    stride=128+768*frames
    payload=bytearray()
    for i in range(events):
        pre=(i<<32|0xc0dec035, (1792635714+i)<<32|12, 0x5452475200000080+i,
             0x5566778811223344,0,0,0)+(0x1234567812345678,)*9
        payload+=struct.pack("<16Q",*pre)
        for f in range(frames): payload+=struct.pack("<96Q",*((128+i+f)<<32|w for w in range(96)))
    line=(f"BANK v=2 board=1 channel={channel} run={'a'*32} seq={seq} bytes={stride*events} "
          f"events={events} frames={frames} prev=0 triggers=1 crc={zlib.crc32(payload)} clock={clock} "
          f"gtu_ns={1050 if clock=='posix' else 0}")
    return line,payload


class ScienceTest(unittest.TestCase):
    def setUp(self):
        tmp=tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root=Path(tmp.name)
        self.archive=None
        self.open()
        self.addCleanup(lambda: self.archive.close())

    def open(self):
        if self.archive: self.archive.close()
        self.archive=Archive(self.root)

    def transfer(self,line,payload,mode="ok",limit=6500,*,check_bank=None,progress=None):
        with socket.socket() as listener:
            listener.bind(("127.0.0.1",0))
            listener.listen()
            errors=[]
            def server():
                try:
                    with listener.accept()[0] as s, s.makefile("rb") as f:
                        s.settimeout(3)
                        self.assertEqual(f.readline(),b"NEXT 7\n")
                        raw=(line+"\n").encode()
                        s.sendall(raw[:3]); s.sendall(raw[3:]+payload)
                        if mode=="cut": return
                        try: ack=f.readline()
                        except ConnectionResetError:
                            if mode=="reject": return
                            raise
                        if mode=="reject": self.assertEqual(ack,b""); return
                        h=parse_header(line,7)
                        self.assertEqual(ack,f"ACK {h['run']} {h['seq']} {h['crc']}\n".encode())
                        if mode!="lost": s.sendall(b"OK\n")
                except BaseException as exc: errors.append(exc)
            t=threading.Thread(target=server)
            t.start()
            try:
                return receive("127.0.0.1",listener.getsockname()[1],3,7,self.archive,limit,True,
                               check_bank=check_bank,progress=progress)
            finally:
                t.join(5)
                self.assertFalse(t.is_alive())
                if errors: raise errors[0]

    def test_unexpected_test_bank_is_not_committed_or_acknowledged(self):
        def check_trigger(header, stream):
            self.assertEqual(header["events"], 1)
            stream.seek(16)
            frame, = struct.unpack("<I", stream.read(4))
            if frame != 129:
                raise ValueError(f"unexpected trigger frame {frame}")

        with self.assertRaisesRegex(ValueError, "unexpected trigger frame 128"):
            self.transfer(*bank(events=1), mode="reject", check_bank=check_trigger)
        self.assertEqual(list(self.root.glob("*.dat")), [])
        self.assertEqual(self.archive.db.execute("SELECT COUNT(*) FROM banks").fetchone()[0], 0)

    def test_event_above_old_payload_limit(self):
        line, data = bank(events=1, frames=5209)
        header, state, _ = self.transfer(line, data, limit=len(data))
        self.assertEqual(header["stride"], 4000640)
        self.assertEqual(state, "saved")
        self.assertEqual(next(self.root.glob("*.dat")).read_bytes(), data)

    def test_hardware_and_bank_limits(self):
        def header(frames, events=1, prev=64):
            size = events * (128 + 768 * frames)
            return (f"BANK v=2 board=1 channel=1 run={'a'*32} seq=1 bytes={size} "
                    f"events={events} frames={frames} prev={prev} triggers=1 crc=0 clock=ticks gtu_ns=0")

        self.assertEqual(parse_header(header(131072), 1)["stride"], 100663424)
        self.assertEqual(parse_header(header(87381, events=2), 1)["bytes"], 134217472)
        with self.assertRaisesRegex(ValueError, "extent"):
            parse_header(header(87382, events=2), 1)
        with self.assertRaisesRegex(ValueError, "metadata"):
            parse_header(header(131073), 1)
        with self.assertRaisesRegex(ValueError, "metadata"):
            parse_header(header(131072, prev=65), 1)
        with self.assertRaisesRegex(ValueError, "extent"):
            parse_header(header(131072, events=2), 1)

    def test_reconnect_rotate_and_names(self):
        line,data=bank()
        with self.assertRaises(NetworkError): self.transfer(line,data,"lost")
        self.open()
        self.assertEqual(self.transfer(line,data)[1],"replayed")
        self.transfer(*bank(seq=2))
        self.transfer(*bank(channel=3,events=1))
        rows=list(self.archive.db.execute("SELECT channel,number,size,name FROM files ORDER BY channel,number"))
        self.assertEqual([(c,n,s) for c,n,s,_ in rows],[(1,1,6400),(1,2,6400),(1,3,6400),(3,1,3200)])
        self.assertRegex(rows[0][3],r"^frm_z1_d1_\d{14}-1\.dat$")
        self.assertEqual(b"".join((self.root/name).read_bytes() for *_,name in rows[:3]),data*2)
        self.assertEqual(self.archive.db.execute("SELECT COUNT(*) FROM banks").fetchone()[0],3)

    def test_rejected_banks_and_integrity(self):
        line,data=bank()
        with self.assertRaises(NetworkError): self.transfer(line,data[:100],"cut")
        corrupt=bytearray(data); corrupt[-1]^=1
        with self.assertRaisesRegex(ValueError,"CRC"): self.transfer(line,corrupt,"reject")
        line2=line.replace(str(zlib.crc32(data)),str(zlib.crc32(corrupt)))
        with self.assertRaisesRegex(ValueError,"COUNTER"): self.transfer(line2,corrupt,"reject")
        with self.assertRaisesRegex(ValueError,"file limit"): self.transfer(line,data,"reject",3199)
        self.assertEqual(list(self.root.glob("*.dat")),[])

    def test_partial_rx_and_confirmation_are_distinguishable(self):
        line, data = bank(events=1)
        messages = []
        with self.assertRaisesRegex(NetworkError, "RX 317/3200 bytes"):
            self.transfer(line, data[:317], "cut", progress=messages.append)
        self.assertFalse(any("ACK" in message for message in messages))
        self.assertEqual(list(self.root.glob("*.dat")), [])
        with self.assertRaisesRegex(NetworkError, "saved, confirming release"):
            self.transfer(line, data, "lost", progress=messages.append)
        self.assertTrue(any("RX 3200/3200 bytes, CRC32 OK" in message for message in messages))
        self.assertIn("waiting for OK", messages[-1])
        self.assertEqual(self.transfer(line, data, progress=messages.append)[1], "replayed")
        self.assertEqual(next(self.root.glob("*.dat")).read_bytes(), data)

    def test_crash_recovery_and_exclusion(self):
        with self.assertRaises(BlockingIOError): Archive(self.root)
        line,data=bank(events=1)
        self.transfer(line,data)
        name=self.archive.db.execute("SELECT name FROM files").fetchone()[0]
        with (self.root/name).open("ab") as f: f.write(b"uncommitted")
        line2,data2=bank(seq=2,events=3)
        parts=self.archive.reserve(parse_header(line2,7),io.BytesIO(data2),6500,0)
        new_file=self.root/parts[-1][0]
        new_file.write_bytes(b"partial")
        self.open()
        self.assertEqual((self.root/name).read_bytes(),data)
        self.assertFalse(new_file.exists())
        self.transfer(line2,data2)
        self.assertEqual(self.archive.db.execute("SELECT SUM(size) FROM files").fetchone()[0],12800)

    def test_toc_matches_run_channel_and_sequence_while_recording(self):
        self.transfer(*bank(seq=61))
        self.transfer(*bank(seq=62))
        self.transfer(*bank(channel=3,seq=61))
        live = {
            "d1A": f"0x10000000,134217728,ready,{'a'*32},61,3,9600",
            "d1B": f"0x18000000,134217728,sending,{'b'*32},62,3,9600",
        }
        snapshot = bank_toc(live, self.root, 1, 1)
        self.assertEqual([row["indexed"] for row in snapshot["ddr"]], [True, False])
        self.assertEqual([row["seq"] for row in snapshot["archive"]], [62])
        self.assertEqual(len(snapshot["archive"][0]["parts"]), 2)
        self.assertIn(" @ 3200 + 3200", format_toc(snapshot))
        self.assertIn("ready", format_toc(snapshot))
        # A stale prefix must survive inspection. Recovery belongs to the writer.
        path = self.root / snapshot["archive"][0]["parts"][0][0]
        with path.open("ab") as f:
            f.write(b"pending")
        cli = Path(__file__).with_name("aragatz")
        result = subprocess.run(
            [sys.executable, str(cli), "--json", "ddr", "toc", "--channel", "1",
             "--archive", str(self.root), "--offline"], check=True, capture_output=True, text=True)
        saved = json.loads(result.stdout)
        self.assertNotIn("ddr", saved)
        self.assertEqual([r["seq"] for r in saved["archive"]], [62, 61])
        self.assertTrue(path.read_bytes().endswith(b"pending"))

    def test_toc_only_requests_control_metadata(self):
        cli = Path(__file__).with_name("aragatz")
        with socket.socket() as listener:
            listener.bind(("127.0.0.1", 0))
            listener.listen()
            listener.settimeout(4)
            with subprocess.Popen(
                [sys.executable, str(cli), "--board", "127.0.0.1", "--port",
                 str(listener.getsockname()[1]), "--json", "ddr", "toc", "--channel", "1"],
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True
            ) as process:
                with listener.accept()[0] as peer, peer.makefile("rb") as stream:
                    peer.settimeout(4)
                    self.assertEqual(stream.readline(), b"ddr banks 1\n")
                    peer.sendall((f"OK d1A=0x10000000,134217728,writing,{'a'*32},91,0,320000 "
                                  "d1B=0x18000000,134217728,free,none,0,0,0\n").encode())
                    self.assertEqual(stream.read(1), b"")
                out, err = process.communicate(timeout=4)
                self.assertEqual(process.returncode, 0, err)
        writing, free = json.loads(out)["ddr"]
        self.assertIsNone(writing["bytes"])
        self.assertIsNone(writing["indexed"])
        self.assertIsNone(free["seq"])
        missing = self.root/"missing"
        with self.assertRaises(FileNotFoundError):
            bank_toc(None, missing, 1, 10)
        self.assertFalse(missing.exists())

    def test_ring_page_across_wrap_and_matching_archive(self):
        self.transfer(*bank(seq=839, events=1))
        page = dict(d1_total="838", d1_used="6", d1_free="832", d1_active="2",
                    d1_ready="4", d1_sending="1", d1_crc="0", d1_faulted="0",
                    d1_offset="2", d1_bank_bytes="320000", d1_config_bytes="320000")
        page["d1_837"] = f"0x1ff6ea00,320000,ready,{'a'*32},838,100,320000"
        page["d1_0"] = f"0x10000000,320000,ready,{'a'*32},839,1,3200"
        result = bank_toc(page, self.root, 1, 10)
        self.assertEqual(result["rings"]["d1"]["free"], 832)
        self.assertEqual([b["bank"] for b in result["ddr"]], ["d1_837", "d1_0"])
        self.assertEqual([b["indexed"] for b in result["ddr"]], [False, True])
        self.assertIn("--channel 1 --offset 4", format_toc(result))
        page.pop("d1_0")
        page.pop("d1_837")
        with self.assertRaisesRegex(ValueError, "incomplete DDR page"):
            bank_toc(page, None, 1, 10)
        page.update(d1_used="0", d1_free="838", d1_active="-1", d1_ready="0",
                    d1_sending="0", d1_offset="0")
        empty = bank_toc(page, None, 1, 10)
        self.assertEqual(empty["ddr"], [])
        self.assertIn("used=0/838 free=838", format_toc(empty))

    def test_clock_modes(self):
        line,data=bank(clock="ticks",events=1)
        h=parse_header(line,1)
        self.archive.commit(io.BytesIO(data),h,3200,0)
        self.assertTrue((self.root/"frm_z1_d1_19700101000000-1.dat").is_file())
        with self.assertRaises(ValueError): parse_header(line,2)
        with self.assertRaises(ValueError): parse_header(line.replace("clock=ticks","clock=posix"),1)
        with self.assertRaises(ValueError): parse_header(line.replace("bytes=3200","bytes=6400"),1)


if __name__=="__main__":
    unittest.main()
