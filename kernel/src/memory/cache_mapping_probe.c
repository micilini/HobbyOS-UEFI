#include "../smp/cpu_local.h"
/* Layered guest proof: actual instructions on owned WB RAM. No MMIO cache-type
 * conversion is claimed; that decision/owner transition is tested in hosted C. */
#include "mapping_probe.h"
#include "cache_alias_history.h"
#include "cache_observation.h"
#include "kernel_tlb.h"
#include "paging_private.h"
#include "../core/clock.h"
#include "../core/idt.h"
#include "../core/scheduler.h"
#include "../drivers/serial.h"
#include "../libc/string.h"
#include "../libc/memory.h"
#include <stdarg.h>

static cache_alias_history_t g_cache_probe_history;
static uint32_t g_cache_probe_owner;
static dma_buffer_t g_cache_probe_backing;
static mapping_view_t g_cache_probe_view;
static bool emit(const char *format,...) __attribute__((format(printf,1,2)));
static bool emit(const char *format,...)
{
    char text[768];va_list args;va_start(args,format);
    int n=kvsnprintf(text,sizeof(text),format,args);va_end(args);
    if(n<1 || (size_t)n>=sizeof(text))return false;
    serial_write_all(text);return true;
}
#define U(v) ((unsigned long long)(v))
int cache_mapping_probe_report(void)
{
    uint32_t count;
    if (!owned_cache_observation_count(&count)) return 1;
    cpu_cache_capability_t common=cpu_cache_common();
    for (unsigned cpu=0;cpu<g_cpu_count;++cpu) {
        cpu_cache_snapshot_t c;
        if (!cpu_cache_snapshot(cpu,&c) || !emit("[DEVICE_CACHE][CAPABILITY] cpu=%u apic=%u leaf1=%u ebx1=0x%x edx1=0x%x leaf7=%u ebx7=0x%x line=%u method=%u common_line=%u common_method=%u limit=%u\n",
            cpu,c.apic,c.leaf1,c.ebx1,c.edx1,c.leaf7,c.ebx7,c.capability.line_bytes,
            c.capability.method,common.line_bytes,common.method,CPU_CACHE_RANGE_LINES)) return 1;
    }
    for (uint32_t index=0;index<count;++index) {
        cache_observation_t c;
        if (!owned_cache_observation_copy(index,&c) || !emit("[DEVICE_CACHE][DECISION] index=%u slot=%u generation=%llu physical=0x%llx requested=%llu first=0x%llx va=0x%llx pages=%llu origin=%u selection=%u sealed=%u revision=%llu method=%u dirty_bytes=%llu lines=%llu line=%u instruction=%u retired=%llu installed=%llu cache_first=%llu cache_last=%llu requests=%u status=%u\n",
            index,c.view.handle.slot,U(c.view.handle.generation),U(c.view.physical),U(c.view.bytes),
            U(c.physical_first),U(c.virtual_first),U(c.pages),c.origin,c.selection,c.sealed,
            U(c.plan.history_revision),c.plan.method,U(c.plan.bytes),U(c.plan.lines),
            c.plan.capability.line_bytes,c.plan.capability.method,U(c.retired_generation),
            U(c.installed_generation),U(c.cache_first),U(c.cache_last),c.cache_requests,c.status)) return 1;
    }
    return 0;
}
static bool request_record(const cpu_request_result_t *r)
{
    if (!r->generation) return true;
    cpu_request_audit_t audit;
    if (!cpu_request_audit_copy(r->generation,&audit)) return false;
    if (!emit("[DEVICE_CACHE][REQUEST] generation=%llu operation=%u root=0x%llx first=0x%llx pages=%llu targets=0x%x ack=0x%x missing=0x%x failed=0x%x send_failed=0x%x status=%u elapsed_ns=%llu\n",
        U(r->generation),audit.spec.operation,U(audit.spec.root),U(audit.spec.interval.first),
        U(audit.spec.interval.pages),r->requested,r->acknowledged,r->missing,r->failed,r->send_failed,
        r->status,U(r->elapsed_ns))) return false;
    for (unsigned cpu=0;cpu<g_cpu_count;++cpu) {
        cpu_request_timing_t timing;char text[640];
        if (!cpu_request_timing_copy(r->generation,cpu,&timing) ||
            !cpu_request_timing_format(text,sizeof(text),r->generation,audit.spec.root,cpu,&timing) ||
            !emit("[DEVICE_CACHE][CYCLES] values=%s\n",text)) return false;
    }
    return true;
}

static int late_handler(void)
{
    cpu_cache_capability_t c=cpu_cache_common();
    if (!cpu_cache_capability_valid(&c) || g_cpu_count<2 ||
        dma_buffer_allocate(4096,4096,UINT32_MAX,&g_cache_probe_backing)!=MAPPING_OK ||
        owned_mapping_test_buffer(&g_cache_probe_backing,&g_cache_probe_view)!=MAPPING_OK ||
        !dma_buffer_state(g_cache_probe_backing.handle,DMA_PERSISTENT)) return 1;
    cpu_slot_t caller;
    if (!cpu_local_current_slot(&caller) || !cpu_request_test_claim_delay((caller+1)%g_cpu_count)) return 1;
    cpu_request_result_t result=kernel_cache_range((uintptr_t)g_cache_probe_view.cpu,4096,
                                                  g_cache_probe_view.physical);
    /* Retain both resources before allowing the claimed handler to proceed. */
    bool held=owned_mapping_probe_cache_quarantine(g_cache_probe_view.handle) &&
        dma_buffer_state(g_cache_probe_backing.handle,DMA_UNCERTAIN);
    uint64_t physical=0;
    bool before=held && paging_query_range((uintptr_t)g_cache_probe_view.cpu,4096,&physical) &&
        physical==g_cache_probe_view.physical;
    cpu_request_result_t late={0};uint32_t entered=0;bool quarantined=false;
    bool captured=cpu_request_test_claim_snapshot(&late,&entered,&quarantined);
    cpu_request_test_claim_release();
    bool ok=result.status==CPU_REQUEST_TIMEOUT && captured && entered==1 && quarantined &&
        before && late.missing && !(late.acknowledged & late.missing);
    uint64_t start=0,now=0;
    if (!clock_monotonic_read_ns(&start)) return 1;
    do {
        if (!cpu_request_test_claim_snapshot(&late,&entered,&quarantined) ||
            !clock_monotonic_read_ns(&now) || now<start) return 1;
        if (!late.missing) break;
        schedule();
    } while (now-start<CPU_REQUEST_DEADLINE_NS);
    mapping_view_sample_t owner;
    bool present=paging_query_range((uintptr_t)g_cache_probe_view.cpu,4096,&physical) &&
        physical==g_cache_probe_view.physical;
    bool retained=owned_mapping_sample(g_cache_probe_view.handle.slot,&owner) && owner.state==4 &&
        owned_mapping_release(g_cache_probe_view.handle)==MAPPING_QUARANTINED &&
        dma_buffer_release(g_cache_probe_backing.handle)==MAPPING_QUARANTINED;
    cpu_request_result_t retry=kernel_cache_range((uintptr_t)g_cache_probe_view.cpu,4096,
                                                 g_cache_probe_view.physical);
    ok=ok && !late.missing && !late.failed && late.acknowledged==late.requested &&
        quarantined && present && retained && retry.status==CPU_REQUEST_QUARANTINED;
    ok=emit("[DEVICE_CACHE][LATE] generation=%llu status=%u elapsed_ns=%llu entered=%u targets=0x%x initial_ack=0x%x initial_missing=0x%x late_ack=0x%x late_missing=0x%x late_failed=0x%x va=0x%llx physical=0x%llx present_before=%u present_after=%u retained=%u quarantined=%u retry=%u result=%s\n",
        U(result.generation),result.status,U(result.elapsed_ns),entered,result.requested,result.acknowledged,
        result.missing,late.acknowledged,late.missing,late.failed,U((uintptr_t)g_cache_probe_view.cpu),
        U(g_cache_probe_view.physical),before,present,retained,quarantined,retry.status,ok?"PASS":"FAIL") && ok;
    return ok?0:1;
}

int cache_mapping_probe_run(bool timeout)
{
    uint32_t free=0;
    if (!irq_is_enabled() || !cpu_request_context_allowed() ||
        !__atomic_compare_exchange_n(&g_cache_probe_owner,&free,1,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) return 1;
    if (timeout) return late_handler(); /* This destructive role never recycles. */
    cpu_cache_capability_t cap=cpu_cache_common();
    uint32_t line=cpu_cache_capability_valid(&cap)?cap.line_bytes:64;
    uint64_t boundary=(uint64_t)CPU_CACHE_RANGE_LINES*line;
    if (boundary<4096) boundary=4096;
    if (dma_buffer_allocate(boundary+4096,4096,UINT32_MAX,&g_cache_probe_backing)!=MAPPING_OK) return 1;
    bool ok=emit("[DEVICE_CACHE][BEGIN] version=1 fixture=layered-owned-wb transition=HOSTED primitive=GUEST cpus=%u line=%u instruction=%u limit=%u repetitions=3\n",
                 g_cpu_count,cap.line_bytes,cap.method,CPU_CACHE_RANGE_LINES);
    const uint64_t sizes[]={4096,boundary>4096?boundary-4096:4096,boundary,boundary+4096};
    for (unsigned kind=0;ok && kind<4;++kind) for (unsigned repetition=0;ok && repetition<3;++repetition) {
        memset(&g_cache_probe_history,0,sizeof(g_cache_probe_history));
        ok=cache_alias_seal(&g_cache_probe_history,true,true,true,true);
        uint64_t bytes=sizes[kind];
        if(kind) ok=ok && cache_alias_mark(&g_cache_probe_history,g_cache_probe_backing.device_address,bytes);
        volatile uint64_t *data=g_cache_probe_backing.cpu;
        uint64_t marker=UINT64_C(0x915e733b00000000)|((uint64_t)kind<<16)|repetition;
        for(uint64_t i=0;i<g_cache_probe_backing.backing_bytes/8;++i)data[i]=marker^i;
        cache_alias_plan_t plan;
        ok=ok && cache_alias_plan(&g_cache_probe_history,g_cache_probe_backing.device_address,bytes,&cap,&plan);
        uint64_t admitted,completed,after,done;
        ok=ok && cpu_request_audit_snapshot(&admitted,&completed) && admitted==completed;
        uint64_t begin=0,end=0;
        ok=ok && clock_monotonic_read_ns(&begin);
        cpu_request_result_t result={.status=CPU_REQUEST_OK};
        if(ok && plan.method==CACHE_PLAN_RANGE)
            result=kernel_cache_range((uintptr_t)data,bytes,g_cache_probe_backing.device_address);
        else if(ok && plan.method!=CACHE_PLAN_NONE)result=kernel_cache_writeback();
        ok=ok && clock_monotonic_read_ns(&end) && end>begin && result.status==CPU_REQUEST_OK;
        if(!ok) {
            /* A failed request may still own this backing on another CPU. */
            (void)dma_buffer_state(g_cache_probe_backing.handle,DMA_PERSISTENT);
            (void)dma_buffer_state(g_cache_probe_backing.handle,DMA_UNCERTAIN);
            return 1;
        }
        bool conservative=false;
        if(kind) ok=cache_alias_clean(&g_cache_probe_history,g_cache_probe_backing.device_address,
                                     bytes,result.generation,&conservative) && !conservative;
        for(uint64_t i=0;ok && i<g_cache_probe_backing.backing_bytes/8;++i)ok=data[i]==(marker^i);
        ok=ok && cpu_request_audit_snapshot(&after,&done) && after==done &&
            after-admitted==(kind?1u:0u);
        ok=ok && emit("[DEVICE_CACHE][SAMPLE] kind=%u repetition=%u physical=0x%llx va=0x%llx bytes=%llu dirty_bytes=%llu lines=%llu method=%u instruction=%u line=%u generation=%llu admitted=%llu completed=%llu operation_ns=%llu history_remaining=%u integrity=%u\n",
            kind,repetition,U(g_cache_probe_backing.device_address),U((uintptr_t)data),U(bytes),U(plan.bytes),
            U(plan.lines),plan.method,cap.method,cap.line_bytes,U(result.generation),U(admitted),U(after),
            U(end-begin),g_cache_probe_history.count,ok) && request_record(&result);
    }
    if(ok)ok=dma_buffer_release(g_cache_probe_backing.handle)==MAPPING_OK;
    ok=emit("[DEVICE_CACHE][END] result=%s backing_released=%u transition=HOSTED\n",ok?"PASS":"FAIL",ok) && ok;
    if(ok)__atomic_store_n(&g_cache_probe_owner,0,__ATOMIC_RELEASE);
    return ok?0:1;
}
