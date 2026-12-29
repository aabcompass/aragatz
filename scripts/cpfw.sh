#!/usr/bin/env bash
# Copy the existing Control BIT and ELF to the TFTP server over SSH.
set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
mode=control
if [[ $# == 1 && $1 == --control-wdt ]]; then
    mode=control_wdt
elif (( $# )); then
    echo "Usage: $0 [--control-wdt]" >&2
    exit 2
fi
config="$root/scripts/cpfw.conf"
if [[ ! -f "$config" || ! -r "$config" ]]; then
    echo "Create scripts/cpfw.conf from scripts/cpfw.conf.example first." >&2
    exit 2
fi

# Read the file as data, without executing shell commands or expanding values.
ip='' login='' port='' jump=''
while IFS= read -r line || [[ -n "$line" ]]; do
    line=${line%$'\r'}
    case "$line" in
        ''|'#'*) continue ;;
        IP=*)    ip=${line#*=} ;;
        LOGIN=*) login=${line#*=} ;;
        PORT=*)  port=${line#*=} ;;
        JUMP=*)  jump=${line#*=} ;;
        *) echo "Invalid line in scripts/cpfw.conf. Use KEY=value." >&2; exit 2 ;;
    esac
done < "$config"

if [[ ! $ip =~ ^[[:alnum:]][[:alnum:]._-]*$ ||
      ! $login =~ ^[[:alnum:]_][[:alnum:]_.-]*$ ||
      ! $port =~ ^[0-9]{1,5}$ ]] || (( 10#$port < 1 || 10#$port > 65535 )); then
    echo "Set IP, LOGIN and PORT (1-65535) in scripts/cpfw.conf." >&2
    exit 2
fi
if [[ -n $jump && ! $jump =~ ^[[:alnum:]_][[:alnum:]_.@,:-]*$ ]]; then
    echo "Invalid JUMP in scripts/cpfw.conf." >&2
    exit 2
fi

bit="$root/vitis_workspace/design_1_wrapper_1/export/design_1_wrapper_1/hw/design_1_wrapper.bit"
elf="$root/build/$mode/aragatz_control.elf"
for file in "$bit" "$elf"; do
    if [[ ! -f "$file" || ! -r "$file" || ! -s "$file" ]]; then
        echo "Missing, unreadable or empty file: $file" >&2
        exit 1
    fi
done

# The exported BIT may be owner-only (0600). Stage both TFTP files with
# read permissions and U-Boot filenames. Leave the local build untouched.
tmp=$(mktemp -d)
trap 'rm -f -- "$tmp/design_1_wrapper.bit" "$tmp/lwip_proj.elf"; rmdir -- "$tmp"' EXIT
install -m 0644 -- "$bit" "$tmp/design_1_wrapper.bit"
install -m 0644 -- "$elf" "$tmp/lwip_proj.elf"
opts=(-p -P "$port")
if [[ -n "$jump" ]]; then
    opts+=(-J "$jump")
fi
scp "${opts[@]}" -- "$tmp/design_1_wrapper.bit" "$tmp/lwip_proj.elf" "$login@$ip:/tftpboot/"
