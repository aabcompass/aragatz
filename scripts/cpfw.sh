#!/usr/bin/env bash
# Copy the existing Control BIT and ELF to the TFTP server over SSH.
set -euo pipefail

SERVER=''  # [user@]IP of the TFTP server
PORT=''    # SSH port on that server
JUMP=''    # Optional SSH jump host: [user@]host[:port]

if [[ -z "$SERVER" || -z "$PORT" ]]; then
    echo "Set SERVER and PORT in scripts/cpfw.sh first." >&2
    exit 2
fi

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
bit="$root/vitis_workspace/design_1_wrapper_1/export/design_1_wrapper_1/hw/design_1_wrapper.bit"
elf="$root/build/control/aragatz_control.elf"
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
opts=(-p -P "$PORT")
if [[ -n "$JUMP" ]]; then
    opts+=(-J "$JUMP")
fi
scp "${opts[@]}" -- "$tmp/design_1_wrapper.bit" "$tmp/lwip_proj.elf" "$SERVER:/tftpboot/"
