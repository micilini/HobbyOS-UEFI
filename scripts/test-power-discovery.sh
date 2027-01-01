#!/usr/bin/env bash
set -euo pipefail
umask 077
ulimit -c 0
out=${1:?use a fresh output directory}
mkdir "$out"
sha256sum scripts/{power-discovery-host.c,test-power-discovery.sh} kernel/src/acpi/{sleep.c,sleep.h,acpi.h,aml_static.h} \
    kernel/src/power/{power_sequence.h,efi_reset.h,wake_status.h} > "$out/inputs.sha256"
for mode in normal ubsan asan; do
    flags=()
    if [[ $mode == ubsan ]]; then flags=(-fsanitize=undefined -fno-sanitize-recover=all); fi
    if [[ $mode == asan ]]; then flags=(-fsanitize=address -fno-omit-frame-pointer); fi
    gcc -std=gnu11 -O2 -g -Wall -Wextra -Werror -fno-builtin -fno-pie -no-pie \
        "${flags[@]}" scripts/power-discovery-host.c -o "$out/$mode"
    ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 timeout 10 "$out/$mode" >"$out/$mode.log" 2>&1
    grep -Fx 'POWER_DISCOVERY cases=265871 status=PASS' "$out/$mode.log"
done
sha256sum --quiet -c "$out/inputs.sha256"
