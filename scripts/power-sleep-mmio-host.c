/* Real FADT decoder, physical provenance and mapping owner. Stub only the
 * boot inventories, page installation and two terminal device accesses. */
#define HOBBYOS_RESET_MMIO_HOST
#define HOBBYOS_SLEEP_MMIO_HOST
#define main inherited_origin_main
#include "device-origin-host.c"
#undef main
#include "../kernel/src/cpu/mmio.h"
#include "../kernel/src/core/io.h"

#define TABLE UINT64_C(0x81000)
#define BASE UINT64_C(0x1abcde000)
#define CONTROL (BASE + 4095)
#define RESET (BASE + 32)
#define REQUEST 0x34
static uint64_t status_address;
static unsigned writes;
static bool io_control, io_status;
static uint8_t bus[] = {0x11, 0, 0x22, 0, 0x33};
static void bus_write(void *cpu, uint8_t value)
{
    uint64_t offset = (uintptr_t)cpu - DEVICE_WINDOW_BASE;
    C(offset < DEVICE_WINDOW_BYTES && writes < 2);
    C(!(writes ? io_control : io_status));
    uint64_t physical = page_backing[offset / 4096] + offset % 4096;
    C(physical == (writes ? CONTROL : status_address));
    C(value == (writes ? REQUEST : 0x80));
    mmio_write8(&bus[1 + 2 * writes], value);
    ++writes;
}
static void port_write(uint16_t port, uint8_t value)
{
    C(writes < 2 && (writes ? io_control : io_status));
    C(port == (writes ? 0xa40 : 0xa41));
    C(value == (writes ? REQUEST : 0x80));
    bus[1 + 2 * writes++] = value;
}
#define outb port_write
#define mmio_write8 bus_write
#include "../kernel/src/power/reset_mmio.c"
#include "../kernel/src/power/sleep_mmio.c"
#undef mmio_write8
#undef outb

static bool frozen;
static unsigned copies = 1;
static uint64_t source = TABLE;
static AcpiFadt fadt = {
    .header = {.signature = "FACP", .length = sizeof(AcpiFadt), .revision = 6},
    .flags = (1u << 10) | (1u << 20),
    .reset_reg = {.address = RESET, .register_bit_width = 8, .access_size = 1},
    .reset_value = 0xa6,
    .sleep_control_reg = {.address = CONTROL, .register_bit_width = 8, .access_size = 1},
    .sleep_status_reg = {.register_bit_width = 8, .access_size = 1}
};
static ram_map_plan_t ram = {.ready = true, .features.physical_bits = 48};
static device_instance_t device = {.resource_count = 1,
    .resources = {{.kind = DEVICE_MMIO, .first = BASE, .bytes = 1}}};

unsigned acpi_retained_observe(const char *name, const void **data, uint64_t *physical, uint64_t *bytes)
{
    C(!memcmp(name, "FACP", 4));
    *data = &fadt;
    *physical = source;
    *bytes = sizeof(fadt);
    return copies;
}
aml_static_status_t aml_static_s5(uint8_t *a, uint8_t *b)
{
    *a = 5; *b = 0;
    return AML_STATIC_OK;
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

static void reject(void)
{
    C(!power_sleep_mmio_init());
    C(!power_sleep_mmio_ready(CONTROL, status_address));
    C(!power_sleep_mmio_write(CONTROL, status_address, REQUEST));
    C(!writes && !effects && !g_generation);
}

static void check_pin(const mmio_origin_t *c, const mmio_origin_t *s)
{
    mapping_view_t a, b, other;
    C(mmio_mapping_acquire(c, CACHE_UNCACHED_MINUS, &a) == MAPPING_INVALID);
    C(mmio_mapping_acquire(s, CACHE_WRITE_COMBINING, &b) == MAPPING_INVALID);
    C(mmio_mapping_acquire(c, CACHE_UNCACHEABLE, &a) == MAPPING_OK);
    C(mmio_mapping_acquire(c, CACHE_UNCACHEABLE, &other) == MAPPING_CONFLICT);
    C(mmio_mapping_acquire(s, CACHE_UNCACHEABLE, &b) == MAPPING_OK);
    C(!mmio_mapping_pin_sleep_pair(b.handle, a.handle));
    C(!mmio_mapping_pin_sleep_pair(a.handle, a.handle));
    mapping_handle_t bad = a.handle;
    bad.domain = 0;
    C(!mmio_mapping_pin_sleep_pair(bad, b.handle));
    bad = b.handle;
    bad.slot = OWNED_MAPPING_CAPACITY;
    C(!mmio_mapping_pin_sleep_pair(a.handle, bad));
    bad = b.handle;
    ++bad.generation;
    C(!mmio_mapping_pin_sleep_pair(a.handle, bad));
    C(owned_mapping_release(a.handle) == MAPPING_OK);
    C(!mmio_mapping_pin_sleep_pair(a.handle, b.handle));
    C(owned_mapping_release(b.handle) == MAPPING_OK);
}

static void mixed_case(const acpi_power_plan_t *p)
{
    uint64_t control = io_control ? 0 : CONTROL;
    uint64_t status = io_status ? 0 : status_address;
    uint64_t memory = io_control ? status : control;
    mmio_origin_kind_t kind = io_control ? MMIO_ACPI_SLEEP_STATUS : MMIO_ACPI_SLEEP_CONTROL;
    mmio_origin_kind_t other = io_control ? MMIO_ACPI_SLEEP_CONTROL : MMIO_ACPI_SLEEP_STATUS;
    C(p->control == ACPI_POWER_OK && p->sleep_control_address == control &&
      p->sleep_status_address == status && p->sleep_control == (io_control ? 0xa40 : 0) &&
      p->sleep_status == (io_status ? 0xa41 : 0));
    mmio_origin_t origin;
    C(!mmio_origin_resolve(other, TABLE, &origin));
    C(mmio_origin_resolve(kind, TABLE, &origin) && origin.physical == memory);
    physical_region_t *r = &g_physical_contract.regions[io_control];
    r->attributes = 0; reject(); r->attributes = 1;
    r->kind = PHYSICAL_RAM; reject(); r->kind = PHYSICAL_DEVICE;
    device.resources[0].first = memory; reject(); device.resources[0].first = BASE;
    mapping_view_t view;
    C(mmio_mapping_acquire(&origin, CACHE_UNCACHEABLE, &view) == MAPPING_OK);
    C(!mmio_mapping_pin_sleep_byte(view.handle, other));
    C(!mmio_mapping_pin_sleep_byte(view.handle, MMIO_ACPI_RESET));
    C(owned_mapping_release(view.handle) == MAPPING_OK);
    C(!mmio_mapping_pin_sleep_byte(view.handle, kind));
    C(power_sleep_mmio_init() && g_generation == 2);
    C(!power_sleep_mmio_init());
    C(power_sleep_mmio_ready(control, status));
    C(!power_sleep_mmio_ready(status, control));
    C(!power_sleep_mmio_ready(io_control ? 0xa40 : control, io_status ? 0xa41 : status));
    C(owned_mapping_device_view(memory, 1, &view));
    C(!mmio_mapping_pin_sleep_byte(view.handle, kind));
    C(owned_mapping_release(view.handle) == MAPPING_BUSY);
    C(!owned_mapping_device_view(io_control ? 0xa40 : 0xa41, 1, &view));
    AcpiGas *port = io_control ? &fadt.sleep_control_reg : &fadt.sleep_status_reg;
    AcpiGas *target = io_control ? &fadt.sleep_status_reg : &fadt.sleep_control_reg;
    g_view_lock.word = SPINLOCK_HELD;
    C(!power_sleep_mmio_write(control, status, REQUEST - 1));
    C(!power_sleep_mmio_write(status, control, REQUEST));
    C(!power_sleep_mmio_write(CONTROL, status_address, REQUEST));
    port->address++; checksum();
    C(!power_sleep_mmio_write(control, status, REQUEST));
    port->address--; port->address_space_id = 0; checksum();
    C(!power_sleep_mmio_write(control, status, REQUEST));
    port->address_space_id = 1; target->address ^= UINT64_C(1) << 32; checksum();
    C(!power_sleep_mmio_write(control, status, REQUEST));
    target->address = memory; checksum();
    ++g_physical_contract.epoch;
    C(!power_sleep_mmio_write(control, status, REQUEST));
    --g_physical_contract.epoch;
    r->attributes = 0;
    C(!power_sleep_mmio_write(control, status, REQUEST));
    r->attributes = 1;
    C(!writes && power_sleep_mmio_write(control, status, REQUEST));
    C(writes == 2 && !memcmp(bus, (uint8_t[]){0x11, 0x80, 0x22, REQUEST, 0x33}, sizeof(bus)));
    C(g_view_lock.word == SPINLOCK_HELD);
}

int main(int argc, char **argv)
{
    C(argc == 2);
    bool same = !strcmp(argv[1], "shared");
    bool incomplete = !strcmp(argv[1], "incomplete");
    bool collision = !strcmp(argv[1], "collision");
    io_control = !strcmp(argv[1], "io-control");
    io_status = !strcmp(argv[1], "io-status");
    C(same || incomplete || collision || io_control || io_status || !strcmp(argv[1], "separate"));
    status_address = collision ? RESET : (same ? CONTROL - 1 : CONTROL + 1);
    fadt.sleep_status_reg.address = status_address;
    if (io_control) fadt.sleep_control_reg = (AcpiGas){1,8,0,1,0xa40};
    if (io_status) fadt.sleep_status_reg = (AcpiGas){1,8,0,1,0xa41};
    checksum();
    cpu_policy_features_t features = {.basic_edx = CPU_FEATURE_REQUIRED,
        .extended_edx = CPU_FEATURE_LM | CPU_FEATURE_NX, .basic_valid = true,
        .extended_valid = true, .identity_valid = true};
    C(cpu_policy_build(&features, &policy) == CPU_POLICY_OK);
    g_physical_contract = (physical_contract_t){.ready = true, .epoch = 4,
        .image_first = KERNEL_IMAGE_OFFSET + 0x100000, .image_end = KERNEL_IMAGE_OFFSET + 0x200000,
        .identity_retired = true, .direct_map = &ram, .count = 2};
    physical_region_t *r = g_physical_contract.regions;
    for (unsigned i = 0; i < 2; ++i)
        r[i] = (physical_region_t){.first = BASE + 4096 * i, .end = BASE + 4096 * (i + 1),
            .attributes = 1, .type = EFI_MEMORY_MAPPED_IO, .kind = PHYSICAL_DEVICE};
    owned_mapping_close_bootstrap();
    C(owned_mapping_seal_cache_history());
    reject();
    acpi_power_discover(incomplete);
    const acpi_power_plan_t *p = acpi_power_plan();
    C(p && p->reduced);
    reject();
    frozen = true;
    if (io_control || io_status) {
        mixed_case(p);
        printf("PASS SLEEP_MMIO %s writes=2\n", argv[1]);
        return 0;
    }
    if (collision || incomplete) {
        C(incomplete ? p->sleep == AML_STATIC_INCOMPLETE : p->control == ACPI_POWER_CONFLICT);
        reject();
        printf("PASS SLEEP_MMIO %s writes=0\n", argv[1]);
        return 0;
    }
    C(p->control == ACPI_POWER_OK && p->sleep_control_address == CONTROL &&
      p->sleep_status_address == status_address && p->sleep == AML_STATIC_OK);
    device.resources[0].first = status_address; reject();
    device.resources[0].first = CONTROL; reject(); device.resources[0].first = BASE;
    copies = 2; reject(); copies = 1;
    fadt.header.checksum ^= 1; reject(); checksum();
    fadt.sleep_control_reg.address -= 8; checksum(); reject();
    fadt.sleep_control_reg.address = CONTROL; checksum();
    fadt.sleep_status_reg.address += 8; checksum(); reject();
    fadt.sleep_status_reg.address = status_address; checksum();
    physical_region_t *sr = &r[!same];
    sr->attributes = 0x20001; reject(); sr->attributes = 1;
    sr->kind = PHYSICAL_RAM; reject(); sr->kind = PHYSICAL_DEVICE;
    sr->type = EFI_RESERVED_MEMORY_TYPE; reject(); sr->type = EFI_MEMORY_MAPPED_IO;
    ram.framebuffer = (ram_extent_t){sr->first, sr->end}; reject();
    ram.framebuffer = (ram_extent_t){0};
    ram.features.physical_bits = 32; reject(); ram.features.physical_bits = 48;
    mmio_origin_t c, s;
    C(!mmio_origin_resolve(MMIO_ACPI_SLEEP_CONTROL, TABLE + 1, &c));
    C(mmio_origin_resolve(MMIO_ACPI_SLEEP_CONTROL, TABLE, &c));
    C(mmio_origin_resolve(MMIO_ACPI_SLEEP_STATUS, TABLE, &s));
    C(c.physical == CONTROL && c.bytes == 1 && s.physical == status_address && s.bytes == 1);
    check_pin(&c, &s);
    /* A collision only on the status page must roll back the control byte. */
    mapping_view_t view, other;
    pci_base = sr->first; pci_bytes = 1; pci_source = 0x100;
    mmio_origin_t competitor;
    C(mmio_origin_resolve(MMIO_PCI_BAR, pci_source, &competitor));
    C(mmio_mapping_acquire(&competitor, CACHE_UNCACHEABLE, &view) == MAPPING_OK);
    uint64_t previous = g_generation;
    C(!power_sleep_mmio_init());
    C(g_generation == previous + !same);
    C(!owned_mapping_device_view(CONTROL, 1, &other));
    C(!power_sleep_mmio_write(CONTROL, status_address, REQUEST));
    C(owned_mapping_release(view.handle) == MAPPING_OK);
    if (same) C(power_reset_mmio_init());
    C(power_sleep_mmio_init());
    if (!same) C(power_reset_mmio_init());
    C(power_reset_mmio_ready(RESET, fadt.reset_value));
    C(!power_sleep_mmio_init());
    C(power_sleep_mmio_ready(CONTROL, status_address));
    C(owned_mapping_device_view(CONTROL, 1, &view));
    C(owned_mapping_device_view(status_address, 1, &other));
    C(!mmio_mapping_pin_sleep_pair(view.handle, other.handle));
    C(owned_mapping_release(view.handle) == MAPPING_BUSY);
    C(owned_mapping_release(other.handle) == MAPPING_BUSY);
    C(mmio_mapping_acquire(&competitor, CACHE_UNCACHEABLE, &view) == MAPPING_CONFLICT);
    C(!power_sleep_mmio_ready(status_address, CONTROL));
    ++g_physical_contract.epoch;
    C(!power_sleep_mmio_ready(CONTROL, status_address));
    --g_physical_contract.epoch;
    C(power_sleep_mmio_ready(CONTROL, status_address));
    /* Terminal access must be lockless. Invalid inputs never clear WAK_STS. */
    g_view_lock.word = SPINLOCK_HELD;
    for (unsigned i = 0; i < 256; ++i)
        if (i != REQUEST) C(!power_sleep_mmio_write(CONTROL, status_address, (uint8_t)i));
    C(!power_sleep_mmio_write(CONTROL, CONTROL, REQUEST));
    C(!power_sleep_mmio_write(status_address, CONTROL, REQUEST));
    ++source; C(!power_sleep_mmio_write(CONTROL, status_address, REQUEST)); --source;
    sr->attributes = 0; C(!power_sleep_mmio_write(CONTROL, status_address, REQUEST));
    sr->attributes = 1;
    fadt.sleep_status_reg.address += 2; checksum();
    C(!power_sleep_mmio_write(CONTROL, status_address, REQUEST));
    fadt.sleep_status_reg.address = status_address; checksum();
    C(!writes);
    C(power_sleep_mmio_write(CONTROL, status_address, REQUEST));
    C(writes == 2 && !memcmp(bus, (uint8_t[]){0x11, 0x80, 0x22, REQUEST, 0x33}, sizeof(bus)));
    C(g_view_lock.word == SPINLOCK_HELD);
    printf("PASS SLEEP_MMIO %s writes=2\n", argv[1]);
}
