#!/usr/bin/env bash
# Usage: ./scripts/build_capture.sh [vitis_workspace]
# ARM_GCC can override the compiler, e.g. ARM_GCC=/opt/Xilinx/.../arm-none-eabi-gcc.
set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
ws=$(cd -- "${1:-$root/vitis_workspace}" && pwd)
echo_src="$ws/lwip_test/src"
platform=design_1_wrapper_1
bsp="$ws/$platform/export/$platform/sw/$platform/lwip_test_bsp"
inc="$bsp/bspinclude/include"
lib="$bsp/bsplib/lib"
app="$root/ps_sw/lwip_capture"
out="$root/build/lwip_capture"

cc=${ARM_GCC:-}
if [[ -z "$cc" ]]; then
    vitis=${XILINX_VITIS:-"$HOME/vivado_installed/Vitis/2023.1"}
    cc="$vitis/gnu/aarch32/lin/gcc-arm-none-eabi/bin/arm-none-eabi-gcc"
    [[ -x "$cc" ]] || cc=arm-none-eabi-gcc
fi
if ! command -v "$cc" >/dev/null || [[ $("$cc" -dumpmachine) != arm-none-eabi ]]; then
    echo "Set ARM_GCC to the Vitis 2023.1 arm-none-eabi-gcc executable." >&2
    exit 1
fi
cc=$(realpath -- "$(command -v "$cc")")
for file in "$echo_src"/{main.c,platform_zynq.c,lscript.ld,Xilinx.spec} \
            "$inc"/{xparameters.h,lwipopts.h,lwip/tcp.h} "$lib"/{libxil.a,liblwip4.a,xil-crt0.o}; do
    [[ -f "$file" ]] || { echo "Missing file from the working echo project: $file" >&2; exit 1; }
done

mkdir -p -- "$out"
stage=$(mktemp -d "$out/.compile.XXXXXXXX")
trap 'rm -rf -- "$stage"' EXIT
# Reserve Capture DDR in a private copy of the echo linker script.
python3 -B - "$app" "$echo_src/lscript.ld" "$stage/lscript.ld" <<'PY'
from pathlib import Path
import sys
sys.path.insert(0, sys.argv[1])
from prepare_app import reserve
Path(sys.argv[3]).write_text(reserve(Path(sys.argv[2]).read_text()))
PY

sources=("$app/capture.c" "$app/server.c")
for source in "$echo_src"/*.c; do
    [[ ${source##*/} == echo.c ]] || sources+=("$source")
done

printf 'CC %s\nBSP %s\n' "$(command -v "$cc")" "$bsp"
(
    cd -- "$stage"
    "$cc" -mcpu=cortex-a9 -mfpu=vfpv3 -mfloat-abi=hard -O2 -g -std=gnu11 \
        -I "$inc" -I "$echo_src" -I "$root/ps_sw/baremetal/include" \
        -specs="$echo_src/Xilinx.spec" -B"$lib/" -L "$lib" -T lscript.ld \
        "${sources[@]}" -Wl,--start-group -llwip4 -lxil -lgcc -lc -Wl,--end-group \
        -Wl,--build-id=none,-Map=aragatz_capture.map -o aragatz_capture.elf
    exec 9<"$out"
    flock -x 9
    mv -- aragatz_capture.map aragatz_capture.elf "$out/"
)
printf 'ELF %s/aragatz_capture.elf\n' "$out"
