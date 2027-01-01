#!/usr/bin/env bash
set -euo pipefail
umask 077
ulimit -c 0
out=${1:?specify a new output directory}
mkdir "$out"
mem=kernel/src/memory
files=(scripts/firmware-storage-host.c "$mem"/{cache_alias_history,physical_contract,ram_map_plan,mapping_core,cache_attributes}.c
       kernel/src/cpu/{cache_maintenance,control_policy}.c kernel/src/utils/bitmap.c)
sha256sum "${files[@]}" scripts/{device-origin-host.c,acpi-consumers-host.c,test-firmware-storage.sh} kernel/src/{acpi/acpi.h,power/power.c,power/power_ports.h,drivers/watchdog/acpi_wd{at,rt}.c} "$mem"/{physical_internal.h,physical_translation.c,owned_mapping.c} > "$out/inputs.sha256"
for mode in normal ubsan asan; do
    flags=()
    if [[ $mode == ubsan ]]; then flags=(-fsanitize=undefined -fno-sanitize-recover=all); fi
    if [[ $mode == asan ]]; then flags=(-fsanitize=address -fno-omit-frame-pointer); fi
    gcc -std=gnu11 -O2 -g -Wall -Wextra -Werror -fno-builtin -fno-pie -no-pie -ffunction-sections \
        -fdata-sections -Wl,--gc-sections -DHOBBYOS_CONTROL_POLICY_HOST_TEST -DHOBBYOS_CACHE_HOST_TEST \
        "${flags[@]}" "${files[@]}" -o "$out/$mode"
    ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 timeout 10 "$out/$mode" > "$out/$mode.log" 2>&1
    grep -Fx 'FIRMWARE_STORAGE cases=68 status=PASS' "$out/$mode.log"
    gcc -std=gnu11 -O2 -g -Wall -Wextra -Werror -fno-builtin -fno-pie -no-pie -ffunction-sections \
        -fdata-sections -Wl,--gc-sections "${flags[@]}" scripts/acpi-consumers-host.c -o "$out/fields-$mode"
    ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 timeout 10 "$out/fields-$mode" > "$out/fields-$mode.log" 2>&1
    grep -Fx 'ACPI_CONSUMERS checks=533 status=PASS' "$out/fields-$mode.log"
done
sha256sum --quiet -c "$out/inputs.sha256"
