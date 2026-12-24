"""Generate the board-specific Capture list and linker reservation from an exported XSA."""
from pathlib import Path
import os
import re
import sys
import xml.etree.ElementTree as ET
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lwip_capture"))
from prepare_app import reserve

FIRST = 0x10000000
POOL = 0x10000000
HVPS_WINDOWS = {"axi_cathode_ctrl_bd_0": 0x43C00000, "hv_hk_bd_0": 0x43C20000}


def hvps_present(hw, modules, defs):
    """Keep legacy camera-only builds. Never enable a partial or stale HVPS map."""
    ranges = [r for r in hw.iter("MEMRANGE") if r.get("INSTANCE") in HVPS_WINDOWS]
    if not ranges and not any(name in modules or "XPAR_" + name.upper() + "_BASEADDR" in defs
                              for name in HVPS_WINDOWS):
        return False
    for name, base in HVPS_WINDOWS.items():
        high = base + 0xffff
        prefix = "XPAR_" + name.upper()
        windows = {(int(r.get("BASEVALUE", "-1"), 0), int(r.get("HIGHVALUE", "-1"), 0))
                   for r in ranges if r.get("INSTANCE") == name}
        if (name not in modules or windows != {(base, high)}
                or int(defs.get(prefix + "_BASEADDR", "-1"), 0) != base
                or int(defs.get(prefix + "_HIGHADDR", "-1"), 0) != high):
            raise ValueError(f"HVPS: expected {name} at {base:#010x}..{high:#010x} in both XSA and BSP")
    return True


def generate(hw, params, posix_gtu_ns=None):
    modules = {m.get("INSTANCE"): m for m in hw.iter("MODULE")}
    names = sorted(n for n in modules if n and re.fullmatch(r"camera_capture_bd_\d+", n))
    if not 1 <= len(names) <= 3 or names != [f"camera_capture_bd_{i}" for i in range(len(names))]:
        raise ValueError(f"expected consecutive camera_capture_bd_0..2 instances, found {names}")
    defs = dict(re.findall(r"^[ \t]*#[ \t]*define[ \t]+(XPAR_\w+)[ \t]+\(?[ \t]*"
                           r"(0[xX][\da-fA-F]+|[0-9]+)[uUlL]*[ \t]*\)?[ \t]*(?=$|/)", params, re.M))
    header, bases, lows, highs, ports = [], [], [], [], []
    header.append(f"#define AR_HAVE_HVPS {int(hvps_present(hw, modules, defs))}")
    def check_regs(name):
        macro = "XPAR_" + name.upper() + "_BASEADDR"
        addresses = {int(r.get("BASEVALUE"), 0) for r in hw.iter("MEMRANGE")
                     if r.get("INSTANCE") == name and r.get("BASEVALUE")}
        if macro not in defs or int(defs[macro], 0) not in addresses:
            raise ValueError(f"XSA and xparameters.h disagree on {macro}")
        return macro
    check_regs("camera_test_gen_bd_0")
    for i, name in enumerate(names):
        macro = check_regs(name)
        bases.append(macro)
        # Some HWH writers use a separate MASTER record with the same INSTANCE.
        owners = [n for n in hw.iter() if n.tag in ("MODULE", "MASTER", "PROCESSOR")
                  and n.get("INSTANCE") == name]
        ranges = {(int(r.get("BASEVALUE"), 0), int(r.get("HIGHVALUE"), 0), int(r.get("SLAVEBUSINTERFACE")[-1]))
                  for owner in owners for r in owner.iter("MEMRANGE")
                  if r.get("INSTANCE") == "processing_system7_0"
                  and r.get("MASTERBUSINTERFACE") == "M_AXI"
                  and re.fullmatch(r"S_AXI_HP[0-3]", r.get("SLAVEBUSINTERFACE", ""))
                  and "DDR" in r.get("ADDRESSBLOCK", "")}
        base = FIRST + i * POOL
        matching = [(lo, hi, port) for lo, hi, port in ranges if lo <= base and hi >= base + POOL - 1]
        if len(matching) != 1:
            raise ValueError(f"{name}: cannot verify master DDR window for {base:#x}..{base+POOL-1:#x}: {ranges}")
        lows.append(hex(matching[0][0])+"U")
        highs.append(hex(matching[0][1])+"U")
        ports.append(str(matching[0][2]))
    limit = FIRST + len(names)*POOL
    if int(defs["XPAR_PS7_DDR_0_S_AXI_BASEADDR"], 0) > FIRST or int(defs["XPAR_PS7_DDR_0_S_AXI_HIGHADDR"], 0) < limit-1:
        raise ValueError("reserved banks exceed PS DDR")
    for key, values in (("BASES", bases), ("HP_LOW", lows), ("HP_HIGH", highs), ("HP_PORT", ports)):
        header.append("#define AR_CAPTURE_" + key + " " + ", ".join(values))
    ns = 0 if posix_gtu_ns is None else int(posix_gtu_ns)
    if posix_gtu_ns is not None and not 1 <= ns <= 1000000000:
        raise ValueError("ARAGATZ_POSIX_GTU_NS must be in [1,1000000000]")
    if ns:
        def clock_wire(module):
            return {p.get("SIGNAME") for p in module.iter("PORT")
                    if p.get("NAME", "").lower()=="timestamp" and p.get("SIGNAME")}
        gen = modules.get("camera_test_gen_bd_0")
        for name in names:
            if gen is not None and clock_wire(modules[name]) & clock_wire(gen):
                raise ValueError(f"{name} timestamp is still wired to the generator tick counter")
    header += ['#define AR_CLOCK "' + ("posix" if ns else "ticks") + '"',
               f"#define AR_GTU_NS {ns}U"]
    return "\n".join(header) + "\n", limit


def main():
    xsa, params, ld, out = map(Path, sys.argv[1:])
    with zipfile.ZipFile(xsa) as archive:
        designs = [ET.fromstring(archive.read(p)) for p in archive.namelist() if p.endswith(".hwh")]
    designs = [d for d in designs if any(m.get("INSTANCE") == "camera_capture_bd_0" for m in d.iter("MODULE"))]
    if len(designs) != 1:
        raise ValueError("expected one Aragatz hardware handoff in XSA")
    header, limit = generate(designs[0], params.read_text(), os.environ.get("ARAGATZ_POSIX_GTU_NS"))
    (out/"board_layout.h").write_text(header)
    (out/"lscript.ld").write_text(reserve(ld.read_text(), limit))


if __name__ == "__main__":
    main()
