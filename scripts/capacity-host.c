/* Firmware and instruction execution are simulated. Slot admission, affinity,
 * ordering, bootstrap lifetime and remote completion are the kernel C units. */
#include "../kernel/src/acpi/madt.h"
#include "../kernel/src/core/scheduler_placement.h"
#include "../kernel/src/memory/bootstrap_memory.h"
#include "../kernel/src/smp/cpu_request.h"
#include "../kernel/src/smp/smp_topology.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned count, bsp, calls;
static bool extended = true;
static madt_cpu_t table[HOBBYOS_MAX_CPUS+2];
static bootstrap_lifetime_t life;
static cpu_request_storage_t storage;
static cpu_request_spec_t spec;
static scheduler_placement_t maps[HOBBYOS_MAX_CPUS];

void serial_write_all(const char *line) { (void)line; }
uint32_t lapic_get_id(void) { return bsp; }
bool lapic_is_x2apic(void) { return extended; }
uint32_t madt_get_cpu_count(void) { return count; }
bool madt_cpu_at(uint32_t i, madt_cpu_t *out)
{
    if (i>=count) return false;
    *out=table[i];
    return true;
}
static void fill(unsigned n)
{
    count=n;
    for (unsigned i=0;i<n;++i)
        table[i]=(madt_cpu_t){.acpi_id=0x2000+i,.apic_id=0x10000+i*3,.flags=1};
    bsp=table[n-1].apic_id;
}
static void admission(void)
{
    assert(!smp_topology_init());
    fill(HOBBYOS_MAX_CPUS+2);
    assert(smp_topology_init() && g_cpu_count==HOBBYOS_MAX_CPUS);
    assert(smp_bsp_cpu_slot()==g_cpu_count-1 && g_cpus[g_cpu_count-1].apic_id==bsp);
    cpu_slot_t slot;
    assert(!smp_cpu_slot_from_apic_id(table[g_cpu_count-1].apic_id,&slot));
    fill(3);
    table[1].apic_id=table[0].apic_id;
    assert(!smp_topology_init());
    fill(3);
    bsp=1;
    assert(!smp_topology_init());
    table[1].apic_id=UINT32_MAX;
    assert(!smp_topology_init());
    extended=false;
    table[0].apic_id=255;
    table[1].apic_id=1;
    assert(smp_topology_init() && g_cpu_count==1 && g_cpus[0].acpi_id==0x2001);
    extended=true;
}
static bool execute(void *arg,const cpu_request_spec_t *published,cpu_request_sample_t *sample)
{
    assert(arg==&calls && published->apic[sample->slot]==sample->apic);
    ++calls;
    return true;
}
static void service(unsigned n)
{
    calls=0;
    storage=(cpu_request_storage_t){0};
    assert(cpu_request_admit(&storage) && !cpu_request_admit(&storage));
    assert(cpu_request_publish(&storage,&spec)==CPU_REQUEST_OK);
    cpu_request_result_t r={0};
    unsigned last=n-1;
    for (unsigned i=0;i<last;++i)
        assert(cpu_request_handle(&storage,i,spec.apic[i],execute,&calls));
    cpu_request_collect(&storage,&r);
    assert(r.target_count==n && r.missing_count==1 && r.ack_count==last && !cpu_request_complete(&r));
    assert(n<=32 || r.requested==r.acknowledged);
    assert(cpu_request_handle(&storage,last,spec.apic[last],execute,&calls));
    assert(!cpu_request_handle(&storage,last,spec.apic[last],execute,&calls));
    cpu_request_collect(&storage,&r);
    assert(calls==n && r.ack_count==n && cpu_request_complete(&r));
    assert(cpu_request_retire(&storage,true) && cpu_request_admit(&storage));
    assert(cpu_request_publish(&storage,&spec)==CPU_REQUEST_OK);
    for (unsigned i=0;i<n;++i)
        assert(cpu_request_handle(&storage,i,spec.apic[i]+(i==last),execute,&calls));
    cpu_request_collect(&storage,&r);
    assert(calls==2*n-1 && r.failed_count==1 && !r.missing_count && !cpu_request_complete(&r));
    assert(!cpu_request_retire(&storage,true) && storage.quarantined);
    assert(cpu_request_admit(&storage) && cpu_request_publish(&storage,&spec)==CPU_REQUEST_QUARANTINED);
}
/* Two different IDs with the same initial bucket, then only a high target. */
static void sparse(void)
{
    storage=(cpu_request_storage_t){0};
    spec=(cpu_request_spec_t){.root=0x1000,.operation=CPU_REQUEST_INVALIDATE};
    assert(tlb_interval_normalize(0x4000,4096,&spec.interval));
    const unsigned last=HOBBYOS_MAX_CPUS-1;
    assert(smp_add(&spec.target_set,0) && smp_add(&spec.target_set,last));
    assert(cpu_request_admit(&storage));
    assert(cpu_request_publish(&storage,&spec)==CPU_REQUEST_INVALID);
    spec.apic[last]=2*HOBBYOS_MAX_CPUS;
    assert(cpu_request_publish(&storage,&spec)==CPU_REQUEST_OK);
    assert(cpu_request_handle(&storage,0,0,execute,&calls));
    assert(cpu_request_handle(&storage,last,spec.apic[last],execute,&calls));
    assert(cpu_request_retire(&storage,true) && cpu_request_admit(&storage));
    smp_remove(&spec.target_set,0);
    assert(cpu_request_publish(&storage,&spec)==CPU_REQUEST_OK);
    assert(!cpu_request_handle(&storage,0,0,execute,&calls) && !storage.publication[0]);
    cpu_request_result_t r={0};
    cpu_request_collect(&storage,&r);
    assert(r.missing_count==1 && !cpu_request_complete(&r));
    assert(cpu_request_handle(&storage,last,spec.apic[last],execute,&calls));
    cpu_request_collect(&storage,&r);
    assert(r.target_count==1 && r.ack_count==1 && cpu_request_complete(&r));
    assert(cpu_request_retire(&storage,true));
}
static void bootstrap(unsigned n)
{
    life=(bootstrap_lifetime_t){0};
    if (n==1) {
        assert(bootstrap_lifetime_not_needed(&life,0x2000,n));
        return;
    }
    smp_mask_t aps=spec.target_set;
    smp_remove(&aps,smp_bsp_cpu_slot());
    assert(bootstrap_lifetime_begin(&life,1,0x1000,0x2000,&aps,spec.apic,n));
    const uint64_t addr=UINT64_C(0xffff800000010000);
    for (unsigned i=0;i<n;++i) {
        if (i==smp_bsp_cpu_slot()) continue;
        bootstrap_departure_t d={.slot=i,.apic_id=spec.apic[i],.generation=1,.cs=8,.tr=40,
            .stack_first=addr,.stack_bytes=16384,.rsp=addr+8192,.previous_root=0x1000,.root=0x2000,
            .gdtr=addr,.idtr=addr,.tss=addr,.ist1=addr,.ist2=addr,.ist3=addr};
        assert(bootstrap_lifetime_start(&life,i,d.apic_id,1));
        assert(!bootstrap_lifetime_seal(&life,0x2000));
        assert(bootstrap_lifetime_depart(&life,&d) && !bootstrap_lifetime_depart(&life,&d));
    }
    assert(bootstrap_lifetime_seal(&life,0x2000) && bootstrap_lifetime_finish(&life));
}
static void run(unsigned n)
{
    fill(n);
    bsp=table[0].apic_id;
    assert(smp_topology_init() && g_cpu_count==n && smp_bsp_cpu_slot()==0);
    spec=(cpu_request_spec_t){.root=0x1000,.operation=CPU_REQUEST_INVALIDATE};
    assert(tlb_interval_normalize(0x4000,4096,&spec.interval));
    smp_mask_t only={0};
    task_affinity_t policy;
    assert(task_mask_add(&only,n-1) && task_affinity_copy(&policy,&only,n));
    assert(!task_affinity_copy(&policy,&only,n-1));
    for (unsigned i=0;i<n;++i) {
        assert(task_affinity_allows(&policy,i)==(i==n-1));
        assert(g_cpus[i].slot==i && g_cpus[i].apic_id==table[i].apic_id);
        assert(smp_add(&spec.target_set,i));
        spec.apic[i]=g_cpus[i].apic_id;
        maps[i]=(scheduler_placement_t){0};
        for (unsigned level=0;level<CPU_TOPOLOGY_DOMAIN_COUNT;++level) {
            unsigned width=2u<<(level*2);
            for (unsigned j=i/width*width;j<n && j<(i/width+1)*width;++j)
                assert(smp_add(&maps[i].domains[level],j));
        }
    }
    assert(!smp_add(&only,HOBBYOS_MAX_CPUS) && smp_within(&spec.target_set,n));
    placement_order(maps,n-1,n);
    scheduler_placement_t *m=&maps[n-1];
    assert(m->count==n && m->order[0]==n-1);
    smp_mask_t seen={0};
    for (unsigned i=0;i<n;++i) {
        assert(m->order[i]<n && !smp_has(&seen,m->order[i]));
        smp_add(&seen,m->order[i]);
        unsigned l=m->level[i], first=i;
        if (l) for (unsigned j=0;j<i;++j)
            if (m->level[j]==l && task_mask_has(&maps[i].domains[l-1],j)) { first=j; break; }
        assert(m->group[i]==first);
    }
    assert(smp_equal(&seen,&spec.target_set));
    bootstrap(n);
    service(n);
    printf("slots=%u apic_last=%u status=PASS\n",n,spec.apic[n-1]);
}
int main(void)
{
    static const unsigned cases[]={1,31,32,33,63,64,65,255,256,257,1024,2048};
    admission();
    sparse();
    for (unsigned i=0;i<sizeof cases/sizeof cases[0];++i)
        if (cases[i]<=HOBBYOS_MAX_CPUS) run(cases[i]);
    return 0;
}
