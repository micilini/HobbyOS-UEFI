#!/usr/bin/env bash
# Standalone geometry replay with synthetic firmware contents and no EFI calls.
# Optional second argument verifies the embedded extents against a host capture.
# Use --expect-page-limit as the third argument only with the pre-fix source.
set -euo pipefail
umask 077
ulimit -c 0
out=${1:?use a fresh output directory}
shift
expected='EFI_LAYOUT regions=8 runtime_pages=76020 stack_pages=4 leaves_2m=136 leaves_4k=6392 mmio_4k=20 status=PASS'
if (( $# == 2 )) && [[ $2 == --expect-page-limit ]]; then
    expected='EFI_LAYOUT expected_refusal=runtime-page-limit status=REPRODUCED'
elif (( $# > 1 )); then
    exit 2
fi
mkdir -- "$out"
sources=(scripts/efi-runtime-layout-host.c kernel/src/memory/{paging_entry,ram_map_plan}.c)
flags=(-std=gnu11 -O2 -g -Wall -Wextra -Werror -fno-builtin -ffunction-sections
       -fdata-sections -fno-pie -no-pie)
gcc "${flags[@]}" -MM -MT '' "${sources[@]}" > "$out/dependencies"
{
    echo scripts/test-efi-runtime-layout.sh
    tr ' ' '\n' < "$out/dependencies" | grep -E '\.[ch]$'
} | sort -u | xargs sha256sum > "$out/inputs.sha256"
if (( $# )); then sha256sum -- "$1" >> "$out/inputs.sha256"; fi
for mode in normal ubsan asan; do
    extra=()
    if [[ $mode == ubsan ]]; then extra=(-fsanitize=undefined -fno-sanitize-recover=all); fi
    if [[ $mode == asan ]]; then extra=(-fsanitize=address -fno-omit-frame-pointer); fi
    gcc "${flags[@]}" "${extra[@]}" "${sources[@]}" -Wl,--gc-sections -lz -o "$out/$mode"
    ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 timeout 20 "$out/$mode" "$@" > "$out/$mode.log" 2>&1
    grep -Fx "$expected" "$out/$mode.log"
    cmp "$out/normal.log" "$out/$mode.log"
done
sha256sum --quiet -c "$out/inputs.sha256"
