#include "kernel_init.h"
#include "../power/power.h"
#include "../power/reset_mmio.h"
#include "../power/sleep_mmio.h"
#include "../power/pm1_mmio.h"
#include "../power/legacy_reset.h"
#include "rcu_internal.h"
#include "../smp/cpu_topology.h"
#include "../acpi/numa_topology.h"
#include "../smp/cpu_local.h"
#include "../cpu/control_policy.h"
#include "../cpu/cache_maintenance.h"
#include "../cpu/cpu.h"
#include "../memory/gdt.h"
#include "idt.h"
#include "../graphics/console.h"
#include "../graphics/graphics.h"
#include "../graphics/splash.h"
#include "../graphics/boot_activity.h"
#include "../memory/pmem.h"
#include "../memory/paging.h"
#include "../memory/owned_mapping.h"
#include "../memory/kernel_tlb.h"
#include "../memory/kernel_stack.h"
#include "../memory/boot_address.h"
#ifdef HOBBYOS_SELFTEST
#include "../memory/memory_observation.h"
#endif
#include "../memory/heap.h"
#include "../acpi/acpi.h"
#include "../acpi/board.h"
#include "../acpi/boot_error.h"
#include "../drivers/device_registry.h"
#include "../acpi/madt.h"
#include "../apic/lapic.h"
#include "../apic/ioapic.h"
#include "../apic/legacy_pic.h"
#include "../timer/hpet.h"
#include "clock.h"
#include "clocksource.h"
#include "task_metrics.h"
#include "../drivers/keyboard.h"
#include "../shell/serial_console.h"
#include "../shell/measurement_plan.h"
#include "../shell/serial_workload_control.h"
#include "../drivers/timer.h"
#include "../drivers/pci.h"
#include "../drivers/watchdog/intel_tco.h"
#include "../drivers/watchdog/acpi_wdat.h"
#include "../drivers/watchdog/acpi_wddt.h"
#include "../drivers/watchdog/acpi_wdrt.h"
#include "../drivers/serial.h"
#include "../core/input_router.h"
#include "modal_session.h"
#include "modal_ui.h"
#include "panic.h"
#include "timers.h"
#include "dpc.h"
#include "scheduler.h"
#include "interrupt_context.h"
#include "irq_bootstrap.h"
#include "selftest.h"
#include "runtime_ready.h"
#include "semaphore.h"
#include "../smp/smp_topology.h"
#include "../smp/smp_boot.h"
#include "../libc/string.h"
#if defined(HOBBYOS_FORMAT_TEST)
#include "../libc/format_selftest.h"
#endif
#if defined(HOBBYOS_ASSERT_TEST)
#include "assert_selftest.h"
#endif
#if defined(HOBBYOS_ARCH_TEST)
#include "../cpu/arch_selftest.h"
#endif
#include "list.h"
#include "queue.h"
#include "task.h"

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

static void kinit_debug(const char *msg)
{
    serial_write_all(msg);
}

static int kinit_progress_format_line(char *line, size_t size,
                                     const char *stage,
                                     uint64_t monotonic_ms,
                                     uint64_t clockevent_ticks)
{
    return ksnprintf(line, size,
                     "[BOOT][PROGRESS] stage=%s monotonic_ms=%llu "
                     "clockevent_ticks=%llu\n",
                     stage, (unsigned long long)monotonic_ms,
                     (unsigned long long)clockevent_ticks);
}

#if defined(HOBBYOS_FORMAT_TEST)
bool kinit_progress_format_probe(void)
{
    char line[8];
    int result = kinit_progress_format_line(line, sizeof(line),
                                            "PCI_SCAN_COMPLETE",
                                            UINT64_MAX, UINT64_MAX);
    return result > 0 && (size_t)result >= sizeof(line) &&
           line[sizeof(line) - 1u] == '\0';
}
#endif

static uint64_t kinit_progress(const char *stage)
{
    timer_clockevent_snapshot_t event = {0};
    (void)timer_clockevent_snapshot(&event);
    uint64_t monotonic_ms = timer_get_uptime_ms();
    char line[176];
    int result = kinit_progress_format_line(line, sizeof(line), stage,
                                            monotonic_ms,
                                            event.total_ticks);
    if (result < 0 || (size_t)result >= sizeof(line))
    {
        serial_write_all("[BOOT][PROGRESS] FORMAT_ERROR\n");
        kpanic("Boot progress formatting failed");
    }
    serial_write_all(line);
    return monotonic_ms;
}

static uint32_t g_device_initialization_complete;
static void report_boot_error(void)
{
    const boot_error_snapshot_t *prior = boot_error_snapshot();
    char report[256];
    int n = ksnprintf(report, sizeof(report),
        "\n[BOOT][BERT] status=%s reason=%s tables=%u region=%u copied=%u "
        "block=%u severity=%u entries=%u data=%u raw=%u\n",
        boot_error_status_name(prior->status), boot_error_reason_name(prior->reason),
        prior->tables, prior->region_bytes, prior->copied_bytes, prior->block_status,
        prior->severity, prior->entries, prior->data_bytes, prior->raw_bytes);
    serial_write_all(n > 0 && (size_t)n < sizeof(report) ? report :
                     "\n[BOOT][BERT] status=unknown reason=format\n");
}

static void initialize_runtime_devices(void *unused)
{
    (void)unused;
    task_handle_t owner;
    if (!scheduler_current_task_handle(&owner)) kpanic("Device initialization owner unavailable");
    char line[128];
    int length=ksnprintf(line,sizeof(line),"\n[BOOT][DEVICE_OWNER] id=%llu generation=%llu\n",
        (unsigned long long)owner.id,(unsigned long long)owner.lifecycle_generation);
    if (length<0 || (size_t)length>=sizeof(line)) kpanic("Device initialization owner format");
    serial_write_all(line);
    /* The BSP completed the per-CPU IRQ barrier before starting this task.
     * External device routes are enabled later, after driver discovery. */
    if (!device_registry_add(DEVICE_IRQ_RUNTIME_ID) ||
        !device_registry_begin(DEVICE_IRQ_RUNTIME_ID) ||
        !device_registry_finish(DEVICE_IRQ_RUNTIME_ID,
                                irq_bootstrap_state() == IRQ_BOOTSTRAP_CLOCKEVENT_ACTIVE))
        kpanic("IRQ provider registration failed");
    acpi_board_discover();
    boot_error_discover();
    report_boot_error();
    console_begin_batch();
    pci_init();
    console_end_batch();
    if (!device_registry_frozen())
        kpanic("Device registry publication failed");
    /* Only claim a reset page after the board and driver maps are known. */
    power_reset_mmio_init();
    power_sleep_mmio_init();
    power_pm1_init();
    acpi_board_report(false);
    runtime_ready_mark_pci_scan_complete();
    __atomic_store_n(&g_device_initialization_complete, 1, __ATOMIC_RELEASE);
}

#ifdef HOBBYOS_BACKGROUND_PROBE
static void start_probe_service(void (*entry)(void *), const char *name, int cls, unsigned cpu)
{
    cpu_topology_mask_t mask = {.words = {UINT64_C(1) << cpu}};
    task_create_options_t options = {.name = name, .task_class = cls,
        .flags = TASK_FLAG_SYSTEM | TASK_FLAG_KILL_PROTECTED, .affinity = &mask};
    if (!thread_create_ex(entry, NULL, &options))
        kpanic("Background measurement CPU binding failed");
}
#endif

void init_system_core(BootInfo *boot_info)
{
    irq_disable();
    runtime_ready_init();

    /* The BSP already selected and initialized the UARTs at kernel entry. */
    kinit_debug("[CORE] Serial init OK (dynamic ports from BootInfo)\n");

    kinit_debug("[CORE] Init GDT...\n");
    init_gdt();

    kinit_debug("[CORE] Init IDT...\n");
    init_idt();

    cpu_policy_init_bsp();

#if defined(HOBBYOS_FORMAT_TEST)
    if (!format_selftest_run())
        kpanic("Bounded format selftest failed");
#endif
#if defined(HOBBYOS_ASSERT_TEST)
    if (!assertion_selftest_early())
        kpanic("Runtime assertion early selftest failed");
#endif
#if defined(HOBBYOS_ARCH_TEST)
    if (!arch_selftest_early())
        kpanic("Architecture contract early selftest failed");
#endif

    kinit_debug("[CORE] Init PMM...\n");
    init_pmm(boot_info->memory_map);
#ifdef HOBBYOS_SELFTEST
    memory_observation_init(boot_info);
#endif

    kinit_debug("[CORE] Init Paging...\n");

    init_paging(physical_boot_objects()->framebuffer,
                (uint64_t)boot_info->framebuffer->BufferSize);
    if (!physical_boot_activate())
        kpanic("Framebuffer physical range is not mapped");

    kinit_debug("[CORE] Paging OK! Switched CR3.\n");

    kinit_debug("[CORE] Init Heap...\n");
    init_heap();

    kinit_debug("[CORE] Init Console...\n");
    console_init(boot_info);
    console_clear(CONSOLE_COLOR_BLACK);
    boot_activity_begin();
    console_set_debug_enabled(1);

    void *test_heap = kmalloc(16);
    if (!test_heap)
        kpanic("CRITICAL: Heap Failed.");
    kfree(test_heap);

    kinit_debug("[CORE] Init ACPI...\n");
    init_acpi(boot_info->rsdp);
    power_init(boot_info);

    acpi_list_tables_debug();

    intel_tco_disable();
    acpi_wdat_disable();
    acpi_wddt_disable();
    acpi_wdrt_disable();

    kinit_debug("[CORE] Init Interrupt Controller (MADT/APIC)...\n");
    if (!init_madt())
        kpanic("MADT validation failed");
    madt_snapshot_t madt;
    if (!madt_snapshot(&madt) ||
        !legacy_pic_quiesce(madt.pcat_compat != 0))
        kpanic("Legacy PIC quiescence failed");
    if (!init_lapic())
        kpanic("Local APIC quiescence failed");

    kinit_debug("[CORE] Init SMP Topology...\n");
    if (!smp_topology_init())
        kpanic("SMP topology validation failed");
    if (!cpu_local_prepare() || !cpu_local_bind(smp_bsp_cpu_slot()))
        kpanic("BSP CPU-local binding failed");
    if (!cpu_topology_prepare_boot())
        kpanic("CPU topology storage preparation failed");
    smp_prepare_cpu_structures();

    uint32_t control_bsp_apic;
    if (!cpu_local_arch_id(&control_bsp_apic) ||
        !cpu_policy_confirm_local(control_bsp_apic, paging_kernel_root_physical(), "BSP") ||
        !cpu_cache_prepare_local())
        kpanic("BSP control policy readback failed");
    if (!cpu_topology_collect_local(smp_bsp_cpu_slot()))
        kpanic("BSP topology collection context failed");
    if (!numa_topology_prepare_boot())
        kpanic("NUMA mandatory input consistency failed");

    if (!irq_bootstrap_init() || !irq_bootstrap_controllers_quiescent())
        kpanic("Interrupt controller quiescence failed");

    init_hpet();
    if (!hpet_counter_access_selftest())
        kpanic("HPET counter access selftest failed");
    if (!clock_monotonic_init() || !clock_monotonic_selftest())
        kpanic("Monotonic HPET clock unavailable");
    if (!hpet_validation_selftest())
        kpanic("HPET validation selftest failed");
    boot_activity_progress();
    if (!task_metrics_sampler_selftest() || !task_metrics_format_selftest() ||
        !task_metrics_long_selftest())
        kpanic("Task metrics selftest failed");
    if (!scheduler_bootstrap_selftest())
        kpanic("Scheduler pre-global guards failed");
    if (scheduler_global_init() != SCHED_BOOT_OK)
        kpanic("Scheduler global init failed");
    if (!scheduler_cancellation_selftest())
        kpanic("Cancellation guards failed");
    if (!madt_validation_selftest() || !legacy_pic_contract_selftest() ||
        !ioapic_model_selftest() || !lapic_timer_model_selftest() ||
        !hpet_timer0_model_selftest() || !irq_bootstrap_model_selftest() ||
        !timer_clockevent_model_selftest() ||
        !interrupt_context_selftest() ||
        !scheduler_preemption_gate_selftest() ||
        !graphics_binding_selftest() || !splash_model_selftest())
        kpanic("Interrupt bootstrap selftest failed");
    serial_write_all("[IRQ][SELFTEST] PASS\n");

    cpu_slot_t bsp_slot = smp_bsp_cpu_slot();
    if (bsp_slot == CPU_SLOT_INVALID || scheduler_cpu_init_bsp(bsp_slot) != SCHED_BOOT_OK)
        kpanic("Scheduler BSP init failed");
    clocksource_prepare_local();

    keyboard_init();
    if (!irq_bootstrap_routes_prepared())
        kpanic("Interrupt route preparation failed");

    timer_init();
    timers_init();
    lapic_timer_calibration_t bsp_cal;
    if (!lapic_timer_calibrate(1000, &bsp_cal) ||
        !lapic_timer_prepare_periodic(INT_VECTOR_LAPIC_TIMER, &bsp_cal))
        kpanic("BSP LAPIC timer calibration failed");
    if (scheduler_cpu_mark_timer_ready(bsp_slot) != SCHED_BOOT_OK ||
        !scheduler_cpu_is_ready(bsp_slot) ||
        !irq_bootstrap_cpu_prepare(bsp_slot) ||
        !smp_mark_cpu_online(bsp_slot))
        kpanic("Scheduler BSP timer/online transition failed");
    smp_log_cpu_online(bsp_slot, "BSP");

    if (!scheduler_bootstrap_selftest())
        kpanic("Scheduler post-init guards failed");
    boot_activity_progress();

    power_legacy_reset_init(boot_info);
    owned_mapping_close_bootstrap();
    if (!kernel_stack_close_bootstrap()) kpanic("Stack preparation is not sealed before AP startup");
    kernel_tlb_close_bootstrap();
    smp_boot_aps();
    if (irq_bootstrap_state() != IRQ_BOOTSTRAP_CPUS_PREPARED ||
        smp_online_cpu_count() != g_cpu_count || smp_failed_cpu_count())
        kpanic("AP interrupt preparation barrier failed");
    if (!cpu_local_publish_runtime())
        kpanic("CPU-local binding barrier failed");
    if (!cpu_topology_publish_boot())
        kpanic("CPU topology publication failed");
    if (!numa_topology_publish_boot())
        kpanic("NUMA boot publication consistency failed");
    if (!scheduler_numa_publish_boot(numa_topology_view()))
        kpanic("Scheduler NUMA boot publication failed");
    if (!owned_mapping_seal_cache_history()) kpanic("Device cache history bootstrap barrier failed");
    boot_activity_progress();
    clocksource_select();
    clocksource_report();
    boot_activity_progress();

    kinit_debug("[CORE] Init Drivers & Scheduler...\n");
    if (!kernel_tlb_runtime_init())
        kpanic("Kernel invalidation service initialization failed");
    dpc_init();


    input_router_init();
    modal_session_init();
    if (!modal_ui_init())
        kpanic("Modal UI runtime initialization failed");

#ifdef HOBBYOS_BACKGROUND_PROBE
    start_probe_service(input_thread_entry, "input-thread", TASK_CLASS_INTERACTIVE, 0);
#else
    thread_create_named_with_class_flags(input_thread_entry, NULL, TASK_CLASS_INTERACTIVE, "input-thread", TASK_FLAG_SYSTEM | TASK_FLAG_KILL_PROTECTED);
#endif

#ifdef HOBBYOS_SERIAL_CONSOLE
    serial_console_boot_init();
#endif
#ifdef HOBBYOS_MEASUREMENT_PLAN
    measurement_plan_init();
#endif
#ifdef HOBBYOS_SERIAL_WORKLOAD_CONTROL
    serial_workload_control_init();
#endif
    extern void shell_thread_entry(void *arg);
#ifdef HOBBYOS_BACKGROUND_PROBE
    start_probe_service(shell_thread_entry, "shell-thread", TASK_CLASS_INTERACTIVE, 0);
#else
    thread_create_named_with_class_flags(shell_thread_entry, NULL, TASK_CLASS_INTERACTIVE, "shell-thread", TASK_FLAG_SYSTEM | TASK_FLAG_KILL_PROTECTED);
#endif


    extern void reaper_thread_entry(void *arg);
#ifndef HOBBYOS_BACKGROUND_PROBE
    thread_create_named_with_class_flags(reaper_thread_entry, NULL, TASK_CLASS_NORMAL, "reaper", TASK_FLAG_SYSTEM | TASK_FLAG_KILL_PROTECTED);
#endif
#if defined(HOBBYOS_ARCH_TEST)
    if (!arch_selftest_start_runtime_task())
        kpanic("Architecture runtime task creation failed");
#endif

    if (!rcu_boot()) kpanic("RCU boot admission failed");
    if (!scheduler_validate_task_identity())
        kpanic("Task identity validation failed");

    serial_write_all("[BOOTTRACE][BSP] 1 before-scheduler-start\n");
    boot_activity_progress();
    if (scheduler_start() != SCHED_BOOT_OK)
        kpanic("Scheduler start readiness validation failed");
    serial_write_all("[BOOTTRACE][BSP] 2 after-scheduler-start\n");

#ifdef HOBBYOS_IRQ_NEGATIVE_EARLY_PREEMPTION
    if (!scheduler_cpu_enable_irq_preemption(bsp_slot)) {
        serial_write_all(
            "[IRQ][NEGATIVE] PREEMPTION_BEFORE_HANDOFF_DETECTED\n");
        kpanic("Early IRQ preemption negative detected");
    }
#endif

    boot_activity_progress();
    serial_write_all("[BOOTTRACE][BSP] 3 before-irq-enable\n");
    if (!irq_bootstrap_verify_bsp_lapic(250000u))
        kpanic("BSP LAPIC enter-return probe failed");
    if (!irq_bootstrap_verify_hpet_clocksource(4096u))
        kpanic("HPET clocksource probe failed");
    if (!timer_clockevent_configure_bsp_lapic(bsp_slot, 1000u) ||
        !timer_clockevent_activate() ||
        !irq_bootstrap_activate_clockevent())
        kpanic("BSP LAPIC runtime clockevent activation failed");
    if (!scheduler_bootstrap_handoff_current_cpu() ||
        !scheduler_cpu_enable_irq_preemption(bsp_slot) ||
        !irq_bootstrap_cpu_complete_runtime(bsp_slot))
        kpanic("BSP scheduler bootstrap handoff failed");
    if (!irq_bootstrap_release_cpus())
        kpanic("AP interrupt release failed");
    boot_activity_release(kinit_progress("CPU_RELEASE"));
    irq_enable();
    serial_write_all("[BOOTTRACE][BSP] 4 after-irq-enable\n");
    if (!irq_bootstrap_wait_all_runtime_ready(10000000u))
        kpanic("CPU interrupt runtime readiness failed");

    serial_write_all("[BOOTTRACE][BSP] 5 before-pci-init\n");
    if (!cpu_request_mapping_enable()) kpanic("Device mapping admission precedes CPU IRQ readiness");
    if (!kernel_stack_runtime_enable()) kpanic("Stack runtime admission precedes CPU IRQ readiness");
#ifdef HOBBYOS_BACKGROUND_PROBE
    /* Remote placement requires a live scheduler and released APs. */
    start_probe_service(reaper_thread_entry, "reaper", TASK_CLASS_NORMAL, 1);
#endif
    kinit_progress("PCI_BEGIN");
    if (!thread_create_named_with_class_flags(initialize_runtime_devices, NULL,
        TASK_CLASS_NORMAL, "device-initialization", TASK_FLAG_SYSTEM | TASK_FLAG_KILL_PROTECTED))
        kpanic("Device initialization worker creation failed");
    /* The bootstrap context cannot enter a blocking cross-CPU API. The worker
     * owns device acquisition, while this IF-enabled boot wait owns no lock. */
    uint64_t device_deadline = clock_monotonic_ns() + UINT64_C(120000000000);
    while (!__atomic_load_n(&g_device_initialization_complete, __ATOMIC_ACQUIRE)) {
        uint64_t now = clock_monotonic_ns();
        if (now >= device_deadline) kpanic("Device initialization worker deadline");
        boot_activity_at(now / UINT64_C(1000000));
        __asm__ volatile("hlt" ::: "memory");
    }
    kinit_progress("PCI_SCAN_COMPLETE");

    kinit_progress("CORE_COMPLETE");
    kinit_debug("[CORE] System Core Initialization Complete.\n");
}
