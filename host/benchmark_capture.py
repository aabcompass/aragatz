#!/usr/bin/env python3
"""Benchmark periodic COUNTER capture on d1 with the Aragatz v3 DDR ring."""
import argparse
from concurrent.futures import ThreadPoolExecutor, wait
from contextlib import closing
import csv
from datetime import datetime, timezone
from pathlib import Path
import sqlite3
import sys
import threading
import time
import uuid

from board_protocol import request
from check_max_event import GEN, configure, wait_for
from check_trigger_gaps import audit_archive
from science import Archive, NetworkError, data_port, receive


FRAME_HZ = 400_000  # 200 MHz x 24/125, 96 words per frame
EVENT_BYTES = 128 + 4 * 768
CAP = dict(N_FRAMES=4, N_PREV=2, TRIGGER_ENABLE=1)
RING_FIELDS = ("total", "used", "free", "ready", "sending", "crc", "faulted",
               "head", "active", "next", "bank_bytes")
STAT_FIELDS = ("accepted", "missed", "fragments", "fifo_overflows", "axi_errors",
               "ps_bank_stalls")


def options():
    p = argparse.ArgumentParser(description=__doc__,
        formatter_class=argparse.ArgumentDefaultsHelpFormatter)
    p.add_argument("--board", default="192.168.7.10", help="Bench board IPv4 address")
    p.add_argument("--periods", type=int, nargs="+", default=[56], metavar="P",
                   help="Trigger periods in frames, in test order, e.g. 64 56 48")
    p.add_argument("--duration", type=float, default=120, help="Acquisition seconds per period")
    p.add_argument("--interval", type=float, default=5, help="Seconds between DDR samples")
    p.add_argument("--events-per-bank", type=int, default=1000, help="Events per DDR slot")
    p.add_argument("--max-file-bytes", type=int, default=3200000,
                   help="File rotation limit in bytes, at least one 3200-byte event")
    p.add_argument("--verify-counter", action="store_true",
                   help="Also verify every COUNTER word before ACK (affects throughput)")
    p.add_argument("--out", type=Path, default=Path("benchmarks"),
                   help="Parent for a new timestamped session with a CSV summary")
    args = p.parse_args()
    if not 0.1 <= args.duration < (2**32 - GEN["TRIG_FIRST"]) / FRAME_HZ:
        p.error("duration must be at least 0.1 s and fit one 32-bit frame schedule")
    if not 0 < args.interval < float("inf"):
        p.error("interval must be positive and finite")
    if not 0 < args.events_per_bank * EVENT_BYTES <= 128 << 20:
        p.error("events-per-bank must fit one 128 MiB bank")
    if args.max_file_bytes < EVENT_BYTES:
        p.error("max-file-bytes must be at least 3200")
    if any(not 1 <= period <= 0xffffffff for period in args.periods):
        p.error("periods must be positive 32-bit integers")
    return args


def idle(state):
    return state["enabled"] == "0" and state["active"] == "-1" and state["stop_pending"] == "0"


def preflight(call):
    info = call("info")
    if info["board"] != "1" or info["protocol"] != "2" or not info["firmware"].startswith("control-3."):
        raise ValueError(f"Expected control-3.x with protocol 2, got {info}")
    if int(call("gen", "status")["STATUS"]) & 1:
        raise ValueError("Generator already running")
    for number in range(1, int(info["channels"]) + 1):
        state = call("capture", number, "status")
        if not idle(state):
            raise ValueError(f"d{number} is busy")
        if number == 1 and (int(state["fault"]) or int(state["errors"])):
            raise ValueError(f"d1 has a pending fault: {state}")
    if int(call("ddr", "status", 1)["d1_used"]):
        raise ValueError("d1 holds data. Drain the previous run before benchmarking.")
    return info


class Reader:
    """One worker owns the SQLite connection and the data socket for this run."""

    def __init__(self, args, folder, run):
        self.args = args
        self.folder = folder
        self.run = run
        self.done = threading.Event()
        self.acked = 0
        self.rx_seconds = 0.0
        self.retries = 0

    def check_bank(self, header, stream):
        if (header["run"] != self.run or header["frames"] != CAP["N_FRAMES"]
                or header["prev"] != CAP["N_PREV"] or header["triggers"] != 1
                or header["events"] > self.args.events_per_bank):
            raise ValueError(f"Unexpected bank, withholding ACK: {header}")

    def read(self):
        with closing(Archive(self.folder)) as archive:
            failures = 0
            while not self.done.is_set():
                try:
                    result = receive(self.args.board, 5003, 15, 1, archive,
                                     self.args.max_file_bytes, self.args.verify_counter,
                                     check_bank=self.check_bank)
                except NetworkError as exc:
                    self.retries += 1
                    failures += 1
                    if failures >= 3:
                        raise
                    print(f"Reader retry: {exc}", file=sys.stderr, flush=True)
                    self.done.wait(1)
                    continue
                failures = 0
                if result is None:
                    self.done.wait(0.1)
                    continue
                header, _, elapsed = result
                self.acked += header["bytes"]
                self.rx_seconds += elapsed


def capture_stats(call):
    stats = call("capture", 1, "stats")
    return {key: int(stats[key]) for key in STAT_FIELDS}


def sample(call, reader, start):
    ring = call("ddr", "status", 1)
    row = dict(seconds=round(time.monotonic() - start, 6), ack_bytes=reader.acked)
    row.update({name: int(ring["d1_" + name]) for name in RING_FIELDS})
    row.update(capture_stats(call))
    return row


def monitor(call, reader, worker, start, args):
    rows = []
    step = min(args.interval, args.duration / 2)
    due = 0.0
    with (reader.folder / "ddr.csv").open("x", newline="") as out:
        while True:
            delay = start + due - time.monotonic()
            if wait([worker], timeout=max(0, delay)).done:
                worker.result()
                raise ValueError("Reader exited early")
            row = sample(call, reader, start)
            if not rows:
                writer = csv.DictWriter(out, fieldnames=row)
                writer.writeheader()
            writer.writerow(row)
            out.flush()
            rows.append(row)
            print(f"  {row['seconds']:7.2f}s  used={row['used']}/{row['total']} "
                  f"ready={row['ready']}  fragments={row['fragments']} "
                  f"stalls={row['ps_bank_stalls']}", flush=True)
            if row["faulted"] or row["fifo_overflows"] or row["axi_errors"]:
                raise ValueError(f"Capture error: {row}")
            if row["seconds"] >= args.duration:
                return rows
            due = min(args.duration, due + step)
            if due < args.duration and due <= row["seconds"]:
                due = min(args.duration, row["seconds"] + step)


def stop_and_drain(call, reader, worker, generator_requested):
    current = call("capture", 1, "status")
    if current["run"] != reader.run:
        if generator_requested:
            raise ValueError(f"Capture ownership changed: {current}")
        return  # START was rejected before this run owned d1.
    if not idle(current):
        call("capture", 1, "stop")

    # Keep the source running until Capture can finish the last TLAST.
    def stopped():
        s = call("capture", 1, "status")
        if s["run"] != reader.run:
            raise ValueError(f"Capture ownership changed: {s}")
        return s if idle(s) else None

    final = wait_for("Capture STOP", stopped, timeout=10)
    if generator_requested:
        call("gen", "stop")
    if int(final["fault"]) or int(final["errors"]):
        raise ValueError(f"Capture fault: {final}")
    stats = capture_stats(call)
    generated = int(call("gen", "stats")["ALG_COUNT"])
    print(f"  STOP  fragments={stats['fragments']}  draining d1...", flush=True)

    remaining = None
    while True:
        if worker.done():
            worker.result()
        ring = call("ddr", "status", 1)
        if int(ring["d1_faulted"]):
            raise ValueError(f"Quarantined bank: {ring}")
        used = int(ring["d1_used"])
        if not used:
            break
        if remaining is None or used < remaining:
            remaining = used
            deadline = time.monotonic() + 120
        if time.monotonic() >= deadline:
            raise TimeoutError(f"DDR drain stalled with {used} occupied banks")
        time.sleep(0.1)
    stats["partial"] = int(final["partial"])
    return stats, generated


def acquire(call, reader, worker, args):
    def armed():
        s = call("capture", 1, "status")
        if s["run"] != reader.run or int(s["fault"]) or int(s["errors"]) or not int(s["enabled"]):
            raise ValueError(f"Capture failed to start: {s}")
        return int(s["accepted"]) == 1

    generator_requested = False
    try:
        call("capture", 1, "start", reader.run)
        wait_for("Capture START", armed, timeout=10)
        if worker.done():
            worker.result()
        generator_requested = True
        try:
            call("gen", "start")
        except ValueError:
            generator_requested = False  # Explicit rejection, e.g. another owner.
            raise
        start = time.monotonic()
        rows = monitor(call, reader, worker, start, args)
    finally:
        final = stop_and_drain(call, reader, worker, generator_requested)
    stats, generated = final
    return rows, stats, generated


def run_period(call, args, folder, period, run):
    configure(call, dict(GEN, TRIG_PERIOD=period), "gen")
    configure(call, dict(CAP, N_FRAGMENTS=args.events_per_bank), "capture", 1)
    call("gen", "clear-stats")
    call("capture", 1, "clear-stats")
    reader = Reader(args, folder, run)
    with ThreadPoolExecutor(max_workers=1) as pool:
        worker = pool.submit(reader.read)
        try:
            rows, stats, generated = acquire(call, reader, worker, args)
        finally:
            reader.done.set()
        worker.result()

    audit = audit_archive(folder, run, first=GEN["TRIG_FIRST"], period=period,
                          generated=generated, expect_events=stats["fragments"])
    return measurement(args, period, reader, rows, stats, generated, audit)


def measurement(args, period, reader, rows, stats, generated, audit):
    """Use samples taken before STOP for throughput and queue growth."""
    last = rows[-1]
    first = rows[1] if len(rows) >= 3 else rows[0]
    growth = last["used"] - first["used"]
    missing = audit["missing_within"] + audit["missing_between"] + audit["before_first"]
    status = "PASS"
    if stats["fifo_overflows"] or stats["axi_errors"]:
        status = "ERROR"
    elif stats["accepted"] != audit["events"] + stats["partial"]:
        status = "COUNT"
    elif missing or stats["missed"]:
        status = "GAPS"
    elif stats["ps_bank_stalls"]:
        status = "STALL"
    elif growth > 2:
        status = "BACKLOG"
    elif reader.acked != audit["bytes"]:
        status = "ACK_LOST"
    elif not last["ack_bytes"]:
        status = "SHORT"

    return dict(period=period, result=status, target_Hz=round(FRAME_HZ / period, 3),
                target_MB_s=round(FRAME_HZ * EVENT_BYTES / period / 1e6, 3),
                ack_MB_s=round(last["ack_bytes"] / last["seconds"] / 1e6, 3),
                rx_MB_s=round(reader.acked / reader.rx_seconds / 1e6, 3) if reader.rx_seconds else 0,
                used_first=first["used"], used_peak=max(row["used"] for row in rows),
                used_last=last["used"], seconds=last["seconds"], run=reader.run,
                events_per_bank=args.events_per_bank, max_file_bytes=args.max_file_bytes,
                verify_counter=args.verify_counter, retries=reader.retries, generated=generated,
                after_last=generated - audit["scheduled"] - audit["before_first"],
                **stats, **audit)


def summary(results):
    print("\nPeriod   Target Hz   Target MB/s   ACK MB/s    RX MB/s   DDR first/peak/end    Events    Gaps  Stalls  Result")
    for row in results:
        used = f"{row['used_first']}/{row['used_peak']}/{row['used_last']}"
        missing = row["before_first"] + row["missing_within"] + row["missing_between"]
        print(f"{row['period']:6}  {row['target_Hz']:10.1f}  {row['target_MB_s']:11.2f} "
              f"{row['ack_MB_s']:10.2f} "
              f"{row['rx_MB_s']:10.2f} {used:>20} {row['events']:9} {missing:7} "
              f"{row['ps_bank_stalls']:7}  {row['result']}")


def benchmark(args, call):
    info = preflight(call)
    old_gen = call("gen", "config")
    old = call("capture", 1, "config")
    old_cap = dict(N_FRAMES=old["frames"], N_PREV=old["prev"],
                   N_FRAGMENTS=old["events"], TRIGGER_ENABLE=old["triggers"])
    session = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ") + "-" + uuid.uuid4().hex[:8]
    root = args.out.resolve() / session
    root.mkdir(parents=True)
    print(f"{info['firmware']} d1  verify_counter={args.verify_counter}  {root}", flush=True)
    results = []
    with (root / "summary.csv").open("x", newline="") as out:
        try:
            if old_gen["PAUSE"] == "1":
                call("gen", "resume")
            for period in args.periods:
                if results:
                    preflight(call)
                run = uuid.uuid4().hex
                folder = root / f"p{period}-{run}"
                folder.mkdir()
                print(f"\nPeriod {period}  run={run}  {folder}", flush=True)
                row = run_period(call, args, folder, period, run)
                row.update(board=args.board, firmware=info["firmware"])
                if not results:
                    writer = csv.DictWriter(out, fieldnames=row)
                    writer.writeheader()
                writer.writerow(row)
                out.flush()
                results.append(row)
                print(f"Period {period}: {row['result']}", flush=True)
        finally:
            if results:
                summary(results)
                print(root / "summary.csv")
            if idle(call("capture", 1, "status")) and not (int(call("gen", "status")["STATUS"]) & 1):
                configure(call, {k: old_gen[k] for k in GEN}, "gen")
                if old_gen["PAUSE"] == "1":
                    call("gen", "pause")
                configure(call, old_cap, "capture", 1)
            else:
                print("Board busy. Check Capture and generator status before restoring settings.",
                      file=sys.stderr)
    return int(any(row["result"] != "PASS" for row in results))


def main():
    args = options()

    def call(*tokens):
        try:
            return request(args.board, 5002, 5, tokens)
        except (OSError, EOFError):
            # A lost START response may already have armed the hardware.
            if "start" in tokens:
                raise
            return request(args.board, 5002, 5, tokens)

    with data_port(args.board, 5003, benchmark=True):
        return benchmark(args, call)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(130)
    except (OSError, EOFError, ValueError, KeyError, NetworkError, sqlite3.Error) as exc:
        sys.exit(f"FAIL: {exc}")
