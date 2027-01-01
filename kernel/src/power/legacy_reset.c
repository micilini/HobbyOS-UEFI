#include "legacy_reset.h"
#include "power_smp.h"
#include "../acpi/sleep.h"
#include "../core/idt.h"
#include "../drivers/device_registry.h"
#include "../libc/memory.h"
#include "../memory/bootstrap_claim.h"
#include "../memory/firmware_mapping.h"
#include "../memory/heap.h"
#include "../memory/paging_entry.h"
#include "../memory/paging_private.h"
#include "../smp/cpu_local.h"

/* The EFI protocol is a boot-time observation only. Its entry points are
 * never called by the kernel. Require separate evidence that Compatibility16
 * and a PC reset vector actually survived the EFI handoff. */
enum {
    ROM_FIRST = 0xe0000, ROM_LAST = 0x100000, VECTOR = 0xffff0,
    ATTR_WP = 0x1000, ATTR_RP = 0x2000, ATTR_XP = 0x4000, ATTR_RO = 0x20000,
    LEGACY_DEVICES = 1u, NO_CMOS = 32u, HW_REDUCED = 1u << 20
};

extern size_t legacy_reset_stage(void *out, size_t capacity, uint32_t physical);
extern bool legacy_reset_controls(uint64_t current_root);
extern void legacy_reset_enter(uint64_t root, uint32_t page) __attribute__((noreturn));

static struct {
    mapping_view_t rom;
    uint8_t *snapshot;
    const uint8_t *bda;
    uint32_t conventional_end;
    uint8_t *page;
    uint32_t physical;
    uint8_t image[512];
    size_t length;
    PageTable *kernel;
    uint64_t root;
    bool ready;
} legacy;
static PageTable transition[4];

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((unsigned)p[1] << 8));
}

static bool checksum(const void *ptr, size_t size)
{
    const uint8_t *p = ptr;
    uint8_t sum = 0;
    for (size_t i = 0; i < size; ++i) sum += p[i];
    return !sum;
}

static bool rom_valid(const uint8_t *p, uint32_t base)
{
    /* Require exactly one aligned, bounded Compatibility16 table. Its far
     * pointer is the function dispatcher, distinct from the POST entry. */
    if (!p || (base != ROM_FIRST && base != 0xf0000)) return false;
    uint32_t table = 0, last = 0, dispatch = 0;
    for (uint32_t at = base; at < VECTOR; at += 16) {
        const uint8_t *t = p + (at - base);
        if (memcmp(t, "IFE$", 4)) continue;
        /* The packed CSM 0.97 layout ends at LastPciBus (83 bytes).
         * The 0.98 extension adds four complete 32-bit memory fields. */
        if (table || (t[5] != 83 && t[5] < 99) || at + t[5] > VECTOR ||
            !checksum(t, t[5]) || get16(t + 10)) return false;
        table = at;
        last = table + t[5];
        dispatch = ((uint32_t)get16(t + 12) << 4) + get16(t + 14);
    }
    const uint8_t *v = p + (VECTOR - base);
    if (!table || v[0] != 0xea || get16(v + 3) != 0xf000) return false;
    uint32_t post = 0xf0000u + get16(v + 1);
    if (post == dispatch || dispatch < base || dispatch > VECTOR - 16 ||
        post > VECTOR - 16 || (post < last && table < post + 16) ||
        (dispatch < last && table < dispatch + 16)) return false;
    for (unsigned i = 0; i < 2; ++i) {
        const uint8_t *entry = p + ((i ? dispatch : post) - base);
        if (!entry[0] || entry[0] == 0xff || entry[0] == 0xf4 ||
            (entry[0] == 0xeb && entry[1] == 0xfe)) return false;
    }
    return true;
}

static bool conflicts(uint64_t port, uint64_t bytes)
{
    return port && port <= 0x71 && (port >= 0x70 || bytes > 0x70 - port);
}

static bool cmos_alias(const AcpiGas *g, unsigned minimum)
{
    if (g->address_space_id != 1 || !g->address) return false;
    if (g->access_size > 4) return true;
    unsigned unit = g->access_size ? 1u << (g->access_size - 1) : 1;
    unsigned bytes = (g->register_bit_width + g->register_bit_offset + 7u) / 8u;
    if (bytes < minimum) bytes = minimum;
    return conflicts(g->address, (bytes + unit - 1) & ~(unit - 1));
}

static bool board_valid(bool runtime)
{
    const void *data;
    uint64_t physical, size;
    if (acpi_retained_observe(ACPI_SIG_FADT, &data, &physical, &size) != 1 ||
        !data || !physical || size < offsetof(AcpiFadt, x_firmware_ctrl) ||
        size > ACPI_TABLE_BYTE_LIMIT) return false;
    const AcpiFadt *f = data;
    if (memcmp(f->header.signature, ACPI_SIG_FADT, 4) || f->header.length != size ||
        f->header.revision < 3 || !checksum(f, size) || (f->flags & HW_REDUCED) ||
        (f->iapc_boot_arch & (LEGACY_DEVICES | NO_CMOS)) != LEGACY_DEVICES ||
        conflicts(f->smi_cmd, 1) || conflicts(f->pm1a_evt_blk, f->pm1_evt_len) ||
        conflicts(f->pm1b_evt_blk, f->pm1_evt_len) ||
        conflicts(f->pm1a_cnt_blk, f->pm1_cnt_len) || conflicts(f->pm1b_cnt_blk, f->pm1_cnt_len) ||
        conflicts(f->pm2_cnt_blk, f->pm2_cnt_len) || conflicts(f->pm_tmr_blk, f->pm_tmr_len) ||
        conflicts(f->gpe0_blk, f->gpe0_blk_len) || conflicts(f->gpe1_blk, f->gpe1_blk_len) ||
        cmos_alias(&f->reset_reg, 1)) return false;
    /* Reject aliases even if the two representations of a fixed block disagree. */
    const unsigned lengths[] = {f->pm1_evt_len, f->pm1_evt_len, f->pm1_cnt_len, f->pm1_cnt_len,
                                f->pm2_cnt_len, f->pm_tmr_len, f->gpe0_blk_len, f->gpe1_blk_len, 1, 1};
    for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); ++i) {
        size_t n = offsetof(AcpiFadt, x_pm1a_evt_blk) + i * sizeof(AcpiGas);
        if (n >= size) break;
        if (size - n < sizeof(AcpiGas)) return false;
        const AcpiGas *g = (const AcpiGas *)((const uint8_t *)f + n);
        if (cmos_alias(g, lengths[i])) return false;
    }
    /* The BSP must acquire the ROM while boot mappings are still open.
     * Device discovery publishes the power plan later, after AP startup. */
    if (!runtime) return true;
    const acpi_power_plan_t *plan = acpi_power_plan();
    return plan && acpi_power_registers_match(f, plan);
}

static bool ports_free(void)
{
    if (!device_registry_frozen()) return false;
    unsigned count = device_registry_count();
    for (unsigned i = 0; i < count; ++i) {
        const device_instance_t *d = device_registry_at(i);
        if (!d) return false;
        for (unsigned j = 0; j < d->resource_count; ++j) {
            const device_resource_t *r = &d->resources[j];
            if (r->kind == DEVICE_IO && conflicts(r->first, r->bytes)) return false;
        }
    }
    return true;
}

static bool low_pages(uint32_t first, uint32_t end, uint32_t type, uint64_t exclude)
{
    const physical_contract_t *c = &g_physical_contract;
    /* No runtime-owned aliases, including anomalous reserved descriptors. */
    exclude |= UINT64_C(1) << 63;
    for (unsigned i = 0; i < c->count && first < end; ++i) {
        const physical_region_t *r = &c->regions[i];
        if (r->end <= first) continue;
        if (r->first > first || r->type != type || (r->attributes & exclude)) return false;
        if (r->end >= end) return true;
        first = (uint32_t)r->end;
    }
    return false;
}

static uint32_t bda_end(const uint8_t *bda)
{
    uint32_t ebda = (uint32_t)get16(bda + 0x0e) << 4;
    uint32_t kb = get16(bda + 0x13);
    return ebda >= 0x80000 && ebda < 0xa0000 && kb * 1024 == ebda ? ebda : 0;
}

/* The PMM reserves the whole first MiB. Claim a distinct conventional
 * page within that reservation, excluding the AP owner, EBDA, firmware,
 * every boot object, the image and both bitmaps. No AP page is retagged. */
static bool claim_page(void)
{
    PmmTopologyLimits limits;
    bootstrap_claim_t ap = {0}, candidate;
    const boot_physical_objects_t *boot = physical_boot_objects();
    if (!g_cpu_count || !pmm_topology_limits(&limits) || limits.minimum < ROM_LAST ||
        limits.bitmap_end <= limits.bitmap_first ||
        (g_cpu_count > 1 && !pmm_claim_bootstrap(&ap))) return false;
    for (uint32_t pa = PAGE_SIZE; pa + PAGE_SIZE <= legacy.conventional_end; pa += PAGE_SIZE) {
        void *view;
        if (pa == ap.physical ||
            !low_pages(pa, pa + PAGE_SIZE, EFI_CONVENTIONAL_MEMORY,
                       ATTR_RP | ATTR_XP | ATTR_WP | ATTR_RO) ||
            !bootstrap_claim_candidate(&g_physical_contract, boot, limits.bitmap_first,
                                       limits.bitmap_end - limits.bitmap_first, pa, &candidate) ||
            !physical_pointer_range(pa, PAGE_SIZE, PHYSICAL_RAM, &view)) continue;
        legacy.physical = pa;
        legacy.page = view;
        return true;
    }
    return false;
}

static bool prepare_root(void)
{
    const ram_features_t *features = &g_physical_contract.direct_map->features;
    void *kernel;
    if (!paging_low_half_empty() ||
        !physical_pointer_range(paging_kernel_root_physical(), PAGE_SIZE, PHYSICAL_RAM, &kernel) ||
        !physical_image_address_range((uintptr_t)transition, sizeof(transition), &legacy.root) ||
        !legacy.root || (legacy.root & (PAGE_SIZE - 1u))) return false;
    legacy.kernel = kernel;
    for (unsigned i = 0; i < 3; ++i)
        if (!paging_entry_encode(features, 4 - i, false, legacy.root + (i + 1u) * PAGE_SIZE,
                                 0, false, false, &transition[i].entries[0])) return false;
    return paging_entry_encode(features, 1, true, legacy.physical, 0, false, false,
                               &transition[3].entries[legacy.physical / PAGE_SIZE]);
}

/* These tables have never been loaded. Even an accessed, writable or
 * extra low entry indicates a different mapping from the one prepared.
 * The active kernel's high entries are copied only after the final check. */
static bool private_root_intact(void)
{
    uint64_t root;
    if (!physical_image_address_range((uintptr_t)transition, sizeof(transition), &root) ||
        root != legacy.root || legacy.physical < PAGE_SIZE ||
        (legacy.physical & (PAGE_SIZE - 1u)) ||
        legacy.physical > legacy.conventional_end - PAGE_SIZE) return false;
    for (unsigned level = 0; level < 4; ++level) {
        unsigned index = level == 3 ? legacy.physical / PAGE_SIZE : 0;
        uint64_t next = level == 3 ? legacy.physical : root + (level + 1u) * PAGE_SIZE;
        for (unsigned i = 0; i < 512; ++i)
            if (transition[level].entries[i] != (i == index ? next | PAGE_PRESENT : 0))
                return false;
    }
    return true;
}

void power_legacy_reset_init(const BootInfo *boot)
{
    const physical_contract_t *c = &g_physical_contract;
    const unsigned deny = ATTR_RP | ATTR_RO | ATTR_WP;
    void *data;
    if (!boot || !hobbyos_boot_header_valid(&boot->header) ||
        !(boot->header.required_flags & BOOT_INFO_LEGACY_BIOS_PRESENT) ||
        legacy.ready || irq_is_enabled() || !c->ready || !c->identity_retired ||
        !c->direct_map || !c->direct_map->ready || !c->direct_map->features.nx ||
        !board_valid(false) ||
        (!low_pages(0, PAGE_SIZE, EFI_CONVENTIONAL_MEMORY, deny) &&
         !low_pages(0, PAGE_SIZE, EFI_BOOT_SERVICES_DATA, deny)) ||
        !ram_map_contains(c->direct_map, 0, PAGE_SIZE) ||
        !physical_pointer_range(0x400, 0x100, PHYSICAL_RAM, &data)) return;
    legacy.bda = data;
    legacy.conventional_end = bda_end(data);
    if (!legacy.conventional_end ||
        !low_pages(0xf0000, ROM_LAST, EFI_RESERVED_MEMORY_TYPE, ATTR_RP | ATTR_XP)) return;
    uint32_t first = low_pages(ROM_FIRST, 0xf0000, EFI_RESERVED_MEMORY_TYPE, ATTR_RP | ATTR_XP)
                   ? ROM_FIRST : 0xf0000;
    size_t bytes = ROM_LAST - first;
    if (firmware_mapping_acquire(first, bytes, &legacy.rom) != MAPPING_OK) return;
    if (!rom_valid(legacy.rom.cpu, first) || !claim_page() || !prepare_root()) goto reject;
    legacy.length = legacy_reset_stage(legacy.image, sizeof(legacy.image), legacy.physical);
    if (!legacy.length || legacy.length > sizeof(legacy.image)) goto reject;
    legacy.snapshot = kmalloc(bytes);
    if (!legacy.snapshot) goto reject;
    memcpy(legacy.snapshot, legacy.rom.cpu, bytes);
    if (!rom_valid(legacy.snapshot, first)) {
        kfree(legacy.snapshot);
        goto reject;
    }
    memcpy(legacy.page, legacy.image, legacy.length);
    __atomic_store_n(&legacy.ready, true, __ATOMIC_RELEASE);
    return;
reject:
    (void)owned_mapping_release(legacy.rom.handle);
}

bool power_legacy_reset_ready(void)
{
    cpu_slot_t slot;
    return __atomic_load_n(&legacy.ready, __ATOMIC_ACQUIRE) &&
           cpu_local_runtime_ready() && cpu_local_validate_current(&slot, NULL) &&
           slot == smp_bsp_cpu_slot() && slot < g_cpu_count && g_cpus[slot].is_bsp &&
           board_valid(true) && ports_free() && bda_end(legacy.bda) == legacy.conventional_end &&
           !memcmp(legacy.rom.cpu, legacy.snapshot, legacy.rom.bytes) &&
           !memcmp(legacy.page, legacy.image, legacy.length) && private_root_intact() &&
           legacy_reset_controls(paging_kernel_root_physical());
}

void power_legacy_reset(void)
{
    if (!power_smp_committed_on_bsp() || !power_legacy_reset_ready()) return;
    /* No allocation, lock or low alias in the running kernel's own root. */
    for (unsigned i = 256; i < 512; ++i)
        transition[0].entries[i] = legacy.kernel->entries[i];
    legacy_reset_enter(legacy.root, legacy.physical);
}
