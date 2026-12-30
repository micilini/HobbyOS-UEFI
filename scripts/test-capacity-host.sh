#!/usr/bin/env bash
# Run from repository root. The caller owns the new output directory.
set -eu -o pipefail
out=$(realpath -m "${1:?new output directory required}")
mkdir "$out"
flags=(-std=gnu11 -Wall -Wextra -Werror -O2 -g -pthread -fno-pie -no-pie
       -ffunction-sections -fdata-sections -Wl,--gc-sections -DHOBBYOS_DEBUG_ASSERT=0)
run_case() {
    local name=$1 rc=0
    shift
    local base="$out/$name-$mode"
    printf '%q ' gcc "${flags[@]}" "${extra[@]}" "$@" -o "$base" > "$base.log"
    printf '\n' >> "$base.log"
    gcc "${flags[@]}" "${extra[@]}" "$@" -o "$base" >> "$base.log" 2>&1 || rc=$?
    if ((rc==0));then
        ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
          timeout 120 "$base" >> "$base.log" 2>&1 || rc=$?
    fi
    if ((rc!=0));then
        printf '%s %s FAIL code=%s\n' "$mode" "$name" "$rc"
        tail -n+2 "$base.log" | tail -10
        failed=1
    else
        printf '%s %s PASS\n' "$mode" "$name"
    fi
}
failed=0
for mode in ${MODES:-normal ubsan asan}; do
    case $mode in
        normal) extra=();;
        ubsan) extra=(-fsanitize=undefined -fno-sanitize-recover=all);;
        asan) extra=(-fsanitize=address -fno-omit-frame-pointer);;
        *) exit 2;;
    esac
    for slots in 32 65 2048;do
        run_case "capacity-$slots" "-DHOBBYOS_MAX_CPUS=$slots" scripts/capacity-host.c \
            kernel/src/{smp/{smp_topology,cpu_request_state},memory/{tlb_interval,bootstrap_lifetime}}.c
    done
    run_case irq-storage -ffreestanding -UHOBBYOS_DEBUG_ASSERT -DHOBBYOS_DEBUG_ASSERT=1 \
        -DHOBBYOS_SELFTEST=1 -DHOBBYOS_IRQ_LATENCY=1 scripts/capacity-irq-host.c kernel/src/core/irq_latency_record.c
    for plan in standalone plan; do
        profile=()
        if [[ $plan == plan ]];then profile=(-DHOBBYOS_MEASUREMENT_PLAN=1);fi
        run_case "recorder-$plan" -ffreestanding -DHOBBYOS_MAX_CPUS=2048 \
            -DHOBBYOS_SELFTEST=1 -DHOBBYOS_CONCURRENCY_MEASURE=1 "${profile[@]}" scripts/capacity-recorder-host.c
    done
    run_case lock scripts/capacity-lock-host.c kernel/src/core/lock_graph.c
    run_case efi -I/usr/include/efi -I/usr/include/efi/x86_64 -fshort-wchar -DGNU_EFI_USE_MS_ABI \
        scripts/capacity-efi-host.c bootloader/src/mem.c
    run_case tlb -DHOBBYOS_SELFTEST=1 scripts/tlb-shootdown-host.c \
        kernel/src/{apic/lapic_delivery,memory/{tlb_interval,tlb_deferred},smp/cpu_request_state}.c
    run_case runtime -DHOBBYOS_SELFTEST=1 scripts/tlb-runtime-host.c \
        kernel/src/{apic/lapic_delivery,memory/tlb_interval,smp/{cpu_request_state,cpu_request,cpu_request_pair}}.c
    run_case preparation -DHOBBYOS_SELFTEST=1 -DHOBBYOS_IRQ_LATENCY=0 scripts/tlb-preparation-host.c
    run_case deferred scripts/tlb-deferred-worker-host.c \
        kernel/src/memory/{kernel_tlb,tlb_deferred,tlb_interval}.c
    run_case pmm scripts/physical-pmm-host.c kernel/src/utils/bitmap.c
    run_case boundary scripts/physical-translation-host.c \
        kernel/src/{memory/{physical_contract,ram_map_plan},utils/bitmap}.c
    run_case bootstrap scripts/bootstrap-host.c \
        kernel/src/memory/{ram_map_plan,physical_contract,paging_entry,paging_build,image_permissions,mapping_core,stack_domain,stack_map,bootstrap_claim,bootstrap_tables,bootstrap_lifetime,null_probe_match,low_fault}.c
done
exit "$failed"
