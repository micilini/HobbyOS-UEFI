#include "../shared/protocol.h"
#include "src/core/kernel_init.h"
#include "src/shell/shell.h"
#include "src/shell/serial_console.h"
#include "src/shell/measurement_plan.h"
#include "src/shell/serial_workload_control.h"
#include "src/graphics/terminal.h"
#include "src/graphics/graphics.h"
#include "src/graphics/splash.h"
#include "src/core/dpc.h"
#include "src/drivers/keyboard.h"
#include "src/drivers/timer.h"
#include "src/core/clock.h"
#include "src/drivers/usb/xhci/xhci.h"
#include "src/core/timers.h"
#include "src/drivers/serial.h"
#include "src/memory/boot_address.h"
#include "src/memory/image_walk.h"
#include "src/libc/string.h"

#include "src/core/interrupts.h"
#include "src/core/scheduler.h"
#include "src/core/runtime_ready.h"
#include "src/core/diagnostics.h"
#include "src/core/irq_bootstrap.h"
#include "src/core/selftest.h"
#include "src/core/panic.h"
#include "src/core/build_profile.h"

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define KERNEL_STACK_SIZE (1024 * 1024)

__attribute__((aligned(16), used)) static unsigned char g_kernel_stack[KERNEL_STACK_SIZE];

static void debug_serial(const char *str)
{
    serial_write_all(str);
}

static task_handle_t usb_service_owner;
static uint32_t usb_service_published, usb_service_complete;

static void activate_usb_service(void *unused)
{
    (void)unused;
    /* The task can run before its creator finishes publishing its handle
     * and creation record. Yield until both are visible on this CPU. */
    uint64_t deadline = clock_monotonic_ns() + UINT64_C(5000000000);
    while (!__atomic_load_n(&usb_service_published, __ATOMIC_ACQUIRE)) {
        if (clock_monotonic_ns() >= deadline)
            kpanic("USB service publication deadline");
        timer_sleep(1);
    }
    task_handle_t owner;
    if (!scheduler_current_task_handle(&owner) || owner.id != usb_service_owner.id ||
        owner.lifecycle_generation != usb_service_owner.lifecycle_generation)
        kpanic("USB service owner mismatch");
    char line[128];
    int length = ksnprintf(line, sizeof(line),
        "[BOOT][USB_SERVICE_OWNER] id=%llu generation=%llu\n",
        (unsigned long long)owner.id, (unsigned long long)owner.lifecycle_generation);
    if (length < 0 || (size_t)length >= sizeof(line))
        kpanic("USB service owner format");
    serial_write_all(line);
    if (!irq_bootstrap_services_are_ready())
        (void)xhci_stop();
    else if (!xhci_release_services())
        debug_serial("[KERNEL] USB service unavailable after boot activation.\n");
    __atomic_store_n(&usb_service_complete, 1, __ATOMIC_RELEASE);
}

static void release_device_services(void)
{
    bool released = irq_bootstrap_release_services();
    /* A retry can sleep on command ownership or retire mappings on other
     * CPUs. Only the worker can block. The BSP waits with IRQs enabled. */
    if (!thread_create_named_with_class_flags_handle(activate_usb_service, NULL,
        TASK_CLASS_NORMAL, "usb-activation", TASK_FLAG_SYSTEM | TASK_FLAG_KILL_PROTECTED,
        &usb_service_owner))
        kpanic("USB service worker creation failed");
    __atomic_store_n(&usb_service_published, 1, __ATOMIC_RELEASE);
    uint64_t deadline = clock_monotonic_ns() + UINT64_C(120000000000);
    while (!__atomic_load_n(&usb_service_complete, __ATOMIC_ACQUIRE)) {
        if (clock_monotonic_ns() >= deadline)
            kpanic("USB service worker deadline");
        __asm__ volatile("hlt" ::: "memory");
    }
    if (!released)
        kpanic("External interrupt service release failed");
}

static char *boot_progress_append_text(char *out, const char *text)
{
    while (*text)
        *out++ = *text++;
    return out;
}

static char *boot_progress_append_u64(char *out, uint64_t value)
{
    char reverse[21];
    uint32_t count = 0;
    do {
        reverse[count++] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value);
    while (count)
        *out++ = reverse[--count];
    return out;
}

static void boot_progress(const char *stage)
{
    timer_clockevent_snapshot_t event = {0};
    (void)timer_clockevent_snapshot(&event);
    char line[176];
    char *p = boot_progress_append_text(line, "[BOOT][PROGRESS] stage=");
    p = boot_progress_append_text(p, stage);
    p = boot_progress_append_text(p, " monotonic_ms=");
    p = boot_progress_append_u64(p, timer_get_uptime_ms());
    p = boot_progress_append_text(p, " clockevent_ticks=");
    p = boot_progress_append_u64(p, event.total_ticks);
    *p++ = '\n';
    *p = 0;
    serial_write_all(line);
}

void kernel_main_high(BootInfo *boot_info, uint64_t entry_rsp_mod16,
                      uint64_t entry_df);

void kernel_main_high(BootInfo *boot_info, uint64_t entry_rsp_mod16,
                      uint64_t entry_df)
{
#if HOBBYOS_DEBUG_ASSERT
    build_profile_record_bsp_entry(entry_rsp_mod16, entry_df);
#else
    (void)entry_rsp_mod16;
    (void)entry_df;
#endif

    /* Do not program fallback UARTs before learning the actual destinations.
     * A rejected handoff cannot supply any port, even for its own diagnostic. */
    BootInfo *adapted = NULL;
    bool valid = physical_boot_adapt((uintptr_t)boot_info, &adapted);
    serial_init_from_bootinfo(valid ? adapted : NULL);
    serial_write_all("\n[KERNEL] ENTRY OK\n");
    if (!valid) {
        serial_write_all("[PHYSICAL][BOOT] ERROR reason=");
        serial_write_all(physical_boot_error());
        serial_write_all("\n");
        for (;;) __asm__ volatile("cli; hlt" ::: "memory");
    }
    boot_info = adapted;
    physical_translation_stats_t physical;
    physical_translation_stats(&physical);
    char physical_line[384];
    int physical_length = ksnprintf(physical_line, sizeof(physical_line),
        "[PHYSICAL][HANDOFF] READY version=%u reservations=checked\n"
        "[PHYSICAL][BOOT] READY schema=1 early_sealed=%u nested_objects=1 "
        "descriptors=%llu identity_limit=%llu ceiling=%llu handoff=0x%llx map=0x%llx map_bytes=%llu\n",
        (unsigned)boot_info->header.version, physical.bootstrap_sealed,
        (unsigned long long)physical.descriptor_count,
        (unsigned long long)physical.identity_limit,
        (unsigned long long)physical.allocation_ceiling,
        (unsigned long long)physical_boot_objects()->handoff,
        (unsigned long long)physical_boot_objects()->map,
        (unsigned long long)physical_boot_objects()->map_bytes);
    if (physical_length > 0 && (size_t)physical_length < sizeof(physical_line))
        serial_write_all(physical_line);
    else kpanic("Physical boot record exceeded capacity");

    serial_write_all("[KERNEL] sizeof(BootInfo)=0x");
    serial_write_hex64_all((uint64_t)sizeof(BootInfo));
    serial_write_all("\n");

    serial_write_all("[KERNEL] offsetof(serial)=0x");
    serial_write_hex64_all((uint64_t)offsetof(BootInfo, serial));
    serial_write_all("\n");

    serial_write_all("[KERNEL] offsetof(serial.count)=0x");
    serial_write_hex64_all((uint64_t)offsetof(BootInfo, serial) + (uint64_t)offsetof(typeof(boot_info->serial), count));
    serial_write_all("\n");

    serial_write_all("[KERNEL] boot_info ptr=0x");
    serial_write_hex64_all((uint64_t)(uintptr_t)boot_info);
    serial_write_all("\n");

    serial_report_active();
#if defined(HOBBYOS_IMAGE_SOURCE) && defined(HOBBYOS_MEASUREMENT_PLAN)
    serial_write_all("[BOOT][IMAGE] schema=2 profile=selftest source=" HOBBYOS_IMAGE_SOURCE " rx=0\n");
#elif defined(HOBBYOS_IMAGE_SOURCE) && !defined(HOBBYOS_SELFTEST) && !HOBBYOS_DEBUG_ASSERT
    serial_write_all("[BOOT][IMAGE] schema=2 profile=production source=" HOBBYOS_IMAGE_SOURCE " rx=0\n");
#endif

    debug_serial("\n\n[KERNEL] Alive on Higher Half (0xFFFFFFFF82...)\n");

    debug_serial("[KERNEL] boot_info address: 0x");
    serial_write_hex64_all((uint64_t)boot_info);
    debug_serial("\n");

    debug_serial("[KERNEL] boot_info->serial.count = 0x");
    serial_write_hex64_all((uint64_t)boot_info->serial.count);
    debug_serial("\n");

    debug_serial("[KERNEL] Initializing Core (Paging, GDT, IDT)...\n");
    init_system_core(boot_info);
    debug_serial("[KERNEL] Core Initialized!\n");

    debug_serial("[KERNEL] Initializing Graphics...\n");
    init_graphics(boot_info->framebuffer, NULL);
    debug_serial("[KERNEL] Graphics Initialized.\n");
    boot_progress("GRAPHICS_INITIALIZED");

    splash_result_t splash_result = play_splash_screen(boot_info);
    (void)splash_result;

    boot_progress("TERMINAL_TRANSITION");
    debug_serial("[KERNEL] Starting Terminal & Shell...\n");
    init_terminal();
    shell_init();
    release_device_services();

    shell_runtime_snapshot_t shell_runtime = {0};
    uint64_t shell_deadline = timer_get_uptime_ms() + 10000u;
    do {
        (void)shell_runtime_snapshot(&shell_runtime);
        if (shell_runtime.initialized && shell_runtime.thread_started)
            break;
        timer_sleep(10);
    } while (timer_get_uptime_ms() <= shell_deadline);

    if (shell_runtime.initialized && shell_runtime.thread_started) {
        debug_serial("\n[BOOT][SHELL_READY] PASS\n");
        boot_progress("SHELL_READY");
    } else
        debug_serial("\n[BOOT][SHELL_READY] FAIL\n");

    if (!paging_image_boot_check("DEVICES")) kpanic("Device-ready image protection scan failed");
    bool runtime_ok = shell_runtime.initialized &&
        shell_runtime.thread_started &&
        runtime_ready_wait_and_publish(10000, 1000);
    diagnostics_boot_publish(runtime_ok, graphics_framebuffer_is_bound() && boot_info->font);
    bool autorun_enabled = false;
#if defined(HOBBYOS_SELFTEST) && defined(HOBBYOS_SELFTEST_AUTORUN)
    autorun_enabled = true;
#endif
    bool autorun_ok = true;
    if (runtime_ok) {
        runtime_ready_mark_testing(autorun_enabled);
#if defined(HOBBYOS_SELFTEST) && defined(HOBBYOS_SELFTEST_AUTORUN)
        autorun_ok = selftest_autorun_if_enabled();
#endif
    } else {
        debug_serial("\n[BOOT][RUNTIME_READY] FAIL\n");
    }
    runtime_ready_mark_test_complete(autorun_enabled,
                                     runtime_ok && autorun_ok);

    if (runtime_ok && autorun_ok)
        boot_progress("RUNTIME_READY");
    boot_progress("MAIN_LOOP");
    debug_serial("[KERNEL] Entering Main Loop.\n");
#ifdef HOBBYOS_SERIAL_CONSOLE
    serial_console_boot_complete();
#endif
#ifdef HOBBYOS_MEASUREMENT_PLAN
    if (runtime_ok && autorun_ok) measurement_plan_release();
#endif
#ifdef HOBBYOS_SERIAL_WORKLOAD_CONTROL
    if (runtime_ok && autorun_ok) serial_workload_control_release();
#endif

    for (;;)
        scheduler_idle_wait();
}
