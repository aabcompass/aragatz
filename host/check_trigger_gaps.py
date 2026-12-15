#!/usr/bin/env python3
"""Audit one Aragatz archive run with a single periodic ALG generator start."""

import argparse
from collections import Counter
from contextlib import closing
import json
from pathlib import Path
import sqlite3
import struct
import sys
import zlib


HEADER = struct.Struct("<II8xII")  # Magic, fragment index, skip timestamp, frame, TRGR


def read_frames(root, meta, parts):
    """Follow the index across file rotations, validating the data in bank order."""
    seq = meta["seq"]
    stride = 128 + 768 * meta["frames"]
    size = meta["bytes"]
    if not 2 <= meta["frames"] <= 131072 or meta["triggers"] != 1:
        raise ValueError(f"seq={seq} requires a valid ALG-only capture")
    if not 0 < size <= 128 << 20 or size != meta["events"] * stride:
        raise ValueError(f"seq={seq} inconsistent bank size")

    crc = 0
    index = 0
    block_size = max(1, (1 << 20) // stride) * stride
    for name, offset, length in parts:
        path = (root / name).resolve(strict=True)
        if path.parent != root or path.suffix != ".dat" or offset < 0:
            raise ValueError(f"seq={seq} invalid archive location")
        if length <= 0 or length % stride or index * stride + length > size:
            raise ValueError(f"seq={seq} invalid part length in {name}")
        with path.open("rb") as stream:
            stream.seek(offset)
            remaining = length
            while remaining:
                count = min(remaining, block_size)
                data = stream.read(count)
                if len(data) != count:
                    raise ValueError(f"seq={seq} truncated data in {name}")
                crc = zlib.crc32(data, crc)
                for pos in range(0, count, stride):
                    magic, fragment, frame, tag = HEADER.unpack_from(data, pos)
                    if magic != 0xC0DEC035 or fragment != index or tag != 0x54524752:
                        raise ValueError(f"seq={seq} event={index} invalid header")
                    yield index, frame
                    index += 1
                remaining -= count
    if index != meta["events"] or crc != meta["crc"]:
        raise ValueError(f"seq={seq} event count or CRC32 mismatch")


def report_gaps(label, histogram):
    intervals = sum(histogram.values())
    skipped = sum(count * gaps for gaps, count in histogram.items())
    print(f"{label} intervals={intervals} gaps={intervals - histogram[0]} "
          f"missing={skipped} max_missing={max(histogram, default=0)}")
    if histogram:
        top = ", ".join(f"{n} x {freq}" for n, freq in histogram.most_common(6))
        print(f"  Most common (missing triggers x intervals)  {top}")
    return skipped


def audit_archive(archive, run, *, first, period, board=1, channel=1,
                  expect_events=None, generated=None):
    """Verify one run, print its diagnostics and return the measured counts."""
    root = archive.resolve(strict=True)
    uri = (root / "aragatz.sqlite3").as_uri() + "?mode=ro"
    key = (board, channel, run)
    with closing(sqlite3.connect(uri, uri=True)) as db:
        rows = db.execute(
            "SELECT seq, metadata, parts FROM banks "
            "WHERE board=? AND channel=? AND run=? ORDER BY seq", key
        ).fetchall()
    if not rows:
        raise ValueError("no banks indexed for this board, channel and run")

    within = Counter()
    between = Counter()
    previous = None
    events = total_bytes = 0
    first_seq = rows[0][0]
    for expected, (seq, raw, parts) in enumerate(rows, first_seq):
        if seq != expected:
            raise ValueError(f"archive sequence gap: expected {expected}, found {seq}")
        meta = json.loads(raw)
        if (meta["board"], meta["channel"], meta["run"], meta["seq"]) != (*key, seq):
            raise ValueError(f"seq={seq} archive key mismatch")
        for index, frame in read_frames(root, meta, json.loads(parts)):
            step, remainder = divmod(frame - first, period)
            if step < 0 or remainder:
                raise ValueError(f"seq={seq} event={index} frame={frame} off schedule")
            if previous is None:
                first_frame = frame
                before = step
            elif frame <= previous:
                raise ValueError(f"seq={seq} event={index} repeated or reversed frame {frame}")
            else:
                missing = (frame - previous) // period - 1
                histogram = within if index else between
                histogram[missing] += 1
            previous = frame
            events += 1
        total_bytes += meta["bytes"]

    if expect_events is not None and events != expect_events:
        raise ValueError(f"expected {expect_events} events, found {events}")
    span = (previous - first_frame) // period + 1
    if generated is not None and generated < before + span:
        raise ValueError("ALG_COUNT is inconsistent with the last saved frame")

    print(f"z{board}/d{channel} run={run}")
    print(f"seq={first_seq}..{rows[-1][0]} banks={len(rows)} events={events} "
          f"bytes={total_bytes} CRC32=OK headers=OK")
    print(f"first_frame={first_frame} last_frame={previous} period={period}")
    inside = report_gaps("within_banks", within)
    across = report_gaps("between_banks", between)
    print(f"saved_span scheduled={span} saved={events} missing={inside + across} "
          f"saved_pct={100 * events / span:.5f}")
    print(f"before_first_saved={before}")
    if generated is not None:
        print(f"after_last_saved={generated - before - span} generated={generated}")
    return dict(first_seq=first_seq, last_seq=rows[-1][0], banks=len(rows),
                events=events, bytes=total_bytes, before_first=before,
                missing_within=inside, missing_between=across, scheduled=span)


def audit(args):
    return audit_archive(**vars(args))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path, help="directory written by aragatz-read")
    parser.add_argument("--run", required=True, help="capture run ID from the log")
    parser.add_argument("--board", type=int, default=1, help="board number (default 1)")
    parser.add_argument("--channel", type=int, default=1, choices=(1, 2, 3),
                        help="capture channel (default 1)")
    parser.add_argument("--first", type=int, default=128, help="TRIG_FIRST (default 128)")
    parser.add_argument("--period", type=int, default=128, help="TRIG_PERIOD (default 128)")
    parser.add_argument("--expect-events", type=int, help="expected complete events in the run")
    parser.add_argument("--generated", type=int,
                        help="final ALG_COUNT for one generator start with cleared statistics")
    args = parser.parse_args()
    if not 0 <= args.first < 2**32 or not 1 <= args.period < 2**32:
        parser.error("use a 32-bit first frame and a positive 32-bit period")
    if args.generated is not None and not 1 <= args.generated <= 1 + (0xFFFFFFFF - args.first) // args.period:
        parser.error("ALG_COUNT must fit one generator schedule")
    try:
        audit(args)
    except (OSError, sqlite3.Error, ValueError, TypeError, KeyError, OverflowError) as error:
        sys.exit(f"FAIL: {error}")


if __name__ == "__main__":
    main()
