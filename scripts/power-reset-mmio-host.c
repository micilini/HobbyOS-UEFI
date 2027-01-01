/* Real FADT decoder, reset origin, mapping owner and byte store. Replace the
 * boot inventories, page installation and final device bus with local data. */
#define HOBBYOS_RESET_MMIO_HOST
#define main inherited_origin_main
#include "device-origin-host.c"
#undef main
#include "../kernel/src/cpu/mmio.h"

#define TARGET UINT64_C(0x1abcdefff)
#define TABLE UINT64_C(0x80000)
#define VALUE 0xa6u
static unsigned writes;
static uint8_t bus[] = {0x77, 0, 0x88};
static void bus_write(void *cpu, uint8_t value)
{
    uint64_t offset = (uintptr_t)cpu - DEVICE_WINDOW_BASE;
    C(offset < DEVICE_WINDOW_BYTES);
    C(page_backing[offset / 4096] + offset % 4096 == TARGET);
    C(value == VALUE);
    ++writes;
    mmio_write8(&bus[1], value);
}
#define mmio_write8 bus_write
#include "../kernel/src/power/reset_mmio.c"
#undef mmio_write8

static unsigned copies = 1;
static uint64_t source = TABLE;
static AcpiFadt fadt = {
    .header = {.signature = "FACP", .length = sizeof(AcpiFadt), .revision = 6},
    .flags = 1u << 10,
    .reset_reg = {.address = TARGET, .register_bit_width = 8, .access_size = 1},
    .reset_value = VALUE
};
static uint64_t retained_bytes = sizeof(fadt);
static ram_map_plan_t ram = {.ready = true, .features.physical_bits = 48};
static bool frozen;
static device_instance_t device = {.resource_count = 1,
    .resources = {{.kind = DEVICE_MMIO, .first = TARGET - 1, .bytes = 1}}};

unsigned acpi_retained_observe(const char *name, const void **data, uint64_t *physical, uint64_t *bytes)
{
    C(!memcmp(name, "FACP", 4));
    *data = &fadt;
    *physical = source;
    *bytes = retained_bytes;
    return copies;
}
aml_static_status_t aml_static_s5(uint8_t *a, uint8_t *b)
{
    (void)a; (void)b;
    return AML_STATIC_ABSENT;
}
bool device_registry_frozen(void) { return frozen; }
unsigned device_registry_count(void) { return 1; }
const device_instance_t *device_registry_at(unsigned i) { return i == 0 ? &device : NULL; }

static void checksum(void)
{
    fadt.header.checksum = 0;
    uint8_t sum = 0;
    for (unsigned i = 0; i < sizeof(fadt); ++i) sum += ((const uint8_t *)&fadt)[i];
    fadt.header.checksum = (uint8_t)(0u - sum);
}

static unsigned refusals;
static void reject(void)
{
    uint64_t address = 123, bytes = 456;
    C(!power_reset_mmio_extent(TABLE, &address, &bytes));
    C(address == 123 && bytes == 456);
    C(!power_reset_mmio_init());
    C(!power_reset_mmio_ready(TARGET, VALUE));
    C(!power_reset_mmio_write(TARGET, VALUE));
    C(!writes && !effects && !g_generation);
    ++refusals;
}

int main(void)
{
    cpu_policy_features_t features = {.basic_edx = CPU_FEATURE_REQUIRED,
        .extended_edx = CPU_FEATURE_LM | CPU_FEATURE_NX, .basic_valid = true,
        .extended_valid = true, .identity_valid = true};
    C(cpu_policy_build(&features, &policy) == CPU_POLICY_OK);
    g_physical_contract = (physical_contract_t){.ready = true, .epoch = 4,
        .image_first = KERNEL_IMAGE_OFFSET + 0x100000, .image_end = KERNEL_IMAGE_OFFSET + 0x200000,
        .identity_retired = true, .direct_map = &ram, .count = 1};
    physical_region_t *r = &g_physical_contract.regions[0];
    *r = (physical_region_t){.first = TARGET - 4095, .end = TARGET + 1,
        .attributes = 1, .type = EFI_MEMORY_MAPPED_IO, .kind = PHYSICAL_DEVICE};
    owned_mapping_close_bootstrap();
    C(owned_mapping_seal_cache_history());
    checksum();
    reject();
    acpi_power_discover(true);
    const acpi_power_plan_t *p = acpi_power_plan();
    C(p && p->reset == ACPI_POWER_OK && p->reset_kind == ACPI_RESET_MMIO);
    C(p->reset_address == TARGET && !p->reset_port && p->reset_value == VALUE);
    reject();
    frozen = true;
    device.resources[0].bytes = 2; reject(); device.resources[0].bytes = 1;
    copies = 2; reject(); copies = 1;
    retained_bytes = offsetof(AcpiFadt, reset_value); reject(); retained_bytes = sizeof(fadt);
    fadt.header.length++; reject(); fadt.header.length--;
    fadt.header.checksum ^= 1; reject(); checksum();
    fadt.header.signature[0] = 'X'; checksum(); reject(); fadt.header.signature[0] = 'F'; checksum();
    fadt.reset_reg.address--; checksum(); reject(); fadt.reset_reg.address++; checksum();
    fadt.reset_value++; checksum(); reject(); fadt.reset_value--; checksum();
    fadt.x_pm1a_cnt_blk.address = TARGET - 1; checksum(); reject();
    fadt.x_pm1a_cnt_blk.address = 0; checksum();
    g_physical_contract.count = 0; reject(); g_physical_contract.count = 1;
    --r->end; reject(); ++r->end;
    ++r->first; reject(); --r->first;
    r->kind = PHYSICAL_RAM; reject(); r->kind = PHYSICAL_DEVICE;
    for (unsigned i = 0; i <= 15; ++i) {
        if (i == EFI_MEMORY_MAPPED_IO) continue;
        r->type = i; reject();
    }
    r->type = EFI_MEMORY_MAPPED_IO;
    const uint64_t invalid[] = {0, 8, 0x1001, 0x2001, 0x20001};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        r->attributes = invalid[i]; reject();
    }
    r->attributes = 1;
    ram.framebuffer = (ram_extent_t){r->first, r->first + 1};
    reject();
    ram.framebuffer = (ram_extent_t){0};
    ram.features.physical_bits = 32; reject(); ram.features.physical_bits = 48;
    mmio_origin_t origin;
    C(!mmio_origin_resolve(MMIO_ACPI_RESET, TABLE + 1, &origin));
    C(mmio_origin_resolve(MMIO_ACPI_RESET, TABLE, &origin));
    C(origin.physical == TARGET && origin.bytes == 1 && origin.generation == 4);
    mapping_view_t view;
    C(mmio_mapping_acquire(&origin, CACHE_UNCACHED_MINUS, &view) == MAPPING_INVALID);
    C(mmio_mapping_acquire(&origin, CACHE_WRITE_COMBINING, &view) == MAPPING_INVALID);
    origin.bytes = 2;
    C(mmio_mapping_acquire(&origin, CACHE_UNCACHEABLE, &view) == MAPPING_INVALID);
    origin.bytes = 1;
    C(!effects && !writes);
    pci_base = r->first; pci_bytes = 1; pci_source = 0x100;
    mmio_origin_t other;
    C(mmio_origin_resolve(MMIO_PCI_BAR, pci_source, &other));
    C(mmio_mapping_acquire(&other, CACHE_UNCACHEABLE, &view) == MAPPING_OK);
    C(!power_reset_mmio_init());
    C(owned_mapping_release(view.handle) == MAPPING_OK);
    C(power_reset_mmio_init());
    C(!power_reset_mmio_init());
    C(power_reset_mmio_ready(TARGET, VALUE));
    C(!writes);
    C(owned_mapping_device_view(TARGET, 1, &view));
    C(owned_mapping_release(view.handle) == MAPPING_BUSY);
    C(mmio_mapping_acquire(&other, CACHE_UNCACHEABLE, &view) == MAPPING_CONFLICT);
    C(!power_reset_mmio_ready(TARGET - 1, VALUE));
    C(!power_reset_mmio_ready(TARGET, VALUE - 1));
    ++g_physical_contract.epoch;
    C(!power_reset_mmio_ready(TARGET, VALUE));
    --g_physical_contract.epoch;
    C(power_reset_mmio_ready(TARGET, VALUE));
    /* A terminal operation that retakes this lock will fail the fixture. */
    g_view_lock.word = SPINLOCK_HELD;
    C(!power_reset_mmio_write(TARGET, VALUE - 1));
    C(!power_reset_mmio_write(TARGET + 1, VALUE));
    ++source; C(!power_reset_mmio_write(TARGET, VALUE)); --source;
    fadt.reset_value++; checksum(); C(!power_reset_mmio_write(TARGET, VALUE));
    fadt.reset_value--; checksum();
    C(!writes && !bus[1]);
    C(power_reset_mmio_write(TARGET, VALUE));
    C(writes == 1 && bus[0] == 0x77 && bus[1] == VALUE && bus[2] == 0x88);
    C(g_view_lock.word == SPINLOCK_HELD);
    printf("PASS RESET_MMIO origin_refusals=%u writes=%u\n", refusals, writes);
}
