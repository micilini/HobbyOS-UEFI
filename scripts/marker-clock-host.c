/* Exercise the scheduler's actual common cut with the real monotonic reader,
 * HPET extension, spinlocks and graph. Supply counter values in host memory.
 * Extra queue slots model capacity only. They do not run additional CPUs. */
#define HOBBYOS_MARKER_CLOCK_HOST 1
#define main retained_queue_host_main
#include "per-cpu-runqueue-scheduler-host.c"
#undef main
#include "../kernel/src/timer/hpet.c"
#include "../kernel/src/core/clock.c"

static uint64_t counters[HOST_CPUS];
static unsigned hpet_width, marker_samples;
static uint32_t event_busy, event_release;

uint64_t timer_get_uptime_ms(void) { return clock_monotonic_ms(); }
clocksource_id_t clocksource_current(void) { return hpet_width ? CLOCKSOURCE_HPET : CLOCKSOURCE_KVM; }
uint64_t clocksource_epoch(void) { return 2; }
void clocksource_invalidate(void) { CHECK(false,"clock_must_remain_valid"); }
bool tsc_clocksource_global_floor(uint64_t local_ns, uint64_t global_before)
{
    (void)local_ns;
    (void)global_before;
    CHECK(false,"tsc_not_selected");
    return false;
}
bool clocksource_read_local(cpu_slot_t slot, clocksource_sample_t *out)
{
    CHECK(!host_if && slot == cpu_local_slot_raw() && slot < HOST_CPUS,"clock_slot");
    if (slot == 0 && g_lock_graph.count[0] == g_cpu_count) ++marker_samples;
    uint64_t ns = counters[slot];
    *out = (clocksource_sample_t){.ns=ns, .counter=ns, .cpu=slot, .epoch=2, .source=CLOCKSOURCE_KVM};
    return true;
}

static void *hold_event_ring(void *arg)
{
    (void)arg;
    bind(1);
    irq_flags_t flags = spin_lock_irqsave(&g_clock_event_lock);
    __atomic_store_n(&event_busy,1,__ATOMIC_RELEASE);
    wait_flag(&event_release);
    spin_unlock_irqrestore(&g_clock_event_lock,flags);
    unbind();
    return NULL;
}

static void observe(unsigned count, bool lag, bool busy)
{
    initialize();
    irq_flags_t flags = irq_save();
    for (unsigned i=HOST_CPUS; i<count; ++i) {
        CHECK(scheduler_runqueue_init(&g_scheduler_cpus[i].runqueue,i) == SCHED_RUNQ_OK,"queue_init");
        g_scheduler_cpus[i].initialized = 1;
    }
    irq_restore(flags);
    g_cpu_count = count;
    static uint64_t registers[128];
    uint64_t *ticks = &registers[HPET_REG_MAIN_COUNTER / 8];
    g_hpet_base = (uintptr_t)registers;
    g_clk_period_fs = 10000000;
    *ticks = host_now / 10;
    g_hpet_counter_is_64bit = hpet_width != 32;
    spinlock_init_named(&g_hpet_lock,LOCK_CLASS_HPET);
    CHECK(clock_monotonic_init(),"clock_ready");

    counters[0] = host_now;
    CHECK(clock_monotonic_ns() == host_now,"baseline");
    unbind();
    bind(1);
    counters[1] = host_now + 250;
    *ticks += 25;
    CHECK(clock_monotonic_ns() == host_now + 250,"peer_advances_floor");
    unbind();
    bind(0);
    /* Local time always advances. Only the peer's published floor can be ahead. */
    counters[0] = host_now + (lag ? 200 : 300);
    *ticks += 5;
    pthread_t peer;
    if (busy) {
        CHECK(!pthread_create(&peer,NULL,hold_event_ring,NULL),"start_peer");
        wait_flag(&event_busy);
    }
    uint64_t hpet_before = g_lock_graph.statistics[LOCK_CLASS_HPET].acquired;
    task_snapshot_t rows[HOST_TASKS];
    task_snapshot_result_t result = scheduler_snapshot_tasks(rows,HOST_TASKS,0);
    if (busy) {
        __atomic_store_n(&event_release,1,__ATOMIC_RELEASE);
        CHECK(!pthread_join(peer,NULL),"join_peer");
    }
    CHECK(result.status == TASK_OBSERVE_OK && result.attempts == 1 &&
          result.written == HOST_TASKS && !result.truncated,"complete_cut");
    uint64_t expected = lag ? 250 : 300;
    CHECK(result.sample_time_ns == host_now + expected &&
          rows[RUNNER].runtime_ns_total == expected,"cut_and_projection");
    CHECK(!g_lock_graph.failure.error && !g_lock_graph.marker_owner && !g_lock_graph.count[0] &&
          !g_lock_graph.count[1] && !preempt_count() && host_if,"balanced_marker");
    CHECK(marker_samples == (hpet_width == 0),"provider_ran_at_marker");
    const lock_statistics_t *hp = &g_lock_graph.statistics[LOCK_CLASS_HPET];
    const lock_statistics_t *ev = &g_lock_graph.statistics[LOCK_CLASS_CLOCK_EVENT];
    CHECK(hp->acquired - hpet_before == (hpet_width == 32) && hp->released == hp->acquired,
          "hpet_extension_acquired_once");
    CHECK(ev->try_failed == busy && ev->acquired == lag && ev->released == ev->acquired &&
          g_clock_state.event_sequence == (lag && !busy),"ring_try_and_release");
    CHECK(g_clock_state.stats.cross_cpu_lag_clamps == lag &&
          g_clock_state.stats.max_cross_cpu_lag_ns == (lag ? 50u : 0u) &&
          !g_clock_state.stats.source_local_regressions,"lag_classification");
    g_cpu_count = HOST_CPUS;
    balance();
    unbind();
    printf("PASS profile=%s queues=%u projected_ns=%llu busy=%u\n",
           mode,count,(unsigned long long)expected,busy);
}

/* Directly exercise rejections that legal clock paths cannot request. */
static const uintptr_t hp_addr = 16, ev_addr = 24, other_addr = 32;
static uint64_t hp_gen, ev_gen, other_gen, queues[HOBBYOS_MAX_CPUS];
static lock_context_t owner;
static uintptr_t qaddr(unsigned slot) { return 4096 + 16 * slot; }

static lock_error_t acquire(uintptr_t address, uint64_t gen, unsigned cls, bool attempt)
{
    lock_attempt_t token;
    lock_error_t e = lock_graph_begin(&g_lock_graph,address,gen,cls,&owner,0,attempt,&token);
    if (e) return e;
    return lock_graph_acquired(&g_lock_graph,token,&owner,true,false,(lock_stamp_t){0},(lock_stamp_t){0});
}

static void release(uintptr_t address, uint64_t gen)
{
    uint32_t entry;
    CHECK(lock_graph_release_prepare(&g_lock_graph,address,gen,&owner,&entry) == LOCK_OK,"release_prepare");
    CHECK(lock_graph_release_sample(&g_lock_graph,owner.cpu,entry,(lock_stamp_t){0}) == LOCK_OK,"release_sample");
    lock_graph_release_finish(&g_lock_graph,owner.cpu,entry);
}

static void setup(unsigned count, bool first_try, bool reverse_edge)
{
    lock_graph_t *g = &g_lock_graph;
    memset(g,0,sizeof(*g));
    owner = (lock_context_t){.cpu=HOBBYOS_MAX_CPUS-1, .task=7, .lifecycle=11};
    CHECK(lock_graph_class(g,LOCK_CLASS_RUNQUEUE) == LOCK_OK &&
          lock_graph_class(g,LOCK_CLASS_HPET) == LOCK_OK &&
          lock_graph_class(g,LOCK_CLASS_CLOCK_EVENT) == LOCK_OK &&
          lock_graph_class(g,LOCK_CLASS_SEMAPHORE) == LOCK_OK,"classes");
    CHECK(lock_graph_register(g,hp_addr,LOCK_CLASS_HPET,&hp_gen) == LOCK_OK &&
          lock_graph_register(g,ev_addr,LOCK_CLASS_CLOCK_EVENT,&ev_gen) == LOCK_OK &&
          lock_graph_register(g,other_addr,LOCK_CLASS_SEMAPHORE,&other_gen) == LOCK_OK,"leaf_setup");
    for (unsigned i=0; i<count; ++i) {
        CHECK(lock_graph_register(g,qaddr(i),LOCK_CLASS_RUNQUEUE,&queues[i]) == LOCK_OK &&
              lock_graph_runqueue_identity(g,qaddr(i),queues[i],i) == LOCK_OK,"queue_setup");
    }
    if (reverse_edge) {
        CHECK(acquire(hp_addr,hp_gen,LOCK_CLASS_HPET,false) == LOCK_OK &&
              acquire(qaddr(0),queues[0],LOCK_CLASS_RUNQUEUE,false) == LOCK_OK,"reverse_edge");
        release(qaddr(0),queues[0]);
        release(hp_addr,hp_gen);
    }
    for (unsigned i=0; i<count; ++i)
        CHECK(acquire(qaddr(i),queues[i],LOCK_CLASS_RUNQUEUE,i == 0 && first_try) == LOCK_OK,"ordered_queue");
}

static void boundaries(void)
{
    const unsigned d = LOCK_GRAPH_DEPTH;
    setup(d,false,false);
    CHECK(acquire(other_addr,other_gen,LOCK_CLASS_SEMAPHORE,false) == LOCK_DEPTH_CAPACITY,"ordinary_lock");
    setup(d,false,false);
    CHECK(acquire(hp_addr,hp_gen,LOCK_CLASS_HPET,true) == LOCK_DEPTH_CAPACITY,"hpet_try");
    setup(d,false,false);
    CHECK(acquire(ev_addr,ev_gen,LOCK_CLASS_CLOCK_EVENT,false) == LOCK_DEPTH_CAPACITY,"event_blocking");
    setup(d,false,false);
    owner.enabled = true;
    CHECK(acquire(hp_addr,hp_gen,LOCK_CLASS_HPET,false) == LOCK_DEPTH_CAPACITY,"enabled");
    setup(d,false,false);
    ++owner.lifecycle;
    CHECK(acquire(ev_addr,ev_gen,LOCK_CLASS_CLOCK_EVENT,true) == LOCK_DEPTH_CAPACITY,"foreign_context");
    setup(d,true,false);
    CHECK(acquire(hp_addr,hp_gen,LOCK_CLASS_HPET,false) == LOCK_DEPTH_CAPACITY,"try_queue");
    setup(d-1,false,false);
    CHECK(acquire(other_addr,other_gen,LOCK_CLASS_SEMAPHORE,false) == LOCK_OK &&
          acquire(hp_addr,hp_gen,LOCK_CLASS_HPET,false) == LOCK_DEPTH_CAPACITY,"mixed_stack");
    setup(d,false,true);
    CHECK(acquire(hp_addr,hp_gen,LOCK_CLASS_HPET,false) == LOCK_CYCLE,"cycle_still_checked");
    setup(d,false,false);
    CHECK(acquire(hp_addr,hp_gen,LOCK_CLASS_HPET,false) == LOCK_OK &&
          acquire(ev_addr,ev_gen,LOCK_CLASS_CLOCK_EVENT,true) == LOCK_DEPTH_CAPACITY,"nested_leaf");
    setup(HOBBYOS_MAX_CPUS,false,false);
    CHECK(acquire(ev_addr,ev_gen,LOCK_CLASS_CLOCK_EVENT,true) == LOCK_OK &&
          acquire(hp_addr,hp_gen,LOCK_CLASS_HPET,false) == LOCK_DEPTH_CAPACITY,"one_leaf_at_max");
    const lock_failure_t *f = &g_lock_graph.failure;
    CHECK(f->held_count == HOBBYOS_MAX_CPUS + 1u &&
          g_lock_graph.instances[f->held[HOBBYOS_MAX_CPUS].instance].address == ev_addr &&
          f->address == hp_addr,"whole_diagnostic");
    printf("PASS refusals=10 diagnostic=%u\n",f->held_count);
}

int main(int argc, char **argv)
{
    CHECK(argc == 3,"profile_and_queue_count");
    mode = argv[1];
    unsigned count = atoi(argv[2]);
    if (!strcmp(mode,"bounds")) {
        boundaries();
        return 0;
    }
    CHECK(count >= HOST_CPUS && count <= HOBBYOS_MAX_CPUS,"queue_count");
    bool busy = !strcmp(mode,"kvm-busy");
    bool lag = busy || !strcmp(mode,"kvm-lag");
    hpet_width = !strcmp(mode,"hpet32") ? 32 : !strcmp(mode,"hpet64") ? 64 : 0;
    CHECK(lag || hpet_width || !strcmp(mode,"kvm"),"known_profile");
    observe(count,lag,busy);
    return 0;
}
