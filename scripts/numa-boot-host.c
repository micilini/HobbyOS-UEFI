#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../kernel/src/acpi/numa_topology.c"

/* Actual boot integration and planner; immutable firmware/PMM/SMP providers
 * are substituted. No AP execution, heap implementation or hardware credit. */
physical_contract_t g_physical_contract;
SmpCpuInfo g_cpus[HOBBYOS_MAX_CPUS];
uint32_t g_cpu_count;
static unsigned online, failed;
static bool mismatch, invalid;
static unsigned allocation_preparations;
void pmm_numa_prepare_boot(const numa_plan_t *plan)
{ assert(plan == &g_numa && plan->source && !g_numa_published); ++allocation_preparations; }
uint32_t smp_online_cpu_count(void) { return online; }
uint32_t smp_failed_cpu_count(void) { return failed; }
const SmpCpuInfo *smp_cpu_by_slot_const(uint32_t slot)
{ return slot<g_cpu_count?&g_cpus[slot]:NULL; }
uint64_t physical_allocation_ceiling(void) { return 0x1000000; }
unsigned acpi_retained_observe(const char *signature,const void **out,uint64_t *physical,uint64_t *bytes)
{ assert(signature);*out=NULL;*physical=0;*bytes=0;return 0; }
void *kmalloc(size_t bytes) { return malloc(bytes); }
void kfree(void *p) { free(p); }
int pmm_topology_next(uint64_t *cursor,uint64_t *first,uint64_t *end)
{
    if(invalid)return -1;
    if(*cursor)return 0;
    *first=0x100000;*end=0x200000;*cursor=*end;return 1;
}
bool pmm_get_reachability(PmmReachability *out)
{ *out=(PmmReachability){.eligible_frames=mismatch?257:256};return true; }
static void reset(void)
{
    numa_plan_destroy(&g_numa);g_numa_published=0;g_cpu_count=online=2;failed=0;mismatch=invalid=false;
    g_cpus[0]=(SmpCpuInfo){.slot=0,.apic_id=17};g_cpus[1]=(SmpCpuInfo){.slot=1,.apic_id=4097};
    g_physical_contract=(physical_contract_t){.ready=true,.count=2};
    g_physical_contract.regions[0]=(physical_region_t){.first=0x100000,.end=0x180000,.type=7};
    g_physical_contract.regions[1]=(physical_region_t){.first=0x180000,.end=0x200000,.type=7};
}
int main(void)
{
    reset();assert(!numa_topology_view() && !numa_topology_publish_boot());
    assert(numa_topology_prepare_boot() && !numa_topology_view() && allocation_preparations == 1);
    assert(!numa_topology_prepare_boot());
    online=1;assert(!numa_topology_publish_boot());online=2;
    failed=1;assert(!numa_topology_publish_boot());failed=0;
    g_cpus[1].slot=7;assert(!numa_topology_publish_boot());g_cpus[1].slot=1;
    assert(numa_topology_publish_boot() && numa_topology_view()==&g_numa);
    assert(!numa_topology_publish_boot());
    reset();mismatch=true;assert(!numa_topology_prepare_boot() && !g_numa.source);
    reset();invalid=true;assert(!numa_topology_prepare_boot());
    reset();g_physical_contract.regions[1].type=11;assert(!numa_topology_prepare_boot());
    reset();g_physical_contract.regions[1].first+=4096;assert(!numa_topology_prepare_boot());
    reset();g_cpus[1].apic_id=17;assert(!numa_topology_prepare_boot());
    reset();g_physical_contract.ready=false;assert(!numa_topology_prepare_boot());
    numa_plan_destroy(&g_numa);
    puts("PASS actual_numa_boot checks=16 before_publication_hidden=1 mandatory_refusal_preserved=1");
    return 0;
}
