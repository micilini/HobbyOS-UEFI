/* Included by the hosted actual-C controller fixture, guarded profile only. */
#include <sched.h>
static unsigned guard_tail_fault;

static void guarded_tail(void)
{
    if (guard_tail_fault==1) ++g_irq_entry_sequence[host_cpu];
    if (guard_tail_fault==2) g_slots[23].tag+=4;
}

static bool sibling_guard_enabled(void)
{
    return writer_depth ? true : irq_is_enabled();
}

static void sibling_guard_wait(unsigned kind)
{
    assert(sibling_guard_enabled());
    if (guard_schedule && kind == SIBLING_RESERVED && !guard_released) {
        guard_released = true;
        sibling_handshake();
    } else if (!guard_schedule) {
        __atomic_store_n(&guard_waiting,1,__ATOMIC_RELEASE);
        sched_yield();
    }
}

static void *guarded_writer(void *argument)
{
    (void)argument;
    irq_sibling_ticket_t t = irq_sibling_open(IRQ_SIBLING_POLL);
    assert(t.cpu == 23 && (t.tag & 3) == IRQ_SIBLING_POLL);
    __atomic_store_n(&guard_entered,1,__ATOMIC_RELEASE);
    irq_sibling_close(t);
    return NULL;
}

static void guarded_probes(void)
{
    assert(irq_latency_record_init(&g_irq_calibration_records[0],0,1,UINT64_MAX));
    assert(!pthread_barrier_init(&rendezvous,NULL,2));
    pthread_t worker;
    guard_schedule = true;
    assert(!pthread_create(&worker,NULL,sibling_writer,NULL));
    for (unsigned i=0;i<6;++i) {
        guard_released = false;
        sibling_handshake();
        irq_latency_irq_probe_t p;
        assert(irq_latency_irq_probe(&p) && p.valid);
        assert(guard_released && p.sibling_before == 8*i+7 && p.sibling_after == p.sibling_before);
        assert(g_slots[23].reservations == i+1 && irq_is_enabled() && !pin_depth && !g_invalid);
        sibling_handshake();
    }
    assert(!pthread_join(worker,NULL));
    assert(!pthread_barrier_destroy(&rendezvous));
    guard_schedule = false;
    assert(g_slots[23].tag == 48 && irq_sibling_report(0) && emitted == 48);

    /* Reverse the ordering: a real writer cannot enter an HPET publication
     * while the remote probe owns the same atomic word. */
    irq_sibling_prepare();
    preempt_disable();
    irq_sibling_reservation_t t;
    assert(irq_sibling_reserve(&t) && t.peer == 23 && t.tag == 3);
    guard_waiting = guard_entered = 0;
    assert(!pthread_create(&worker,NULL,guarded_writer,NULL));
    for (unsigned i=0;!__atomic_load_n(&guard_waiting,__ATOMIC_ACQUIRE);++i) {
        assert(i<1000000);sched_yield();
    }
    assert(!__atomic_load_n(&guard_entered,__ATOMIC_ACQUIRE) && g_slots[23].tag == 3);
    assert(irq_sibling_release(t));
    preempt_enable();
    assert(!pthread_join(worker,NULL));
    assert(guard_entered && g_slots[23].polls == 1 && g_slots[23].reservations == 1 &&
           g_slots[23].tag == 8 && !g_invalid);

    irq_sibling_prepare();
    host_cpu = 8;
    assert(irq_latency_record_init(&g_irq_calibration_records[8],8,1,UINT64_MAX));
    irq_latency_irq_probe_t p;
    assert(irq_latency_irq_probe(&p) && p.sibling_before == UINT64_MAX && p.sibling_after == UINT64_MAX);
    host_cpu = 0;
}

static void guarded_refusals(void)
{
    /* An ineligible interrupt and an early arm refusal still retire their
     * reservation. A damaged reservation invalidates even an otherwise valid
     * probe, instead of being hidden by its eligibility flag. */
    for (unsigned fault=1;fault<=3;++fault) {
        irq_sibling_prepare();
        host_cpu=0;
        guard_tail_fault=fault;
        if (fault==3) g_irq_probe_armed[0]=1;
        irq_latency_irq_probe_t p;
        assert(!irq_latency_irq_probe(&p) && !p.valid && !pin_depth && irq_is_enabled());
        if (fault==2) assert(g_invalid && g_slots[23].reservations==0);
        else assert(!g_invalid && g_slots[23].reservations==1 && g_slots[23].tag==4);
        g_irq_probe_armed[0]=0;
    }
    guard_tail_fault=0;
    for (unsigned i=0;i<10;++i) {
        irq_sibling_prepare();
        host_cpu=0;host_flags=IRQ_LATENCY_IF;
        irq_sibling_reservation_t t;
        preempt_disable();
        if (i==0) {
            host_flags=0;
            assert(!irq_sibling_reserve(&t));
        } else if (i==1) {
            g_slots[23].tag=IRQ_SIBLING_POLL;
            assert(!irq_sibling_reserve(&t));
        } else if (i==2) {
            g_slots[23].tag=UINT64_MAX-3;
            assert(!irq_sibling_reserve(&t) && g_slots[23].tag==UINT64_MAX-3);
        } else if (i==3) {
            g_slots[23].sibling=1;
            assert(!irq_sibling_reserve(&t));
        } else {
            assert(irq_sibling_reserve(&t));
            if (i==4) ++g_slots[23].tag;
            if (i==5) { irq_sibling_prepare(); irq_sibling_reservation_t newer;
                assert(irq_sibling_reserve(&newer) && newer.tag==t.tag); }
            if (i==6) ++g_irq_switch_sequence[0];
            if (i==7) host_cpu=1;
            if (i==8) host_flags=0;
            if (i==9) assert(irq_sibling_release(t));
            assert(!irq_sibling_release(t));
        }
        assert(g_invalid);
        host_flags=IRQ_LATENCY_IF;
        preempt_enable();
    }
    host_cpu=0;
    g_count=0;
    assert(!irq_sibling_report(0));
}
