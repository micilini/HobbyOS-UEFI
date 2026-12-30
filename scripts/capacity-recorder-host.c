/* Exercise the freestanding recorder with substituted frame and clock APIs. */
#include "../kernel/src/core/concurrency_measurement.c"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if __STDC_HOSTED__
#error Test the PMM path
#endif

uint32_t g_cpu_count;
static uint32_t slot, calls, fail_alloc, fail_view, live;
static bool enabled=true;
static uint64_t now;
static void *views[HOBBYOS_MAX_CPUS];
static size_t freed[HOBBYOS_MAX_CPUS];
static const uintptr_t base=UINT64_C(0x10000000);

irq_flags_t irq_save(void) { irq_flags_t f=enabled ? 512u : 0; enabled=false; return f; }
void irq_restore(irq_flags_t f) { enabled=(f & 512u)!=0; }
bool irq_is_enabled(void) { return enabled; }
bool cpu_local_current_slot(cpu_slot_t *out) { *out=slot; return true; }
clocksource_id_t clocksource_current(void) { return CLOCKSOURCE_HPET; }
uint64_t clocksource_epoch(void) { return 1; }
uint64_t hpet_period_fs(void) { return 10000000; }
bool hpet_read_clock_sample(hpet_clock_sample_t *out)
{
    *out=(hpet_clock_sample_t){.ns=++now,.valid=true};
    return true;
}
bool clocksource_read_local(cpu_slot_t cpu,clocksource_sample_t *out)
{ (void)cpu; (void)out; abort(); }

void *pmm_alloc_contiguous_frames(size_t count)
{
    assert(enabled && count==ACCOUNT_PAGES && calls<g_cpu_count);
    uint32_t i=calls++;
    if (fail_alloc==calls) return NULL;
    assert(!views[i]);
    views[i]=malloc(ACCOUNT_BYTES);
    assert(views[i]);
    memset(views[i],0xa5,ACCOUNT_BYTES);
    freed[i]=0; ++live;
    return (void *)(base+i*ACCOUNT_PAGES*PAGE_SIZE);
}

bool physical_pointer_range(physical_address_t address,size_t bytes,
                            physical_kind_t kind,void **out)
{
    assert(enabled && calls && bytes==ACCOUNT_BYTES && kind==PHYSICAL_RAM);
    assert(address==base+(calls-1)*ACCOUNT_PAGES*PAGE_SIZE);
    if (fail_view==calls) return false;
    *out=views[calls-1];
    return true;
}

void pmm_free_frame(void *p)
{
    uintptr_t offset=(uintptr_t)p-base;
    unsigned i=offset/(PAGE_SIZE*ACCOUNT_PAGES);
    assert(enabled && i<g_cpu_count && views[i]);
    assert(offset%ACCOUNT_BYTES==freed[i]*PAGE_SIZE);
    if (++freed[i]==ACCOUNT_PAGES) {
        free(views[i]); views[i]=NULL; --live;
    }
}

int main(void)
{
    task_handle_t handle={.id=1,.lifecycle_generation=1};
    uint64_t wait=1;
    assert(sizeof(g_concurrency)<16u*1024u*1024u);
    assert(!concurrency_measurement_prepare(&handle,&wait,1) && !calls);
    g_cpu_count=4;
    for (unsigned mode=0;mode<2;++mode) {
        for (unsigned fail=1;fail<=g_cpu_count;++fail) {
            calls=0; fail_alloc=mode ? 0 : fail; fail_view=mode ? fail : 0;
            assert(!concurrency_measurement_prepare(&handle,&wait,1));
            assert(!live && calls==fail && !g_session_owned && !concurrency_measurement_snapshot());
            for (unsigned i=0;i<g_cpu_count;++i)
                assert(!g_concurrency.cpu[i].backing && !g_concurrency.cpu[i].account);
        }
    }
    calls=fail_alloc=fail_view=0;
    assert(concurrency_measurement_prepare(&handle,&wait,1) && live==4);
    assert(!concurrency_measurement_prepare(&handle,&wait,1) && calls==4);
    assert(concurrency_measurement_abort_prepared() && !live);
    const uint32_t populations[]={1,24,65};
    for (unsigned p=0;p<3;++p) {
        calls=0; g_cpu_count=populations[p]; slot=g_cpu_count-1;
        assert(concurrency_measurement_prepare(&handle,&wait,1) && live==g_cpu_count);
        assert(calls==g_cpu_count && !g_concurrency.cpu[g_cpu_count].backing);
        irq_flags_t flags=irq_save();
        assert(concurrency_measurement_activate(&handle));
        uint64_t token=concurrency_measurement_tick_begin(slot);
        assert(token);
        concurrency_measurement_account_end(concurrency_measurement_account_begin(token));
        concurrency_measurement_close();
        assert(!concurrency_measurement_release() && live==g_cpu_count);
        concurrency_measurement_tick_complete(token);
        irq_restore(flags);
        const concurrency_snapshot_t *s=concurrency_measurement_snapshot();
        assert(s && s->cpus==g_cpu_count && s->cpu[slot].intervals==1);
        assert(s->cpu[slot].account[0].valid && !s->cpu[slot].account[65535].valid);
        assert(concurrency_measurement_release() && !live && !concurrency_measurement_release());
    }
    puts("Recorder storage 1/24/65 CPUs and eight allocation/translation refusals PASS");
    return 0;
}
