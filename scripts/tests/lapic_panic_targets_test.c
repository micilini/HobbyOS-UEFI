/* The real panic target-selection function is linked separately. Only the
 * architectural ID read and ICR delivery are substituted at this boundary. */
#include <assert.h>
#include <stdio.h>
#include "../../kernel/src/apic/lapic.h"
#include "../../kernel/src/smp/smp_topology.h"
#include "../../kernel/src/smp/smp_boot.h"

SmpCpuInfo g_cpus[HOBBYOS_MAX_CPUS];
uint32_t g_cpu_count;
static uint32_t self=17, sent[HOBBYOS_MAX_CPUS], sent_count;
static bool id_available=true;
bool cpu_local_arch_id(uint32_t *id) { *id=self;return id_available; }
void lapic_write_icr(uint32_t destination,uint32_t vector,uint32_t flags)
{
    assert(!vector && flags==(APIC_DM_NMI | APIC_LEVEL_ASSERT));
    assert(sent_count<HOBBYOS_MAX_CPUS);
    sent[sent_count++]=destination;
}
int main(void)
{
    g_cpu_count=4;
    const uint32_t ids[]={301,17,49,3};
    for (unsigned i=0;i<g_cpu_count;++i)
        g_cpus[i]=(SmpCpuInfo){.slot=i,.apic_id=ids[i],.state=CPU_STATE_PREPARE};
    lapic_send_broadcast_halt();assert(!sent_count); /* APs still in firmware. */
    g_cpus[0].state=CPU_STATE_STARTING;g_cpus[1].state=CPU_STATE_ONLINE;
    g_cpus[2].state=CPU_STATE_FAILED;
    lapic_send_broadcast_halt();assert(!sent_count);
    g_cpus[3].state=CPU_STATE_ONLINE;
    lapic_send_broadcast_halt();assert(sent_count==1 && sent[0]==3);
    sent_count=0;g_cpus[0].state=CPU_STATE_ONLINE;g_cpus[2].state=CPU_STATE_ONLINE;
    lapic_send_broadcast_halt();
    assert(sent_count==3 && sent[0]==301 && sent[1]==49 && sent[2]==3);
    sent_count=0;id_available=false;lapic_send_broadcast_halt();assert(!sent_count);
    id_available=true;g_cpus[3].slot=0;lapic_send_broadcast_halt();
    assert(sent_count==2 && sent[0]==301 && sent[1]==49);
    sent_count=0;g_cpu_count=0;lapic_send_broadcast_halt();assert(!sent_count);
    g_cpu_count=HOBBYOS_MAX_CPUS+1u;lapic_send_broadcast_halt();assert(!sent_count);
    puts("PASS actual panic target C: early boot, ONLINE publication, sparse APIC IDs, nonzero BSP slot, no self or firmware NMI, unknown identity and bounds");
    return 0;
}
