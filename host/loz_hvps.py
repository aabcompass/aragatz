"""Operations for the three wired ECs on loz. No board access at import time."""
import argparse
import ipaddress
import signal
import sys
import time

from check_hvps import (CONFIG, CONNECTED, ERRORS, SETTLE_S, STATUS, Trial, accepted,
                        check_idle, check_pins, expect, switch_off)
from science import data_port


MASK = "0x1c0"
DAC = (0, 0, 0, 0, 0, 0, 3800, 3800, 3800)
DAC_COMMAND = "hvps all configure dac " + ",".join(map(str, DAC))
ON_COMMAND = "hvps 7,8,9 on"


def check_board(call, *, init):
    info = call("info")
    expect(info, board="1", protocol="2", firmware="control-3.16-wdt", channels="1",
           address_source="uEnv.txt", uenv_octet="103", sd_status="ok", boot_wdt="confirmed",
           hvps_init="ok", hvps_init_frames="39", hvps_init_error="none",
           hvps_irq="61", hvps_irq_test="pass")
    chain = info.get("hvps_irq_chain")
    if chain != "pass" and not (init and chain == "untested"):
        raise ValueError(f"hvps_irq_chain={chain}. Check IRQ with HV independently disabled.")
    expect(call("diag ps"), ps="ok", pl="ready")
    dev = call("devices")
    expect(dev, hvps_ops="status,config,configure,on,off,init", hvps_fields="dac,cathode")
    # Never silently replace a different installation's declared wiring.
    if not init or dev.get("hvps_ec_mask") != "0x000":
        expect(dev, hvps_ec_mask=MASK)
    check_idle(call)
    pins = call(STATUS)
    expect(pins, hvps_ec_mask=dev["hvps_ec_mask"], active="0x000", pending="0x00000",
           tripped="0x000", unconfirmed="0x000", fault="none")
    cfg = call(CONFIG)
    expect(cfg, error="none")
    if cfg.get("result") not in ("idle", "off", "sent", "written"):
        raise ValueError("HVPS is not idle. Check config and status.")
    return chain, cfg, pins


def initialize(call):
    chain, _, pins = check_board(call, init=True)
    sample = int(pins["sample_id"])
    expect(call("hvps 7,8,9 init"), hvps_ec_mask=MASK)
    expect(call("devices"), hvps_ec_mask=MASK)
    before = call("diag hvps snapshot")
    expect(before, frames="27", restored="1")
    for chip in range(1, 4):
        for reg in ("iodir", "iocon", "ipol", "gpinten", "defval", "intcon", "gppu", "intf", "olat"):
            value = {"iodir": "0x2a", "iocon": "0x3c"}.get(reg, "0x00")
            expect(before, **{f"exp{chip}_{reg}": value})
    expect(call("diag hvps gpio"), frames="18", restored="1", hvps_ec_mask=MASK)
    check_pins(call(STATUS), previous=sample)
    if chain == "untested":
        irq = call("diag hvps irq")
        expect(irq, irq="pass", irq_id="61", exp="3", ec="7", intf="0x02", restored="1")
        if int(irq["intcap"], 0) & 2 or call("diag hvps snapshot") != before:
            raise ValueError("unexpected IRQ capture or expander state")
    expect(call("info"), hvps_irq_chain="pass", hvps_init="ok", boot_wdt="confirmed")
    expect(call("diag hvps"), ready="1", intr_level="1", adcv="0", transmit="0")
    print("INIT OK  EC7-9=000  mask=0x1c0  IRQ61=pass  DAC and cathodes unchanged.")


def job_id(cfg):
    value = cfg.get("id", "")
    if not value.isdecimal() or not 0 <= int(value) <= 0xffffffff:
        raise ValueError("invalid job ID")
    return int(value)


def next_job(reply, previous):
    job = accepted(reply)
    # Control increments a uint32_t and skips zero. Detect intervening jobs.
    if int(job) != (previous % 0xffffffff) + 1:
        raise ValueError(f"unexpected job ID {job} after {previous}")
    return job


def check_dac(cfg):
    expect(cfg, dac_known="1", **{f"ec{i}_dac": str(code) for i, code in enumerate(DAC, 1)})


def set_dac(call, previous, sample):
    job = next_job(call(DAC_COMMAND), previous)
    for _ in range(10):
        time.sleep(0.05)
        # A concurrent OFF refreshes the pins and supersedes the DAC job.
        # Verify its ID last, immediately before sending the ON request.
        if check_pins(call(STATUS)) != sample:
            raise ValueError("GPIO updated during DAC setup. Check status.")
        cfg = call(CONFIG)
        expect(cfg, id=job, error="none")
        if cfg.get("result") == "pending":
            continue
        expect(cfg, result="sent", frames="3")
        check_dac(cfg)
        return int(job)
    raise TimeoutError(f"DAC job {job} did not complete")


def verify_on(call, previous, job):
    cfg = call(CONFIG)
    expect(cfg, id=job, error="none", result="on", cathode_known="1",
           **{f"ec{i}_cathode": "3" for i in range(1, 10)})
    check_dac(cfg)
    expect(call("diag hvps"), ready="1", intr_level="1", adcv="0", transmit="0",
           cathode_word="0x3ffff", gtu_width="3", divider="9", hvps_irq_chain="pass")
    check_pins(call(STATUS), CONNECTED, previous)


def off(trial):
    # No preliminary status query or capture lock, even on an error path.
    # A positive sample ID and age <= 500 ms are required by check_pins.
    try:
        switch_off(trial.call, previous=0)
    except ERRORS as error:
        print(f"OFF UNCONFIRMED. Isolate HV independently NOW. {error}", file=sys.stderr)
        return 3
    print("OFF OK  EC7-9=000  active=0x000  unconfirmed=0x000")
    return 0


def start(trial, call, run):
    _, cfg, pins = check_board(call, init=False)
    previous = check_pins(pins)
    last = job_id(cfg)
    if not run:
        print("READY  EC7-9=000  IRQ61=pass. No HVPS writes requested.")
        print("With --run: EC7-9 DAC=3800, all cathodes=3. HV stays ON until switched off.")
        return 0

    # Program the complete DAC image while off. ON itself writes and checks
    # all nine cathodes before pulsing the first HVON. Do not send ON twice.
    dac_job = set_dac(call, last, previous)
    confirmed = False
    try:
        job = next_job(call(ON_COMMAND), dac_job)
        deadline = time.monotonic() + SETTLE_S
        while not trial.stop:
            left = deadline - time.monotonic()
            if left <= 0:
                break
            time.sleep(min(left, 0.05))
        verify_on(call, previous, job)
        if trial.stop:
            raise InterruptedError(trial.stop)
        print(f"ON OK  id={job}  EC7-9=333  DAC=3800,3800,3800  CATH=3,3,3  HVON+HVOK",
              flush=True)
        if trial.stop:
            raise InterruptedError(trial.stop)
        confirmed = True
    except ERRORS as error:
        problem = error
    finally:
        # A lost ON acknowledgement can mean that the HVON pulses have begun.
        # No diagnostic queries, file access or error logging before OFF.
        if not confirmed:
            shutdown = off(trial)
    if not confirmed:
        print(f"ON failed - {problem}", file=sys.stderr)
        return shutdown or 2
    return 0


def main(operation):
    parser = argparse.ArgumentParser(description={
        "init": "Initialize loz EC7-9 and check GPIO and IRQ. Independently disable HV first.",
        "on": "Check loz readiness. Only --run starts EC7-9 at DAC 3800, cathodes 3.",
        "off": "Request immediate OFF for all connected ECs and verify EC7-9.",
    }[operation], allow_abbrev=False)
    parser.add_argument("--board", type=ipaddress.IPv4Address, default="192.168.7.10")
    parser.add_argument("--port", type=int, default=5002)
    if operation == "on":
        parser.add_argument("--run", action="store_true",
                            help="Leave HV on after verification. No automatic time limit.")
    args = parser.parse_args()
    if not 1 <= args.port <= 65535:
        parser.error("invalid control port")
    trial = Trial(str(args.board), args.port)
    for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP, signal.SIGQUIT, signal.SIGTSTP):
        signal.signal(sig, trial.interrupt)

    def call(command):
        if trial.stop:
            raise InterruptedError(trial.stop)
        return trial.call(command)

    if operation == "off":
        return off(trial)
    try:
        with data_port(trial.board, 5003, benchmark=True):
            if operation == "init":
                initialize(call)
                return 0
            return start(trial, call, args.run)
    except ERRORS + (KeyError,) as error:
        print(f"STOP - {error}", file=sys.stderr)
        return 1
