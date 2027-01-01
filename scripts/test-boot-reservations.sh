#!/usr/bin/env bash
# Hosted UEFI, handoff, bitmap, PMM and bootstrap checks. No guest or device.
set -euo pipefail
umask 077
ulimit -c 0
if (( $# != 1 )) || [[ -z $1 ]]; then
    printf 'Usage: %s NEW_OUTPUT_DIRECTORY\n' "$0" >&2
    exit 2
fi
out=$(realpath -ms -- "$1")
script=$(realpath -- "$0")
cd -- "$(dirname -- "$script")/.."
mkdir -- "$out" || exit 2
export LC_ALL=C TMPDIR="$out"
export ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1
limit=(timeout --kill-after=5s 120s)
common=(-std=gnu11 -O2 -g -Wall -Wextra -Werror -fno-pie -no-pie
        -ffunction-sections -fdata-sections -Wl,--gc-sections -DHOBBYOS_DEBUG_ASSERT=0)

cp -- "$script" "$out/runner.sh"
"${limit[@]}" gcc --version > "$out/compiler.log"
{
    printf 'cd %q\n' "$PWD"
    printf 'export LC_ALL=C TMPDIR=%q ASAN_OPTIONS=%q UBSAN_OPTIONS=%q\n' \
        "$TMPDIR" "$ASAN_OPTIONS" "$UBSAN_OPTIONS"
    printf 'ulimit -c 0\n'
} > "$out/commands.log"

# Keep the adapter population pinned to its actual loop, including new cases.
boot_cases=$(sed -nE '/^int main\(void\)/,$ s/^[[:space:]]*for \(unsigned i=0;i<([0-9]+);i\+\+\) \{$/\1/p' \
    scripts/physical-boot-host.c)
if [[ ! $boot_cases =~ ^[1-9][0-9]{1,5}$ ]] || (( boot_cases < 40 )); then
    printf 'Invalid or reduced boot adapter case count: %s\n' "$boot_cases" >&2
    exit 1
fi

expected_output() {
    case "$1" in
        efi) echo 'UEFI capacity, resize, exact key, ownership and refusal status=PASS' ;;
        boundary) echo 'PHYSICAL_TRANSLATION_HOST status=PASS checks=313260 privileged_operations=NONE' ;;
        boot) echo "status=PASS cases=$boot_cases scope=actual_boot_adapter physical_backing=SUBSTITUTED nonidentity_host_buffers=1" ;;
        bitmap) echo '{"status":"PASS","checks":92697,"full_span_bits":268435456,"words":4194304,"timing_scope":"host_process_cpu_time_not_guest_irq_latency","reference_seconds":TIME,"word_seconds":TIME}' ;;
        boot-pmm) echo 'BOOT_PMM_HOST status=PASS cases=6 strides=40,48,256 bitmap_pages=1,65 eligible=93,37 exhausted=1 restored=1 topology=UNCHANGED' ;;
        physical-pmm) echo 'status=PASS checks=176 logical_frames=268435456 scope=actual_pmm_wrappers privileged_operations=SUBSTITUTED' ;;
        numa-pmm) echo 'PASS actual_pmm_topology checks=15373 allocation_bits_independent=1 reservations_unchanged=1' ;;
        reservation)
            echo 'status=PASS cases=12 scope=actual_bitmap_pointer_and_coverage_publication original_storage_unchanged=1 logical_frames=268435456 privileged_locks=HOSTED'
            echo 'BOOTSTRAP_PMM_HOST status=PASS cases=15 full_frames=268435456 reservation=ADOPTED free_count=UNCHANGED if=RESTORED' ;;
        bootstrap) echo 'BOOTSTRAP_HOST checks=3570 status=PASS' ;;
        *) return 1 ;;
    esac
}

passed=0
total=0
hosted_case() {
    local subject=$1 name="$1-$mode" base="$out/$1-$mode"
    local compile=0 execute=SKIP reason=PASS
    shift
    local build=("${limit[@]}" gcc "${common[@]}" "${extra[@]}" "$@" -o "$base")
    local run=("${limit[@]}" "$base")
    {
        printf '%q ' "${build[@]}"
        printf '\n'
        printf '%q ' "${run[@]}"
        printf '\n'
    } >> "$out/commands.log"
    expected_output "$subject" > "$base.expected"
    "${build[@]}" > "$base.build" 2>&1 || compile=$?
    if ((compile != 0)); then
        reason=COMPILE
    else
        execute=0
        "${run[@]}" > "$base.stdout" 2> "$base.stderr" || execute=$?
        if ((execute != 0)); then
            reason=EXECUTE
        elif [[ -s $base.stderr ]]; then
            reason=STDERR
        elif [[ $subject == bitmap ]]; then
            # Only the two measured host times vary. Keep stdout untouched.
            if ! grep -Eq '"reference_seconds":[0-9]+\.[0-9]{6},"word_seconds":[0-9]+\.[0-9]{6}\}$' "$base.stdout" ||
               ! sed -E 's/("(reference|word)_seconds":)[0-9]+\.[0-9]{6}/\1TIME/g' "$base.stdout" \
                    | cmp -s - "$base.expected"; then
                reason=OUTPUT
            fi
        elif ! cmp -s "$base.stdout" "$base.expected"; then
            reason=OUTPUT
        fi
    fi
    total=$((total+1))
    printf '%s compile=%s run=%s result=%s\n' "$name" "$compile" "$execute" "$reason" \
        | tee -a "$out/result.log"
    if [[ $reason == PASS ]]; then
        passed=$((passed+1))
    else
        printf '%s failed. See %s.*\n' "$name" "$base" >&2
        if [[ $reason == COMPILE ]]; then
            tail -n 16 "$base.build" >&2
        else
            tail -n 16 "$base.stderr" >&2
            diff -u "$base.expected" "$base.stdout" >&2 || true
        fi
    fi
}

for mode in normal ubsan asan; do
    case "$mode" in
        normal) extra=() ;;
        ubsan) extra=(-fsanitize=undefined -fno-sanitize-recover=all) ;;
        asan) extra=(-fsanitize=address -fno-omit-frame-pointer) ;;
    esac
    hosted_case efi -I/usr/include/efi -I/usr/include/efi/x86_64 -fshort-wchar \
        -DGNU_EFI_USE_MS_ABI scripts/capacity-efi-host.c bootloader/src/mem.c
    hosted_case boundary scripts/physical-translation-host.c \
        kernel/src/memory/{physical_contract,ram_map_plan}.c kernel/src/utils/bitmap.c
    hosted_case boot -mcmodel=large \
        -Wl,--defsym,_kernel_start=0xffffffff82000000,--defsym,_kernel_end=0xffffffff82400000 \
        scripts/physical-boot-host.c \
        kernel/src/memory/{physical_contract,ram_map_plan,physical_translation,stack_domain,kernel_stack}.c
    hosted_case bitmap scripts/bitmap-integrity-host.c kernel/src/utils/bitmap.c
    hosted_case boot-pmm -DHOBBYOS_PHYSICAL_HOST=1 -mcmodel=large \
        -Wl,--defsym,_boot_text_start=0x1fc000,--defsym,_kernel_start=0xffffffff80200000,--defsym,_kernel_end=0xffffffff80204000 \
        -Wl,--wrap=physical_pointer_range,--wrap=ram_map_pointer scripts/boot-reservations-host.c \
        kernel/src/memory/{physical_contract,ram_map_plan,physical_translation,boot_address}.c kernel/src/utils/bitmap.c
    hosted_case physical-pmm scripts/physical-pmm-host.c kernel/src/utils/bitmap.c
    hosted_case numa-pmm scripts/numa-pmm-host.c kernel/src/utils/bitmap.c
    hosted_case reservation scripts/bootstrap-pmm-host.c \
        kernel/src/memory/{ram_map_plan,physical_contract,physical_translation,bootstrap_claim,stack_domain,kernel_stack}.c \
        kernel/src/utils/bitmap.c
    hosted_case bootstrap scripts/bootstrap-host.c \
        kernel/src/memory/{ram_map_plan,physical_contract,paging_entry,paging_build,image_permissions,mapping_core}.c \
        kernel/src/memory/{stack_domain,stack_map,bootstrap_claim,bootstrap_tables,bootstrap_lifetime,null_probe_match,low_fault}.c
done

status=FAIL
if ((total==27 && passed==27)); then status=PASS; fi
printf 'BOOT_RESERVATIONS_HOST status=%s passed=%u total=%u adapter_cases=%s\n' \
    "$status" "$passed" "$total" "$boot_cases" | tee "$out/summary.log"
(cd -- "$out" && sha256sum -- * > SHA256SUMS)
[[ $status == PASS ]]
