#!/usr/bin/env bash
# Standalone Zynq-7000 diagnostic. No generated hardware or BSP files.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
app="$root/ps_sw/ps_diag"
out="$root/build/ps_diag"
mkdir -p "$out"
stage=$(mktemp -d "$out/.build.XXXXXXXX")
trap 'rm -rf -- "$stage"' EXIT
export TMPDIR="$stage"

if [[ -z ${ZIG:-} ]] && { [[ -n ${ARM_GCC:-} ]] || command -v arm-none-eabi-gcc >/dev/null; }; then
    cc=("${ARM_GCC:-arm-none-eabi-gcc}" -mcpu=cortex-a9 -mfloat-abi=soft)
else
    # Do not assume a coprocessor or support for unaligned transfers after bootelf.
    cc=("${ZIG:-zig}" cc -target arm-freestanding-eabi
        -mcpu=cortex_a9-neon-vfp3-vfp2+strict_align -mfpu=none -msoft-float
        -fno-vectorize -fno-slp-vectorize -fno-sanitize=all)
fi
"${cc[@]}" -marm -mno-unaligned-access -ffreestanding -fno-builtin \
    -nostdlib -fno-stack-protector -fno-unwind-tables -fno-asynchronous-unwind-tables \
    -std=c11 -Wall -Wextra -Werror -Os -T "$app/diag.ld" -Wl,--build-id=none \
    "$app/entry.S" "$app"/*.c -o "$stage/lwip_proj.elf"
mv "$stage"/lwip_proj.elf "$out/"
printf 'ELF %s/lwip_proj.elf\n' "$out"
