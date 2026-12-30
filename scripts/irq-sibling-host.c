/* Use real CPUID decoding and the IRQ entry controller with synthetic devices. */
#include <stdarg.h>
#define main topology_checks
#include "cpu-topology-host.c"
#undef main
#if HOBBYOS_IRQ_SMT_GUARD
static void guarded_tail(void);
#define IRQ_LATENCY_HOST_PROBE_TAIL_HOOK guarded_tail
#endif
#define main controller_checks
#include "irq-latency-controller-host.c"
#undef main

static _Thread_local unsigned writer_depth;
static _Thread_local uint32_t writer_slot = 23;
static _Thread_local uint64_t writer_switch;
static pthread_barrier_t rendezvous;
#if HOBBYOS_IRQ_SMT_GUARD
static bool guard_schedule, guard_released;
static unsigned guard_waiting, guard_entered;
static bool sibling_guard_enabled(void);
static void sibling_guard_wait(unsigned kind);
#endif
extern void *sibling_writer(void *argument);
void sibling_handshake(void);
bool sibling_writer_pinned(void);

bool sibling_writer_pinned(void)
{
    return writer_depth == 1;
}

void sibling_handshake(void)
{
    int result = pthread_barrier_wait(&rendezvous);
    assert(!result || result == PTHREAD_BARRIER_SERIAL_THREAD);
}

static void writer_pin(void) { ++writer_depth; }
static void writer_unpin(void)
{
    assert(writer_depth); --writer_depth;
#if HOBBYOS_IRQ_SMT_GUARD
    if (guard_schedule) sibling_handshake();
#endif
}
static bool writer_identity(uint32_t *cpu, uint64_t *sw)
{
#if HOBBYOS_IRQ_SMT_GUARD
    if (!writer_depth) {
        assert(pin_depth);
        return irq_latency_identity_sample(cpu,sw);
    }
#endif
    assert(writer_depth);
    *cpu = writer_slot;
    *sw = writer_switch;
    return *sw != UINT64_MAX;
}

cpu_topology_result_t cpu_topology_summary(cpu_topology_summary_t *out)
{
    return cpu_topology_store_summary(&store, out);
}

cpu_topology_result_t cpu_topology_cpu(uint32_t slot, cpu_topology_cpu_t *out)
{
    return cpu_topology_store_cpu(&store, slot, out);
}

static unsigned emitted;
bool stack_test_emit_checked(const char *format, ...)
{
    char line[768];
    va_list args;
    va_start(args,format);
    int length = vsnprintf(line,sizeof(line),format,args);
    va_end(args);
    assert(length > 0 && length < 750);
    assert(strstr(line,"[IRQ_LATENCY][SIBLING"));
#if HOBBYOS_IRQ_SMT_GUARD
    if (strstr(line,"[SIBLING]")) assert(strstr(line," invalid=0\n"));
#else
    assert(strstr(line,"[IRQ_LATENCY][SIBLING] role=0 ") && strstr(line," invalid=0\n"));
    if (emitted == 23) assert(strstr(line,"peer=0 endpoints=2 polls=4 tag=24 "));
#endif
    ++emitted;
    return true;
}

/* Only this translation unit's writer uses these identity and pin adapters.
 * Each reader continues to run the original hosted boundary controller. */
#define irq_latency_identity_sample writer_identity
#define preempt_disable writer_pin
#define preempt_enable writer_unpin
#if HOBBYOS_IRQ_SMT_GUARD
#define IRQ_SIBLING_HOSTED_WAIT sibling_guard_wait
#define irq_is_enabled sibling_guard_enabled
#endif
#ifndef SIBLING_SOURCE
#define SIBLING_SOURCE "../kernel/src/core/irq_latency_sibling.c"
#endif
#include SIBLING_SOURCE
#undef irq_latency_identity_sample
#undef preempt_disable
#undef preempt_enable
#if HOBBYOS_IRQ_SMT_GUARD
#undef irq_is_enabled
#endif

static void prepare_machine(void)
{
    setup(24,1,7);
    g_cpu_count = 24;
    reset();
    g_irq_ready = 0;
    irq_sibling_prepare();
    assert(!g_count && g_invalid);
    for (unsigned i=0; i<24; ++i) {
        bool single = i >= 8 && i < 16;
        uint32_t id = single ? 64+2*(i-8) : i < 8 ? i*8 : (23-i)*8+1;
        apic(i,id);
        g_cpus[i].apic_id = id;
        fixture.hybrid[i] = 1;
        fixture.types[i] = single ? 0x20000022u : 0x40000011u;
        if (single) {
            fixture.levels[i][0].ebx = 1;
            fixture.caches[i][2] = cache_row(3,2,8,1024,4);
        }
    }
    collect();
    assert(cpu_topology_store_publish(&store) == CPU_TOPOLOGY_OK);
    assert(store.summary.cores == 16 && store.summary.packages == 1);
    irq_sibling_prepare();
    assert(g_count == 24 && !g_invalid);
    for (unsigned i=0; i<24; ++i) {
        bool single = i >= 8 && i < 16;
        assert(g_slots[i].sibling == (single ? UINT32_MAX : 23-i));
        assert(irq_sibling_read(i) == (single ? UINT64_MAX : 0));
    }
}

static void concurrent_probes(void)
{
    assert(irq_latency_record_init(&g_irq_calibration_records[0],0,1,UINT64_MAX));
    assert(!pthread_barrier_init(&rendezvous,NULL,2));
    pthread_t worker;
    assert(!pthread_create(&worker,NULL,sibling_writer,NULL));
    for (unsigned i=0; i<6; ++i) {
        sibling_handshake();
        irq_latency_irq_probe_t p;
        assert(irq_latency_irq_probe(&p) && p.valid);
        uint64_t kind = i==0 || i==5 ? IRQ_SIBLING_ENDPOINT : IRQ_SIBLING_POLL;
        assert(p.sibling_before == 4*i + kind && p.sibling_after == p.sibling_before);
        assert(p.sequence_after == i+1 && p.irq_after == p.irq_before+1);
        assert(irq_is_enabled() && !pin_depth && !g_irq_invalid_boundaries);
        sibling_handshake();
    }
    assert(!pthread_join(worker,NULL));
    assert(!pthread_barrier_destroy(&rendezvous));
    assert(irq_sibling_read(0) == 24 && !g_invalid);
    assert(irq_sibling_report(0) && emitted == 24);
    irq_sibling_prepare();
    assert(irq_sibling_read(0) == 0 && !g_slots[23].endpoints && !g_slots[23].polls);
    host_cpu = 8;
    assert(irq_latency_record_init(&g_irq_calibration_records[8],8,1,UINT64_MAX));
    irq_latency_irq_probe_t single;
    assert(irq_latency_irq_probe(&single) && single.valid);
    assert(single.sibling_before == UINT64_MAX && single.sibling_after == UINT64_MAX);
}

static void reject_bad_states(void)
{
    cpu_topology_cpu_t *a = &store.decoded[0].cpu;
    cpu_topology_cpu_t saved = *a;
    for (unsigned i=0; i<9; ++i) {
        switch (i) {
        case 0: ++a->generation; break;
        case 1: ++a->apic_id; break;
        case 2: a->source = CPU_TOPOLOGY_SOURCE_FALLBACK; break;
        case 3: ++a->core_key; break;
        case 4: ++a->package_key; break;
        case 5: a->thread_id = store.decoded[23].cpu.thread_id; break;
        case 6: smp_remove(&a->domains[CPU_TOPOLOGY_SMT],23); break;
        case 7: smp_add(&a->domains[CPU_TOPOLOGY_SMT],1); break;
        case 8: smp_remove(&a->domains[CPU_TOPOLOGY_SMT],0); break;
        }
        irq_sibling_prepare();
        assert(g_invalid && !g_count && irq_sibling_read(0) == UINT64_MAX);
        *a = saved;
    }
    for (unsigned i=0; i<8; ++i) {
        irq_sibling_prepare();
        assert(g_count == 24 && !g_invalid);
        writer_slot = 23;
        writer_switch = 0;
        if (i==0) g_slots[23].tag = UINT64_MAX-3;
        if (i==1) writer_slot = 24;
        if (i==2) writer_switch = UINT64_MAX;
        irq_sibling_ticket_t t = irq_sibling_open(i==3 ? 3 : IRQ_SIBLING_POLL);
        if (i==4) ++writer_switch;
        if (i==5) { --writer_slot; g_slots[writer_slot].tag = t.tag; }
        if (i==6) irq_sibling_close(irq_sibling_open(IRQ_SIBLING_ENDPOINT));
        if (i==7) g_slots[23].tag += 4;
        irq_sibling_close(t);
        assert(g_invalid && !writer_depth);
        if (i==0) assert(g_slots[23].tag == UINT64_MAX-3);
    }
}

#if HOBBYOS_IRQ_SMT_GUARD
#include "irq-sibling-guard-host.h"
#endif

int main(void)
{
    prepare_machine();
#if HOBBYOS_IRQ_SMT_GUARD
    (void)concurrent_probes;
    guarded_probes();
    guarded_refusals();
#else
    concurrent_probes();
#endif
    reject_bad_states();
    puts("PASS hosted sibling telemetry, 24 slots, 16 cores, 2 endpoints, 4 interior polls, 7 probes");
    return 0;
}
