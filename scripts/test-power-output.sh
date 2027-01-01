#!/usr/bin/env bash
set -euo pipefail
umask 077
ulimit -c 0
out=${1:?use a fresh output directory}
mkdir -- "$out"
sources=(scripts/power-output-host.c kernel/src/libc/string.c)
flags=(-std=gnu11 -O2 -g -Wall -Wextra -Werror -fno-builtin -ffunction-sections
       -fdata-sections -flto -fno-pie -no-pie)
# Let the host libc compare the kernel formatter's output independently.
rename=()
for fn in strlen strcmp strncmp strchr strcpy strcat; do rename+=("-D$fn=kernel_$fn"); done
gcc "${flags[@]}" -MM -MT '' "${sources[@]}" > "$out/dependencies"
{
    echo scripts/test-power-output.sh
    tr ' ' '\n' < "$out/dependencies" | grep -E '\.[ch]$'
} | sort -u | xargs sha256sum > "$out/inputs.sha256"
for mode in normal ubsan asan; do
    extra=()
    if [[ $mode == ubsan ]]; then extra=(-fsanitize=undefined -fno-sanitize-recover=all); fi
    if [[ $mode == asan ]]; then extra=(-fsanitize=address -fno-omit-frame-pointer); fi
    gcc "${flags[@]}" "${extra[@]}" "${rename[@]}" -c "${sources[1]}" -o "$out/$mode.o"
    gcc "${flags[@]}" "${extra[@]}" "${sources[0]}" "$out/$mode.o" -Wl,--gc-sections -o "$out/$mode"
    ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 timeout 10 "$out/$mode" > "$out/$mode.log" 2>&1
    grep -Fx 'POWER_OUTPUT cases=52 status=PASS' "$out/$mode.log"
done
sha256sum --quiet -c "$out/inputs.sha256"
