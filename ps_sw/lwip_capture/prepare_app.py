#!/usr/bin/env python3
"""Install the capture sources into the src/ of a second Vitis 2023.1 echo project."""
import argparse
from pathlib import Path
import re
import shutil

HERE = Path(__file__).resolve().parent
BASE = 0x10000000
LIMIT = 0x10100000
SYMBOL = "__aragatz_capture_base"


def reserve(script, limit=LIMIT):
    # The classic Vitis linker generator uses literal addresses in MEMORY.
    memory = re.search(r"\bMEMORY\s*\{([^{}]*)\}", script, re.S)
    if not memory:
        raise ValueError("no Vitis MEMORY block")
    token = r"(?:0[xX][0-9a-fA-F]+|[0-9]+)"
    line = re.compile(r"(\s*([\w.]+)(?:\s*\([^)]*\))?\s*:\s*ORIGIN\s*=\s*("
                      + token + r")\s*,\s*LENGTH\s*=\s*)(" + token + r")\s*", re.I)
    entries, assertions = [], []
    found = False
    for original in memory[1].splitlines():
        if not original.strip():
            entries.append(original)
            continue
        match = line.fullmatch(original)
        if not match:
            raise ValueError(f"unrecognized MEMORY region: {original}")
        name = match[2]
        origin, size = int(match[3], 0), int(match[4], 0)
        if name == "ps7_ddr_0":
            if found or not (origin < BASE and origin + size >= limit):
                raise ValueError("unexpected ps7_ddr_0 extent")
            original = match[1] + hex(BASE - origin)
            found = True
        elif origin < limit and origin + size > BASE:
            raise ValueError(f"{name} also maps the Capture window")
        entries.append(original)
        assertions.append(f'ASSERT(ORIGIN({name}) >= __aragatz_capture_limit || '
                          f'ORIGIN({name}) + LENGTH({name}) <= {SYMBOL}, '
                          f'"{name} overlaps Capture DDR")')
    if not found:
        raise ValueError("no ps7_ddr_0; inspect XSA and linker script")
    return (script[:memory.start(1)] + "\n".join(entries) + "\n" + script[memory.end(1):]
            + f"\n{SYMBOL} = {hex(BASE)};\n__aragatz_capture_limit = {hex(limit)};\n"
            + "\n".join(assertions) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("src", type=Path, help="src directory of the capture app")
    args = parser.parse_args()
    src = args.src
    if not all((src / f).is_file() for f in ("main.c", "echo.c", "platform_config.h", "lscript.ld")):
        parser.error("expected a generated raw echo src/ with main.c, echo.c, platform_config.h, lscript.ld")
    if not re.search(r"\bxemacif_input\s*\(", (src / "main.c").read_text()):
        parser.error("main.c is missing the Xilinx raw adapter loop")
    linker = src / "lscript.ld"
    script = linker.read_text()
    if SYMBOL not in script:
        try:
            updated = reserve(script)
        except ValueError as exc:
            parser.error(str(exc))
        # Never destroy the generated original when reinstalling the sources.
        with (src / "lscript.ld.original").open("x") as backup:
            backup.write(script)
        linker.write_text(updated)
    for name in ("capture.c", "capture.h", "server.c"):
        shutil.copyfile(HERE / name, src / ("echo.c" if name == "server.c" else name))
    shutil.copyfile(HERE.parent / "baremetal/include/aragatz_hw.h", src / "aragatz_hw.h")
    print(f"Capture sources installed in {src}; rebuild this app and inspect its ELF map.")


if __name__ == "__main__":
    main()
