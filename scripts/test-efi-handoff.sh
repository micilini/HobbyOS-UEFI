#!/usr/bin/env bash
# Run from the project root. Keep each run in a new external directory.
set -euo pipefail
out=$(realpath -m "${1:?new output directory required}")
mkdir "$out"
export TMPDIR="$out" LC_ALL=C
ulimit -c 0
flags=(-std=gnu11 -Wall -Wextra -Werror -O2 -g -fno-pie -no-pie
       -fshort-wchar -DGNU_EFI_USE_MS_ABI -I/usr/include/efi -I/usr/include/efi/x86_64)
export ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1
sha256sum scripts/{test-efi-handoff.sh,efi-handoff-host.c,capacity-efi-host.c} \
    bootloader/src/{mem.c,starter.c,mem.h,starter.h,font.h,boot.h,gop.h,serial.h,utils.h,smbios.h,legacy_bios.h} \
    shared/{protocol.h,mem_map.h} > "$out/sources.sha256"
gcc --version > "$out/compiler.log"
run_case() {
    local name=$1
    shift
    local bin="$out/$name-$mode"
    local compile=(gcc "${flags[@]}" "${extra[@]}" "$@" -o "$bin")
    printf '%q ' "${compile[@]}" > "$bin.log"
    printf '\n' >> "$bin.log"
    "${compile[@]}" 2>&1 | tee -a "$bin.log"
    timeout 30 "$bin" 2>&1 | tee "$bin.result" | tee -a "$bin.log"
}
for mode in normal ubsan asan; do
    case "$mode" in
        normal) extra=() ;;
        ubsan)  extra=(-fsanitize=undefined -fno-sanitize-recover=all) ;;
        asan)   extra=(-fsanitize=address -fno-omit-frame-pointer) ;;
    esac
    echo "EFI handoff $mode"
    run_case capacity scripts/capacity-efi-host.c bootloader/src/mem.c
    run_case handoff scripts/efi-handoff-host.c
done
for name in capacity handoff; do
    cmp "$out/$name-normal.result" "$out/$name-ubsan.result"
    cmp "$out/$name-normal.result" "$out/$name-asan.result"
done
sha256sum --check --quiet "$out/sources.sha256"
