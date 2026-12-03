"""Loopback tests for the bank reader, durable ACKs and file rotation."""
import io
from pathlib import Path
import socket
import struct
import tempfile
import threading
import unittest
import zlib

from science import Archive, NetworkError, parse_header, receive


def bank(channel=1, seq=1, events=3, clock="posix"):
    stride=3200
    payload=bytearray()
    for i in range(events):
        pre=(i<<32|0xc0dec035, (1792635714+i)<<32|12, 0x5452475200000080+i,
             0x5566778811223344,0,0,0)+(0x1234567812345678,)*9
        payload+=struct.pack("<16Q",*pre)
        for f in range(4): payload+=struct.pack("<96Q",*((128+i+f)<<32|w for w in range(96)))
    line=(f"BANK v=2 board=1 channel={channel} run={'a'*32} seq={seq} bytes={stride*events} "
          f"events={events} frames=4 prev=0 triggers=1 crc={zlib.crc32(payload)} clock={clock} "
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

    def transfer(self,line,payload,mode="ok",limit=6500):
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
                return receive("127.0.0.1",listener.getsockname()[1],3,7,self.archive,limit,True)
            finally:
                t.join(5)
                self.assertFalse(t.is_alive())
                if errors: raise errors[0]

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
