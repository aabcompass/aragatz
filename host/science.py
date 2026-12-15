"""Receive and commit whole Aragatz events into bounded, per-channel science files."""
import contextlib
import datetime
import fcntl
import json
import os
from pathlib import Path
import re
import socket
import sqlite3
import struct
import tempfile
import time
import zlib
from board_protocol import CAP_MAX_FRAMES, read_line, fields

FRAME = struct.Struct("<96Q")
CHUNK = 65536
MAX_BANK = 128 << 20


@contextlib.contextmanager
def data_port(board, port, *, benchmark=False):
    """Keep local readers from consuming the benchmark's banks."""
    host = socket.gethostbyname(board)
    path = Path(tempfile.gettempdir()) / f"aragatz-{os.getuid()}-{host}-{port}.lock"
    with path.open("a") as lock:
        mode = fcntl.LOCK_EX if benchmark else fcntl.LOCK_SH
        try:
            fcntl.flock(lock, mode | fcntl.LOCK_NB)
        except BlockingIOError:
            raise ValueError(f"{host}:{port} in use by a local reader or benchmark") from None
        yield


def parse_header(line, mask):
    h = fields(line, "BANK")
    for key in ("v","board","channel","seq","bytes","events","frames","prev","triggers","crc","gtu_ns"):
        h[key] = int(h[key])
    if (h["v"] != 2 or h["board"] != 1 or h["channel"] not in (1,2,3) or
        not mask & (1 << (h["channel"]-1)) or not re.fullmatch("[0-9a-f]{32}",h["run"]) or
        not 0 <= h["seq"] <= 0x7fffffffffffffff or not 0 <= h["crc"] <= 0xffffffff or
        not 2 <= h["frames"] <= CAP_MAX_FRAMES or not 0 <= h["prev"] <= min(64,h["frames"]-1) or
        not 1 <= h["triggers"] <= 7 or h["clock"] not in ("ticks","posix") or
        (h["clock"]=="posix" and h["gtu_ns"]<=0)):
        raise ValueError("unsupported bank metadata")
    h["stride"] = 128 + h["frames"]*768
    if not 0 < h["events"]*h["stride"] == h["bytes"] <= MAX_BANK:
        raise ValueError("invalid bank extent")
    return h


class NetworkError(Exception):
    pass


@contextlib.contextmanager
def network_io(stage):
    try:
        yield
    except (OSError, EOFError) as exc:
        raise NetworkError(f"{stage}: {exc}") from exc


def chunks(stream, length):
    while length:
        data=stream.read(min(length,CHUNK))
        if not data: raise EOFError(f"{length} bytes missing")
        length-=len(data)
        yield data


def verify(stream,h,counter):
    stream.seek(0)
    for index in range(h["events"]):
        pre=struct.unpack("<16Q",stream.read(128))
        if pre[0] != (index<<32 | 0xc0dec035):
            raise ValueError(f"invalid header for event {index}")
        if pre[3:7] != (0x5566778811223344,0,0,0) or pre[7:] != (0x1234567812345678,)*9:
            raise ValueError(f"invalid auxiliary or reserved header words for event {index}")
        if counter:
            if h["triggers"]!=1 or pre[2]>>32 != 0x54524752:
                raise ValueError("COUNTER verification requires algorithmic generator triggers")
            trigger=pre[2]&0xffffffff
            for i in range(h["frames"]):
                first=((trigger-h["prev"]+i)&0xffffffff)<<32
                if any(word!=first+j for j,word in enumerate(FRAME.unpack(stream.read(768)))):
                    raise ValueError(f"COUNTER mismatch at event {index}, frame {i}")
        else: stream.seek(h["stride"]-128,1)
    stream.seek(0)


class Archive:
    """One writer. Persist reservations before append, file contents before the bank receipt."""
    def __init__(self, path):
        self.path=Path(path)
        self.path.mkdir(exist_ok=True,parents=True)
        self.dirfd=os.open(self.path,os.O_RDONLY|os.O_DIRECTORY)
        try:
            fcntl.flock(self.dirfd,fcntl.LOCK_EX|fcntl.LOCK_NB)
            self.db=sqlite3.connect(self.path/"aragatz.sqlite3")
            self.db.execute("PRAGMA synchronous=FULL")
            self.db.executescript("""
                CREATE TABLE IF NOT EXISTS files(name TEXT PRIMARY KEY, board INTEGER, channel INTEGER,
                    number INTEGER, size INTEGER, UNIQUE(board, channel, number));
                CREATE TABLE IF NOT EXISTS counters(board INTEGER, channel INTEGER, last INTEGER,
                    PRIMARY KEY(board,channel));
                CREATE TABLE IF NOT EXISTS banks(board INTEGER, channel INTEGER, run TEXT, seq INTEGER,
                    metadata TEXT, parts TEXT, PRIMARY KEY(board,channel,run,seq));
            """)
            self.recover()
        except BaseException:
            if hasattr(self,"db"): self.db.close()
            os.close(self.dirfd)
            raise

    def close(self):
        self.db.close()
        os.close(self.dirfd)

    def recover(self):
        with self.db:
            for name,size in list(self.db.execute("SELECT name,size FROM files")):
                path=self.path/name
                if not size:
                    if path.exists(): path.unlink()
                    self.db.execute("DELETE FROM files WHERE name=?", (name,))
                    continue
                actual=path.stat().st_size
                if actual<size: raise OSError(f"{name} is shorter than its committed length")
                if actual>size:
                    with path.open("r+b") as f:
                        f.truncate(size)
                        os.fsync(f.fileno())
            os.fsync(self.dirfd)

    def reserve(self,h,stream,limit,received):
        pair=(h["board"],h["channel"])
        row=self.db.execute("SELECT name,size FROM files WHERE board=? AND channel=? ORDER BY number DESC LIMIT 1",pair).fetchone()
        name,size=row or (None,0)
        if name and size>limit: name=None
        parts=[]
        with self.db:
            index=0
            while index<h["events"]:
                if not name or size+h["stride"]>limit:
                    row=self.db.execute("SELECT last FROM counters WHERE board=? AND channel=?",pair).fetchone()
                    number=(row[0] if row else 0)+1
                    stream.seek(index*h["stride"]+8)
                    raw,=struct.unpack("<Q",stream.read(8))
                    utc=raw>>32 if h["clock"]=="posix" else received
                    stamp=datetime.datetime.fromtimestamp(utc,datetime.timezone.utc).strftime("%Y%m%d%H%M%S")
                    name=f"frm_z{pair[0]}_d{pair[1]}_{stamp}-{number}.dat"
                    if (self.path/name).exists(): raise FileExistsError(name)
                    self.db.execute("INSERT OR REPLACE INTO counters VALUES(?,?,?)",(*pair,number))
                    self.db.execute("INSERT INTO files VALUES(?,?,?,?,0)",(name,*pair,number))
                    size=0
                count=min((limit-size)//h["stride"],h["events"]-index)
                length=count*h["stride"]
                parts.append((name,size,length))
                index+=count
                size+=length
        return parts

    def check_disk(self,parts,h):
        crc=0
        for name,offset,length in parts:
            with (self.path/name).open("rb") as f:
                f.seek(offset)
                for data in chunks(f,length): crc=zlib.crc32(data,crc)
        if crc!=h["crc"]: raise ValueError("on-disk bank CRC mismatch")

    def commit(self,stream,h,limit,received):
        key=tuple(h[k] for k in ("board","channel","run","seq"))
        meta=json.dumps(h,sort_keys=True)
        old=self.db.execute("SELECT metadata,parts FROM banks WHERE board=? AND channel=? AND run=? AND seq=?",key).fetchone()
        if old:
            if old[0]!=meta: raise ValueError("bank ID reused with different metadata")
            self.check_disk(json.loads(old[1]),h)
            return "replayed"
        parts=self.reserve(h,stream,limit,received)
        stream.seek(0)
        with self.db:
            for name,offset,length in parts:
                with (self.path/name).open("r+b" if offset else "x+b") as f:
                    if f.seek(0,2)!=offset: raise OSError("file length changed while recording")
                    for data in chunks(stream,length): f.write(data)
                    f.flush()
                    os.fsync(f.fileno())
                self.db.execute("UPDATE files SET size=? WHERE name=?",(offset+length,name))
            os.fsync(self.dirfd)
            self.check_disk(parts,h)
            self.db.execute("INSERT INTO banks VALUES(?,?,?,?,?,?)",(*key,meta,json.dumps(parts)))
        return "saved"


def receive(board,port,timeout,mask,archive,limit,counter,*,check_bank=None,progress=None):
    with contextlib.ExitStack() as stack:
        with network_io("requesting bank"):
            sock=stack.enter_context(socket.create_connection((board,port),timeout))
            stream=stack.enter_context(sock.makefile("rb"))
            sock.sendall(f"NEXT {mask or 'ALL'}\n".encode())
            line=read_line(stream)
        if line=="EMPTY": return None
        h=parse_header(line,mask or 7)
        if h["stride"]>limit: raise ValueError(f"file limit must fit one event ({h['stride']} bytes)")
        bank = f"d{h['channel']} run={h['run']} seq={h['seq']}"
        if progress:
            progress(f"{bank} RX 0/{h['bytes']} bytes")
        received=time.time()
        with tempfile.TemporaryFile(dir=archive.path) as spool:
            # In diagnostic mode account for short reads even if the peer stalls
            # before filling the first 64 KiB block.
            read = stream.read1 if progress else stream.read
            start=time.monotonic()
            next_update = start
            crc=0
            left=h["bytes"]
            while left:
                try:
                    block = read(min(left, CHUNK))
                    if not block:
                        raise EOFError("connection closed")
                except KeyboardInterrupt:
                    if progress:
                        progress(f"RX interrupted at {h['bytes']-left}/{h['bytes']} bytes")
                    raise
                except (OSError, EOFError) as exc:
                    raise NetworkError(f"{bank} RX {h['bytes']-left}/{h['bytes']} bytes: {exc}") from exc
                left-=len(block)
                spool.write(block)
                crc=zlib.crc32(block,crc)
                if progress and left and time.monotonic() >= next_update:
                    progress(f"RX {h['bytes']-left}/{h['bytes']} bytes")
                    next_update = time.monotonic() + 1
            elapsed=time.monotonic()-start
            if crc!=h["crc"]: raise ValueError("received bank CRC mismatch")
            if progress:
                checks = "headers and COUNTER" if counter else "headers"
                progress(f"RX {h['bytes']}/{h['bytes']} bytes, CRC32 OK, verifying {checks}")
            verify(spool,h,counter)
            if check_bank is not None:
                check_bank(h, spool)
            if progress:
                progress("Verification OK, committing archive and checking on-disk CRC32")
            state=archive.commit(spool,h,limit,received)
        if progress:
            progress(f"Bank {state}, sending ACK and waiting for OK")
        with network_io(f"{bank} {state}, confirming release"):
            sock.sendall(f"ACK {h['run']} {h['seq']} {crc}\n".encode())
            if read_line(stream)!="OK": raise ValueError("bank release not confirmed")
    return h,state,elapsed
