#ifndef MMIO_MAPPING_H
#define MMIO_MAPPING_H
#include "owned_mapping.h"

typedef enum {
    MMIO_FRAMEBUFFER = 1, MMIO_LAPIC, MMIO_IOAPIC, MMIO_HPET,
    MMIO_WATCHDOG, MMIO_PCI_ECAM, MMIO_PCI_BAR, MMIO_ACPI_RESET,
    MMIO_ACPI_SLEEP_CONTROL, MMIO_ACPI_SLEEP_STATUS,
    MMIO_PM1_CONTROL_A, MMIO_PM1_CONTROL_B, MMIO_PM1_STATUS_A, MMIO_PM1_STATUS_B
} mmio_origin_kind_t;
typedef struct {
    mmio_origin_kind_t kind;
    uint64_t physical, bytes, source, generation;
} mmio_origin_t;

/* Resolve an exact retained BootInfo/controller/table/PCI source identity.
 * There is no public arbitrary-range registration. Sources are immutable for
 * this boot; generation binds a claim to the physical-boundary epoch. */
bool mmio_origin_resolve(mmio_origin_kind_t kind, uint64_t source, mmio_origin_t *out);
bool mmio_origin_valid(const mmio_origin_t *origin);

/* origin describes a discovered BootInfo/ACPI/PCI extent. It cannot authorize
 * RAM, linked-image or firmware-table storage as registers. UC/UC-/WC only;
 * every page-rounded byte is validated before a cache-alias transition.
 * First acquisition must precede any consumer of the device's old alias.
 * Keep a stable handle for repeated register access, including IRQ paths.
 * Terminal power pages are uncached and exclusive to distinct, validated
 * registers of the same FADT. Reset is pinned at acquisition. Pin sleep as a
 * pair so a failed second acquisition never strands the first byte.
 */
#if defined(HOBBYOS_SELFTEST) && defined(HOBBYOS_FRAMEBUFFER_REFERENCE)
mapping_status_t mmio_framebuffer_reference(const mmio_origin_t *origin, mapping_view_t *out);
#endif
mapping_status_t mmio_mapping_acquire(const mmio_origin_t *origin,
    cache_attribute_t cache, mapping_view_t *out);
/* Bit i names the word at handles[i]. Check the complete set under one lock. */
bool mmio_mapping_pin_pm1(const mapping_handle_t handles[4], unsigned mask);
/* Mixed address spaces have only one mapping. The I/O peer has no view. */
bool mmio_mapping_pin_sleep_byte(mapping_handle_t handle, mmio_origin_kind_t kind);
bool mmio_mapping_pin_sleep_pair(mapping_handle_t control, mapping_handle_t status);
#endif
