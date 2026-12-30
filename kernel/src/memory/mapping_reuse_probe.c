#include "mapping_probe.h"
#include "paging_private.h"
#include "../smp/cpu_request.h"
#include "../smp/smp_topology.h"
#include "../drivers/serial.h"
#include "../libc/string.h"
#include <stdarg.h>

/* Separate from timing: each CPU really loads A before retirement and B after
 * the same VA is reused. Sampling reads CR3 but never reloads it or uses INVLPG.
 * Static owners survive every failure, including a late sampling handler. */
static dma_buffer_t g_reuse_buffers[2];
static cpu_request_sample_t g_reuse_samples[HOBBYOS_MAX_CPUS];
static uint64_t g_reuse_va, g_reuse_pages;
static uint32_t g_reuse_once, g_reuse_active;

static bool reuse_record(const char *format, ...) __attribute__((format(printf,1,2)));
static bool reuse_record(const char *format, ...)
{
    char line[640];va_list args;va_start(args,format);
    int n=kvsnprintf(line,sizeof(line),format,args);va_end(args);
    if(n<=0 || (size_t)n>=sizeof(line))return false;
    serial_write_all(line);return true;
}

bool mapping_reuse_load(const tlb_interval_t *interval,cpu_request_sample_t *sample)
{
    if(!interval || !sample || !__atomic_load_n(&g_reuse_active,__ATOMIC_ACQUIRE) ||
       interval->first!=g_reuse_va || interval->pages!=g_reuse_pages)return false;
    bool equal=true;
    for(uint64_t page=0;page<interval->pages;++page) {
        uint64_t value=*(volatile uint64_t *)(uintptr_t)(interval->first+page*4096);
        if(!page)sample->value=value;
        else if(value!=sample->value)equal=false;
        ++sample->loads;
    }
    return equal;
}

static bool service_idle(uint64_t *generation)
{
    uint64_t completed;
    return cpu_request_audit_snapshot(generation,&completed) && *generation==completed;
}

int mapping_reuse_probe_run(void)
{
    uint32_t unused=0;
    if(!cpu_request_context_allowed() || !g_cpu_count || g_cpu_count>HOBBYOS_MAX_CPUS ||
       !__atomic_compare_exchange_n(&g_reuse_once,&unused,1,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED))return 1;
    for(unsigned i=0;i<2;++i)
        if(dma_buffer_allocate(65*4096,4096,UINT64_MAX,&g_reuse_buffers[i])!=MAPPING_OK)return 1;
    if(g_reuse_buffers[0].device_address==g_reuse_buffers[1].device_address)return 1;
    const unsigned sizes[]={1,2,63,64,65};
    uint64_t previous_va=0;mapping_handle_t previous={0};
    uint32_t mask=smp_low_mask(g_cpu_count);
    if(!reuse_record("[MAPPING_REUSE][BEGIN] rounds=32 phases=2 cpus=%u frame_a=0x%llx frame_b=0x%llx\n",
        g_cpu_count,(unsigned long long)g_reuse_buffers[0].device_address,
        (unsigned long long)g_reuse_buffers[1].device_address))return 1;
    for(unsigned round=0;round<32;++round)for(unsigned phase=0;phase<2;++phase) {
        unsigned pages=sizes[round%5];
        uint64_t value=UINT64_C(0xd18b000000000000)|((uint64_t)round<<16)|phase;
        dma_buffer_t buffer=g_reuse_buffers[phase];buffer.requested_bytes=pages*4096;
        for(unsigned page=0;page<pages;++page)
            *(volatile uint64_t *)((uint8_t *)buffer.cpu+page*4096)=value;
        mapping_view_t view;uint64_t before,acquired,sampled,released;
        if(!service_idle(&before) || owned_mapping_stress_buffer(&buffer,&view)!=MAPPING_OK ||
           !service_idle(&acquired) || acquired!=before ||
           (previous_va && (uintptr_t)view.cpu!=previous_va) ||
           (previous.generation && owned_mapping_release(previous)!=MAPPING_STALE))return 1;
        g_reuse_va=(uintptr_t)view.cpu;g_reuse_pages=pages;
        tlb_interval_t interval;
        if(!tlb_interval_normalize(g_reuse_va,pages*4096,&interval))return 1;
        __atomic_store_n(&g_reuse_active,1,__ATOMIC_RELEASE);
        cpu_request_result_t result=cpu_request_run_observed(CPU_REQUEST_SAMPLE,&interval,
            g_reuse_samples,HOBBYOS_MAX_CPUS);
        if(result.status!=CPU_REQUEST_OK || result.requested!=mask || result.acknowledged!=mask ||
           result.target_count!=g_cpu_count || !cpu_request_complete(&result) || !service_idle(&sampled) || sampled!=acquired+1 ||
           result.generation!=sampled)return 1;
        __atomic_store_n(&g_reuse_active,0,__ATOMIC_RELEASE);
        for(unsigned cpu=0;cpu<g_cpu_count;++cpu) {
            const cpu_request_sample_t *s=&g_reuse_samples[cpu];
            if(!s->success || s->slot!=cpu || s->apic!=g_cpus[cpu].apic_id ||
               s->loads!=pages || s->value!=value || s->cr3!=paging_kernel_root_physical() ||
               !reuse_record("[MAPPING_REUSE][CPU] round=%u phase=%u cpu=%u apic=%u generation=%llu va=0x%llx loads=%u value=0x%llx root=0x%llx\n",
                   round,phase,cpu,s->apic,(unsigned long long)sampled,(unsigned long long)g_reuse_va,
                   s->loads,(unsigned long long)s->value,(unsigned long long)s->cr3))return 1;
        }
        if(owned_mapping_release(view.handle)!=MAPPING_OK || !service_idle(&released) || released!=sampled+1)return 1;
        cpu_request_audit_t audit;
        if(!cpu_request_audit_copy(released,&audit) || audit.spec.operation!=CPU_REQUEST_INVALIDATE ||
           !audit.mapping || audit.spec.interval.first!=g_reuse_va || audit.spec.interval.pages!=pages ||
           audit.result.status!=CPU_REQUEST_OK || audit.result.requested!=mask ||
           audit.result.acknowledged!=mask || audit.result.target_count!=g_cpu_count ||
           !cpu_request_complete(&audit.result) ||
           !reuse_record("[MAPPING_REUSE][CYCLE] round=%u phase=%u va=0x%llx physical=0x%llx pages=%u handle=%llu before=%llu acquired=%llu sampled=%llu released=%llu targets=0x%x ack=0x%x\n",
               round,phase,(unsigned long long)g_reuse_va,(unsigned long long)buffer.device_address,pages,
               (unsigned long long)view.handle.generation,(unsigned long long)before,(unsigned long long)acquired,
               (unsigned long long)sampled,(unsigned long long)released,audit.result.requested,audit.result.acknowledged))return 1;
        previous_va=g_reuse_va;previous=view.handle;
    }
    for(unsigned i=0;i<2;++i)if(dma_buffer_release(g_reuse_buffers[i].handle)!=MAPPING_OK)return 1;
    return reuse_record("[MAPPING_REUSE][END] status=PASS cycles=64\n")?0:1;
}
