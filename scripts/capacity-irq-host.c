/* Exercise the freestanding storage path before any real IRQ recording. */
#include "../kernel/src/core/irq_latency_boundary.c"
#include "../kernel/src/memory/irq_latency_test.c"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if __STDC_HOSTED__
#error This test must use the same allocation path as the kernel
#endif

SmpCpuInfo g_cpus[HOBBYOS_MAX_CPUS];
uint32_t g_cpu_count;
static size_t ordinal, refused, outstanding, last_bytes;
static bool enabled;
bool irq_is_enabled(void) { return enabled; }
bool cpu_get_cpuid_count(uint32_t leaf,uint32_t subleaf,uint32_t *a,uint32_t *b,uint32_t *c,uint32_t *d)
{
    (void)subleaf;
    *a=*c=0; *b=1; *d=leaf==1 ? 1u<<4 : 0;
    return true;
}
void *kmalloc(size_t bytes)
{
    assert(enabled && bytes && !g_irq_ready);
    if (++ordinal==refused) return NULL;
    void *p=malloc(bytes);
    assert(p);
    last_bytes=bytes;
    ++outstanding;
    return memset(p,0xa5,bytes);
}
void kfree(void *ptr)
{
    assert(enabled && ptr && outstanding);
    --outstanding;
    free(ptr);
}
int main(void)
{
    enabled=true;
    assert(!calibration_storage() && !irq_latency_identity_prepare() && !ordinal);
    g_cpu_count=2;
    for (refused=1;refused<=10;++refused) {
        ordinal=0;
        assert(!calibration_storage() && !outstanding);
        for (unsigned i=0;i<2;++i) {
            calibration_series_t *s=&g_calibration[i];
            assert(!s->points && !s->attempt && !s->order && !s->disposition && !s->pairs);
        }
    }
    ordinal=0;
    refused=1;
    enabled=false;
    assert(!irq_latency_identity_prepare() && !ordinal);
    enabled=true;
    assert(!irq_latency_identity_prepare() && !g_irq_latency_identity_ready && !outstanding);
    g_cpu_count=65;
    refused=0;
    assert(calibration_storage() && outstanding==10);
    unsigned count=CAL_WINDOWS_PER_CPU*g_cpu_count;
    for (unsigned i=0;i<2;++i) {
        calibration_series_t *s=&g_calibration[i];
        assert(!s->attempt[count-1].complete && !s->order[2*count-1] &&
               !s->pairs[count-1].valid && !s->disposition[2*count-1].kind);
    }
    assert(irq_latency_identity_prepare() && g_irq_latency_identity_ready && outstanding==11);
    assert(last_bytes==2*g_cpu_count*sizeof(irq_latency_recorder_t));
    assert(g_irq_calibration_records==g_irq_latency+g_cpu_count);
    for (unsigned i=0;i<g_cpu_count;++i) {
        assert(g_irq_calibration_records[i].cpu==i && g_irq_calibration_records[i].epoch==1);
        assert(!g_irq_latency[i].epoch && !g_irq_latency[i].pending_count);
    }
    assert(irq_latency_identity_prepare() && outstanding==11);
    assert(!irq_latency_request_epoch(g_cpu_count));
    /* Teardown belongs only to this fixture. No IRQ entry is executing. */
    for (unsigned i=0;i<2;++i) {
        calibration_series_t *s=&g_calibration[i];
        kfree(s->points); kfree(s->attempt); kfree(s->order); kfree(s->disposition); kfree(s->pairs);
    }
    kfree(g_irq_latency);
    assert(!outstanding);
    puts("IRQ storage 65 CPUs, 11 allocation failures and publication status=PASS");
    return 0;
}
