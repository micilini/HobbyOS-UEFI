#include "mmio_mapping.h"
#include "physical_internal.h"
#include "boot_address.h"
#include "mapping_core.h"
#include "../acpi/acpi.h"
#include "../acpi/madt.h"
#include "../apic/lapic.h"
#include "../timer/hpet.h"
#include "../drivers/pci.h"
#include "../drivers/pci_ecam.h"
#include "../drivers/watchdog/acpi_wdat.h"
#include "../power/reset_mmio.h"
#include "../power/sleep_mmio.h"
#include "../power/pm1_mmio.h"

/* Discovery queries only read retained facts. In particular they must not call
 * acpi_find_table: a failed admission cannot acquire a new firmware mapping. */
bool mmio_origin_resolve(mmio_origin_kind_t kind, uint64_t source, mmio_origin_t *out)
{
    if (!out || !g_physical_contract.ready) return false;
    mmio_origin_t origin = {.kind=kind, .source=source, .generation=g_physical_contract.epoch};
    const AcpiSdtHeader *header;
    uint64_t physical;
    switch (kind) {
    case MMIO_FRAMEBUFFER: {
        const boot_physical_objects_t *boot = physical_boot_objects();
        if (!boot || source != boot->framebuffer_descriptor) return false;
        origin.physical = boot->framebuffer; origin.bytes = boot->framebuffer_bytes; break;
    }
    case MMIO_LAPIC:
        if (!lapic_discovered_extent(source, &origin.physical, &origin.bytes)) return false;
        break;
    case MMIO_IOAPIC: {
        madt_ioapic_t controller;
        if (!source || source > madt_get_ioapic_count() || !madt_ioapic_at(source-1, &controller)) return false;
        origin.physical = controller.mmio_base; origin.bytes = 0x14; break;
    }
    case MMIO_HPET: {
        header = acpi_retained_table(ACPI_SIG_HPET, &physical);
        if (!header || physical != source || header->length < sizeof(HpetTable)) return false;
        const HpetTable *hpet = (const HpetTable *)header;
        if (hpet->address_space_id != 0 || hpet->register_bit_offset) return false;
        origin.physical = hpet->address; origin.bytes = 0x120; break;
    }
    case MMIO_WATCHDOG:
        if (!acpi_wdat_discovered_extent(source, &origin.physical, &origin.bytes)) return false;
        break;
    case MMIO_PCI_ECAM: {
        if (!pci_ecam_extent(source, &origin.physical, &origin.bytes)) return false;
        /* A window need not be present in the EFI map. Where described,
         * only MMIO or reserved space can host PCI configuration registers.
         * Never let a framebuffer exception admit a configuration view. */
        uint64_t end;
        if (!physical_range_valid(origin.physical, origin.bytes, &end)) return false;
        const boot_physical_objects_t *boot = physical_boot_objects();
        if (!boot) return false;
        if (boot->framebuffer_bytes) {
            uint64_t fb_end;
            if (!physical_range_valid(boot->framebuffer, boot->framebuffer_bytes, &fb_end) ||
                (origin.physical < fb_end && boot->framebuffer < end)) return false;
        }
        for (uint32_t i = 0; i < g_physical_contract.count; ++i) {
            const physical_region_t *r = &g_physical_contract.regions[i];
            if (r->first >= end) break;
            if (r->end > origin.physical && r->type != EFI_RESERVED_MEMORY_TYPE &&
                r->type != EFI_MEMORY_MAPPED_IO) return false;
        }
        break;
    }
    case MMIO_PCI_BAR:
        if (!pci_discovered_xhci_extent(source, &origin.physical, &origin.bytes)) return false;
        break;
    case MMIO_ACPI_RESET:
        if (!power_reset_mmio_extent(source, &origin.physical, &origin.bytes)) return false;
        break;
    case MMIO_PM1_CONTROL_A:
    case MMIO_PM1_CONTROL_B:
    case MMIO_PM1_STATUS_A:
    case MMIO_PM1_STATUS_B:
        if (!power_pm1_extent(source, kind - MMIO_PM1_CONTROL_A, &origin.physical, &origin.bytes))
            return false;
        break;
    case MMIO_ACPI_SLEEP_CONTROL:
    case MMIO_ACPI_SLEEP_STATUS:
        if (!power_sleep_mmio_extent(source, kind == MMIO_ACPI_SLEEP_STATUS,
                                     &origin.physical, &origin.bytes)) return false;
        break;
    default: return false;
    }
    mapping_range_t range;
    if (!origin.physical || !mapping_range_checked(origin.physical, origin.bytes, &range) ||
        !physical_device_extent_allowed(range.first, range.pages*4096)) return false;
    *out = origin; return true;
}

bool mmio_origin_valid(const mmio_origin_t *origin)
{
    mmio_origin_t discovered;
    mapping_range_t requested, backing;
    if (!origin || !origin->generation || !mmio_origin_resolve(origin->kind, origin->source, &discovered) ||
        discovered.generation != origin->generation || origin->physical < discovered.physical ||
        origin->physical-discovered.physical >= discovered.bytes || !origin->bytes ||
        origin->bytes > discovered.bytes-(origin->physical-discovered.physical) ||
        !mapping_range_checked(origin->physical, origin->bytes, &requested) ||
        !mapping_range_checked(discovered.physical, discovered.bytes, &backing)) return false;
    return requested.first >= backing.first && requested.first+requested.pages*4096 <= backing.first+backing.pages*4096;
}
