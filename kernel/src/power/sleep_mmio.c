#include "sleep_mmio.h"
#include "reset_mmio.h"
#include "../acpi/sleep.h"
#include "../core/io.h"
#include "../cpu/mmio.h"
#include "../memory/mmio_mapping.h"

typedef struct {
    uint16_t port;
    mmio_origin_t origin;
    mapping_view_t view;
} sleep_byte_t;

static sleep_byte_t control_byte, status_byte;
static bool sleep_mapped;

static bool sleep_pair(const acpi_power_plan_t *p)
{
    return p && p->control == ACPI_POWER_OK && p->sleep == AML_STATIC_OK &&
        p->reduced && p->type_a <= 7 && p->type_b <= 7 && !p->pm1a && !p->pm1b &&
        (!!p->sleep_control != !!p->sleep_control_address) &&
        (!!p->sleep_status != !!p->sleep_status_address) &&
        p->sleep_control_address != p->sleep_status_address &&
        (p->reset_kind != ACPI_RESET_MMIO || !p->reset_address ||
         (p->reset_address != p->sleep_control_address &&
          p->reset_address != p->sleep_status_address));
}

bool power_sleep_mmio_extent(uint64_t source, bool status, uint64_t *address, uint64_t *bytes)
{
    const acpi_power_plan_t *p = acpi_power_plan();
    if (!address || !bytes || !sleep_pair(p)) return false;
    uint64_t target = status ? p->sleep_status_address : p->sleep_control_address;
    if (!target || !power_mmio_byte_available(source, target)) return false;
    *address = target;
    *bytes = 1;
    return true;
}

static bool valid_byte(const sleep_byte_t *b, mmio_origin_kind_t kind, uint16_t port, uint64_t address)
{
    if (port) return b->port == port && !address && !b->view.cpu && !b->origin.kind;
    return !b->port && b->view.cpu && b->view.bytes == 1 && b->view.physical == address &&
        b->origin.kind == kind && b->origin.physical == address && mmio_origin_valid(&b->origin);
}

static bool valid_pair(const acpi_power_plan_t *p)
{
    /* Every memory origin rechecks the retained FADT, including its I/O
     * peer. Two I/O ports use the independent port-only sequencer. */
    return sleep_pair(p) &&
        valid_byte(&control_byte, MMIO_ACPI_SLEEP_CONTROL, p->sleep_control, p->sleep_control_address) &&
        valid_byte(&status_byte, MMIO_ACPI_SLEEP_STATUS, p->sleep_status, p->sleep_status_address) &&
        (control_byte.port || status_byte.port ||
         (control_byte.origin.source == status_byte.origin.source &&
          control_byte.origin.generation == status_byte.origin.generation));
}

static bool resolve_byte(sleep_byte_t *b, uint16_t port, mmio_origin_kind_t kind, uint64_t table)
{
    *b = (sleep_byte_t){.port = port};
    return port || mmio_origin_resolve(kind, table, &b->origin);
}

static bool acquire_byte(sleep_byte_t *b)
{
    return b->port || mmio_mapping_acquire(&b->origin, CACHE_UNCACHEABLE, &b->view) == MAPPING_OK;
}

static bool pin_memory(void)
{
    if (control_byte.port)
        return mmio_mapping_pin_sleep_byte(status_byte.view.handle, MMIO_ACPI_SLEEP_STATUS);
    if (status_byte.port)
        return mmio_mapping_pin_sleep_byte(control_byte.view.handle, MMIO_ACPI_SLEEP_CONTROL);
    return mmio_mapping_pin_sleep_pair(control_byte.view.handle, status_byte.view.handle);
}

bool power_sleep_mmio_init(void)
{
    const acpi_power_plan_t *p = acpi_power_plan();
    const void *view;
    uint64_t table, length;
    if (__atomic_load_n(&sleep_mapped, __ATOMIC_ACQUIRE) || !sleep_pair(p) ||
        acpi_retained_observe(ACPI_SIG_FADT, &view, &table, &length) != 1 ||
        !resolve_byte(&control_byte, p->sleep_control, MMIO_ACPI_SLEEP_CONTROL, table) ||
        !resolve_byte(&status_byte, p->sleep_status, MMIO_ACPI_SLEEP_STATUS, table) ||
        !acquire_byte(&control_byte))
        return false;
    /* Each handle authorizes one byte, even when both are on the same page.
     * Keep the first handle releasable until the pair is complete. */
    if (acquire_byte(&status_byte)) {
        if (valid_pair(p) && pin_memory()) {
            __atomic_store_n(&sleep_mapped, true, __ATOMIC_RELEASE);
            return true;
        }
        if (!status_byte.port) (void)owned_mapping_release(status_byte.view.handle);
    }
    if (!control_byte.port) (void)owned_mapping_release(control_byte.view.handle);
    return false;
}

static bool sleep_matches(const acpi_power_plan_t *p, uint64_t control, uint64_t status)
{
    return __atomic_load_n(&sleep_mapped, __ATOMIC_ACQUIRE) && valid_pair(p) &&
        control == p->sleep_control_address && status == p->sleep_status_address;
}

static bool live_byte(const sleep_byte_t *b)
{
    void *cpu;
    return b->port || (owned_mapping_subview(b->view.handle, 0, 1, &cpu) && cpu == b->view.cpu);
}

bool power_sleep_mmio_ready(uint64_t control, uint64_t status)
{
    return sleep_matches(acpi_power_plan(), control, status) &&
        live_byte(&control_byte) && live_byte(&status_byte);
}

static void write_byte(const sleep_byte_t *b, uint8_t value)
{
    if (b->port) outb(b->port, value);
    else mmio_write8(b->view.cpu, value);
}

bool power_sleep_mmio_write(uint64_t control, uint64_t status, uint8_t request)
{
    const acpi_power_plan_t *p = acpi_power_plan();
    /* The memory mappings are permanent. Validate both registers before
     * clearing WAK_STS. No fallible work between terminal stores. */
    if (!sleep_matches(p, control, status) || request != (0x20u | (p->type_a << 2)))
        return false;
    write_byte(&status_byte, 0x80u);
    write_byte(&control_byte, request);
    return true;
}
