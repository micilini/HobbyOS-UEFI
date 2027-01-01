#include "reset_mmio.h"
#include "../acpi/sleep.h"
#include "../cpu/mmio.h"
#include "../drivers/device_registry.h"
#include "../libc/memory.h"
#include "../memory/mmio_mapping.h"
#include "../memory/ram_map_plan.h"

/* A power GAS names exactly one byte. It cannot convert RAM, unclassified
 * space, protected firmware pages or a controller's registers into MMIO. */
#define EFI_ATTR_UC UINT64_C(0x1)
#define EFI_ATTR_WP UINT64_C(0x1000)
#define EFI_ATTR_RP UINT64_C(0x2000)
#define EFI_ATTR_RO UINT64_C(0x20000)

static mmio_origin_t reset_origin;
static mapping_view_t reset_view;
static bool reset_mapped;

static bool device_page(uint64_t address)
{
    const physical_contract_t *c = &g_physical_contract;
    const ram_map_plan_t *map = c->direct_map;
    uint64_t page = address & ~(PHYSICAL_PAGE_BYTES - 1u), end;
    if (!c->ready || !map || !map->ready || !c->identity_retired ||
        !physical_range_valid(page, PHYSICAL_PAGE_BYTES, &end) ||
        map->features.physical_bits >= 64 || address >> map->features.physical_bits ||
        (page < map->framebuffer.end && map->framebuffer.first < end)) return false;
    for (unsigned i = 0; i < c->count; ++i) {
        const physical_region_t *r = &c->regions[i];
        if (page >= r->end) continue;
        return r->first <= page && end <= r->end && r->kind == PHYSICAL_DEVICE &&
            r->type == EFI_MEMORY_MAPPED_IO && (r->attributes & EFI_ATTR_UC) &&
            !(r->attributes & (EFI_ATTR_WP | EFI_ATTR_RP | EFI_ATTR_RO));
    }
    return false;
}

static bool register_unclaimed(uint64_t address)
{
    if (!device_registry_frozen()) return false;
    const unsigned count = device_registry_count();
    for (unsigned i = 0; i < count; ++i) {
        const device_instance_t *d = device_registry_at(i);
        if (!d) return false;
        for (unsigned j = 0; j < d->resource_count; ++j) {
            const device_resource_t *r = &d->resources[j];
            if (r->kind == DEVICE_MMIO && address >= r->first &&
                address - r->first < r->bytes) return false;
        }
    }
    return true;
}

bool power_mmio_byte_available(uint64_t source, uint64_t address)
{
    const acpi_power_plan_t *p = acpi_power_plan();
    const void *view;
    uint64_t table, length;
    if (!source || !address || !p ||
        acpi_retained_observe(ACPI_SIG_FADT, &view, &table, &length) != 1 ||
        !view || source != table || length <= offsetof(AcpiFadt, reset_value) ||
        length > ACPI_TABLE_BYTE_LIMIT) return false;
    const AcpiFadt *f = view;
    if (f->header.length != length || memcmp(f->header.signature, ACPI_SIG_FADT, 4))
        return false;
    uint8_t sum = 0;
    for (uint64_t i = 0; i < length; ++i) sum += ((const uint8_t *)view)[i];
    return !sum && acpi_power_registers_match(f, p) && device_page(address) &&
           register_unclaimed(address);
}

bool power_reset_mmio_extent(uint64_t source, uint64_t *address, uint64_t *bytes)
{
    const acpi_power_plan_t *p = acpi_power_plan();
    if (!address || !bytes || !p || p->reset != ACPI_POWER_OK ||
        p->reset_kind != ACPI_RESET_MMIO ||
        !power_mmio_byte_available(source, p->reset_address)) return false;
    *address = p->reset_address;
    *bytes = 1;
    return true;
}

bool power_reset_mmio_init(void)
{
    const void *view;
    uint64_t table, length;
    if (__atomic_load_n(&reset_mapped, __ATOMIC_ACQUIRE) ||
        acpi_retained_observe(ACPI_SIG_FADT, &view, &table, &length) != 1 ||
        !mmio_origin_resolve(MMIO_ACPI_RESET, table, &reset_origin) ||
        mmio_mapping_acquire(&reset_origin, CACHE_UNCACHEABLE, &reset_view) != MAPPING_OK)
        return false;
    __atomic_store_n(&reset_mapped, true, __ATOMIC_RELEASE);
    return true;
}

static bool reset_matches(uint64_t address, uint8_t value)
{
    if (!__atomic_load_n(&reset_mapped, __ATOMIC_ACQUIRE)) return false;
    const acpi_power_plan_t *p = acpi_power_plan();
    return p && p->reset_value == value && reset_view.cpu && reset_view.bytes == 1 &&
        address == reset_view.physical && address == reset_origin.physical &&
        mmio_origin_valid(&reset_origin);
}

bool power_reset_mmio_ready(uint64_t address, uint8_t value)
{
    void *cpu;
    return reset_matches(address, value) &&
        owned_mapping_subview(reset_view.handle, 0, 1, &cpu) && cpu == reset_view.cpu;
}

bool power_reset_mmio_write(uint64_t address, uint8_t value)
{
    /* The mapping owner pins this page through the terminal operation.
     * Recheck the retained descriptor without taking any mapping locks. */
    if (!reset_matches(address, value)) return false;
    mmio_write8(reset_view.cpu, value);
    return true;
}
