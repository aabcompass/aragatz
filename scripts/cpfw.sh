#!/usr/bin/env bash
# Copy and verify Control BIT and ELF over SSH. --check skips the upload.
set -euo pipefail

check_only=0
mode=control
for opt in "$@"; do
    case "$opt" in
        --check) check_only=1 ;;
        --control-wdt) mode=control_wdt ;;
        *) echo "Usage: $0 [--check] [--control-wdt]" >&2; exit 2 ;;
    esac
done

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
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

# Hash exactly the staged bytes under their U-Boot names. Do this before
# scp, so a failed local checksum cannot replace a working pair on the server.
sums=$(cd -- "$tmp" && sha256sum -- design_1_wrapper.bit lwip_proj.elf)
via=()
if [[ -n $jump ]]; then
    via=(-J "$jump")
fi
if (( ! check_only )); then
    scp -p -P "$port" "${via[@]}" -- "$tmp/design_1_wrapper.bit" "$tmp/lwip_proj.elf" "$login@$ip:/tftpboot/"
fi

# Only read the published files. Compare both named hashes locally so
# even a successful SSH exit with missing output cannot pass verification.
printf 'Checking /tftpboot against build/%s (SHA-256)\n' "$mode"
if ! remote_sums=$(ssh -nT -p "$port" "${via[@]}" -- "$login@$ip" '
    cd /tftpboot || exit 1
    for file in design_1_wrapper.bit lwip_proj.elf; do
        perm=$(stat -c %a -- "$file") || exit 1
        if [ "$perm" != 644 ]; then
            echo "$file has mode $perm, expected 644" >&2
            exit 1
        fi
    done
    sha256sum -- design_1_wrapper.bit lwip_proj.elf
'); then
    echo "TFTP verification failed. Check both files before rebooting." >&2
    exit 1
fi
if [[ $remote_sums != "$sums" ]]; then
    printf 'SHA-256 mismatch. Check both files before rebooting.\nLocal\n%s\n/tftpboot\n%s\n' \
        "$sums" "$remote_sums" >&2
    exit 1
fi
printf '%s\n' "$sums"
echo "BIT and ELF verified (SHA-256, mode 0644)."
