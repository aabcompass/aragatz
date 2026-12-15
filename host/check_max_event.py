#!/usr/bin/env python3
"""Capture and verify exactly one maximum-length COUNTER event on d1."""
import argparse
from contextlib import closing
from pathlib import Path
import sqlite3
import struct
import sys
import time
import uuid

from bank_toc import decode_page
from board_protocol import CAP_MAX_FRAMES, request
from science import Archive, NetworkError, receive

TRIGGER = 128
WORD = 47
SIZE = 128 + CAP_MAX_FRAMES * 768
GEN = dict(MODE=0, FRAME_WORDS=96, RATE_NUM=24, RATE_DEN=125, TRIG_MODE=1,
           TRIG_FIRST=TRIGGER, TRIG_PERIOD=0, TRIG_WORD=WORD, EXT_WIDTH=4)


def wait_for(label, probe, timeout=30):
    deadline = time.monotonic() + timeout
    while True:
        result = probe()
        if result:
            return result
        if time.monotonic() >= deadline:
            raise TimeoutError(f"Timed out waiting for {label}")
        time.sleep(0.05)


def banks(call):
    rings, rows = decode_page(call("ddr", "banks", 1))
    if "d1" not in rings and {row["bank"] for row in rows} != {"d1A", "d1B"}:
        raise ValueError("Missing d1 bank information")
    return rows


def configure(call, settings, *device):
    fields = [item for pair in settings.items() for item in pair]
    call(*device, "configure", *fields)


def counters(call):
    capture = call("capture", 1, "stats")
    return {key: int(capture[key]) for key in
            ("accepted", "missed", "fragments", "fifo_overflows", "axi_errors")}


def check_result(call, bank, before, alg_before):
    after = counters(call)
    delta = {}
    for key in before:
        width = 48 if key in ("accepted", "missed") else 32
        delta[key] = (after[key] - before[key]) % (1 << width)
    delta["generated"] = (int(call("gen", "stats")["ALG_COUNT"]) - alg_before) % (1 << 32)
    print("Counter deltas", delta, flush=True)
    expected = dict(accepted=1, missed=0, fragments=1, fifo_overflows=0, axi_errors=0, generated=1)
    if delta != expected:
        raise ValueError(f"Unexpected counters, expected {expected}")
    base = int(bank["base"], 0)
    registers = dict(LAST_STATUS=1, LAST_ADDR=base, LAST_FRAMES=CAP_MAX_FRAMES, LAST_BYTES=SIZE)
    for name, value in registers.items():
        observed = int(call("reg", "read", "d1", name)["value"], 0)
        if observed != value:
            raise ValueError(f"{name}={observed}, expected {value}")
    if bank["events"] != 1 or bank["bytes"] != SIZE:
        raise ValueError(f"Unexpected bank extent: {bank}")
    print(f"DDR 0x{base:08x}..0x{base+SIZE-1:08x} LAST_STATUS=COMPLETE", flush=True)


def take_event(call, run, prev=64):
    info = call("info")
    print(f"Firmware {info['firmware']}, protocol {info['protocol']}", flush=True)
    if info["protocol"] != "2" or info["firmware"] in ("control-2", "control-2.1"):
        raise ValueError("Load control-2.2 or later for maximum-length events")
    if int(call("gen", "status")["STATUS"]) & 1:
        raise ValueError("Generator already running. Stop the previous acquisition first.")
    for channel in range(1, int(info["channels"]) + 1):
        state = call("capture", channel, "status")
        if state["enabled"] != "0" or state["active"] != "-1" or state["stop_pending"] != "0":
            raise ValueError(f"d{channel} is busy: {state}")
        if channel == 1 and (int(state["fault"]) or int(state["errors"])):
            raise ValueError(f"d1 has a pending error: {state}")
    if any(b["state"] != "free" for b in banks(call)):
        raise ValueError("d1 banks occupied. Inspect 'aragatz ddr toc' and drain existing data first.")
    old_gen = call("gen", "config")
    old = call("capture", 1, "config")
    old_cap = dict(N_FRAMES=old["frames"], N_PREV=old["prev"],
                   N_FRAGMENTS=old["events"], TRIGGER_ENABLE=old["triggers"])
    before = counters(call)
    alg_before = int(call("gen", "stats")["ALG_COUNT"])

    def status():
        s = call("capture", 1, "status")
        if s["run"] != run or int(s["fault"]) or int(s["errors"]):
            raise ValueError(f"Unexpected Capture state: {s}")
        return s

    def completed():
        for b in banks(call):
            if b["run"] == run and b["state"] in ("crc", "ready"):
                return b
        if status()["enabled"] != "1":
            raise ValueError("Capture stopped before completing the event")

    def stopped():
        s = call("capture", 1, "status")
        if s["enabled"] == "0" and s["stop_pending"] == "0" and s["active"] == "-1":
            return s

    configure(call, GEN, "gen")
    try:
        if old_gen["PAUSE"] == "1":
            call("gen", "resume")
        capture = dict(N_FRAMES=CAP_MAX_FRAMES, N_PREV=prev, N_FRAGMENTS=1, TRIGGER_ENABLE=1)
        configure(call, capture, "capture", 1)
        generator_requested = False
        try:
            call("capture", 1, "start", run)
            # FILL needs input frames before it can progress to WAIT.
            wait_for("Capture START", lambda: status()["accepted"] == "1")
            print(f"d1 armed, run={run}, frames={CAP_MAX_FRAMES}, prev={prev}", flush=True)
            started = time.monotonic()
            generator_requested = True
            call("gen", "start")
            bank = wait_for("one completed event", completed)
            print(f"{bank['bank']} seq={bank['seq']} events={bank['events']} bytes={bank['bytes']} "
                  f"start_to_observed_completion_s={time.monotonic()-started:.3f}", flush=True)
        finally:
            # The PS can already be arming the other bank. Keep supplying TLAST
            # until STOP completes. A trigger period of zero prevents a second event.
            if call("capture", 1, "status")["run"] == run:
                call("capture", 1, "stop")
                wait_for("Capture STOP", stopped, timeout=5)
                if generator_requested:
                    call("gen", "stop")
    finally:
        idle = stopped()
        if idle and not (int(call("gen", "status")["STATUS"]) & 1):
            configure(call, {key: old_gen[key] for key in GEN}, "gen")
            if old_gen["PAUSE"] == "1":
                call("gen", "pause")
            if idle["state"] in ("0", "6"):
                configure(call, old_cap, "capture", 1)

    status()
    check_result(call, bank, before, alg_before)

    def ready():
        current = [b for b in banks(call) if b["state"] != "free"]
        if len(current) != 1 or (current[0]["run"], current[0]["seq"]) != (run, bank["seq"]):
            raise ValueError(f"Bank ownership changed: {current}")
        return current[0]["state"] == "ready"

    wait_for("bank CRC", ready)
    return bank


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--board", default="192.168.7.10", help="Board address (default: %(default)s)")
    parser.add_argument("--out", type=Path, default=Path("max-event"),
                        help="Parent directory for a fresh run directory (default: %(default)s)")
    parser.add_argument("--prev", type=int, default=64, metavar="P",
                        help="Full frames before trigger frame 128 (0..64, default: %(default)s)")
    parser.add_argument("--progress", action="store_true",
                        help="Show received bytes, verification, disk and ACK stages on stderr")
    parser.add_argument("--timeout", type=float, default=120,
                        help="Timeout per data socket operation in seconds (default: %(default)s)")
    args = parser.parse_args()
    if not 0 <= args.prev <= 64:
        parser.error("--prev must be between 0 and 64")
    if not 0 < args.timeout < float("inf"):
        parser.error("--timeout must be positive and finite")

    def call(*tokens):
        return request(args.board, 5002, 5, tokens)

    run = uuid.uuid4().hex
    path = args.out / run

    def check_bank(header, stream):
        expected = dict(run=run, seq=bank["seq"], channel=1, frames=CAP_MAX_FRAMES,
                        events=1, prev=args.prev, bytes=SIZE, triggers=1)
        if any(header[k] != value for k, value in expected.items()):
            raise ValueError(f"Unexpected data header: {header}")
        stream.seek(16)
        trigger, = struct.unpack("<Q", stream.read(8))
        if trigger != (0x54524752 << 32 | TRIGGER):
            raise ValueError(f"Unexpected trigger data: {trigger:#018x}")

    def report(message):
        print(f"[{time.monotonic()-started:8.2f}s] {message}", file=sys.stderr, flush=True)

    with closing(Archive(path)) as archive:
        bank = take_event(call, run, args.prev)
        print("Reading the completed bank and checking every COUNTER word...", flush=True)
        started = time.monotonic()
        result = receive(args.board, 5003, args.timeout, 1, archive, SIZE, True,
                         check_bank=check_bank, progress=report if args.progress else None)
    if result is None:
        raise ValueError("The completed bank was unavailable")
    header, _, rx_time = result
    elapsed = time.monotonic() - started
    files = list(path.glob("*.dat"))
    if len(files) != 1 or files[0].stat().st_size != SIZE:
        raise ValueError(f"Expected one {SIZE}-byte .dat file in {path}")
    if any(b["state"] != "free" for b in banks(call)):
        raise ValueError("Expected the d1 queue to be empty after ACK")
    first = TRIGGER - args.prev
    print(f"PASS frames={first}..{first+CAP_MAX_FRAMES-1} trigger_frame={TRIGGER} "
          f"words={CAP_MAX_FRAMES*96} CRC32={header['crc']:08x} ACK=OK banks=free")
    print(f"RX {SIZE/rx_time/1e6:.2f} MB/s, read through disk and ACK {SIZE/elapsed/1e6:.2f} MB/s")
    print(files[0].resolve())


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        sys.exit(130)
    except (OSError, EOFError, ValueError, KeyError, NetworkError, sqlite3.Error) as exc:
        sys.exit(f"FAIL: {exc}")
