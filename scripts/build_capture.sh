#!/usr/bin/env bash
# Usage: ./scripts/build_capture.sh [--control] [vitis_workspace]
# ARM_GCC can override the compiler, e.g. ARM_GCC=/opt/Xilinx/.../arm-none-eabi-gcc.
set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
control=0
if [[ ${1:-} == --control ]]; then control=1; shift; fi
ws=$(cd -- "${1:-$root/vitis_workspace}" && pwd)
echo_src="$ws/lwip_test/src"
platform=design_1_wrapper_1
bsp="$ws/$platform/export/$platform/sw/$platform/lwip_test_bsp"
inc="$bsp/bspinclude/include"
lib="$bsp/bsplib/lib"
app="$root/ps_sw/lwip_capture"
out="$root/build/lwip_capture"

name=aragatz_capture
flags=()
if ((control)); then
    app="$root/ps_sw/control"
    out="$root/build/control"
    name=aragatz_control
    flags+=(-Wl,--wrap=outbyte)
fi

cpu=(-mcpu=cortex-a9 -mfpu=vfpv3 -mfloat-abi=hard)
names=(arm-none-eabi-gcc arm-xilinx-eabi-gcc)
if [[ -n ${ARM_GCC:-} ]]; then
    candidates=("$ARM_GCC")
else
    roots=()
    [[ -z ${XILINX_VITIS:-} ]] || roots+=("$XILINX_VITIS")
    roots+=("$HOME/vivado_installed/Vitis/2023.1")
    if xsct=$(type -P xsct); then
        roots+=("$(dirname -- "$(dirname -- "$xsct")")")
    fi
    candidates=()
    for vitis in "${roots[@]}"; do
        [[ -d "$vitis/gnu/aarch32" ]] || continue
        candidates+=("$vitis/gnu/aarch32/lin/gcc-arm-none-eabi/bin/arm-none-eabi-gcc")
        while IFS= read -r -d '' driver; do
            candidates+=("$driver")
        done < <(find -H "$vitis/gnu/aarch32" \
            \( -name arm-none-eabi-gcc -o -name arm-xilinx-eabi-gcc \) -print0)
    done
    candidates+=("${names[@]}")
fi

cc=
declare -A tried=()
for driver in "${candidates[@]}"; do
    path=$(type -P -- "$driver") || continue
    [[ "$path" == /* ]] || path="$PWD/$path"
    [[ -z ${tried["$path"]:-} ]] || continue
    tried["$path"]=1
    printf 'Checking CC %s\n' "$path"
    # Test the options actually used by the build. GCC target triples vary by vendor.
    if PATH="${path%/*}:$PATH" "$path" "${cpu[@]}" -x c -c -o /dev/null - <<'C'
#if !defined(__arm__) || defined(__linux__)
#error Expected a bare-metal ARM toolchain
#endif
int aragatz_cc_probe;
C
    then
        cc="$path"
        export PATH="${cc%/*}:$PATH"
        break
    fi
done
if [[ -z "$cc" ]]; then
    if [[ -n ${ARM_GCC:-} ]]; then
        printf 'ARM_GCC=%s is missing or could not compile for Cortex-A9.\n' "$ARM_GCC" >&2
    else
        printf 'No usable Cortex-A9 GCC. Checked PATH and gnu/aarch32 under:\n' >&2
        printf '  %s\n' "${roots[@]}" >&2
    fi
    exit 1
fi
for file in "$echo_src"/{main.c,platform_zynq.c,lscript.ld,Xilinx.spec} \
            "$inc"/{xparameters.h,lwipopts.h,lwip/tcp.h} "$lib"/{libxil.a,liblwip4.a,xil-crt0.o}; do
    [[ -f "$file" ]] || { echo "Missing file from the working echo project: $file" >&2; exit 1; }
done

mkdir -p -- "$out"
stage=$(mktemp -d "$out/.compile.XXXXXXXX")
trap 'rm -rf -- "$stage"' EXIT
# Reserve Capture DDR in a private copy of the echo linker script.
if ((control)); then
    python3 -B "$app/layout.py" "$ws/$platform/export/$platform/hw/design_1_wrapper.xsa" "$inc/xparameters.h" "$echo_src/lscript.ld" "$stage"
    sources=("$app"/*.c)
else
    python3 -B - "$app" "$echo_src/lscript.ld" "$stage/lscript.ld" <<'PY'
from pathlib import Path
import sys
sys.path.insert(0, sys.argv[1])
from prepare_app import reserve
Path(sys.argv[3]).write_text(reserve(Path(sys.argv[2]).read_text()))
PY

    sources=("$app/capture.c" "$app/server.c")
fi
for source in "$echo_src"/*.c; do
    [[ ${source##*/} == echo.c ]] || sources+=("$source")
done

printf 'CC %s\nBSP %s\n' "$(command -v "$cc")" "$bsp"
(
    cd -- "$stage"
    "$cc" "${cpu[@]}" -O2 -g -std=gnu11 \
        "${flags[@]}" -I "$stage" -I "$inc" -I "$echo_src" -I "$root/ps_sw/baremetal/include" \
        -specs="$echo_src/Xilinx.spec" -B"$lib/" -L "$lib" -T lscript.ld \
        "${sources[@]}" -Wl,--start-group -llwip4 -lxil -lgcc -lc -Wl,--end-group \
        -Wl,--build-id=none,-Map="$name.map" -o "$name.elf"
    exec 9<"$out"
    flock -x 9
    mv -- "$name.map" "$name.elf" "$out/"
)
printf 'ELF %s/%s.elf\n' "$out" "$name"
