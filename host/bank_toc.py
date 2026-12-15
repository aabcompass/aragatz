"""Read-only views of Capture bank ownership and the science archive."""
from contextlib import closing
import json
from pathlib import Path
import re
import sqlite3


def decode_bank(name, record):
    if not re.fullmatch(r"d[1-3][AB]", name):
        raise ValueError(f"unknown Capture bank {name}")
    base, capacity, state, run, seq, events, size = record.split(",")
    # During preparation and writing the PS reports the target length.
    # Only finish() knows the actual length, especially after an early STOP.
    complete = state in ("crc", "ready", "sending")
    return {
        "board": 1, "channel": int(name[1]), "bank": name,
        "base": base, "capacity": int(capacity), "state": state,
        "run": None if run == "none" else run,
        "seq": int(seq) if run != "none" else None,
        "events": int(events) if complete else None,
        "bytes": int(size) if complete else None,
        "indexed": None,
    }


def read_index(db, live, channel, limit):
    # The reader commits the bank before sending its ACK. A replay can be
    # resident and indexed at the same time, even outside the last N rows.
    db.execute("BEGIN")
    for bank in live:
        if bank["events"] is None:
            continue
        key = (bank["board"], bank["channel"], bank["run"], bank["seq"])
        match = db.execute(
            "SELECT 1 FROM banks WHERE board=? AND channel=? AND run=? AND seq=?", key
        ).fetchone()
        bank["indexed"] = match is not None

    where, params = ("WHERE channel=?", (channel,)) if channel else ("", ())
    query = f"""SELECT board, channel, run, seq, metadata, parts FROM banks
                {where} ORDER BY rowid DESC LIMIT ?"""
    recent = []
    for board, ch, run, seq, metadata, parts in db.execute(query, (*params, limit)):
        meta = json.loads(metadata)
        recent.append({
            "board": board, "channel": ch, "run": run, "seq": seq,
            "events": meta["events"], "bytes": meta["bytes"],
            "crc32": f"{meta['crc']:08x}", "parts": json.loads(parts),
        })
    return recent


def bank_toc(live, archive, channel, limit):
    result = {}
    if live is not None:
        result["ddr"] = [decode_bank(name, record) for name, record in live.items()]
    if archive:
        path = (Path(archive) / "aragatz.sqlite3").resolve(strict=True)
        # Opening science.Archive here would take the writer lock and run recovery.
        with closing(sqlite3.connect(path.as_uri() + "?mode=ro", uri=True)) as db:
            result["archive"] = read_index(db, result.get("ddr", []), channel, limit)
    return result


def format_toc(result):
    lines = []
    if "ddr" in result:
        lines.append("BANK  BASE        STATE         SEQ  EVENTS      BYTES  INDEXED  RUN")
        for bank in result["ddr"]:
            indexed = {None: "-", True: "yes", False: "no"}[bank["indexed"]]
            row = {k: v if v is not None else "-" for k, v in bank.items()}
            lines.append(f"{row['bank']:<5} {row['base']:<11} {row['state']:<10} "
                         f"{row['seq']:>6} {row['events']:>7} {row['bytes']:>10}  "
                         f"{indexed:<7}  {row['run']}")
    if "archive" in result:
        lines.append("PC        SEQ  EVENTS      BYTES  CRC32     RUN                               FILE @ OFFSET + LENGTH")
        if not result["archive"]:
            lines.append("(no indexed banks)")
        for row in result["archive"]:
            parts = ", ".join(f"{name} @ {offset} + {length}" for name, offset, length in row["parts"])
            lines.append(f"z{row['board']}/d{row['channel']}  {row['seq']:>6} {row['events']:>7} "
                         f"{row['bytes']:>10}  {row['crc32']}  {row['run']}  {parts}")
    return "\n".join(lines)
