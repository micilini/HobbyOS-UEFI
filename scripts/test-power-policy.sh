#!/usr/bin/env bash
set -euo pipefail
umask 077
ulimit -c 0
out=$(realpath -m "${1:?use a fresh output directory}")
mkdir "$out"
export TMPDIR="$out" LC_ALL=C
export ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1
sha256sum shared/{protocol.h,mem_map.h} kernel/src/acpi/{acpi,aml_static,sleep}.h \
    kernel/src/power/{platform_policy,efi_reset,power_sequence}.h kernel/src/power/power_sequence.c \
    scripts/{power-policy-host.c,test-power-policy.sh} > "$out/inputs.sha256"
gcc --version > "$out/compiler.log"
for mode in normal ubsan asan; do
    flags=()
    case "$mode" in
        ubsan) flags=(-fsanitize=undefined -fno-sanitize-recover=all) ;;
        asan) flags=(-fsanitize=address -fno-omit-frame-pointer) ;;
    esac
    gcc -std=gnu11 -O2 -g -Wall -Wextra -Werror -fno-builtin -fno-pie -no-pie \
        "${flags[@]}" scripts/power-policy-host.c kernel/src/power/power_sequence.c -o "$out/$mode"
    timeout 15 "$out/$mode" > "$out/$mode.log" 2>&1
    grep -Fx 'POWER_FIRMWARE_PROFILE arch_values=65536 oem_positions=14 status=PASS' "$out/$mode.log"
    grep -Fx 'POWER_POLICY rules=38 cases=1333 status=PASS' "$out/$mode.log"
    grep -Fx 'POWER_POLICY_VARIANTS cases=258 status=PASS' "$out/$mode.log"
    grep -Fx 'POWER_POLICY_SELECTION rules=38 cases=304 status=PASS' "$out/$mode.log"
done
cmp "$out/normal.log" "$out/ubsan.log"
cmp "$out/normal.log" "$out/asan.log"
sha256sum --quiet -c "$out/inputs.sha256"
