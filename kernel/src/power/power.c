#include "power.h"
#include "efi_reset.h"
#include "platform_policy.h"
#include "wake_status.h"
#include "power_ports.h"
#include "pm1_mmio.h"
#include "power_sequence.h"
#include "power_smp.h"
#include "pci_reset.h"
#include "reset_mmio.h"
#include "sleep_mmio.h"
#include "legacy_reset.h"
#include "x86_reset.h"
#include "../core/clock.h"
#include "../core/dpc.h"
#include "../core/io.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../drivers/usb/xhci/xhci.h"
#include "../graphics/console.h"
#include "../libc/string.h"
#include "../timer/hpet.h"

static power_policy_t policy;
static const char *firmware_status = "not-probed";
static uint16_t wake_a, wake_b;

void power_init(const BootInfo *boot)
{
    policy = power_policy_for(&boot->platform);
    const void *view = NULL;
    uint64_t physical, bytes;
    const AcpiFadt *f = acpi_get_fadt();
    if (f && acpi_retained_observe(ACPI_SIG_FADT, &view, &physical, &bytes) == 1 &&
        view == f && bytes >= sizeof(AcpiSdtHeader) && f->header.length == bytes)
        power_wake_ports(f, &wake_a, &wake_b);
    firmware_status = efi_reset_init(boot->efi_runtime_table, boot->efi_memory_attributes);
    efi_reset_summary_t s = efi_reset_summary();
    char line[224];
    ksnprintf(line, sizeof(line),
              "[EFI_MAP] regions=%u rp=%u ro=%u xp=%u runtime=%u code=%u data=%u mmio=%u other=%u leaves_4k=%u leaves_2m=%u\n",
              s.regions, s.read_protected, s.read_only, s.execute_protected, s.requested,
              s.code, s.data, s.device, s.other, s.leaves_4k, s.leaves_2m);
    serial_write_all(line);
    ksnprintf(line, sizeof(line), "[POWER_FIRMWARE] reset-system=%s policy=%s\n",
              firmware_status, policy.name);
    serial_write_all(line);
}

static void clear_wake(void)
{
    power_clear_wake(acpi_get_fadt(), wake_a, wake_b, outw);
}

static bool drain_work(void)
{
    dpc_close_admission();
    uint64_t start = clock_monotonic_ns();
    for (unsigned i = 0; i < 5000u; ++i) {
        if (clock_monotonic_ns() - start >= UINT64_C(5000000000)) break;
        if (dpc_drained()) return true;
        timer_sleep(1);
    }
    return false;
}

static bool restore_services(void)
{
    dpc_reopen();
    return xhci_power_restore();
}

static void await_effect(uint32_t polls)
{
    /* The HPET keeps running with IF clear. Bound the reads as well, so a
     * frozen counter or a lost mapping cannot stall the final fallback. */
    uint64_t ticks;
    uint32_t start, now;
    bool timed = hpet_duration_ms_to_ticks(500, &ticks) && ticks && ticks <= UINT32_MAX &&
                 hpet_counter_low32(&start);
    while (polls--) {
        if (timed && (!hpet_counter_low32(&now) || (uint32_t)(now - start) >= ticks)) break;
        __asm__ volatile("pause" ::: "memory");
    }
}

/* No LAPIC tick, lock or indefinite wait after stopping the other CPUs.
 * Round up from the minimum pulse spacing even with integer tick conversion. */
static bool reset_delay(uint64_t us, unsigned budget)
{
    uint64_t ticks;
    uint32_t start, now, previous = 0;
    if (!hpet_duration_us_to_ticks(us, &ticks) || !ticks || ticks >= INT32_MAX ||
        !hpet_counter_low32(&start)) return false;
    while (budget--) {
        if (!hpet_counter_low32(&now)) return false;
        uint32_t elapsed = now - start;
        if (elapsed < previous || elapsed > INT32_MAX) return false;
        if (elapsed > ticks) return true;
        previous = elapsed;
        __asm__ volatile("pause" ::: "memory");
    }
    return false;
}

static bool keyboard_delay(void)
{
    return reset_delay(2, 1024);
}

static bool pulse_delay(void)
{
    return reset_delay(50, 100000);
}

static void terminal_halt(void)
{
    for (;;) __asm__ volatile("cli; hlt" ::: "memory");
}

/* Slow PM1 chipsets may sample a request seconds after the write. Accumulate
 * bounded increments so the low HPET word may wrap during the interval.
 * A stalled or discontinuous clock cannot authorize another request. */
static bool sleep_retry_delay(void)
{
    uint64_t ticks;
    uint32_t previous, stalled = 0;
    if (!hpet_duration_ms_to_ticks(10000, &ticks) || !ticks || ticks == UINT64_MAX ||
        !hpet_counter_low32(&previous)) return false;
    ++ticks;
    for (unsigned i = 0; i < 500000000u; ++i) {
        __asm__ volatile("pause" ::: "memory");
        uint32_t now;
        if (!hpet_counter_low32(&now)) return false;
        uint32_t delta = now - previous;
        if (delta > INT32_MAX || (!delta && ++stalled >= 65536u)) return false;
        if (delta >= ticks) return true;
        if (delta) stalled = 0;
        ticks -= delta;
        previous = now;
    }
    return false;
}

static const char *reason_name(power_reason_t r)
{
    static const char *const reasons[] = {
        "duplicate", "missing-plan", "reset-unavailable", "s5-unavailable",
        "control-unavailable", "smi-unavailable", "sci-timeout", "8042-unavailable",
        "cpu-preflight", "usb-not-stopped", "work-timeout", "cpu-timeout",
        "usb-restore-failed", "no-effect", "hardware-changed", "platform-preference",
        "target-unavailable"
    };
    return (unsigned)r < sizeof(reasons) / sizeof(reasons[0]) ? reasons[r] : "unknown";
}

static void report_transition(const power_record_t *r)
{
    static const char *const methods[] = {
        "acpi-reset", "acpi-s5", "8042", "uefi-reset", "uefi-shutdown", "acpi-reduced-s5",
        "uefi-warm", "acpi-reset-mmio", "acpi-reset-pci", "x86-triple-fault", "chipset-cf9",
        "acpi-sleep-mmio", "legacy-bios", "none"
    };
    _Static_assert(sizeof(methods) / sizeof(methods[0]) == POWER_NO_METHOD + 1, "method names");
    const char *method = methods[r->method];
    const char *request = r->request == POWER_RESTART ? "restart" : "shutdown";
    char line[224];
    switch (r->event) {
    case POWER_PLAN:
        if (r->method == POWER_UEFI_RESET || r->method == POWER_UEFI_SHUTDOWN ||
            r->method == POWER_UEFI_WARM) {
            ksnprintf(line, sizeof(line),
                      "[POWER] request=%s stage=plan method=%s port=0x0 reason=%s\n",
                      request, method, reason_name(r->reason));
        } else {
            ksnprintf(line, sizeof(line), "[POWER] request=%s stage=plan method=%s port=0x%x\n",
                      request, method, (unsigned)r->port);
        }
        serial_write_all(line);
        /* A retry after ACPI mode setup already announced the shutdown. */
        if (r->method == POWER_UEFI_SHUTDOWN &&
            (r->reason == POWER_NO_MODE || r->reason == POWER_MODE_TIMEOUT)) break;
        console_write(r->request == POWER_RESTART ? "Restarting...\n" : "Shutting down...\n");
        break;
    case POWER_MODE:
        ksnprintf(line, sizeof(line), "[POWER] request=%s stage=mode method=smi port=0x%x polls=%u\n",
                  request, (unsigned)r->port, r->polls);
        serial_write_all(line);
        break;
    case POWER_DRAINED:
        ksnprintf(line, sizeof(line), "[POWER] request=%s stage=drained usb=stopped\n", request);
        serial_write_all(line);
        break;
    case POWER_PARKED:
        ksnprintf(line, sizeof(line), "[POWER] request=%s stage=parked online=%u peers=%u\n",
                  request, r->online, r->parked);
        serial_terminal_write(line);
        break;
    case POWER_EXECUTE:
        ksnprintf(line, sizeof(line), "[POWER] request=%s stage=execute method=%s port=0x%x polls=%u\n",
                  request, method, (unsigned)r->port, r->polls);
        serial_terminal_write(line);
        break;
    case POWER_FALLBACK:
        ksnprintf(line, sizeof(line), "[POWER] request=%s stage=fallback method=%s reason=%s polls=%u\n",
                  request, method, reason_name(r->reason), r->polls);
        serial_terminal_write(line);
        break;
    case POWER_REFUSE:
        ksnprintf(line, sizeof(line), "[POWER] request=%s stage=refused reason=%s online=%u peers=%u\n",
                  request, reason_name(r->reason), r->online, r->parked);
        serial_write_all(line);
        ksnprintf(line, sizeof(line), "Cannot %s (%s). See acpi power for available routes.\n",
                  request, reason_name(r->reason));
        console_write(line);
        break;
    case POWER_EMERGENCY:
        ksnprintf(line, sizeof(line),
                  "[POWER] request=%s stage=emergency method=halt reason=%s action-unconfirmed=1\n",
                  request, reason_name(r->reason));
        serial_terminal_write(line);
        break;
    }
}

/* The catalog records the mapped length separately from the live header.
 * Check that length before rereading any optional fields or the checksum. */
static bool retained_registers_match(const AcpiFadt *f, const acpi_power_plan_t *p)
{
    const void *view = NULL;
    uint64_t physical, bytes;
    if (!f || !p || acpi_retained_observe(ACPI_SIG_FADT, &view, &physical, &bytes) != 1 ||
        view != f || bytes < offsetof(AcpiFadt, reset_reg) || bytes > ACPI_TABLE_BYTE_LIMIT ||
        f->header.length != bytes || strncmp(f->header.signature, ACPI_SIG_FADT, 4))
        return false;
    const uint8_t *data = view;
    uint8_t sum = 0;
    for (uint64_t i = 0; i < bytes; ++i) sum += data[i];
    return !sum && acpi_power_registers_match(f, p);
}

static const acpi_power_plan_t *checked_plan(power_request_t request)
{
    const acpi_power_plan_t *plan = acpi_power_plan();
    const AcpiFadt *f = acpi_get_fadt();
    /* The retained plan is authoritative. Refuse a mismatch at the I/O
     * boundary even if a second interpretation would yield a usable port. */
    if (!f && plan && plan->reset == ACPI_POWER_ABSENT && plan->control == ACPI_POWER_ABSENT) {
        /* No ACPI register will be touched. EFI can operate independently. */
    } else if (!retained_registers_match(f, plan)) {
        plan = NULL;
    } else if (plan && request == POWER_SHUTDOWN && plan->control == ACPI_POWER_OK) {
        if (plan->reduced)
            return acpi_reduced_ports_match(f, plan) ? plan : NULL;
        if (f->flags & (1u << 20)) return NULL;
        uint16_t a = power_block(f, f->pm1a_cnt_blk, offsetof(AcpiFadt, x_pm1a_cnt_blk), f->pm1_cnt_len);
        uint16_t b = power_block(f, f->pm1b_cnt_blk, offsetof(AcpiFadt, x_pm1b_cnt_blk), f->pm1_cnt_len);
        if (plan->pm1a != a || plan->pm1b != b || f->pm1_cnt_len != 2 ||
            (plan->smi == ACPI_POWER_OK &&
             (f->smi_cmd != plan->smi_port || f->acpi_enable != plan->acpi_enable)))
            plan = NULL;
    } else if (plan && request == POWER_RESTART) {
        if (plan->reset == ACPI_POWER_OK && plan->reset_kind == ACPI_RESET_PORT &&
            power_reset_port(f) != plan->reset_port)
            plan = NULL;
    }
    return plan;
}

/* The retained catalog is immutable. This path also runs after a firmware
 * call returns, with no scheduler, mapping or lock available. */
static bool revalidate(power_request_t request)
{
    return checked_plan(request) != NULL;
}

static bool reset_register_ready(const acpi_power_plan_t *p)
{
    if (p->reset_kind == ACPI_RESET_MMIO)
        return power_reset_mmio_ready(p->reset_address, p->reset_value);
    return p->reset_kind == ACPI_RESET_PCI && power_pci_reset_ready(p->reset_address);
}

static bool reset_register_write(const acpi_power_plan_t *p)
{
    if (p->reset_kind == ACPI_RESET_MMIO)
        return power_reset_mmio_write(p->reset_address, p->reset_value);
    return p->reset_kind == ACPI_RESET_PCI &&
           power_pci_reset_write(p->reset_address, p->reset_value);
}

static void status_line(const char *line)
{
    console_write(line);
#ifndef HOBBYOS_SERIAL_CONSOLE
    serial_write_all(line);
#endif
}

/* Use the same retained descriptors as a real request. No port probes,
 * firmware calls or changes to driver state are allowed here. */
void power_show_status(void)
{
    const acpi_power_plan_t *p = acpi_power_plan();
    char line[144];
    status_line("Power capabilities at boot\n");
    ksnprintf(line, sizeof(line), "UEFI ResetSystem  %s   Restart policy  %s\n",
              firmware_status, policy.name ? policy.name : "not-probed");
    status_line(line);
    if (!p) {
        status_line("ACPI power discovery is incomplete. No plan is available.\n");
        return;
    }
    ksnprintf(line, sizeof(line), "Shutdown  ACPI %s  control=%s  S5=%s\n",
              p->reduced ? "hardware-reduced" : "PM1",
              acpi_power_status_name(p->control), aml_static_status_name(p->sleep));
    status_line(line);
    if (p->control == ACPI_POWER_OK) {
        if (p->reduced && p->sleep_control_address && p->sleep_status)
            ksnprintf(line, sizeof(line), "          Sleep control=MMIO 0x%llx  status=I/O 0x%x\n",
                      (unsigned long long)p->sleep_control_address, (unsigned)p->sleep_status);
        else if (p->reduced && p->sleep_status_address && p->sleep_control)
            ksnprintf(line, sizeof(line), "          Sleep control=I/O 0x%x  status=MMIO 0x%llx\n",
                      (unsigned)p->sleep_control, (unsigned long long)p->sleep_status_address);
        else if (p->reduced && p->sleep_control_address)
            ksnprintf(line, sizeof(line), "          Sleep MMIO control=0x%llx  status=0x%llx\n",
                      (unsigned long long)p->sleep_control_address,
                      (unsigned long long)p->sleep_status_address);
        else if (p->reduced)
            ksnprintf(line, sizeof(line), "          Sleep control=0x%x  status=0x%x\n",
                      (unsigned)p->sleep_control, (unsigned)p->sleep_status);
        else if (acpi_pm1_uses_memory(&p->pm1))
            ksnprintf(line, sizeof(line), "          PM1a %s=0x%llx  PM1b %s=0x%llx  ACPI enable=%s\n",
                      p->pm1a ? "IO" : "MMIO", (unsigned long long)(p->pm1a ? p->pm1a : p->pm1.address[0]),
                      p->pm1b ? "IO" : p->pm1.address[1] ? "MMIO" : "absent",
                      (unsigned long long)(p->pm1b ? p->pm1b : p->pm1.address[1]),
                      acpi_power_status_name(p->smi));
        else
            ksnprintf(line, sizeof(line), "          PM1a=0x%x  PM1b=0x%x  ACPI enable=%s\n",
                      (unsigned)p->pm1a, (unsigned)p->pm1b, acpi_power_status_name(p->smi));
        status_line(line);
    }
    if (p->reset_kind == ACPI_RESET_PORT)
        ksnprintf(line, sizeof(line), "Restart   ACPI reset=%s  port=0x%x  8042=%s\n",
                  acpi_power_status_name(p->reset), (unsigned)p->reset_port,
                  acpi_power_status_name(p->i8042));
    else
        ksnprintf(line, sizeof(line), "Restart   ACPI descriptor=%s  %s=0x%llx  8042=%s\n",
                  acpi_power_status_name(p->reset),
                  p->reset_kind == ACPI_RESET_MMIO ? "MMIO" : "PCI GAS",
                  (unsigned long long)p->reset_address, acpi_power_status_name(p->i8042));
    status_line(line);
    if (!checked_plan(POWER_SHUTDOWN)) status_line("Shutdown plan failed firmware validation.\n");
    else if (p->reduced)
        status_line("          Hardware-reduced ACPI prefers UEFI shutdown when ready.\n");
    if (!checked_plan(POWER_RESTART))
        status_line("Restart plan failed firmware validation.\n");
    else if (policy.prefer_cf9_restart && power_cf9_advertised(p))
        status_line("          Chipset reset preferred on the advertised CF9 register.\n");
    else if (policy.prefer_legacy_restart)
        status_line("          Legacy restart requires a verified resident BIOS on the boot CPU.\n");
    else if (p->warm_restart && !policy.prefer_8042_restart && !policy.prefer_acpi_restart &&
             !policy.prefer_efi_restart)
        status_line(power_cold_reset_required(acpi_get_fadt()) ?
                    "          UEFI cold restart preferred (QEMU without 8042).\n" :
                    "          Hardware-reduced ACPI prefers UEFI warm restart when ready.\n");
    status_line("Live checks run only when you request shutdown or restart.\n");
}

static void request_transition(power_request_t request)
{
    const acpi_power_plan_t *plan = checked_plan(request);
    const power_operations_t operations = {
        .read8 = inb, .read16 = inw, .write8 = outb, .write16 = outw,
        .ready = power_smp_ready, .stop_devices = xhci_power_stop, .drain_work = drain_work,
        .restore = restore_services, .park = power_smp_park,
        .report = report_transition, .await_effect = await_effect, .halt = terminal_halt,
        .firmware_ready = efi_reset_ready, .firmware_reset = efi_reset_invoke,
        .clear_wake = clear_wake,
        .pm1_ready = power_pm1_ready, .pm1_read = power_pm1_read, .pm1_write = power_pm1_write,
        .register_ready = reset_register_ready, .register_write = reset_register_write,
        .revalidate = revalidate, .prefer_acpi = policy.prefer_acpi_restart,
        .keyboard_delay = keyboard_delay,
        .pulse_delay = pulse_delay, .reset_cpu = x86_terminal_reset,
        .prefer_cf9 = policy.prefer_cf9_restart,
        .sleep_ready = power_sleep_mmio_ready, .sleep_write = power_sleep_mmio_write,
        .prefer_legacy = policy.prefer_legacy_restart,
        .legacy_ready = power_legacy_reset_ready, .legacy_reset = power_legacy_reset,
        .sleep_retry_delay = sleep_retry_delay,
        .prefer_firmware = request == POWER_RESTART ? policy.prefer_efi_restart :
                           policy.prefer_efi_shutdown || (plan && plan->reduced),
        .prefer_keyboard = policy.prefer_8042_restart,
        .require_cold_reset = request == POWER_RESTART && plan && plan->warm_restart &&
                              power_cold_reset_required(acpi_get_fadt())
    };
    power_transition(request, plan, &operations);
}

void power_shutdown(void)
{
    request_transition(POWER_SHUTDOWN);
}

void power_restart(void)
{
    request_transition(POWER_RESTART);
}
