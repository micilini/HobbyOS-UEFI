#!/usr/bin/env bash
set -euo pipefail
umask 077
ulimit -c 0
out=${1:?provide a fresh output directory}
mkdir -- "$out"
files=(scripts/power-reset-mmio-host.c kernel/src/acpi/sleep.c
       kernel/src/memory/{cache_alias_history,physical_contract,ram_map_plan,mapping_core,cache_attributes}.c
       kernel/src/cpu/{cache_maintenance,control_policy}.c kernel/src/utils/bitmap.c)
flags=(-std=gnu11 -O2 -g -Wall -Wextra -Werror -fno-builtin -fno-pie -no-pie -ffunction-sections
       -fdata-sections -DHOBBYOS_CONTROL_POLICY_HOST_TEST -DHOBBYOS_CACHE_HOST_TEST)
gcc "${flags[@]}" -MM -MT '' "${files[@]}" > "$out/dependencies"
{
    echo scripts/test-power-reset-mmio.sh
    tr ' ' '\n' < "$out/dependencies" | grep -E '\.[ch]$'
} | sort -u | xargs sha256sum > "$out/inputs.sha256"
for mode in normal ubsan asan; do
    opts=()
    if [[ $mode == ubsan ]]; then opts=(-fsanitize=undefined -fno-sanitize-recover=all); fi
    if [[ $mode == asan ]]; then opts=(-fsanitize=address -fno-omit-frame-pointer); fi
    gcc "${flags[@]}" -Wl,--gc-sections "${opts[@]}" "${files[@]}" -o "$out/$mode"
    ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 timeout 10 "$out/$mode" > "$out/$mode.log" 2>&1
    grep -Fx 'PASS RESET_MMIO origin_refusals=37 writes=1' "$out/$mode.log"
done
sha256sum --quiet -c "$out/inputs.sha256"
