/* Full FADT -> mapping -> power sequence. Replace the page installation,
 * devices and firmware and observe every actual bus access. */
#define HOBBYOS_RESET_MMIO_HOST
#define HOBBYOS_PM1_MMIO_HOST
#define main inherited_origin_main
#include "device-origin-host.c"
#undef main
#include "../kernel/src/cpu/mmio.h"
#include "../kernel/src/power/power_sequence.h"
#include "../kernel/src/power/reset_mmio.c"

#define TABLE UINT64_C(0x81000)
#define BASE UINT64_C(0x1abcde000)
static const uint64_t addresses[] = {BASE+4094, BASE+4100, BASE+64, BASE+4096};
static const uint16_t ports[] = {0x604, 0x704, 0x600, 0x700};
static unsigned combo, reads, writes, stops, parked, firmware, halted, delay, mode, refused;
static bool frozen, stale, drift, single;
static uint64_t source = TABLE;
static AcpiFadt fadt = {
    .header = {.signature = "FACP", .length = sizeof(AcpiFadt), .revision = 6},
    .flags = 1u << 10, .pm1_cnt_len = 2, .pm1_evt_len = 4,
    .reset_reg = {0, 8, 0, 1, BASE + 16}, .reset_value = 6,
    .smi_cmd = 0xb2, .acpi_enable = 0xa1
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
    return 1;
}
aml_static_status_t aml_static_s5(uint8_t *a, uint8_t *b)
{
    *a = 5; *b = 6;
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

static unsigned target(uint64_t id, bool memory)
{
    for (unsigned i = 0; i < 4; ++i)
        if (!!(combo & (1u << i)) == memory && id == (memory ? addresses[i] : ports[i])) return i;
    C(0);
    return 4;
}

static unsigned translate(void *cpu)
{
    uint64_t offset = (uintptr_t)cpu - DEVICE_WINDOW_BASE;
    C(offset < DEVICE_WINDOW_BYTES && !(offset & 1));
    return target(page_backing[offset / 4096] + offset % 4096, true);
}

static uint16_t read_bus(unsigned i)
{
    C(i < 2 && (!single || !i) && !firmware && !halted);
    ++reads;
    if (drift && delay && i == 1) return 0x22;
    if (!i && mode == 1) return 0x102;
    return i ? 0x20 : 0x103;
}

static void write_bus(unsigned i, uint16_t value)
{
    const unsigned index[] = {2,3,0,1,0,1,0,1};
    const uint16_t expected[] = {0x8000,0x8000,0x1503,0x1820,0x3503,0x3820,0x3503,0x3820};
    unsigned step = single ? 2 * writes : writes;
    C(parked && !firmware && !halted && step < 8 && index[step] == i && expected[step] == value);
    C((step >= 6) == !!delay);
    ++writes;
}

static uint16_t io_read(uint16_t port) { return read_bus(target(port, false)); }
static void io_write(uint16_t port, uint16_t value) { write_bus(target(port, false), value); }
static void enable(uint16_t port, uint8_t value)
{
    C(!stops && !writes && mode == 1 && port == 0xb2 && value == 0xa1);
    ++mode;
}
#define mmio_read16(cpu) read_bus(translate(cpu))
#define mmio_write16(cpu, value) write_bus(translate(cpu), value)
#include "../kernel/src/power/pm1_mmio.c"
#undef mmio_read16
#undef mmio_write16

static bool start(unsigned *n) { *n = 4; return true; }
static bool stop(void) { C(!stops++ && !writes); return true; }
static bool yes(void) { return true; }
static bool park(unsigned *n, unsigned *others)
{
    C(*n == 4 && stops && !parked++);
    *others = 3;
    if (stale) { fadt.x_pm1a_cnt_blk.address += 2; checksum(); }
    return true;
}
static bool live(power_request_t request)
{
    C(request == POWER_SHUTDOWN);
    return acpi_power_registers_match(&fadt, acpi_power_plan());
}
static void report(const power_record_t *record)
{
    if (record->event == POWER_REFUSE) ++refused;
}
static void wait_effect(uint32_t n) { C(n && parked); }
static bool wait_retry(void) { C(writes == (single ? 3u : 6u) && !delay++); return true; }
static void off(efi_reset_kind_t kind) { C(parked && kind == EFI_RESET_SHUTDOWN && !firmware++); }
static void terminal_stop(void) { C(parked && !halted++); }

int main(int argc, char **argv)
{
    C(argc == 2);
    const char *name = argv[1];
    unsigned mask;
    combo = sscanf(name, "%u", &mask) == 1 ? mask : 15;
    C(combo && combo <= 15);
    single = !strcmp(name, "single");
    if (single) combo = 5;
    stale = !strcmp(name, "stale");
    drift = !strcmp(name, "drift");
    mode = !strcmp(name, "smi");
    AcpiGas *gas[] = {&fadt.x_pm1a_cnt_blk, &fadt.x_pm1b_cnt_blk,
                      &fadt.x_pm1a_evt_blk, &fadt.x_pm1b_evt_blk};
    for (unsigned i = 0; i < 4; ++i) {
        if (single && (i & 1)) continue;
        bool memory = combo & (1u << i);
        *gas[i] = (AcpiGas){!memory, i < 2 ? 16 : 32, 0, 2, memory ? addresses[i] : ports[i]};
    }
    acpi_power_status_t expected = ACPI_POWER_OK;
#define BAD(label, change, why) if (!strcmp(name,label)) { change; expected = ACPI_POWER_##why; }
    BAD("mixed-overlap", *gas[2] = ((AcpiGas){1,32,0,2,0x600});
        fadt.reset_reg = ((AcpiGas){1,32,0,0,0x5fe}), CONFLICT)
    BAD("legacy", fadt.pm1a_cnt_blk = 0x604, CONFLICT)
    BAD("misaligned", ++gas[0]->address, BAD_ADDRESS)
    BAD("wide", gas[0]->address = UINT64_C(1) << 52, BAD_ADDRESS)
    BAD("width", gas[1]->register_bit_width = 8, BAD_WIDTH)
    BAD("access", gas[1]->access_size = 3, BAD_ACCESS)
    BAD("alias", gas[1]->address = gas[0]->address, CONFLICT)
    BAD("reset-high", fadt.reset_reg.address = gas[0]->address + 1, CONFLICT)
    BAD("enable-alias", fadt.reset_reg.address = gas[3]->address + 3, CONFLICT)
    BAD("evt-size", fadt.pm1_evt_len = 2, BAD_WIDTH)
    BAD("evt-missing", gas[2]->address = 0, CONFLICT)
    BAD("evt-legacy", fadt.pm1b_evt_blk = 0x700, CONFLICT)
    BAD("evt-overlap", gas[3]->register_bit_offset = 1, CONFLICT)
    BAD("evt-bad", gas[3]->register_bit_offset = 1; gas[1]->address += 8, BAD_WIDTH)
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
    acpi_power_discover(false);
    const acpi_power_plan_t *p = acpi_power_plan();
    C(p && p->control == expected && !power_pm1_init());
    uint8_t a, b;
    bool panic_ports = expected == ACPI_POWER_OK && !(combo & 3u);
    C(acpi_get_s5_sleep_types(&a, &b) == panic_ports);
    C(a == (panic_ports ? 5 : 0) && b == (panic_ports ? 6 : 0));
    frozen = true;
    bool missing = !strcmp(name, "missing") || !strcmp(name, "no-route");
    if (expected != ACPI_POWER_OK || missing) {
        if (missing) r[1].attributes = 0;
        C(!power_pm1_init() && !power_pm1_ready(p));
    } else {
        for (unsigned i = 0; i < 4; ++i) {
            if (!(combo & (1u << i))) continue;
            C(p->pm1.address[i] == addresses[i]);
            device.resources[0].first = addresses[i] + 1;
            C(!power_pm1_init());
            device.resources[0].first = BASE;
        }
        C(power_pm1_init() && !power_pm1_init() && power_pm1_ready(p));
        ++source; C(!power_pm1_ready(p)); --source;
        ++g_physical_contract.epoch; C(!power_pm1_ready(p)); --g_physical_contract.epoch;
        C(power_pm1_ready(p));
        for (unsigned i = 0; i < 4; ++i)
            if (combo & (1u << i)) C(owned_mapping_release(registers[i].handle) == MAPPING_BUSY);
        C(power_pm1_read(PM1_STATUS_A) == UINT16_MAX);
        power_pm1_write(PM1_STATUS_B, 1);
    }
    C(!reads && !writes);
    const power_operations_t operations = {
        .read16 = io_read, .write16 = io_write, .write8 = enable, .ready = start,
        .stop_devices = stop, .drain_work = yes, .park = park,
        .report = report, .await_effect = wait_effect, .halt = terminal_stop,
        .firmware_ready = yes, .firmware_reset = strcmp(name,"no-route") ? off : NULL,
        .revalidate = live, .sleep_retry_delay = wait_retry,
        .pm1_ready = power_pm1_ready, .pm1_read = power_pm1_read, .pm1_write = power_pm1_write
    };
    power_transition(POWER_SHUTDOWN, p, &operations);
    if (expected != ACPI_POWER_OK || !strcmp(name,"no-route"))
        C(refused == 1 && !stops && !reads && !writes && !firmware);
    else {
        C(parked && halted && !refused && firmware == (!stale && !drift));
        C(writes == (stale || missing ? 0 : drift ? 6 : single ? 4 : 8));
        C(reads == (missing ? 0 : stale ? 2 : single ? 3 : mode ? 7 : 6));
        C(mode != 1);
    }
    printf("PASS PM1 %s reads=%u writes=%u firmware=%u\n", name, reads, writes, firmware);
}
