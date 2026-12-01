#!/usr/bin/env python3
"""Aragatz raw TCP client and capture verifier (Python 3.8+, standard library)."""
import argparse
import json
import math
import os
from pathlib import Path
import socket
import statistics
import struct
import sys
import tempfile
import time
import zlib

CONTROL = struct.Struct("!4sHHII")
PREFIX = struct.Struct("!4sHH")
HEADER_FIELDS = struct.Struct("!14I")
HEADER_SIZE = PREFIX.size + HEADER_FIELDS.size
KEYS = ("id fragments frames prev first period word preamble frame_bytes "
        "payload_bytes status crc32 timestamp_hi timestamp_lo").split()
PREAMBLE = struct.Struct("<16Q")
FRAME = struct.Struct("<96Q")
NEW, READ, PASS, FAIL = 1, 2, 3, 4
RELEASED, RETAINED, ERROR = 0x8001, 0x8002, 0x80ff
REASONS = {1: "invalid command", 2: "capture occupied; use --read",
           3: "no matching capture", 4: "capture hardware fault; inspect UART"}


def receive_into(sock, dest):
    view = memoryview(dest)
    while view:
        count = sock.recv_into(view, min(len(view), 65536))
        if not count:
            raise EOFError(f"peer closed with {len(view)} bytes outstanding")
        view = view[count:]


def exact(sock, size):
    data = bytearray(size)
    receive_into(sock, data)
    return data


def control(sock, op, capture_id, value=0):
    sock.sendall(CONTROL.pack(b"ARGC", 1, op, capture_id, value))


def header(sock, read_id):
    prefix = exact(sock, PREFIX.size)
    magic, version, field = PREFIX.unpack(prefix)
    if magic == b"ARGC" and version == 1 and field == ERROR:
        capture_id, reason = struct.unpack("!II", exact(sock, 8))
        raise ValueError(f"board: {REASONS.get(reason, reason)} (id={capture_id})")
    if (magic, version, field) != (b"ARGD", 1, HEADER_SIZE):
        raise ValueError("unrecognized transfer header")
    h = dict(zip(KEYS, HEADER_FIELDS.unpack(exact(sock, HEADER_FIELDS.size))))
    if h["id"] == 0 or (read_id and h["id"] != read_id):
        raise ValueError("unexpected capture id")
    layout = (h["fragments"], h["frames"], h["prev"], h["first"],
              h["period"], h["word"], h["preamble"], h["frame_bytes"])
    if layout != (16, 80, 4, 128, 128, 47, PREAMBLE.size, FRAME.size):
        raise ValueError(f"unexpected COUNTER profile {layout}")
    size = h["fragments"] * (h["preamble"] + h["frames"] * h["frame_bytes"])
    if h["payload_bytes"] != size or size > 1 << 20:
        raise ValueError("invalid payload extent")
    if (h["status"] & 0x191f) != 6:
        raise ValueError(f"unclean Capture END status 0x{h['status']:08x}")
    return h


def verify(data, h):
    if len(data) != h["payload_bytes"]:
        raise ValueError(f"file size {len(data)}, expected {h['payload_bytes']}")
    crc = zlib.crc32(data)
    if crc != h["crc32"]:
        raise ValueError(f"CRC32 0x{crc:08x}, expected 0x{h['crc32']:08x}")
    offset = 0
    last_ts = None
    for fragment in range(h["fragments"]):
        trigger = h["first"] + fragment * h["period"]
        words = PREAMBLE.unpack_from(data, offset)
        ts = words[1]
        if last_ts is not None and ts <= last_ts:
            raise ValueError(f"fragment {fragment}: timestamp did not increase")
        last_ts = ts
        expected = ((fragment << 32) | 0xc0dec035, ts, (0x54524752 << 32) | trigger,
                    0x5566778811223344, 0, 0, 0) + (0x1234567812345678,) * 9
        if words != expected:
            index = next(i for i in range(16) if words[i] != expected[i])
            raise ValueError(f"fragment {fragment}, preamble word {index}: "
                             f"0x{words[index]:016x}, expected 0x{expected[index]:016x}")
        offset += PREAMBLE.size
        for frame in range(h["frames"]):
            frame_id = trigger - h["prev"] + frame
            for index, word in enumerate(FRAME.unpack_from(data, offset)):
                wanted = (frame_id << 32) | index
                if word != wanted:
                    raise ValueError(f"fragment {fragment}, frame {frame}, word {index}: "
                                     f"0x{word:016x}, expected 0x{wanted:016x}")
            offset += FRAME.size
    if last_ts != (h["timestamp_hi"] << 32 | h["timestamp_lo"]):
        raise ValueError("final DDR timestamp disagrees with Capture registers")


def receipt(sock, op, capture_id, value):
    actual = CONTROL.unpack(exact(sock, CONTROL.size))
    if actual != (b"ARGC", 1, op, capture_id, value):
        raise ValueError(f"unexpected receipt {actual!r}")


def capture_once(args):
    # Allocate before requesting the capture. Disk and pattern checks follow RX.
    buffer = bytearray(1 << 20)
    with socket.create_connection((args.board, args.port), args.timeout) as sock:
        t0 = time.perf_counter_ns()
        control(sock, NEW if args.read is None else READ, args.read or 0)
        h = header(sock, args.read)
        start_rx = time.perf_counter_ns()
        payload = memoryview(buffer)[:h["payload_bytes"]]
        receive_into(sock, payload)
        end_rx = time.perf_counter_ns()
        capture_id = h["id"]
        run = Path(tempfile.mkdtemp(prefix=f"capture-{capture_id:08x}-", dir=args.out))
        raw, meta = run / "capture.bin", run / "capture.json"
        rx_s, request_s = (end_rx - start_rx) / 1e9, (end_rx - t0) / 1e9
        report = dict(h, protocol_version=1, board=args.board, port=args.port,
                      request="new" if args.read is None else "read",
                      rx_seconds=rx_s, request_to_last_byte_seconds=request_s,
                      rx_MB_s=len(payload) / rx_s / 1e6,
                      rx_Mbit_s=len(payload) * 8 / rx_s / 1e6,
                      request_MB_s=len(payload) / request_s / 1e6,
                      verified=False, release_confirmed=False)
        try:
            raw.write_bytes(payload)
            verify(raw.read_bytes(), h)
        except (ValueError, OSError) as exc:
            report["error"] = str(exc)
            try:
                control(sock, FAIL, capture_id)
                receipt(sock, RETAINED, capture_id, 0)
            finally:
                meta.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
            raise
        report["verified"] = True
        meta.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        control(sock, PASS, capture_id, h["crc32"])
        receipt(sock, RELEASED, capture_id, h["crc32"])
        report["request_to_release_seconds"] = (time.perf_counter_ns() - t0) / 1e9
        report["release_confirmed"] = True
        meta.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(f"id={capture_id} CRC32={h['crc32']:08x} PASS  "
              f"RX {report['rx_MB_s']:.2f} MB/s ({report['rx_Mbit_s']:.1f} Mbit/s), "
              f"request to last byte {request_s * 1000:.2f} ms  {run}")
        return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="action", required=True)
    for name in ("echo", "capture"):
        cmd = sub.add_parser(name)
        cmd.add_argument("board")
        cmd.add_argument("--port", type=int, default=7 if name == "echo" else 5001)
        cmd.add_argument("--timeout", type=float, default=10.0, help="socket timeout in seconds")
        if name == "capture":
            cmd.add_argument("--read", type=lambda x: int(x, 0), nargs="?", const=0,
                             metavar="ID", help="retrieve retained capture (zero = current)")
            cmd.add_argument("--repeat", type=int, default=1)
            cmd.add_argument("--out", type=Path, default=Path("captures"))
    args = parser.parse_args()
    if not 0 < args.port < 65536 or not math.isfinite(args.timeout) or args.timeout <= 0:
        parser.error("invalid port or timeout")
    if args.action == "echo":
        with socket.create_connection((args.board, args.port), args.timeout) as sock:
            probe = os.urandom(256)
            sock.sendall(probe)
            if exact(sock, len(probe)) != probe:
                raise ValueError("echo data mismatch")
            print(f"echo PASS, {len(probe)} bytes on TCP {args.port}")
        return
    if args.repeat < 1 or (args.read is not None and
                           (args.repeat != 1 or not 0 <= args.read <= 0xffffffff)):
        parser.error("--repeat must be positive; --read takes one uint32 ID and one run")
    args.out.mkdir(parents=True, exist_ok=True)
    wall_start = time.perf_counter()
    reports = [capture_once(args) for _ in range(args.repeat)]
    wall_seconds = time.perf_counter() - wall_start
    total = sum(r["payload_bytes"] for r in reports)
    rates = [r["rx_MB_s"] for r in reports]
    print(f"{len(reports)} verified, {total} bytes; RX aggregate "
          f"{total / sum(r['rx_seconds'] for r in reports) / 1e6:.2f} MB/s, "
          f"median {statistics.median(rates):.2f}, min {min(rates):.2f}, max {max(rates):.2f}; "
          f"request through RX {total / sum(r['request_to_last_byte_seconds'] for r in reports) / 1e6:.2f} MB/s; "
          f"verified to disk over all runs {total / wall_seconds / 1e6:.2f} MB/s")


if __name__ == "__main__":
    try:
        main()
    except (OSError, EOFError, ValueError) as error:
        sys.exit(f"FAIL: {error}")
