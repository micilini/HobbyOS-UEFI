#include "numa_topology.h"
#include "acpi.h"
#include "../memory/pmem.h"
#include "../memory/heap.h"
#include "../memory/physical_internal.h"
#include "../smp/smp_topology.h"

/* At most one span per EFI descriptor plus cuts for the three reservations.
 * This optional representation never constrains the admitted RAM population. */
_Static_assert(PHYSICAL_DESCRIPTOR_CAPACITY + 3u < NUMA_MEMORY_EXTENTS,
               "NUMA fallback must cover the mandatory PMM extent bound");

static numa_plan_t g_numa;
static uint32_t g_numa_published;

static bool boot_apic(void *context, uint32_t slot, uint32_t *apic)
{
    (void)context;
    const SmpCpuInfo *cpu = smp_cpu_by_slot_const(slot);
    if (!cpu || cpu->slot != slot || !apic) return false;
    *apic = cpu->apic_id; return true;
}
static int boot_extent(void *context, uint64_t *cursor, numa_extent_t *extent)
{
    (void)context;
    uint64_t first, end;
    int result = pmm_topology_next(cursor, &first, &end);
    if (result != 1) return result;
    /* A span may merge adjacent conventional EFI descriptors, never a hole. */
    uint64_t at = first;
    for (uint32_t i = 0; i < g_physical_contract.count && at < end; ++i) {
        const physical_region_t *r = &g_physical_contract.regions[i];
        if (r->end <= at) continue;
        if (r->first > at || r->type != EFI_CONVENTIONAL_MEMORY) return -1;
        at = r->end < end ? r->end : end;
    }
    if (at != end) return -1;
    *extent = (numa_extent_t){first, end}; return 1;
}
static void *boot_allocate(void *context, size_t bytes) { (void)context; return kmalloc(bytes); }
static void boot_release(void *context, void *allocation) { (void)context; kfree(allocation); }

bool numa_topology_prepare_boot(void)
{
    if (g_numa.source || !g_cpu_count || !g_physical_contract.ready) return false;
    const void *srat, *slit;
    uint64_t physical, srat_bytes, slit_bytes;
    unsigned srat_count = acpi_retained_observe("SRAT", &srat, &physical, &srat_bytes);
    unsigned slit_count = acpi_retained_observe("SLIT", &slit, &physical, &slit_bytes);
    numa_inputs_t inputs = {.cpus = g_cpu_count, .ceiling = physical_allocation_ceiling(),
        .cpu_apic = boot_apic, .extent_next = boot_extent, .allocate = boot_allocate,
        .release = boot_release, .budget = NUMA_METADATA_BYTES};
    if (!numa_plan_build(&g_numa, &inputs, srat, srat_bytes, srat_count, slit, slit_bytes, slit_count)) return false;
    PmmReachability pool;
    if (!pmm_get_reachability(&pool) || pool.eligible_frames > UINT64_MAX / PAGE_SIZE ||
        pool.eligible_frames * PAGE_SIZE != g_numa.managed_bytes) {
        numa_plan_destroy(&g_numa); return false;
    }
    pmm_numa_prepare_boot(&g_numa);
    return true;
}
bool numa_topology_publish_boot(void)
{
    if (g_numa_published || !g_numa.source || g_numa.inputs.cpus != g_cpu_count ||
        smp_online_cpu_count() != g_cpu_count || smp_failed_cpu_count()) return false;
    for (uint32_t slot = 0; slot < g_cpu_count; ++slot) {
        uint32_t apic, node;
        if (!numa_plan_cpu(&g_numa, slot, &apic, &node) ||
            apic != g_cpus[slot].apic_id || node >= g_numa.node_count) return false;
    }
    __atomic_store_n(&g_numa_published, 1u, __ATOMIC_RELEASE);
    return true;
}
const numa_plan_t *numa_topology_view(void)
{
    return __atomic_load_n(&g_numa_published, __ATOMIC_ACQUIRE) ? &g_numa : NULL;
}
