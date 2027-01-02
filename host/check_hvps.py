#!/usr/bin/env python3
"""One loz HVPS check. Only --run requests high voltage, once."""

import argparse
import ipaddress
import signal
import socket
import sys
import time

from board_protocol import fields
from science import data_port


SETTLE_S = 3.0
REQUEST_S = 1.0
OFF_ATTEMPTS = 3
CONNECTED = (7, 8, 9)
DAC = (0, 0, 0, 0, 0, 0, 2500, 2500, 2500)
CONFIG = "hvps all config"
STATUS = "hvps all status"
ERRORS = (OSError, EOFError, ValueError)


def parse_ec(value):
    if value == "all":
        return CONNECTED
    parts = value.split(",")
    if len(set(parts)) != len(parts) or not set(parts).issubset(map(str, CONNECTED)):
        raise argparse.ArgumentTypeError("use all or distinct EC numbers from 7 to 9")
    # Control starts a group in ascending EC order regardless of the list order.
    return tuple(sorted(map(int, parts)))


def exchange(board, port, command):
    # Bound the ENTIRE exchange, including a peer sending a partial line
    # one byte at a time. Use a numeric address, no DNS in the shutdown path.
    end = time.monotonic() + REQUEST_S

    def remaining():
        left = end - time.monotonic()
        if left <= 0:
            raise TimeoutError("control deadline")
        return left

    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.settimeout(remaining())
        sock.connect((board, port))
        sock.settimeout(remaining())
        sock.sendall((command + "\n").encode("ascii"))
        reply = bytearray()
        while len(reply) <= 4096:
            sock.settimeout(remaining())
            part = sock.recv(4097 - len(reply))
            if not part:
                raise EOFError("connection closed before reply")
            reply.extend(part)
            if b"\n" in reply:
                if not reply.endswith(b"\n") or reply.count(b"\n") != 1:
                    break
                return fields(reply[:-1].decode("ascii"), "OK")
    raise ValueError("invalid control reply")


def expect(data, **wanted):
    for key, value in wanted.items():
        if data.get(key) != value:
            raise ValueError(f"{key}={data.get(key, 'missing')}, expected {value}")


def check_pins(data, active=(), previous=None):
    mask = sum(1 << (n - 1) for n in active)
    expect(data, source="gpio_cache", valid="1", error="none", hvps_ec_mask="0x1c0",
           active=f"0x{mask:03x}", pending="0x00000", tripped="0x000",
           unconfirmed="0x000", fault="none")
    sample = int(data.get("sample_id", "0"))
    if sample <= 0:
        raise ValueError("missing GPIO sample")
    # The idle board keeps the last sample until another GPIO operation.
    if previous is not None:
        if sample == previous or not 0 <= int(data.get("age_ms", "-1")) <= 500:
            raise ValueError("stale GPIO sample")
    for n in CONNECTED:
        live = n in active
        expect(data, **{
            f"ec{n}": "on_ok" if live else "off",
            f"ec{n}_code": "3" if live else "0",
            f"ec{n}_hvon_pin": "in1" if live else "out0",
            f"ec{n}_hvok_pin": "in1" if live else "in0",
            f"ec{n}_protection": "hvon_hvok" if live else "none",
        })
        if live:
            # The firmware clears these counters when arming this EC.
            expect(data, **{f"ec{n}_hvon_events": "0", f"ec{n}_hvok_events": "0"})
    return sample


def check_idle(call):
    state = call("status")
    expect(state, gen0="0", d1_error="0")
    capture = int(state.get("d1", "-1")) & 15
    if not state.get("d1_banks", "").startswith("0/") or capture not in (0, 6):
        raise ValueError("capture is not idle or banks are not empty")
    expect(call("diag hvps"), ready="1", intr_level="1", adcv="0", transmit="0")


def preflight(call, dac=DAC):
    info = call("info")
    if info.get("firmware") not in ("control-3.15-wdt", "control-3.16-wdt"):
        raise ValueError("expected Control 3.15-wdt or 3.16-wdt")
    expect(info, board="1", protocol="2",
           channels="1", boot_wdt="confirmed", hvps_init="ok", hvps_irq="61",
           hvps_irq_test="pass", hvps_irq_chain="pass")
    expect(call("diag ps"), ps="ok", pl="ready")
    ops = "status,config,configure,on,off"
    if info["firmware"] == "control-3.16-wdt":
        ops += ",init"
    expect(call("devices"), hvps_ec_mask="0x1c0", hvps_ops=ops)
    check_idle(call)
    sample = check_pins(call(STATUS))
    config = call(CONFIG)
    expect(config, dac_known="1", error="none",
           **{f"ec{i}_dac": str(code) for i, code in enumerate(dac, 1)})
    if config.get("result") not in ("sent", "written", "off"):
        raise ValueError("last HVPS job did not finish normally")
    return sample


def accepted(answer):
    expect(answer, accepted="1")
    job = answer.get("id", "")
    if not job.isdecimal() or int(job) == 0:
        raise ValueError("missing job id")
    return job


def switch_off(call, previous):
    # OFF supersedes an unfinished ON. Reconnect if the command or its
    # acknowledgement was lost. After acceptance only poll the same job.
    for attempt in range(OFF_ATTEMPTS):
        try:
            job = accepted(call("hvps all off"))
            break
        except ERRORS:
            if attempt == OFF_ATTEMPTS - 1:
                raise
            time.sleep(0.1)
    for _ in range(5):
        time.sleep(0.05)
        try:
            config = call(CONFIG)
        except (OSError, EOFError):
            continue
        expect(config, id=job, error="none")
        if config.get("result") == "pending":
            continue
        expect(config, result="off")
        check_pins(call(STATUS), previous=previous)
        return
    raise TimeoutError(f"OFF job {job} not confirmed")


class Trial:
    def __init__(self, board, port):
        self.board = board
        self.port = port
        self.stop = None
        self.log = []
        self.started = None

    def interrupt(self, signum, frame):
        # A second Ctrl-C or a disconnected SSH terminal must not interrupt OFF.
        self.stop = signal.Signals(signum).name

    def call(self, command):
        prefix = "" if self.started is None else f"[+{time.monotonic()-self.started:.3f}s] "
        try:
            data = exchange(self.board, self.port, command)
        except ERRORS as error:
            self.log.append(f"{prefix}{command} -> {type(error).__name__} {error}")
            raise
        self.log.append(prefix + command + " -> " + " ".join(f"{k}={v}" for k, v in data.items()))
        return data

    def flush(self):
        print(*self.log, sep="\n", flush=True)
        self.log.clear()

    def run(self, previous, selected):
        # No terminal or filesystem I/O between ON and OFF. In particular,
        # never wait on a stalled SSH output stream to begin shutdown.
        problem = None
        off_error = None
        # Send an explicit list, even for "all". Never expand the selection
        # to a different wiring mask if the board changes between commands.
        targets = ",".join(map(str, selected))
        label = ", ".join(f"EC{n}" for n in selected)
        if self.stop:
            raise InterruptedError(self.stop)
        self.started = time.monotonic()
        try:
            accepted(self.call(f"hvps {targets} on"))
            until = time.monotonic() + SETTLE_S
            while not self.stop:
                remaining = until - time.monotonic()
                if remaining <= 0:
                    break
                time.sleep(min(remaining, 0.05))
            if self.stop:
                raise InterruptedError(self.stop)
            previous = check_pins(self.call(STATUS), selected, previous)
        except ERRORS as error:
            problem = str(error)
        finally:
            # Even a timeout waiting for the ON reply can mean HV is on.
            try:
                switch_off(self.call, previous)
            except ERRORS as error:
                off_error = str(error)
        if off_error is not None:
            print(f"OFF UNCONFIRMED. Isolate HV independently NOW. {off_error}",
                  file=sys.stderr, flush=True)
            self.flush()
            return 3
        self.flush()
        print("OFF verified by job ID and EC7-EC9 GPIO.")
        if problem is not None or self.stop:
            print(f"{label} test failed - {problem or self.stop}", file=sys.stderr)
            return 2
        print(f"PASS {label} on_ok, HVON and HVOK monitored. All connected ECs now off.")
        return 0


def main(*, fixed_ec=None, dac=DAC):
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False,
                                     epilog="Required DAC codes for EC1-9: " + ",".join(map(str, dac)))
    if fixed_ec is None:
        parser.add_argument("--ec", type=parse_ec, action="append", required=True, metavar="EC",
                            help="7, 8, 9, a comma-separated list or all (7,8,9). One ON job.")
    parser.add_argument("--board", type=ipaddress.IPv4Address, default="192.168.7.10")
    parser.add_argument("--port", type=int, default=5002)
    parser.add_argument("--run", action="store_true",
                        help="Enable selected ECs once, wait 3 s, read status, then request OFF for EC7-EC9.")
    args = parser.parse_args()
    if fixed_ec is None and len(args.ec) != 1:
        parser.error("specify --ec once")
    selected = args.ec[0] if fixed_ec is None else fixed_ec
    if not 1 <= args.port <= 65535:
        parser.error("invalid control port")
    trial = Trial(str(args.board), args.port)
    for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP, signal.SIGQUIT, signal.SIGTSTP):
        signal.signal(sig, trial.interrupt)
    try:
        # Share the local exclusion lock with aragatz-read and benchmark_capture.
        with data_port(trial.board, 5003, benchmark=True):
            previous = preflight(trial.call, dac)
            trial.flush()
            if trial.stop:
                raise InterruptedError(trial.stop)
            print("Selected:", ", ".join(f"EC{n}" for n in selected))
            if not args.run:
                print("Preflight OK. No HVPS writes requested.")
                return 0
            print("One ON request, then OFF for all connected ECs.", flush=True)
            return trial.run(previous, selected)
    except ERRORS as error:
        if trial.log:
            trial.flush()
        print(f"STOP - {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
