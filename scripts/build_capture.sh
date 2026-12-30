#!/usr/bin/env bash
# Usage: ./scripts/build_capture.sh [--control|--control-wdt|--hvps-lab|--hw-tests] [vitis_workspace]
# ARM_GCC can override the compiler, e.g. ARM_GCC=/opt/Xilinx/.../arm-none-eabi-gcc.
set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
mode=capture
case ${1:-} in
    --control)  mode=control; shift ;;
    --control-wdt) mode=control_wdt; shift ;;
    --hvps-lab) mode=hvps_lab; shift ;;
    --hw-tests) mode=hw-tests; shift ;;
esac
if (( $# > 1 )) || [[ ${1:-} == --* ]]; then
    echo "Usage: $0 [--control|--control-wdt|--hvps-lab|--hw-tests] [vitis_workspace]" >&2
    exit 2
fi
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
if [[ $mode == control || $mode == control_wdt || $mode == hvps_lab ]]; then
    app="$root/ps_sw/control"
    out="$root/build/$mode"
    name=aragatz_control
    # Keep the generated echo main intact. Check PS before it starts lwIP
    # and keep the static GEM0 address even when the BSP includes DHCP.
    flags+=(-Wl,--wrap=outbyte -Wl,--wrap=main -Wl,--wrap=xemac_add -Wl,--wrap=dhcp_start)
    # Physical wiring for power control and GPIO status. No effect on DAC or cathodes.
    if [[ -v HVPS_EC_MASK ]]; then
        if [[ ! $HVPS_EC_MASK =~ ^0[xX][[:xdigit:]]{1,3}$ ]] || (( HVPS_EC_MASK > 0x1ff )); then
            echo "HVPS_EC_MASK must be hexadecimal in 0x000..0x1ff (bit 0 = EC1)." >&2
            exit 2
        fi
        flags+=("-DARAGATZ_HVPS_EC_MASK=$HVPS_EC_MASK")
    fi
    if [[ $mode == control_wdt ]]; then
        flags+=(-DARAGATZ_BOOT_WDT=1)
        echo "Boot watchdog: send aragatz info within 60 seconds of each ELF start."
    elif [[ $mode == hvps_lab ]]; then
        flags+=(-DARAGATZ_HVPS_LAB=1)
        echo "HVPS SPI and manual cathode lab build. Use only with the HV module disconnected."
    fi
elif [[ $mode == hw-tests ]]; then
    app="$root/ps_sw/baremetal"
    out="$root/build/hw_tests"
    name=aragatz_hw_tests
    flags+=(-DARAGATZ_AUTORUN=0 -I "$app/tests")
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
required=("$echo_src"/{lscript.ld,Xilinx.spec} "$inc/xparameters.h" "$lib"/{libxil.a,xil-crt0.o})
libraries=(-lxil -lgcc -lc)
if [[ $mode != hw-tests ]]; then
    required+=("$echo_src"/{main.c,platform_zynq.c} "$inc"/{lwipopts.h,lwip/tcp.h} "$lib/liblwip4.a")
    libraries=(-llwip4 "${libraries[@]}")
fi
for file in "${required[@]}"; do
    [[ -f "$file" ]] || { echo "Missing file from the working echo project: $file" >&2; exit 1; }
done

mkdir -p -- "$out"
stage=$(mktemp -d "$out/.compile.XXXXXXXX")
trap 'rm -rf -- "$stage"' EXIT
# Reserve Capture DDR in a private copy of the echo linker script.
if [[ $mode == control || $mode == control_wdt || $mode == hvps_lab ]]; then
    python3 -B "$app/layout.py" "$ws/$platform/export/$platform/hw/design_1_wrapper.xsa" "$inc/xparameters.h" "$echo_src/lscript.ld" "$stage"
    sources=("$app"/*.c)
else
    python3 -B - "$root/ps_sw/lwip_capture" "$echo_src/lscript.ld" "$stage/lscript.ld" <<'PY'
from pathlib import Path
import sys
sys.path.insert(0, sys.argv[1])
from prepare_app import reserve
Path(sys.argv[3]).write_text(reserve(Path(sys.argv[2]).read_text()))
PY

    if [[ $mode == hw-tests ]]; then
        sources=("$app/main.c" "$app/tests/hw_tests.c" "$app/tests/ddr_tests.c")
    else
        sources=("$app/capture.c" "$app/server.c")
    fi
fi
if [[ $mode != hw-tests ]]; then
    for source in "$echo_src"/*.c; do
        [[ ${source##*/} == echo.c ]] || sources+=("$source")
    done
fi

printf 'CC %s\nBSP %s\n' "$(command -v "$cc")" "$bsp"
(
    cd -- "$stage"
    "$cc" "${cpu[@]}" -O2 -g -std=gnu11 \
        "${flags[@]}" -I "$stage" -I "$inc" -I "$echo_src" -I "$root/ps_sw/baremetal/include" \
        -specs="$echo_src/Xilinx.spec" -B"$lib/" -L "$lib" -T lscript.ld \
        "${sources[@]}" -Wl,--start-group "${libraries[@]}" -Wl,--end-group \
        -Wl,--build-id=none,-Map="$name.map" -o "$name.elf"
    exec 9<"$out"
    flock -x 9
    mv -- "$name.map" "$name.elf" "$out/"
)
printf 'ELF %s/%s.elf\n' "$out" "$name"
