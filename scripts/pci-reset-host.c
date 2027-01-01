/* Production PCI discovery and ACPI reset backend on a single RAM-backed
 * bus. No hardware I/O or firmware calls are used by this fixture. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#if defined(__SANITIZE_ADDRESS__)
#include <sanitizer/asan_interface.h>
#endif
#include "../kernel/src/drivers/pci.c"
#include "../kernel/src/acpi/sleep.h"
#include "../kernel/src/power/pci_reset.h"

#define BASE UINT64_C(0xe0000000)
#define GAS(s, f, reg) (((uint64_t)(s) << 32) | ((uint64_t)(f) << 16) | (reg))
static _Alignas(4096) uint8_t ecam[1u << 20], saved[sizeof(ecam)];
static struct {
    McfgHeader mcfg;
    McfgDeviceConfig entry;
} table = {
    .mcfg.Header = {.signature="MCFG", .length=sizeof(table), .revision=1},
    .entry.BaseAddress = BASE
};
static AcpiTableEntry link;
static acpi_power_plan_t plan = {.reset_kind=ACPI_RESET_PCI, .reset_value=0xa5};
static bool missing, frozen, protected;
static unsigned checks;

const acpi_power_plan_t *acpi_power_plan(void) { return missing ? NULL : &plan; }
unsigned acpi_inventory_count(void) { return 1; }
const AcpiTableEntry *acpi_inventory_at(unsigned i) { return i ? NULL : &link; }
bool physical_device_extent_allowed(uint64_t first, uint64_t bytes)
{
    return !protected && first == BASE && bytes == sizeof(ecam);
}

bool mmio_origin_resolve(mmio_origin_kind_t kind, uint64_t source, mmio_origin_t *out)
{
    assert(!frozen && kind == MMIO_PCI_ECAM);
    *out = (mmio_origin_t){.kind=kind, .source=source, .generation=1};
    return pci_ecam_extent(source, &out->physical, &out->bytes);
}

mapping_status_t mmio_mapping_acquire(const mmio_origin_t *origin, cache_attribute_t cache,
                                      mapping_view_t *out)
{
    assert(!frozen && origin->physical == BASE && origin->bytes == sizeof(ecam));
    assert(cache == CACHE_UNCACHED_MINUS);
    *out = (mapping_view_t){.physical=BASE, .bytes=sizeof(ecam), .cpu=ecam,
                            .handle={.domain=1, .generation=42}};
    return MAPPING_OK;
}

mapping_status_t owned_mapping_release(mapping_handle_t handle)
{
    (void)handle;
    assert(0 && "unexpected unmap");
    return MAPPING_INVALID;
}

bool owned_mapping_subview(mapping_handle_t h, size_t off, size_t n, void **cpu)
{
    assert(!frozen && h.generation == 42 && off < sizeof(ecam) && n <= sizeof(ecam) - off);
    *cpu = ecam + off;
    return true;
}

static uint8_t *device(unsigned slot, unsigned fn, unsigned type)
{
    uint8_t *p = ecam + 4096 * (8 * slot + fn);
    p[0] = 0x34;
    p[1] = 0x12;
    p[2] = 1;
    p[3] = slot;
    p[14] = type;
    return p;
}

static void rejected(uint64_t gas)
{
    ++checks;
    memcpy(saved, ecam, sizeof(ecam));
    assert(!power_pci_reset_ready(gas));
    assert(!power_pci_reset_write(gas, plan.reset_value));
    assert(!memcmp(saved, ecam, sizeof(ecam)));
}

static void accepted(uint64_t gas, uint8_t *target)
{
    ++checks;
    plan.reset_address = gas;
    memcpy(saved, ecam, sizeof(ecam));
    assert(power_pci_reset_ready(gas));
    assert(!power_pci_reset_write(gas, plan.reset_value ^ 1u));
    assert(!memcmp(saved, ecam, sizeof(ecam)));
    assert(*target != plan.reset_value && power_pci_reset_write(gas, plan.reset_value));
    saved[target - ecam] = plan.reset_value;
    assert(!memcmp(saved, ecam, sizeof(ecam)));
}

int main(void)
{
    const uint64_t gas = GAS(7, 2, 0x83);
    plan.reset_address = gas;
    rejected(gas);
    link = (AcpiTableEntry){.table=&table.mcfg.Header, .length=sizeof(table), .revision=1,
                            .physical=0x400000, .signature="MCFG", .status=ACPI_TABLE_OK};
    for (unsigned i = 0; i < sizeof(table); ++i)
        if (i != offsetof(AcpiSdtHeader, checksum))
            table.mcfg.Header.checksum -= ((const uint8_t *)&table)[i];

    uint8_t *first = device(0, 0, 0);
    uint8_t *hc = device(1, 0, 0);
    hc[9] = 0x30;
    hc[10] = 3;
    hc[11] = 0x0c;
    device(2, 0, 2);
    device(7, 0, 0x80);
    uint8_t *bridge = device(7, 2, 1);
    device(31, 0, 0x80);
    uint8_t *last = device(31, 7, 0);
    last[6] = PCI_STATUS_CAPABILITIES;
    last[0x34] = 0x50;
    last[0x50] = 0x10;
    last[0x51] = 0x80;
    last[0x52] = 2;
    last[0x80] = 5;
    last[0x82] = 0x80;

    pci_ecam_init();
    g_records = pci_ecam_count();
    assert(g_records == 1);
    g_windows[0].record = pci_ecam_at(0);
    assert(!pci_map_window(0) && pci_scan_window(0));
    g_windows[0].scan = "complete";
    pci_match_drivers();
    assert(g_present == 7 && device_registry_freeze());
    frozen = true;
    rejected(gas);
    __atomic_store_n(&g_pci_state, PCI_PUBLISHED, __ATOMIC_RELEASE);

    accepted(0x40, first + 0x40);
    accepted(GAS(31, 7, 0xfff), last + 0xfff);
#if defined(__SANITIZE_ADDRESS__)
    /* Firmware may supply a write-only byte. Even the path that rejects
     * a collision with a capability must not sample that register. */
    plan.reset_address = GAS(31, 7, 0x80);
    __asan_poison_memory_region(last + 0x80, 8);
    assert(!power_pci_reset_ready(plan.reset_address));
    assert(!power_pci_reset_write(plan.reset_address, plan.reset_value));
    __asan_unpoison_memory_region(last + 0x80, 8);
    plan.reset_address = GAS(31, 7, 0x90);
    __asan_poison_memory_region(last + 0x90, 8);
    assert(power_pci_reset_ready(plan.reset_address));
    __asan_unpoison_memory_region(last + 0x90, 8);
#endif
    accepted(GAS(31, 7, 0x90), last + 0x90);
    accepted(gas, bridge + 0x83);
    rejected(0x40);
    missing = true;
    rejected(gas);
    missing = false;
    plan.reset = ACPI_POWER_CONFLICT;
    rejected(gas);
    plan.reset = ACPI_POWER_OK;
    plan.reset_kind = ACPI_RESET_MMIO;
    rejected(gas);
    plan.reset_kind = ACPI_RESET_PCI;
    plan.reset_port = 0xcf9;
    rejected(gas);
    plan.reset_port = 0;

    uint64_t invalid[] = {0, 0x04, 0x10, 0x3f, 0x100, 0x1000, 0xffff,
        GAS(1, 0, 0x40), GAS(2, 0, 0x40), GAS(3, 0, 0x40),
        GAS(31, 7, 0x50), GAS(31, 7, 0x58), GAS(31, 7, 0x80), GAS(31, 7, 0x8f),
        GAS(32, 0, 0x40), GAS(256, 0, 0x40), GAS(0, 8, 0x40), GAS(0, 256, 0x40),
        gas | (UINT64_C(1) << 48), gas | (UINT64_C(1) << 63)};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        plan.reset_address = invalid[i];
        rejected(invalid[i]);
    }

    plan.reset_address = gas;
    const unsigned identity[] = {0, 2, 8, 9, 10, 11, 14, 16, 0x3d};
    for (unsigned i = 0; i < sizeof(identity) / sizeof(identity[0]); ++i) {
        assert(power_pci_reset_ready(gas));
        bridge[identity[i]] ^= 1;
        rejected(gas);
        bridge[identity[i]] ^= 1;
    }
    assert(power_pci_reset_ready(gas));
    table.entry.BaseAddress += sizeof(ecam);
    rejected(gas);
    table.entry.BaseAddress = BASE;
    protected = true;
    rejected(gas);
    protected = false;
    --g_ecam_views[0].bytes;
    rejected(gas);
    ++g_ecam_views[0].bytes;
    g_windows[0].scan = "access_failed";
    rejected(gas);
    g_windows[0].scan = "complete";
    assert(power_pci_reset_ready(gas));
    printf("PCI_RESET cases=%u status=PASS\n", checks);
}
