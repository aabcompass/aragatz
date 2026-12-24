#!/usr/bin/env python3
"""Read a PS snapshot or reboot the diagnostic firmware over UDP."""

import argparse
import datetime
import errno
import json
import secrets
import socket
import struct
import sys
import time
from pathlib import Path

PORT = 5004
PC = "192.168.7.2"
SD = (
    "uEnv.txt",
    "SD clock/reset",
    "SD init failed",
    "SD read failed",
    "no FAT16/32",
    "uEnv.txt missing",
    "invalid IP",
    "uEnv.txt too large",
    "bad FAT chain",
)


def names():
    result = {}

    def add(base, labels):
        for i, label in enumerate(labels.split()):
            result[base + 4 * i] = label

    add(0, "SCL")
    add(0x00C, "SLCR_LOCKSTA")
    add(0x100, "ARM_PLL_CTRL DDR_PLL_CTRL IO_PLL_CTRL PLL_STATUS ARM_PLL_CFG DDR_PLL_CFG IO_PLL_CFG")
    add(
        0x120,
        "ARM_CLK_CTRL DDR_CLK_CTRL DCI_CLK_CTRL APER_CLK_CTRL USB0_CLK_CTRL USB1_CLK_CTRL "
        "GEM0_RCLK_CTRL GEM1_RCLK_CTRL GEM0_CLK_CTRL GEM1_CLK_CTRL SMC_CLK_CTRL LQSPI_CLK_CTRL "
        "SDIO_CLK_CTRL UART_CLK_CTRL SPI_CLK_CTRL CAN_CLK_CTRL CAN_MIOCLK_CTRL DBG_CLK_CTRL "
        "PCAP_CLK_CTRL TOPSW_CLK_CTRL",
    )
    for i in range(4):
        add(
            0x170 + i * 16,
            " ".join(f"FPGA{i}_{s}" for s in ("CLK_CTRL", "THR_CTRL", "THR_CNT", "THR_STA")),
        )
        add(0x8000 + i * 4096, f"HP{i}_RDCHAN_CTRL HP{i}_RDCHAN_ISSUINGCAP HP{i}_RDQOS")
        add(0x8014 + i * 4096, f"HP{i}_WRCHAN_CTRL HP{i}_WRCHAN_ISSUINGCAP HP{i}_WRQOS")
    add(0x1C4, "CLK_621_TRUE")
    add(
        0x200,
        " ".join(
            p + "_RST_CTRL"
            for p in "PSS DDR TOPSW DMAC USB GEM SDIO SPI CAN I2C UART GPIO LQSPI SMC OCM".split()
        ),
    )
    add(0x240, "FPGA_RST_CTRL A9_CPU_RST_CTRL")
    add(0x24C, "RS_AWDT_CTRL")
    add(0x258, "REBOOT_STATUS BOOT_MODE")
    add(0x300, "APU_CTRL WDT_CLK_SEL")
    add(0x440, "TZ_DMA_NS TZ_DMA_IRQ_NS TZ_DMA_PERIPH_NS")
    add(0x530, "PSS_IDCODE")
    add(0x600, "DDR_URGENT")
    add(0x61C, "DDR_URGENT_SEL DDR_DFI_STATUS")
    add(0x700, " ".join(f"MIO_PIN_{i:02}" for i in range(54)))
    add(0x804, "MIO_LOOPBACK")
    add(0x80C, "MIO_MST_TRI0 MIO_MST_TRI1")
    add(0x830, "SD0_WP_CD_SEL SD1_WP_CD_SEL")
    add(0x900, "LVL_SHFTR_EN")
    add(0x910, "OCM_CFG")
    add(0xB00, "GPIOB_CTRL GPIOB_CFG_CMOS18 GPIOB_CFG_CMOS25 GPIOB_CFG_CMOS33")
    add(0xB14, "GPIOB_CFG_HSTL GPIOB_DRVR_BIAS_CTRL")
    add(
        0xB40,
        " ".join(
            "DDRIOB_" + p
            for p in "ADDR0 ADDR1 DATA0 DATA1 DIFF0 DIFF1 CLOCK DRIVE_SLEW_ADDR DRIVE_SLEW_DATA "
            "DRIVE_SLEW_DIFF DRIVE_SLEW_CLOCK DDR_CTRL DCI_CTRL DCI_STATUS".split()
        ),
    )
    add(
        0x6000,
        "DDRC_CTRL TWO_RANK_CFG HPR LPR WR DRAM_PARAM0 DRAM_PARAM1 DRAM_PARAM2 DRAM_PARAM3 "
        "DRAM_PARAM4 DRAM_INIT_PARAM DRAM_EMR DRAM_EMR_MR DRAM_BURST8_RDWR DRAM_DISABLE_DQ "
        "DRAM_ADDR_MAP_BANK DRAM_ADDR_MAP_COL DRAM_ADDR_MAP_ROW DRAM_ODT",
    )
    add(0x6050, "PHY_CMD_TIMEOUT MODE_STS DLL_CALIB ODT_DELAY_HOLD CTRL1 CTRL2 CTRL3 CTRL4")
    add(0x6078, "CTRL5 CTRL6")
    add(0x60A0, "CHE_REFRESH_TIMER01 CHE_T_ZQ CHE_T_ZQ_SHORT DEEP_PWRDWN REG_2C REG_2D DFI_TIMING")
    add(0x60F4, "ECC_SCRUB")
    add(0x6114, "PHY_RCVR_ENABLE")
    for off, key in [
        (0x6118, "PHY_CONFIG"),
        (0x612C, "PHY_INIT_RATIO"),
        (0x6140, "PHY_RD_DQS"),
        (0x6154, "PHY_WR_DQS"),
        (0x6168, "PHY_WE_CFG"),
        (0x617C, "WR_DATA_SLV"),
        (0x61CC, "PHY_DLL_STS"),
        (0x6208, "AXI_PRIORITY_WR_PORT"),
        (0x6218, "AXI_PRIORITY_RD_PORT"),
        (0x62A8, "LPDDR_CTRL"),
    ]:
        add(off, " ".join(key + str(i) for i in range(4)))
    add(0x6190, "REG_64 REG_65")
    add(0x61E0, "DLL_LOCK_STS PHY_CTRL_STS PHY_CTRL_STS2")
    add(0x6204, "PAGE_MASK")
    return result


REG = names()


def clocks(r, osc):
    freq = {"PS_CLK": osc}
    for i, name in enumerate(("ARM_PLL", "DDR_PLL", "IO_PLL")):
        ctrl = r[0x100 + 4 * i]
        bypass = ctrl & 16 or (ctrl & 8 and r[0x25C] & 16)
        locked = r[0x10C] & (1 << i)
        freq[name] = osc if bypass else (None if ctrl & 3 or not locked else osc * ((ctrl >> 12) & 127))

    def divide(key, src, div, enabled=True):
        freq[key] = freq[src] / div if enabled and freq.get(src) and div else None

    arm, ddr = r[0x120], r[0x124]
    src = ("ARM_PLL", "ARM_PLL", "DDR_PLL", "IO_PLL")[(arm >> 4) & 3]
    div = (arm >> 8) & 63
    divide("CPU", src, div, div >= 2 and arm & (1 << 24))
    divide("DDR_3x", "DDR_PLL", (ddr >> 20) & 63, ddr & 1)
    divide("DDR_2x", "DDR_PLL", (ddr >> 26) & 63, ddr & 2)
    for i in range(4):
        val = r[0x170 + i * 16]
        src = ("IO_PLL", "IO_PLL", "ARM_PLL", "DDR_PLL")[(val >> 4) & 3]
        divide(f"FCLK{i}", src, ((val >> 8) & 63) * ((val >> 20) & 63))
    for key, off in (
        ("GEM0", 0x140),
        ("GEM1", 0x144),
        ("SDIO", 0x150),
        ("UART", 0x154),
        ("SPI", 0x158),
        ("PCAP", 0x168),
    ):
        val = r[off]
        src = ("IO_PLL", "IO_PLL", "ARM_PLL", "DDR_PLL")[(val >> 4) & 3]
        div = (val >> 8) & 63
        enabled = val & (3 if key in ("SDIO", "UART", "SPI") else 1)
        if key.startswith("GEM"):
            div *= (val >> 20) & 63
            enabled = enabled and not (val & 64)
        divide(key, src, div, enabled)
    return {k: round(v, 6) if v else None for k, v in freq.items()}


def decode(packet, token, osc=100 / 3):
    if len(packet) < 40 or packet[:8] != b"PS01" + token:
        raise ValueError("invalid PS01 header")
    host, raw, sd, sctlr, ctrl, cfg, err, count = struct.unpack_from("<8I", packet, 8)
    if count > 340 or len(packet) != 40 + 4 * count or sd >= len(SD) or not 1 <= host <= 254:
        raise ValueError("invalid PS01 size or identity")
    r, pos = {}, 40
    while pos < len(packet):
        start, n = struct.unpack_from("<HH", packet, pos)
        pos += 4
        if not n or pos + 4 * n > len(packet):
            raise ValueError("truncated register block")
        for i in range(n):
            off = start + 4 * i
            if off not in REG or off in r:
                raise ValueError(f"unexpected offset {off:#x}")
            r[off] = struct.unpack_from("<I", packet, pos)[0]
            pos += 4
    if set(r) not in (set(REG), {k for k in REG if k < 0x8000}):
        raise ValueError("incomplete register set")

    hp = {}
    for i in range(4):
        base = 0x8000 + 4096 * i
        if base in r:
            hp[f"HP{i}"] = {
                "read_bits": 32 if r[base] & 1 else 64,
                "write_bits": 32 if r[base + 20] & 1 else 64,
                "static_rd_qos": r[base + 8] & 15,
                "static_wr_qos": r[base + 28] & 15,
            }
    gates = {
        0: "DMAC",
        2: "USB0",
        3: "USB1",
        6: "GEM0",
        7: "GEM1",
        10: "SD0",
        11: "SD1",
        14: "SPI0",
        15: "SPI1",
        16: "CAN0",
        17: "CAN1",
        18: "I2C0",
        19: "I2C1",
        20: "UART0",
        21: "UART1",
        22: "GPIO",
        23: "LQSPI",
        24: "SMC",
    }
    return {
        "format": "PS01",
        "received_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
        "ip": f"192.168.7.{host}",
        "mac": f"00:0a:35:00:01:{(host-8)&255:02x}",
        "address_source": SD[sd] if not sd else "fallback: " + SD[sd],
        "uenv_octet": raw or None,
        "sd_error": f"0x{err:08x}",
        "entry_sctlr": f"0x{sctlr:08x}",
        "gem0_nwctrl": f"0x{ctrl:08x}",
        "gem0_nwcfg": f"0x{cfg:08x}",
        "clock_mhz": clocks(r, osc),
        "ddr_bus_bits": {0: 32, 1: 16}.get((r[0x6000] >> 2) & 3),
        "aper_enabled": [name for bit, name in gates.items() if r[0x12C] & (1 << bit)],
        "afi": hp,
        "registers": {
            REG[k]: {"address": f"0x{0xf8000000+k:08x}", "value": f"0x{v:08x}"}
            for k, v in sorted(r.items())
        },
    }


def receive(target, seconds, osc):
    token = secrets.token_bytes(4)
    end = time.monotonic() + seconds
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind((PC, 0))
        sock.connect((target, PORT))
        while time.monotonic() < end:
            try:
                sock.send(b"PS?1" + token)
                sock.settimeout(max(0.01, min(0.7, end - time.monotonic())))
                packet = sock.recv(2048)
            except socket.timeout:
                continue
            except OSError as exc:
                if exc.errno not in (errno.ECONNREFUSED, errno.EHOSTUNREACH, errno.ENETUNREACH):
                    raise
                time.sleep(0.1)
                continue
            if packet[:8] == b"PS01" + token:
                result = decode(packet, token, osc)
                if result["ip"] != sock.getpeername()[0]:
                    raise ValueError("unexpected IP in snapshot")
                return result
    raise TimeoutError(f"no PS01 reply from {target}:{PORT} to {PC}")


def reboot(target, seconds):
    """Only confirm on the same socket, never resend after a possibly lost ACK."""
    nonce = secrets.token_bytes(8)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind((PC, 0))
        sock.connect((target, PORT))
        sock.settimeout(seconds)
        sock.send(b"ARM1" + nonce)
        try:
            ready = sock.recv(2048)
        except socket.timeout as exc:
            raise TimeoutError("No reboot handshake. Check the IP and diagnostic ELF version.") from exc
        if ready == b"LCK1" + nonce:
            raise ValueError("Software reset is locked (SCL). External reset required.")
        if len(ready) != 16 or ready[:12] != b"RDY1" + nonce:
            raise ValueError("Invalid reboot handshake. Reset not requested.")
        ticket = ready[4:]
        sock.send(b"RST1" + ticket)
        try:
            if sock.recv(2048) == b"ACK1" + ticket:
                return
        except OSError:
            pass
        raise RuntimeError("Reboot unconfirmed. Check TFTP logs before retrying.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "command",
        nargs="?",
        choices=("snapshot", "reboot"),
        default="snapshot",
        help="Default: snapshot. Restore the desired ELF on TFTP before reboot.",
    )
    parser.add_argument("--ip", default="192.168.7.10")
    parser.add_argument("--timeout", type=float, help="Seconds (snapshot 30, reboot 3 per reply)")
    parser.add_argument("--ps-mhz", type=float, default=100 / 3)
    parser.add_argument("--out", type=Path, help="Snapshot path (default ps_snapshot.json)")
    parser.add_argument("--raw", action="store_true", help="also print the register table")
    args = parser.parse_args()
    if args.timeout is None:
        args.timeout = 3 if args.command == "reboot" else 30
    if not (0 < args.timeout <= 3600 and 0 < args.ps_mhz < 100):
        parser.error("check --timeout and --ps-mhz")
    try:
        if args.command == "reboot":
            if args.raw or args.out is not None:
                parser.error("--raw and --out are only for snapshots")
            reboot(args.ip, args.timeout)
            print(f"{args.ip} accepted reboot. Verify the next boot in the TFTP log.")
            return
        args.out = args.out or Path("ps_snapshot.json")
        snap = receive(args.ip, args.timeout, args.ps_mhz)
        args.out.write_text(json.dumps(snap, indent=2) + "\n", encoding="utf-8")
    except (OSError, ValueError, RuntimeError) as exc:
        sys.exit(f"ps_diag: {exc}")
    print(snap["ip"], snap["mac"], snap["address_source"], "SD", snap["sd_error"])
    print("Configured MHz (PS_CLK assumed, FCLK routing not inferred)")
    for k, v in snap["clock_mhz"].items():
        print(f"  {k:10s} {v if v is not None else 'off / unknown'}")
    print("DDR bus", snap["ddr_bus_bits"], "bits")
    print("APER clocks", *snap["aper_enabled"])
    regs = snap["registers"]
    for key in (
        "PSS_IDCODE",
        "BOOT_MODE",
        "REBOOT_STATUS",
        "PLL_STATUS",
        "FPGA_RST_CTRL",
        "LVL_SHFTR_EN",
    ):
        print(key, regs[key]["value"])
    if not snap["afi"]:
        print("AFI skipped (check resets and level shifters)")
    for k, v in snap["afi"].items():
        print(k, "PS settings only", v)
    if args.raw:
        for name, row in regs.items():
            print(row["address"], row["value"], name)
    print(f"{len(regs)} registers saved in {args.out}")


if __name__ == "__main__":
    main()
