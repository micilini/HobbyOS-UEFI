#!/usr/bin/env bash
# Optional arguments after the output directory are pairs of saved FADT path
# and expected PM1a event port. No power operation touches the host.
set -euo pipefail
umask 077
ulimit -c 0
out=${1:?use a fresh output directory}
shift
if (( $# % 2 )); then echo "Expected FADT and port pairs" >&2; exit 2; fi
mkdir "$out"
inputs=(kernel/src/acpi/acpi.h kernel/src/power/wake_status.h
        scripts/power-wake-host.c scripts/test-power-wake.sh)
args=("$@")
for ((i = 0; i < $#; i += 2)); do inputs+=("${args[i]}"); done
sha256sum -- "${inputs[@]}" > "$out/inputs.sha256"
replays=$(( $# / 2 ))
for mode in normal ubsan asan; do
    flags=()
    if [[ $mode == ubsan ]]; then flags=(-fsanitize=undefined -fno-sanitize-recover=all); fi
    if [[ $mode == asan ]]; then flags=(-fsanitize=address -fno-omit-frame-pointer); fi
    gcc -std=gnu11 -O2 -g -Wall -Wextra -Werror -fno-builtin -fno-pie -no-pie \
        "${flags[@]}" scripts/power-wake-host.c -o "$out/$mode"
    ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 timeout 15 "$out/$mode" "$@" >"$out/$mode.log" 2>&1
    grep -Fx "POWER_WAKE cases=$((66362 + replays)) replays=$replays status=PASS" "$out/$mode.log"
done
sha256sum --quiet -c "$out/inputs.sha256"
