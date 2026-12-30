/* Actual SELFTEST admission/retirement decisions; hardware and allocators are
 * explicitly substituted. Unreferenced guest-only entry points are discarded. */
#include "../kernel/src/memory/irq_latency_stress.c"
#include <assert.h>
#include <stdio.h>
#include <pthread.h>
#include <stdarg.h>
#include <string.h>

static uint64_t now;
static unsigned sleeps, acquisitions, releases, busy_acquire, busy_release, backing_releases;
static mapping_status_t acquire_result, release_result;
static uint8_t backing[STRESS_DMA_BYTES];
uint32_t g_cpu_count;
static pthread_barrier_t rendezvous;
static _Thread_local int peer;
static int contention, retry_permitted;

static void meet(void)
{
    int result=pthread_barrier_wait(&rendezvous);
    assert(!result || result==PTHREAD_BARRIER_SERIAL_THREAD);
}

bool stack_test_emit(const char *format,...)
{
    va_list ap;
    va_start(ap,format);
    assert(strstr(format,"[MAPPING]") && va_arg(ap,unsigned)==STRESS_MAP_CYCLES);
    va_end(ap);
    return true;
}

uint64_t clock_monotonic_ns(void) { return now; }
void timer_sleep(uint64_t milliseconds)
{
    if (peer) {
        assert(milliseconds==1);
        meet(); /* the coordinator still owns its first view */
        meet(); /* retry after it has released and yielded */
        return;
    }
    if (contention) {
        assert(milliseconds==1 && acquisitions==1 && releases==1 && !sleeps);
        retry_permitted=1;
        meet();
    }
    ++sleeps;
    if (!contention) now += milliseconds * UINT64_C(1000000);
}
uint64_t irq_save(void) { return IRQ_LATENCY_IF; }
void irq_restore(uint64_t flags) { assert(flags == IRQ_LATENCY_IF); }
bool irq_latency_identity_sample(uint32_t *cpu, uint64_t *sequence)
{ *cpu = 0; *sequence = 1; return true; }

mapping_status_t owned_mapping_stress_buffer(const dma_buffer_t *buffer, mapping_view_t *view)
{
    if (peer) {
        if (!retry_permitted) return MAPPING_BUSY;
        *view=(mapping_view_t){{2,0,1},buffer->cpu,buffer->device_address,buffer->requested_bytes};
        return MAPPING_OK;
    }
    ++acquisitions;
    if (contention && acquisitions==1) { meet(); meet(); }
    if (busy_acquire) { --busy_acquire; return MAPPING_BUSY; }
    if (acquire_result == MAPPING_OK) *view = (mapping_view_t){{1, 0, 1}, buffer->cpu, buffer->device_address, buffer->requested_bytes};
    return acquire_result;
}
mapping_status_t owned_mapping_release(mapping_handle_t handle)
{
    if (peer) { assert(handle.generation==2); return MAPPING_OK; }
    assert(handle.generation == 1); ++releases;
    if (busy_release) { --busy_release; return MAPPING_BUSY; }
    return release_result;
}
mapping_status_t dma_buffer_allocate(size_t bytes, size_t alignment, uint64_t maximum, dma_buffer_t *out)
{
    assert(bytes == sizeof(backing) && alignment == PAGE_SIZE && maximum == UINT32_MAX);
    memset(backing, 0, sizeof(backing));
    *out = (dma_buffer_t){{1, 0, 2}, backing, 0x200000, maximum, bytes, bytes, alignment};
    return MAPPING_OK;
}
mapping_status_t dma_buffer_release(mapping_handle_t handle)
{ assert(handle.generation == 1 && handle.domain == 2); ++backing_releases; return MAPPING_OK; }
bool dma_buffer_state(mapping_handle_t handle, dma_lifetime_t state)
{ assert(handle.generation == 1 && (state == DMA_IN_FLIGHT || state == DMA_COMPLETED)); return true; }
bool owned_mapping_subview(mapping_handle_t handle, size_t offset, size_t bytes, void **out)
{ assert(handle.generation == 1 && offset == 0 && bytes == 8); *out = backing; return true; }
bool owned_mapping_physical(const void *pointer, size_t bytes, uint64_t *out)
{ assert(pointer == backing && bytes == 8); *out = 0x200000; return true; }

static void reset(void)
{
    now = 0; sleeps = acquisitions = releases = busy_acquire = busy_release = backing_releases = 0;
    acquire_result = release_result = MAPPING_OK; g_stop = 0; g_cpu_count = 1;
    g_mapping_retries = 0;
}

static void *contender(void *unused)
{
    (void)unused;
    peer=1;
    uint32_t busy=0;
    dma_buffer_t buffer={0};
    mapping_view_t view;
    meet();
    assert(acquire_view(&buffer,&view,&busy)==MAPPING_OK && busy==1);
    assert(release_view(view.handle,&busy)==MAPPING_OK && busy==1);
    return NULL;
}

int main(void)
{
    unsigned scheduled[STRESS_OPERATIONS]={0}, dma[STRESS_OPERATIONS]={0};
    for (unsigned w=0;w<48;++w) {
        unsigned n=0, d=0;
        for (unsigned op=0;op<STRESS_OPERATIONS;++op) {
            if (dma_due(w,op)) {
                assert(op/64==d && op%64==16*(w%4) && !integrity_due(w,op));
                ++dma[op]; ++d;
            }
            if (!integrity_due(w,op)) continue;
            assert(op/128==n && op%64 && op%128==8+16*(w%8));
            ++scheduled[op]; ++n;
        }
        assert(n==8 && d==16);
    }
    for (unsigned op=0;op<STRESS_OPERATIONS;++op) {
        assert(dma[op]==(op%16==0 ? 12 : 0));
        assert(scheduled[op]==(op%16==8 ? 6 : 0));
    }
    dma_buffer_t buffer = {.cpu=backing}; mapping_view_t view;
    uint32_t busy = 0;
    reset(); busy_acquire = 3;
    assert(acquire_view(&buffer, &view, &busy) == MAPPING_OK && busy == 3 && acquisitions == 4 && sleeps == 3);
    assert(mapping_pause_ms()==2 && !mapping_pause_ms());
    reset(); busy = 0; busy_acquire = UINT32_MAX;
    assert(acquire_view(&buffer, &view, &busy) == MAPPING_BUSY && now == STRESS_MAPPING_DEADLINE_NS);
    assert(acquisitions <= STRESS_MAPPING_ATTEMPTS && busy == acquisitions);
    reset(); busy = 0; acquire_result = MAPPING_QUARANTINED;
    assert(acquire_view(&buffer, &view, &busy) == MAPPING_QUARANTINED && acquisitions == 1 && !sleeps);
    reset(); busy = 0; g_stop = 1; busy_acquire = 10;
    assert(acquire_view(&buffer, &view, &busy) == MAPPING_BUSY && acquisitions == 1 && !sleeps);
    reset(); busy = 0; g_stop = 1; busy_release = 3;
    assert(release_view((mapping_handle_t){1,0,1}, &busy) == MAPPING_OK && releases == 4 && sleeps == 3);
    g_cpu_count=24;
    assert(mapping_pause_ms()==3 && !mapping_pause_ms());
    g_mapping_retries=UINT32_MAX;
    assert(mapping_pause_ms()==48 && !mapping_pause_ms());
    reset(); stress_worker_t worker = {0}; busy_acquire=1;
    assert(dma_cycle(&worker, 0) && worker.views_acquired == 1 && worker.views_released == 1 &&
           worker.dma_allocated == sizeof(backing) && worker.dma_released == sizeof(backing) && backing_releases == 1);
    for (unsigned i=1;i<16;++i) assert(dma_cycle(&worker, i*64));
    assert(worker.dma_first_begin==0 && worker.dma_first_end==1000000 && worker.dma_count==16);
    for (unsigned i=0;i<16;++i) assert(worker.dma_at[i]==64*i);
    assert(!dma_cycle(&worker,1024) && worker.dma_count==16 && backing_releases==16);
    reset(); memset(&worker, 0, sizeof(worker)); acquire_result = MAPPING_QUARANTINED;
    assert(!dma_cycle(&worker, 0) && !backing_releases && worker.dma_allocated == sizeof(backing) && !worker.dma_released);
    reset(); memset(&worker, 0, sizeof(worker)); release_result = MAPPING_QUARANTINED;
    assert(!dma_cycle(&worker, 0) && !backing_releases && worker.views_acquired == 1 &&
           !worker.views_released && !worker.dma_count);
    reset(); memset(&worker, 0, sizeof(worker)); acquire_result = MAPPING_INVALID;
    assert(!dma_cycle(&worker, 0) && backing_releases == 1 && worker.dma_allocated == worker.dma_released);
    reset();
    assert(mapping_cycles() && !sleeps && acquisitions==192 && releases==192 && backing_releases==1);
    reset();
    pthread_t thread;
    contention=1;
    assert(!pthread_barrier_init(&rendezvous,NULL,2));
    assert(!pthread_create(&thread,NULL,contender,NULL));
    assert(mapping_cycles() && sleeps==1 && acquisitions==192 && releases==192 && backing_releases==1);
    assert(!pthread_join(thread,NULL) && !pthread_barrier_destroy(&rendezvous));
    puts("IRQ latency actual-C bounded stress admission and quarantine: PASS services=HOSTED");
    return 0;
}
