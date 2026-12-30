/* Actual fixture operation plus request service; delivery is the
 * retained POSIX boundary. Allocation and the full guest workload are not run. */
#define IO_H
#include "cpu_request.h"
#define main retained_runtime_main
#include "tlb-runtime-host.c"
#undef main
static void outb(uint16_t port, uint8_t value) { (void)port; (void)value; CHECK(false); }
static uint8_t inb(uint16_t port) { (void)port; CHECK(false); return 0; }
#ifndef TLB_FIXTURE_IMPLEMENTATION
#define TLB_FIXTURE_IMPLEMENTATION "tlb_fixture.c"
#endif
#include TLB_FIXTURE_IMPLEMENTATION

static cpu_request_result_t first_results[2];
static void *fixture_caller(void *argument)
{
    unsigned window=(unsigned)(uintptr_t)argument;
    current_slot=window;flags=514;
    tlb_interval_t interval;CHECK(tlb_interval_normalize(0x1ff000,4096,&interval));
    CHECK(operation(window,0,&interval));
    first_results[window]=g_windows[window].operations[0].result;
    CHECK(!g_admission_pending[window]);
    for(unsigned phase=1;phase<4;++phase)CHECK(operation(window,phase,&interval));
    CHECK(operation(window,0,&interval));
    CHECK(irq_is_enabled());
    return NULL;
}

int main(void)
{
    initialize(4);g_invocation=1;
    CHECK(cpu_request_pair_prepare(&g_admission_pair,(uint32_t)g_invocation));
    tlb_interval_t interval;CHECK(tlb_interval_normalize(0x1ff000,4096,&interval));
    g_admission_pending[0]=true;
    fixture_operation_t before=g_windows[0].operations[1];
    CHECK(!operation(0,1,&interval));
    CHECK(!memcmp(&before,&g_windows[0].operations[1],sizeof(before)) && g_admission_pending[0]);
    g_admission_pending[1]=true;
    pthread_t workers[2];
    for(unsigned window=0;window<2;++window)
        CHECK(!pthread_create(&workers[window],NULL,fixture_caller,(void*)(uintptr_t)window));
    for(unsigned window=0;window<2;++window)CHECK(!pthread_join(workers[window],NULL));
    cpu_request_pair_snapshot_t snapshot;
    CHECK(cpu_request_pair_close(&g_admission_pair,1,&snapshot));
    CHECK(first_results[snapshot.contender].admission_spins>0);
    for(unsigned window=0;window<2;++window) {
        CHECK(snapshot.completed_generation[window]==first_results[window].generation);
        CHECK(g_windows[window].contentions>=first_results[window].admission_spins);
        CHECK(!g_admission_pending[window]);
    }
    uint64_t admitted,completed;CHECK(cpu_request_audit_snapshot(&admitted,&completed));
    CHECK(admitted==10 && completed==10);
    stop();
    puts("TLB_FIXTURE_PAIR_HOST status=PASS real_fixture_operation=1 requests=10 paired_requests=2 delivery=SUBSTITUTED");
    return 0;
}
