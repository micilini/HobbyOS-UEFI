/* Exercise the actual request service with directed IF-enabled migration.
 * IRQ delivery and privileged page operations are synchronous hosted seams;
 * this is not evidence of simultaneous vCPU execution or hardware latency. */
#include "../kernel/src/smp/cpu_request.h"
#include "../kernel/src/smp/smp_topology.h"
#include "../kernel/src/smp/smp_boot.h"
#include "../kernel/src/apic/lapic.h"
#include "../kernel/src/core/interrupt_context.h"
#include "../kernel/src/core/interrupt_vectors.h"
#include "../kernel/src/core/irq_bootstrap.h"
#include "../kernel/src/core/scheduler.h"
#include "../kernel/src/core/clock.h"
#include "../kernel/src/drivers/serial.h"
#include "../kernel/src/memory/kernel_tlb.h"
#include "../kernel/src/cpu/cpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"NOTIFY_HOST assertion=%s line=%d\n",#x,__LINE__); abort(); } } while (0)
SmpCpuInfo g_cpus[HOBBYOS_MAX_CPUS];
uint32_t g_cpu_count,g_bsp_apic_id;
volatile int g_panic_in_progress;
static unsigned actor,irq_depth,mode,next_slot,pending_migration;
static unsigned sent[HOBBYOS_MAX_CPUS],executed[HOBBYOS_MAX_CPUS],local[HOBBYOS_MAX_CPUS];
static cpu_request_sample_t samples[HOBBYOS_MAX_CPUS];
static uint64_t flags=2,now=1;

static unsigned selected_actor(unsigned slot)
{
    if (mode==0 || g_cpu_count==1) return 0;
    if (mode==1) return (slot+1)%g_cpu_count;
    if (mode==2) return slot;
    return slot%2 ? (slot+1)%g_cpu_count : slot;
}
irq_flags_t irq_save(void) { uint64_t prior=flags; flags&=~UINT64_C(512); return prior; }
void irq_restore(irq_flags_t saved)
{
    flags=saved;
    if (pending_migration && irq_is_enabled()) {
        CHECK(irq_depth==0 && next_slot<g_cpu_count);
        ++next_slot;
        if (next_slot<g_cpu_count) actor=selected_actor(next_slot);
        pending_migration=0;
    }
}
bool irq_is_enabled(void) { return (flags&512)!=0; }
bool smp_current_cpu_slot(cpu_slot_t *out) { *out=actor; return actor<g_cpu_count; }
bool cpu_local_current_slot(cpu_slot_t *out) { return smp_current_cpu_slot(out); }
bool smp_cpu_slot_from_apic_id(uint32_t apic,cpu_slot_t *out)
{ if (apic<7 || (apic-7)%3) return false; *out=(apic-7)/3; return *out<g_cpu_count; }
bool cpu_get_cpuid_count(uint32_t leaf,uint32_t subleaf,uint32_t *a,uint32_t *b,uint32_t *c,uint32_t *d)
{ (void)leaf;(void)subleaf;*a=*b=*c=*d=0;return false; }
uint32_t lapic_get_id(void) { CHECK(!irq_is_enabled());return g_cpus[actor].apic_id; }
uint32_t smp_online_cpu_count(void) { return g_cpu_count; }
uint32_t smp_failed_cpu_count(void) { return 0; }
irq_bootstrap_state_t irq_bootstrap_state(void) { return IRQ_BOOTSTRAP_CPUS_PREPARED; }
bool irq_bootstrap_services_are_ready(void) { return true; }
bool irq_bootstrap_cpu_irq_ready(uint32_t slot) { return slot<g_cpu_count; }
bool scheduler_current_context_can_block(void) { return true; }
bool clock_monotonic_is_ready(void) { return true; }
uint64_t clock_monotonic_ns(void) { CHECK(irq_is_enabled()); return ++now; }
bool clock_monotonic_read_ns(uint64_t *out) { *out=clock_monotonic_ns();return true; }
bool interrupt_context_snapshot(cpu_slot_t slot,interrupt_cpu_snapshot_t *out)
{
    CHECK(!irq_is_enabled() && slot==actor);
    *out=(interrupt_cpu_snapshot_t){.depth=irq_depth,.initialized=1};return true;
}
int ksnprintf(char *dst,size_t bytes,const char *fmt,...)
{ va_list ap;va_start(ap,fmt);int result=vsnprintf(dst,bytes,fmt,ap);va_end(ap);return result; }
void serial_write_all(const char *text) { fputs(text,stderr); }
bool kernel_tlb_execute_local(const cpu_request_spec_t *spec,cpu_request_sample_t *sample)
{
    CHECK(!irq_is_enabled() && actor<g_cpu_count && sample->slot==actor);
    CHECK(spec->operation==CPU_REQUEST_INVALIDATE && spec->root==0x1000);
    CHECK(++executed[actor]==1);
    sample->cr3=0x1000;
    if (!irq_depth) {
        CHECK(actor==next_slot && ++local[actor]==1);
        pending_migration=1;
    }
    return true;
}
lapic_delivery_result_t lapic_send_ipi(uint32_t apic,uint32_t vector)
{
    cpu_slot_t slot;
    CHECK(!irq_is_enabled() && !irq_depth && vector==INT_VECTOR_CPU_REQUEST);
    CHECK(smp_cpu_slot_from_apic_id(apic,&slot) && slot==next_slot && actor!=slot);
    CHECK(++sent[slot]==1);
    unsigned previous=actor;actor=slot;irq_depth=1;
    cpu_request_irq();cpu_request_irq(); /* A repeated interrupt must not execute twice. */
    irq_depth=0;actor=previous;pending_migration=1;
    return LAPIC_DELIVERY_SUBMITTED;
}
int main(int argc,char **argv)
{
    CHECK(argc==3);g_cpu_count=(unsigned)strtoul(argv[1],NULL,10);mode=(unsigned)strtoul(argv[2],NULL,10);
    CHECK(g_cpu_count && g_cpu_count<=HOBBYOS_MAX_CPUS && mode<=3);
    for (unsigned slot=0;slot<g_cpu_count;++slot)
        g_cpus[slot]=(SmpCpuInfo){.slot=slot,.apic_id=slot*3+7,.state=CPU_STATE_ONLINE,.is_bsp=slot==0};
    CHECK(cpu_request_runtime_init(0x1000));flags=514;
    unsigned last_notifications=0;
    for (unsigned round=0;round<2;++round) {
        memset(sent,0,sizeof(sent));memset(executed,0,sizeof(executed));memset(local,0,sizeof(local));
        next_slot=pending_migration=0;actor=selected_actor(0);
        tlb_interval_t interval;CHECK(tlb_interval_normalize(0x1ff000,(round?65:64)*4096u,&interval));
        cpu_request_result_t result=cpu_request_run_observed(CPU_REQUEST_INVALIDATE,&interval,samples,HOBBYOS_MAX_CPUS);
        CHECK(result.status==CPU_REQUEST_OK && cpu_request_complete(&result));
        CHECK(result.target_count==g_cpu_count && result.ack_count==g_cpu_count && next_slot==g_cpu_count);
        unsigned notifications=0;uint32_t low=0;
        for (unsigned slot=0;slot<g_cpu_count;++slot) {
            unsigned expect_remote=selected_actor(slot)!=slot;
            CHECK(sent[slot]==expect_remote && local[slot]==!expect_remote && executed[slot]==1);
            CHECK(samples[slot].slot==slot && samples[slot].apic==slot*3+7 && samples[slot].success);
            notifications+=sent[slot];if (sent[slot] && slot<32) low|=1u<<slot;
        }
        CHECK(result.notifications==notifications && result.sent==low);
        CHECK(notifications==(g_cpu_count==1?0:mode==0?g_cpu_count-1:mode==1?g_cpu_count:mode==2?0:g_cpu_count/2));
        CHECK(irq_is_enabled() && result.elapsed_ns<CPU_REQUEST_DEADLINE_NS);
        last_notifications=notifications;
    }
    printf("TLB_NOTIFICATION_HOST PASS cpus=%u mode=%u notifications=%u requests=2 privileged=SUBSTITUTED migration=IF_ENABLED\n",
           g_cpu_count,mode,last_notifications);
    return 0;
}
