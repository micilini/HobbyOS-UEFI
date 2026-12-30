#include "../smp/cpu_local.h"
/* Observation-only workload also compiled unchanged with the retained old
 * runtime. Compatible UC aliases leave the live driver pointer and type intact. */
#include "mapping_probe.h"
#include "mmio_mapping.h"
#include "../cpu/mmio.h"
#include "../core/clock.h"
#include "../core/idt.h"
#include "../smp/cpu_request.h"
#include "../smp/smp_topology.h"
#include "../drivers/serial.h"
#include "../libc/string.h"

typedef struct {
    mapping_view_t view;
    uint64_t begin, end, released, service_before, acquired_service, service_after;
    uint32_t origin, repetition, value, first_cpu, last_cpu;
} mapping_benchmark_sample_t;
static mapping_benchmark_sample_t g_mapping_benchmark[64];
static uint32_t g_mapping_benchmark_used;

int device_mapping_benchmark(void)
{
    uint32_t expected=0;
    if (!irq_is_enabled() || !cpu_request_context_allowed() ||
        !__atomic_compare_exchange_n(&g_mapping_benchmark_used,&expected,1,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED))return 1;
    unsigned count=0;
    for(unsigned slot=0;slot<OWNED_MAPPING_CAPACITY;++slot) {
        mapping_view_sample_t original;
        if(!owned_mapping_sample(slot,&original) || (original.origin!=MMIO_PCI_ECAM && original.origin!=MMIO_PCI_BAR))continue;
        mmio_origin_t origin;
        if(original.state!=2 || !mmio_origin_resolve(original.origin,original.source,&origin) ||
            origin.physical!=original.view.physical || origin.bytes!=original.view.bytes)return 1;
        uint32_t value=mmio_read32(original.view.cpu);
        for(unsigned repetition=0;repetition<3;++repetition) {
            if(count==64)return 1;
            mapping_benchmark_sample_t *r=&g_mapping_benchmark[count++];
            uint64_t completed;
            r->origin=origin.kind;r->repetition=repetition;r->value=value;
            if(!cpu_request_audit_snapshot(&r->service_before,&completed) || completed!=r->service_before ||
                !cpu_local_current_slot(&r->first_cpu) || !clock_monotonic_read_ns(&r->begin))return 1;
            mapping_status_t status=mmio_mapping_acquire(&origin,
                origin.kind==MMIO_PCI_ECAM?CACHE_UNCACHED_MINUS:CACHE_UNCACHEABLE,&r->view);
            if(!clock_monotonic_read_ns(&r->end) || !cpu_local_current_slot(&r->last_cpu) ||
                status!=MAPPING_OK || r->end<=r->begin)return 1;
            if(!cpu_request_audit_snapshot(&r->acquired_service,&completed) || completed!=r->acquired_service ||
                mmio_read32(r->view.cpu)!=value || mmio_read32(original.view.cpu)!=value ||
                owned_mapping_release(r->view.handle)!=MAPPING_OK ||
                !clock_monotonic_read_ns(&r->released) || r->released<=r->end ||
                !cpu_request_audit_snapshot(&r->service_after,&completed) || completed!=r->service_after)return 1;
        }
    }
    if(!count)return 1;
    /* All printing follows the measured acquire/release endpoints. */
    serial_write_all("[DEVICE_MAPPING_TIME][BEGIN] version=1 clock=guest-monotonic operation=complete-acquire repetitions=3\n");
    for(unsigned i=0;i<count;++i) {
        const mapping_benchmark_sample_t *r=&g_mapping_benchmark[i];char line[640];
#define U(v) ((unsigned long long)(v))
        int n=ksnprintf(line,sizeof(line),"[DEVICE_MAPPING_TIME][SAMPLE] index=%u origin=%u repetition=%u generation=%llu slot=%u physical=0x%llx va=0x%llx bytes=%llu begin_ns=%llu end_ns=%llu released_ns=%llu first_cpu=%u last_cpu=%u before=%llu acquired=%llu after=%llu read32=0x%x\n",
            i,r->origin,r->repetition,U(r->view.handle.generation),r->view.handle.slot,U(r->view.physical),
            U((uintptr_t)r->view.cpu),U(r->view.bytes),U(r->begin),U(r->end),U(r->released),r->first_cpu,
            r->last_cpu,U(r->service_before),U(r->acquired_service),U(r->service_after),r->value);
#undef U
        if(n<=0 || (size_t)n>=sizeof(line))return 1;
        serial_write_all(line);
    }
    serial_write_all("[DEVICE_MAPPING_TIME][END] status=PASS\n");
    return 0;
}
