#!/usr/bin/env bash
set -euo pipefail
umask 077
ulimit -c 0
out=${1:?use a fresh output directory}
mkdir -- "$out"
sources=(scripts/pci-reset-host.c kernel/src/drivers/{pci_ecam,device_registry}.c kernel/src/power/pci_reset.c)
flags=(-std=gnu11 -O2 -g -Wall -Wextra -Werror -fno-builtin -ffunction-sections -fdata-sections -fno-pie -no-pie)
gcc "${flags[@]}" -MM -MT '' "${sources[@]}" > "$out/dependencies"
{
    echo scripts/test-pci-reset.sh
    tr ' ' '\n' < "$out/dependencies" | grep -E '\.[ch]$'
} | sort -u | xargs sha256sum > "$out/inputs.sha256"
for mode in normal ubsan asan; do
    opts=()
    if [[ $mode == ubsan ]]; then opts=(-fsanitize=undefined -fno-sanitize-recover=all); fi
    if [[ $mode == asan ]]; then opts=(-fsanitize=address -fno-omit-frame-pointer); fi
    gcc "${flags[@]}" "${opts[@]}" -Wl,--gc-sections "${sources[@]}" -o "$out/$mode"
    ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 timeout 15 "$out/$mode" > "$out/$mode.log" 2>&1
    grep -Fx 'PCI_RESET cases=44 status=PASS' "$out/$mode.log"
done
sha256sum --quiet -c "$out/inputs.sha256"
