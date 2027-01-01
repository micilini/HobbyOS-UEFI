#!/usr/bin/env bash
set -euo pipefail
umask 077
ulimit -c 0
out=${1:?provide a fresh output directory}
mkdir "$out"
files=(scripts/pci-origin-host.c kernel/src/memory/{cache_alias_history,physical_contract,ram_map_plan,mapping_core,cache_attributes}.c
       kernel/src/cpu/{cache_maintenance,control_policy}.c kernel/src/utils/bitmap.c)
sha256sum "${files[@]}" scripts/{device-origin-host.c,test-pci-origin.sh} kernel/src/drivers/pci_ecam.{c,h} \
  kernel/src/power/{reset,sleep}_mmio.h kernel/src/memory/mmio_mapping.h \
  kernel/src/memory/{physical_internal.h,physical_translation.c,owned_mapping.c,device_origin.c} > "$out/inputs.sha256"
for mode in normal ubsan asan; do
    opts=()
    if [[ $mode == ubsan ]]; then opts=(-fsanitize=undefined -fno-sanitize-recover=all); fi
    if [[ $mode == asan ]]; then opts=(-fsanitize=address -fno-omit-frame-pointer); fi
    gcc -std=gnu11 -O2 -g -Wall -Wextra -Werror -fno-builtin -fno-pie -no-pie -ffunction-sections \
        -fdata-sections -Wl,--gc-sections -DHOBBYOS_CONTROL_POLICY_HOST_TEST -DHOBBYOS_CACHE_HOST_TEST \
        "${opts[@]}" "${files[@]}" -o "$out/$mode"
    ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 timeout 10 "$out/$mode" > "$out/$mode.log" 2>&1
    grep -Fx 'PASS PCI_ORIGIN buses=4-7 descriptors=14' "$out/$mode.log"
done
sha256sum --quiet -c "$out/inputs.sha256"
