#!/usr/bin/env bash
set -euo pipefail
umask 077
ulimit -c 0
if [[ $# == 0 ]]; then
    out=$(mktemp -d)
    printf 'Results in %s\n' "$out"
else
    out=$(realpath -m "$1")
    mkdir -- "$out"
fi
cd "$(dirname "$0")/.."
export TMPDIR="$out" LC_ALL=C
export ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1
sources=(scripts/mem-regions-host.c kernel/src/shell/commands/cmd_mem.c
         kernel/src/memory/physical_contract.c kernel/src/libc/string.c)
flags=(-std=gnu11 -I. -O2 -g -Wall -Wextra -Werror -fno-builtin -fno-pie
       -no-pie -ffunction-sections -fdata-sections)
gcc --version > "$out/compiler.log"
gcc "${flags[@]}" -MM -MT '' "${sources[@]}" > "$out/dependencies"
{
    echo scripts/test-mem-regions.sh
    echo kernel/src/shell/commands/registry.c
    tr ' ' '\n' < "$out/dependencies" | grep -E '\.[ch]$'
} | sort -u | xargs sha256sum > "$out/inputs.sha256"
for mode in normal ubsan asan serial; do
    extra=()
    case "$mode" in
        ubsan) extra=(-fsanitize=undefined -fno-sanitize-recover=all) ;;
        asan) extra=(-fsanitize=address -fno-omit-frame-pointer) ;;
        serial) extra=(-DHOBBYOS_SELFTEST=1 -DHOBBYOS_SERIAL_CONSOLE=1) ;;
    esac
    gcc "${flags[@]}" "${extra[@]}" "${sources[@]}" -Wl,--gc-sections -o "$out/$mode"
    timeout 15 "$out/$mode" > "$out/$mode.log" 2>&1
    grep -Fx 'MEM_REGIONS pages=143 descriptors=1128 cases=162 status=PASS' "$out/$mode.log"
done
sha256sum --quiet -c "$out/inputs.sha256"
