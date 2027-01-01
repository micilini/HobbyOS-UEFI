#include "diagnostics.h"
#include "../acpi/boot_error.h"
#include "../drivers/keyboard.h"
#include "../drivers/pci.h"
#include "../drivers/serial.h"
#include "../drivers/usb/xhci/xhci.h"
#include "../graphics/console.h"
#include "../libc/string.h"
#include "../memory/pmem.h"
#include "../smp/smp_topology.h"
#include "../shell/serial_console.h"

/* The ordinary shell and the BSP may request diagnostics concurrently.
 * Both have preallocated stacks. A single, nonblocking reservation owns
 * all formatted output. No firmware, disk, device command or heap calls.
 * Each row is a local sample. Counters can advance between rows. */
typedef struct {
    char line[256];
    xhci_diagnostic_t drivers[XHCI_CONTROLLER_LIMIT];
    keyboard_diagnostics_t keys;
    pci_summary_t pci;
    bool busy[XHCI_CONTROLLER_LIMIT];
    bool visible;
} diagnostic_workspace_t;

_Static_assert(sizeof(diagnostic_workspace_t) <= 4096, "diagnostic reserve");
static diagnostic_workspace_t reserve;
static unsigned in_use;
enum { PUBLISHED = 1u, RUNTIME = 2u, DISPLAY = 4u };
static unsigned boot_flags;

static bool emit(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static bool emit(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(reserve.line, sizeof(reserve.line), fmt, ap);
    va_end(ap);
    if (n <= 0 || (size_t)n >= sizeof(reserve.line)) return false;
    serial_write_all(reserve.line);
    if (reserve.visible) console_write(reserve.line);
#ifdef HOBBYOS_SERIAL_CONSOLE
    else serial_console_capture(reserve.line, (unsigned)n, false);
#endif
    return true;
}

static const char *rx_profile(void)
{
#ifdef HOBBYOS_SERIAL_CONSOLE
    return serial_console_rx_status();
#elif defined(HOBBYOS_SERIAL_WORKLOAD_CONTROL)
    return "workload";
#else
    return "off";
#endif
}

static bool report(unsigned flags, bool automatic)
{
    diagnostic_workspace_t *w = &reserve;
    bool video = (flags & DISPLAY) != 0;
    w->visible = video && !automatic;
    bool ready = (flags & RUNTIME) != 0;
    bool pci = pci_inventory_summary(&w->pci);
    bool ps2 = keyboard_diagnostics_snapshot(&w->keys) && w->keys.ps2_events != 0;
    unsigned usb = keyboard_usb_connected();
    unsigned devices = 0, blocked = 0;
    bool changing = false, tied = false;
    const xhci_diagnostic_t *last = NULL;
    for (unsigned i = 0; i < XHCI_CONTROLLER_LIMIT; ++i) {
        xhci_diagnostic_t *d = &w->drivers[i];
        w->busy[i] = !xhci_diagnostic_snapshot(i, d);
        if (w->busy[i]) { changing = true; continue; }
        if (!d->owner) continue;
        ++devices;
        if (!d->available) ++blocked;
        if (!d->failure_generation) continue;
        if (!last || d->failure_ns > last->failure_ns) {
            last = d;
            tied = false;
        } else if (d->failure_ns == last->failure_ns) tied = true;
    }
    /* A controller listed in ACPI does not prove a PS/2 keyboard was
     * attached. Observe the first valid event without touching port 0x60. */
    const char *reason = NULL;
    if (!ready) reason = "runtime-incomplete";
    else if (!video) reason = "text-unavailable";
    else if (!pci || w->pci.errors || w->pci.omitted || !w->pci.functions) reason = "pci-incomplete";
    else if (blocked || w->pci.deferred) reason = "driver-unavailable";
    else if (changing) reason = "driver-busy";
    else if (!ps2 && !usb) reason = "input-unconfirmed";
    const boot_error_snapshot_t *prior = boot_error_snapshot();
    if (automatic && !reason && !last && prior->status == BOOT_ERROR_ABSENT) return true;

    bool ok = emit("[DIAG][CURRENT] source=current mode=%s reason=%s video=%u ps2=%u usb=%u rx=%s\n",
                   reason ? "limited" : "normal", reason ? reason : "none",
                   (unsigned)video, (unsigned)ps2, usb, ready ? rx_profile() : "off");
    ok &= emit("[DIAG][PREVIOUS] source=firmware status=%s reason=%s entries=%u\n",
               boot_error_status_name(prior->status), boot_error_reason_name(prior->reason),
               prior->entries);
    if (changing || tied)
        ok &= emit("[DIAG][LAST] source=current cause=unknown reason=%s\n",
                   changing ? "driver-busy" : "equal-timestamps");
    else if (last)
        ok &= emit("[DIAG][LAST] source=current owner=%u generation=%llu failure=%s step=%s error=%u\n",
                   last->owner, (unsigned long long)last->failure_generation,
                   last->failure, last->step, last->error);
    else
        ok &= emit("[DIAG][LAST] source=current cause=unknown\n");
    uint64_t free_bytes;
    if (pmm_try_global_free_bytes(&free_bytes))
        ok &= emit("[DIAG][MEM] total=%llu global_free=%llu cached=excluded\n",
                   (unsigned long long)pmm_get_total_memory(), (unsigned long long)free_bytes);
    else
        ok &= emit("[DIAG][MEM] total=%llu global_free=busy cached=excluded\n",
                   (unsigned long long)pmm_get_total_memory());
    ok &= emit("[DIAG][CPU] online=%u failed=%u\n", smp_online_cpu_count(), smp_failed_cpu_count());
    if (pci)
        ok &= emit("[DIAG][PCI] status=%s functions=%u omitted=%u errors=%u deferred=%u\n",
                   w->pci.status, w->pci.functions, w->pci.omitted, w->pci.errors, w->pci.deferred);
    else
        ok &= emit("[DIAG][PCI] status=unavailable\n");
    for (unsigned i = 0; i < XHCI_CONTROLLER_LIMIT; ++i) {
        const xhci_diagnostic_t *d = &w->drivers[i];
        if (w->busy[i]) {
            ok &= emit("[DIAG][DRIVER] type=xhci hc=%u state=busy\n", i);
        } else if (d->owner) {
            ok &= emit("[DIAG][DRIVER] type=xhci hc=%u owner=%u generation=%llu state=%s available=%u "
                       "last_failure=%s step=%s error=%u\n", i, d->owner,
                       (unsigned long long)d->generation, d->state, (unsigned)d->available,
                       d->failure, d->step, d->error);
        }
    }
    if (!devices && !changing)
        ok &= emit("[DIAG][DRIVER] type=xhci state=unbound\n");
    ok &= emit("[DIAG][END] status=%s\n", ok ? "complete" : "format-error");
    return ok;
}

static bool run_diagnostics(unsigned flags, bool automatic)
{
    if (!(flags & PUBLISHED)) {
        serial_write_all("[DIAG][END] status=not-ready\n");
        return false;
    }
    if (__atomic_exchange_n(&in_use, 1, __ATOMIC_ACQUIRE)) {
        serial_write_all("[DIAG][END] status=busy\n");
        return false;
    }
    bool ok = report(flags, automatic);
    __atomic_store_n(&in_use, 0, __ATOMIC_RELEASE);
    return ok;
}

void diagnostics_boot_publish(bool runtime_ready, bool text_display)
{
    unsigned flags = PUBLISHED | (runtime_ready ? RUNTIME : 0) | (text_display ? DISPLAY : 0);
    unsigned empty = 0;
    if (__atomic_compare_exchange_n(&boot_flags, &empty, flags, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
        (void)run_diagnostics(flags, true);
}

int cmd_diag(int argc, char **argv)
{
    (void)argv;
    if (argc != 1) return 64;
    return run_diagnostics(__atomic_load_n(&boot_flags, __ATOMIC_ACQUIRE), false) ? 0 : 1;
}
