#!/usr/bin/env bash
# Run the real runtime validator and paging helpers without calling firmware.
set -euo pipefail
umask 077
ulimit -c 0
out=${1:?use a fresh output directory}
mkdir "$out"
sources=(scripts/efi-reset-host.c kernel/src/memory/{paging_entry,ram_map_plan}.c)
flags=(-std=gnu11 -O2 -g -Wall -Wextra -Werror -fno-builtin -ffunction-sections
       -fdata-sections -fno-pie -no-pie)
gcc "${flags[@]}" -MM -MT '' "${sources[@]}" > "$out/dependencies"
{
    echo scripts/test-efi-reset.sh
    tr ' ' '\n' < "$out/dependencies" | grep -E '\.[ch]$'
} | sort -u | xargs sha256sum > "$out/inputs.sha256"
for mode in normal ubsan asan; do
    extra=()
    if [[ $mode == ubsan ]]; then extra=(-fsanitize=undefined -fno-sanitize-recover=all); fi
    if [[ $mode == asan ]]; then extra=(-fsanitize=address -fno-omit-frame-pointer); fi
    gcc "${flags[@]}" "${extra[@]}" "${sources[@]}" -Wl,--gc-sections -lz -o "$out/$mode"
    ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 timeout 20 "$out/$mode" >"$out/$mode.log" 2>&1
    grep -Fx 'EFI_RESET cases=246 private_pages=8 status=PASS' "$out/$mode.log"
    grep -Fx 'EFI_MAT mixed_cases=73 versions=2 strides=28 status=PASS' "$out/$mode.log"
done
sha256sum --quiet -c "$out/inputs.sha256"
