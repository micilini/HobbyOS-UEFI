#include "scheduler_registry_test.h"
#include "scheduler.h"
#include "task_registry.h"
#include "task_state.h"
#include "preempt.h"
#include "clock.h"
#include "spinlock.h"
#include "../smp/cpu_local.h"
#include "../drivers/timer.h"
#include "../drivers/serial.h"
#include "../libc/memory.h"
#include "../libc/string.h"

#define REGISTRY_TEST_ROUNDS 8u
#define REGISTRY_TEST_YIELDS 128u
#define REGISTRY_TEST_TICKS 8u
#define REGISTRY_TEST_HOLD_NS UINT64_C(3000000000)
#define REGISTRY_TEST_LIFETIME_NS UINT64_C(5000000000)
#define REGISTRY_OFFER_NS UINT64_C(1000000)

enum { PROBE_ABSENT, PROBE_OFFERED, PROBE_CLAIMED };
enum {
    STATE_PROBE = 1u, STATE_HOLDER = 2u, STATE_CONTENDER = 4u,
    STATE_RESIDENT = STATE_PROBE | STATE_HOLDER | STATE_CONTENDER
};

typedef struct {
    uint32_t ready, entered, release, holder_done, probe_done, holder_slot, probe_slot;
    uint32_t resources_ready, contender_ready, residents;
    uint64_t deadline_ns, identities, acquired, released;
    scheduler_local_accounting_sample_t before, after;
    task_handle_t probe_task;
    bool state_lock;
    uint32_t contender_attempted, contender_acquired, contender_released, contender_done;
    uint32_t contender_slot, observed_waiter;
} local_fixture_t;
typedef struct {
    task_handle_t target;
    uint32_t acquired, prepared, release, done, abort;
    uint64_t deadline_ns, yields, migrations, snapshots, reference_acquires, reference_releases;
    uint64_t captured_acquires, captured_releases;
    uint32_t initial_slot, final_slot, captured_references;
} lifetime_fixture_t;
static local_fixture_t local_fixture;
static lifetime_fixture_t lifetime_fixture;
static uint32_t busy, first_failure;
#if HOBBYOS_LOCK_VALIDATOR
static lock_statistics_t state_statistics[LOCK_GRAPH_CLASSES];
#endif

static void fail(uint32_t reason)
{
    uint32_t expected=0;
    (void)__atomic_compare_exchange_n(&first_failure,&expected,reason,false,
                                     __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
}
static bool sample_local(scheduler_local_accounting_sample_t *out)
{
    irq_flags_t flags=irq_save();
    bool ok=scheduler_local_accounting_sample(out);
    irq_restore(flags);
    return ok;
}
/* A pinned probe may itself be the only consumer for a sleeping peer.
 * Keep the preparation participants runnable until all are resident. */
static bool wait_flag(const uint32_t *flag,uint64_t deadline)
{
    while (!__atomic_load_n(flag,__ATOMIC_ACQUIRE) && clock_monotonic_ns()<deadline)
        schedule_voluntary();
    return __atomic_load_n(flag,__ATOMIC_ACQUIRE)!=0;
}
static bool lifetime_wait_flag(const uint32_t *flag,uint64_t deadline)
{
    while (!__atomic_load_n(flag,__ATOMIC_ACQUIRE) && clock_monotonic_ns()<deadline)
        timer_sleep(1);
    return __atomic_load_n(flag,__ATOMIC_ACQUIRE)!=0;
}
static bool wait_terminated(task_handle_t handle,uint64_t deadline)
{
    if (!handle.id) return true;
    task_snapshot_t task;
    do {
        if (!scheduler_snapshot_task_by_handle(handle,&task)) return true;
        if (task.state==TASK_ZOMBIE && !task.on_cpu && task.cleanup_done &&
            task.lifecycle_notify_completed && !task.wait_active) return true;
        timer_sleep(1);
    } while (clock_monotonic_ns()<deadline);
    return false;
}
static bool create(void (*entry)(void *),const char *name,uint32_t flags,task_handle_t *out)
{
    task_create_options_t options={.name=name,.task_class=TASK_CLASS_NORMAL,.flags=flags};
    return thread_create_ex_handle(entry,NULL,&options,out);
}

/* A pinned NORMAL probe can itself be the only consumer of a pending
 * INTERACTIVE arrival. Do not wait pinned for another NORMAL dispatch.
 * A short offer either meets a resident holder or is atomically withdrawn
 * before unpinning. Only the winning holder may read the published slot. */
static bool local_queue_offer(void)
{
    uint64_t now=clock_monotonic_ns();
    if (now>=local_fixture.deadline_ns) return false;
    uint64_t until=local_fixture.deadline_ns;
    if (until-now>REGISTRY_OFFER_NS) until=now+REGISTRY_OFFER_NS;
    local_fixture.probe_slot=cpu_local_slot_raw();
    __atomic_store_n(&local_fixture.ready,PROBE_OFFERED,__ATOMIC_RELEASE);
    while (clock_monotonic_ns()<until) {
        if (__atomic_load_n(&local_fixture.ready,__ATOMIC_ACQUIRE)==PROBE_CLAIMED)
            return true;
        spin_cpu_relax();
    }
    uint32_t offered=PROBE_OFFERED;
    if (__atomic_compare_exchange_n(&local_fixture.ready,&offered,PROBE_ABSENT,
                                    false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return false;
    return offered==PROBE_CLAIMED;
}

/* A peer may still need a dispatch on our CPU. Offer a short, IRQ-enabled
 * pin and yield on withdrawal. The last arrival seals all three pins in
 * one atomic transition. No earlier arrival can then withdraw its bit.
 * The mask records admission only. Slot and task publication follow it. */
static bool local_state_offer(uint32_t role)
{
    uint64_t now=clock_monotonic_ns(), until=local_fixture.deadline_ns;
    if (now>=until || __atomic_load_n(&local_fixture.release,__ATOMIC_ACQUIRE)) return false;
    if (REGISTRY_OFFER_NS<until-now) until=now+REGISTRY_OFFER_NS;
    uint32_t seen=__atomic_fetch_or(&local_fixture.residents,role,__ATOMIC_ACQ_REL)|role;
    while (seen!=STATE_RESIDENT) {
        if (clock_monotonic_ns()>=until) {
            if (__atomic_compare_exchange_n(&local_fixture.residents,&seen,seen&~role,
                                             false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))
                return false;
        } else {
            spin_cpu_relax();
            seen=__atomic_load_n(&local_fixture.residents,__ATOMIC_ACQUIRE);
        }
    }
    return true;
}

static bool local_state_peer(uint32_t role)
{
    for (;;) {
        preempt_disable();
        if (local_state_offer(role)) return true;
        preempt_enable();
        if (__atomic_load_n(&local_fixture.release,__ATOMIC_ACQUIRE) ||
            clock_monotonic_ns()>=local_fixture.deadline_ns) return false;
        schedule_voluntary();
    }
}

static bool local_state_wait(const uint32_t *flag)
{
    while (clock_monotonic_ns()<local_fixture.deadline_ns &&
           !__atomic_load_n(&local_fixture.release,__ATOMIC_ACQUIRE)) {
        if (__atomic_load_n(flag,__ATOMIC_ACQUIRE)) return true;
        spin_cpu_relax();
    }
    return false;
}

static bool local_probe_prepare(void)
{
    /* BSP timer dispatch may need S for an expired wake before reaching the
     * accounting epilogue. Do not make that independent queue operation wait
     * for the completion of this deliberately held-lock experiment. Observe
     * an AP through normal scheduling, without changing task placement. */
    for (uint32_t attempt=0;attempt<REGISTRY_TEST_YIELDS;++attempt) {
        preempt_disable();
        if (cpu_local_slot_raw()!=smp_bsp_cpu_slot()) {
            if (local_fixture.state_lock ? local_state_offer(STATE_PROBE) : local_queue_offer())
                return true;
        }
        preempt_enable();
        if (clock_monotonic_ns()>=local_fixture.deadline_ns) return false;
        schedule_voluntary();
    }
    return false;
}

static bool local_workers_ready(void)
{
    /* Stack publication may need remote IRQ acknowledgements. Finish every
     * worker allocation before any participant deliberately masks IRQs while
     * holding the tested lock. This barrier does not serialize the workers. */
    if (!irq_is_enabled() || preempt_count()) return false;
    return wait_flag(&local_fixture.resources_ready,local_fixture.deadline_ns) &&
           !__atomic_load_n(&local_fixture.release,__ATOMIC_ACQUIRE);
}

static void local_probe(void *unused)
{
    (void)unused;
    if (!local_workers_ready()) { fail(30);goto finish; }
    /* Take the baseline on the offered AP. The actual accounting interval
     * must permit IRQ scheduling attempts against the remote Q or T. */
    if (!local_probe_prepare()) { fail(23);goto finish; }
    if (!scheduler_current_task_handle(&local_fixture.probe_task)) {
        preempt_enable();fail(24);goto finish;
    }
    if (local_fixture.state_lock) {
        local_fixture.probe_slot=cpu_local_slot_raw();
        __atomic_store_n(&local_fixture.ready,1,__ATOMIC_RELEASE);
    }
    while (!__atomic_load_n(&local_fixture.entered,__ATOMIC_ACQUIRE) &&
           clock_monotonic_ns()<local_fixture.deadline_ns) spin_cpu_relax();
    bool started=__atomic_load_n(&local_fixture.entered,__ATOMIC_ACQUIRE) &&
        clock_monotonic_ns()<local_fixture.deadline_ns &&
        sample_local(&local_fixture.before) && local_fixture.before.slot==local_fixture.probe_slot;
    preempt_enable();
    if (!started) { fail(1);goto finish; }
    do {
        task_identity_snapshot_t identity;
        task_registry_reference_t reference;
        if (task_registry_identity(local_fixture.before.task.id,&identity)!=TASK_REGISTRY_OK ||
            identity.handle.lifecycle_generation!=local_fixture.before.task.lifecycle_generation ||
            task_registry_get(local_fixture.before.task,&reference)!=TASK_REGISTRY_OK) {
            fail(2);break;
        }
        ++local_fixture.identities;++local_fixture.acquired;
        if (reference.task->id!=local_fixture.before.task.id ||
            reference.task->lifecycle_generation!=local_fixture.before.task.lifecycle_generation) fail(3);
        if (task_registry_put(&reference)!=TASK_REGISTRY_OK) { fail(4);break; }
        ++local_fixture.released;
        if (!sample_local(&local_fixture.after)) { fail(5);break; }
        bool waiter=true;
        if (local_fixture.state_lock) {
            const task_t *self=get_current_task();
            waiter=__atomic_load_n(&local_fixture.contender_attempted,__ATOMIC_ACQUIRE) &&
                spinlock_waiter_present(&self->state_lock);
            if (waiter) local_fixture.observed_waiter=1;
        }
        if (waiter && local_fixture.after.received-local_fixture.before.received>=REGISTRY_TEST_TICKS) break;
    } while (clock_monotonic_ns()<local_fixture.deadline_ns);
    if (clock_monotonic_ns()>=local_fixture.deadline_ns) fail(6);
finish:
    __atomic_store_n(&local_fixture.release,1,__ATOMIC_RELEASE);
    __atomic_store_n(&local_fixture.probe_done,1,__ATOMIC_RELEASE);
}
static bool local_state_hold(void)
{
    task_registry_reference_t reference;
    if (task_registry_get(local_fixture.probe_task,&reference)!=TASK_REGISTRY_OK)
        return false;
    irq_flags_t flags=irq_save();
    task_state_guard_t state;
    bool held=task_state_enter(reference.task,reference.handle,false,&state)==TASK_STATE_OK;
    bool ok=held && cpu_local_slot_raw()!=local_fixture.probe_slot &&
        cpu_local_slot_raw()!=local_fixture.contender_slot;
    if (ok) {
        local_fixture.holder_slot=cpu_local_slot_raw();
        __atomic_store_n(&local_fixture.entered,1,__ATOMIC_RELEASE);
        while (!__atomic_load_n(&local_fixture.release,__ATOMIC_ACQUIRE) &&
               clock_monotonic_ns()<local_fixture.deadline_ns) spin_cpu_relax();
        ok=__atomic_load_n(&local_fixture.release,__ATOMIC_ACQUIRE)!=0;
    }
    if (held && task_state_leave(&state)!=TASK_STATE_OK) ok=false;
    if (task_registry_put(&reference)!=TASK_REGISTRY_OK) ok=false;
    irq_restore(flags);
    return ok;
}
static void local_state_contender(void *unused)
{
    (void)unused;
    if (!local_workers_ready()) { fail(30);goto done; }
    if (!local_state_peer(STATE_CONTENDER)) { fail(25);goto done; }
    task_registry_reference_t reference;
    if (!local_state_wait(&local_fixture.ready) ||
        task_registry_get(local_fixture.probe_task,&reference)!=TASK_REGISTRY_OK) {
        preempt_enable();fail(25);goto done;
    }
    /* The holder may be the BSP and mask its timer IRQ. The contender
     * must retain its observed CPU with IRQs enabled before the holder
     * can enter, without relying on a timer wake during the hold. */
    local_fixture.contender_slot=cpu_local_slot_raw();
    if (local_fixture.contender_slot==local_fixture.probe_slot) {
        fail(31);goto unpin;
    }
    __atomic_store_n(&local_fixture.contender_ready,1,__ATOMIC_RELEASE);
    while (!__atomic_load_n(&local_fixture.entered,__ATOMIC_ACQUIRE) &&
           clock_monotonic_ns()<local_fixture.deadline_ns) spin_cpu_relax();
    if (!__atomic_load_n(&local_fixture.entered,__ATOMIC_ACQUIRE) ||
        __atomic_load_n(&local_fixture.release,__ATOMIC_ACQUIRE)) {
        fail(25);goto unpin;
    }
    irq_flags_t flags=irq_save();task_state_guard_t state;
    __atomic_store_n(&local_fixture.contender_attempted,1,__ATOMIC_RELEASE);
    if (task_state_enter(reference.task,reference.handle,false,&state)!=TASK_STATE_OK) fail(26);
    else {
        local_fixture.contender_acquired=1;
        if (task_state_leave(&state)!=TASK_STATE_OK) fail(27);
        else local_fixture.contender_released=1;
    }
    irq_restore(flags);
unpin:
    preempt_enable();
    if (task_registry_put(&reference)!=TASK_REGISTRY_OK) fail(28);
done:
    __atomic_store_n(&local_fixture.contender_done,1,__ATOMIC_RELEASE);
}
static bool local_holder_ready(void)
{
    if (!local_fixture.state_lock) return true;
    if (!irq_is_enabled() || preempt_count()!=1) return false;
    return local_state_wait(&local_fixture.contender_ready);
}
static bool local_queue_hold(void)
{
    while (wait_flag(&local_fixture.ready,local_fixture.deadline_ns)) {
        irq_flags_t flags=irq_save();
        uint32_t offered=PROBE_OFFERED;
        if (clock_monotonic_ns()>=local_fixture.deadline_ns ||
            __atomic_load_n(&local_fixture.release,__ATOMIC_ACQUIRE)) {
            irq_restore(flags);
            return false;
        }
        /* No migration between accepting an offer and releasing its Q.
         * A lost race grants no access to the slot or the queue. */
        if (__atomic_compare_exchange_n(&local_fixture.ready,&offered,PROBE_CLAIMED,
                                         false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
            bool held=scheduler_registry_accounting_hold(&local_fixture.entered,
                &local_fixture.release,&local_fixture.holder_slot,local_fixture.deadline_ns,
                local_fixture.probe_slot);
            irq_restore(flags);
            return held;
        }
        irq_restore(flags);
    }
    return false;
}
static void local_holder(void *unused)
{
    (void)unused;
    if (!local_workers_ready()) {
        fail(30);__atomic_store_n(&local_fixture.holder_done,1,__ATOMIC_RELEASE);return;
    }
    if (!local_fixture.state_lock) {
        if (!local_queue_hold()) fail(7);
        __atomic_store_n(&local_fixture.holder_done,1,__ATOMIC_RELEASE);
        return;
    }
    if (!local_state_peer(STATE_HOLDER)) {
        fail(32);__atomic_store_n(&local_fixture.holder_done,1,__ATOMIC_RELEASE);return;
    }
    if (!local_state_wait(&local_fixture.ready)) {
        preempt_enable();fail(32);__atomic_store_n(&local_fixture.holder_done,1,__ATOMIC_RELEASE);return;
    }
    if (!local_holder_ready()) {
        preempt_enable();fail(32);__atomic_store_n(&local_fixture.holder_done,1,__ATOMIC_RELEASE);return;
    }
    bool held=cpu_local_slot_raw()!=local_fixture.probe_slot && local_state_hold();
    preempt_enable();
    if (!held) fail(7);
    __atomic_store_n(&local_fixture.holder_done,1,__ATOMIC_RELEASE);
}
static bool local_case(bool state_lock)
{
    memset(&local_fixture,0,sizeof(local_fixture));
    local_fixture.state_lock=state_lock;
    local_fixture.deadline_ns=clock_monotonic_ns()+REGISTRY_TEST_HOLD_NS;
    task_handle_t probe=TASK_HANDLE_INVALID,holder=TASK_HANDLE_INVALID,contender=TASK_HANDLE_INVALID;
    bool created=create(local_probe,"registry-probe",TASK_FLAG_SYSTEM,&probe) &&
        create(local_holder,"registry-holder",TASK_FLAG_SYSTEM,&holder) &&
        (!state_lock || create(local_state_contender,"state-contender",TASK_FLAG_SYSTEM,&contender));
    if (!created) { fail(8);__atomic_store_n(&local_fixture.release,1,__ATOMIC_RELEASE); }
    __atomic_store_n(&local_fixture.resources_ready,1,__ATOMIC_RELEASE);
    uint64_t cleanup=local_fixture.deadline_ns+REGISTRY_TEST_LIFETIME_NS;
    /* Do not leave an INTERACTIVE poll dependent on a pinned peer while
     * another NORMAL participant still needs dispatch. */
    uint64_t now=clock_monotonic_ns();
    if (created && now<local_fixture.deadline_ns)
        timer_sleep((local_fixture.deadline_ns-now+999999u)/1000000u);
    bool stopped=wait_terminated(probe,cleanup) && wait_terminated(holder,cleanup) &&
        wait_terminated(contender,cleanup);
    if (!stopped) { fail(9);return false; }
    scheduler_local_accounting_sample_t *a=&local_fixture.before,*b=&local_fixture.after;
    bool ok=created && local_fixture.probe_done && local_fixture.holder_done &&
        a->task.id && a->task.id==b->task.id && a->task.lifecycle_generation==b->task.lifecycle_generation &&
        a->slot==b->slot && a->slot==local_fixture.probe_slot && a->slot!=local_fixture.holder_slot &&
        a->task.id==local_fixture.probe_task.id &&
        a->task.lifecycle_generation==local_fixture.probe_task.lifecycle_generation &&
        b->received>=a->received+REGISTRY_TEST_TICKS &&
        b->accounting_ticks-a->accounting_ticks==b->received-a->received &&
        b->pending-a->pending==b->received-a->received && b->charged==a->charged &&
        b->events-a->events>=b->received-a->received && b->runtime_ns>a->runtime_ns &&
        b->cpu_ns>a->cpu_ns && b->last_ns>a->last_ns &&
        (state_lock ? b->state_try_misses>a->state_try_misses : b->queue_try_misses>a->queue_try_misses) &&
        local_fixture.identities && local_fixture.acquired==local_fixture.released;
    if (!ok) fail(10);
    char line[1024];
    int length=ksnprintf(line,sizeof(line),"[%s][LOCAL] schema=1 holder_cpu=%u cpu=%u task=%llu life=%llu received_before=%llu received_after=%llu accounted_before=%llu accounted_after=%llu pending_before=%llu pending_after=%llu charged_before=%llu charged_after=%llu events_before=%llu events_after=%llu runtime_before=%llu runtime_after=%llu cpu_before=%llu cpu_after=%llu last_before=%llu last_after=%llu misses_before=%llu misses_after=%llu identities=%llu acquired=%llu released=%llu\n",
        state_lock?"TASK_STATE":"SCHED_REGISTRY",local_fixture.holder_slot,a->slot,(unsigned long long)a->task.id,(unsigned long long)a->task.lifecycle_generation,
        (unsigned long long)a->received,(unsigned long long)b->received,
        (unsigned long long)a->accounting_ticks,(unsigned long long)b->accounting_ticks,
        (unsigned long long)a->pending,(unsigned long long)b->pending,
        (unsigned long long)a->charged,(unsigned long long)b->charged,
        (unsigned long long)a->events,(unsigned long long)b->events,
        (unsigned long long)a->runtime_ns,(unsigned long long)b->runtime_ns,
        (unsigned long long)a->cpu_ns,(unsigned long long)b->cpu_ns,
        (unsigned long long)a->last_ns,(unsigned long long)b->last_ns,
        (unsigned long long)(state_lock?a->state_try_misses:a->queue_try_misses),
        (unsigned long long)(state_lock?b->state_try_misses:b->queue_try_misses),
        (unsigned long long)local_fixture.identities,(unsigned long long)local_fixture.acquired,
        (unsigned long long)local_fixture.released);
    if (length<0 || (size_t)length>=sizeof(line)) { fail(22);return false; }
    serial_write_all(line);
    if (state_lock) {
        ok=ok && local_fixture.residents==STATE_RESIDENT &&
            local_fixture.contender_ready && local_fixture.contender_done && local_fixture.observed_waiter &&
            local_fixture.contender_acquired==1 && local_fixture.contender_released==1 &&
            local_fixture.contender_slot!=local_fixture.holder_slot &&
            local_fixture.contender_slot!=a->slot;
        length=ksnprintf(line,sizeof(line),"[TASK_STATE][CONTENTION] schema=2 task=%llu life=%llu holder_cpu=%u contender_cpu=%u probe_cpu=%u ready=%u attempted=%u observed_waiter=%u acquired=%u released=%u done=%u\n",
            (unsigned long long)local_fixture.probe_task.id,
            (unsigned long long)local_fixture.probe_task.lifecycle_generation,
            local_fixture.holder_slot,local_fixture.contender_slot,a->slot,local_fixture.contender_ready,
            local_fixture.contender_attempted,local_fixture.observed_waiter,
            local_fixture.contender_acquired,local_fixture.contender_released,local_fixture.contender_done);
        if (length<0 || (size_t)length>=sizeof(line)) { fail(22);return false; }
        serial_write_all(line);
        if (!ok) fail(29);
    }
    return ok && !__atomic_load_n(&first_failure,__ATOMIC_ACQUIRE);
}

static void lifetime_target(void *unused)
{
    (void)unused;
    while (!__atomic_load_n(&lifetime_fixture.abort,__ATOMIC_ACQUIRE)) {
        task_cancel_point();timer_sleep(1);
    }
}
static void lifetime_reader(void *unused)
{
    (void)unused;
    task_registry_reference_t reference;
    if (task_registry_get(lifetime_fixture.target,&reference)!=TASK_REGISTRY_OK) {
        fail(11);__atomic_store_n(&lifetime_fixture.done,1,__ATOMIC_RELEASE);return;
    }
    lifetime_fixture.reference_acquires=1;
    scheduler_local_accounting_sample_t sample;
    if (!sample_local(&sample)) fail(12);
    lifetime_fixture.initial_slot=lifetime_fixture.final_slot=sample.slot;
    __atomic_store_n(&lifetime_fixture.acquired,1,__ATOMIC_RELEASE);
    while (!__atomic_load_n(&lifetime_fixture.release,__ATOMIC_ACQUIRE) &&
           clock_monotonic_ns()<lifetime_fixture.deadline_ns) {
        if (lifetime_fixture.yields<REGISTRY_TEST_YIELDS) {
            uint32_t previous=lifetime_fixture.final_slot;
            schedule_voluntary();++lifetime_fixture.yields;
            if (!sample_local(&sample)) { fail(13);break; }
            lifetime_fixture.final_slot=sample.slot;
            if (sample.slot!=previous) ++lifetime_fixture.migrations;
            task_snapshot_t copied;
            if (!scheduler_snapshot_task_by_handle(lifetime_fixture.target,&copied)) { fail(14);break; }
            ++lifetime_fixture.snapshots;
            if (lifetime_fixture.yields==32u)
                __atomic_store_n(&lifetime_fixture.prepared,1,__ATOMIC_RELEASE);
            if (reference.task->id!=lifetime_fixture.target.id ||
                reference.task->lifecycle_generation!=lifetime_fixture.target.lifecycle_generation) { fail(15);break; }
        } else spin_cpu_relax();
    }
    if (!__atomic_load_n(&lifetime_fixture.release,__ATOMIC_ACQUIRE)) fail(16);
    if (task_registry_put(&reference)==TASK_REGISTRY_OK) lifetime_fixture.reference_releases=1;
    else fail(17);
    __atomic_store_n(&lifetime_fixture.done,1,__ATOMIC_RELEASE);
}
static bool reference_counts(task_handle_t handle)
{
    task_registry_guard_t guard;
    if (task_registry_enter(&guard)!=TASK_REGISTRY_OK) return false;
    bool found=false;struct list_head *node;
    list_for_each(node,task_registry_head(&guard)) {
        task_t *task=list_entry(node,task_t,registry_list);
        if (task->id!=handle.id || task->lifecycle_generation!=handle.lifecycle_generation) continue;
        found=task_registry_counts(task,&lifetime_fixture.captured_references,
            &lifetime_fixture.captured_acquires,&lifetime_fixture.captured_releases);
        break;
    }
    return task_registry_leave(&guard)==TASK_REGISTRY_OK && found;
}
/* Dropping this reader is not a quiescence barrier. Another reader can
 * prevent the scan from claiming the zombie, then leave before we sample
 * its mask. Accept only exact absence, within the original cleanup budget.
 * No registry guard, reference or task pointer spans the sleep. */
static bool lifetime_removed(task_handle_t target,uint64_t deadline)
{
    while (clock_monotonic_ns()<deadline) {
        (void)scheduler_reap_zombies(0);
        task_identity_snapshot_t identity;
        task_registry_result_t result=task_registry_identity(target.id,&identity);
        if (result==TASK_REGISTRY_NOT_FOUND) return clock_monotonic_ns()<deadline;
        if (result!=TASK_REGISTRY_OK || identity.handle.id!=target.id ||
            identity.handle.lifecycle_generation!=target.lifecycle_generation) return false;
        task_reap_defer_mask_t mask;
        if (!scheduler_test_reap_mask(target.id,timer_get_uptime_ms(),0,&mask))
            return task_registry_identity(target.id,&identity)==TASK_REGISTRY_NOT_FOUND &&
                clock_monotonic_ns()<deadline;
        if (mask && mask!=TASK_REAP_DEFER_REGISTRY_REFS) return false;
        if (clock_monotonic_ns()>=deadline) return false;
        timer_sleep(1);
    }
    return false;
}
static bool lifetime_case(uint32_t round)
{
    memset(&lifetime_fixture,0,sizeof(lifetime_fixture));
    lifetime_fixture.deadline_ns=clock_monotonic_ns()+REGISTRY_TEST_LIFETIME_NS;
    task_handle_t reader=TASK_HANDLE_INVALID;
    bool created=create(lifetime_target,"registry-target",TASK_FLAG_SYSTEM|TASK_FLAG_KILLABLE,&lifetime_fixture.target) &&
        create(lifetime_reader,"registry-reference",TASK_FLAG_SYSTEM,&reader);
    bool held=created && lifetime_wait_flag(&lifetime_fixture.acquired,lifetime_fixture.deadline_ns) &&
        lifetime_wait_flag(&lifetime_fixture.prepared,lifetime_fixture.deadline_ns);
    task_kill_result_t killed=held ? scheduler_request_kill(lifetime_fixture.target.id) : TASK_KILL_ERR_INVALID;
    scheduler_test_reap_observation_t observed={0};
    bool terminal=false;
    while (held && clock_monotonic_ns()<lifetime_fixture.deadline_ns) {
        terminal=scheduler_test_reap_observe_now(lifetime_fixture.target.id,0,&observed) &&
            observed.mask==TASK_REAP_DEFER_REGISTRY_REFS;
        if (terminal) break;
        timer_sleep(1);
    }
    bool retained=false;
    if (terminal) {
        (void)scheduler_reap_zombies(0);
        retained=reference_counts(lifetime_fixture.target) && lifetime_fixture.captured_references &&
            lifetime_fixture.captured_acquires-lifetime_fixture.captured_releases==lifetime_fixture.captured_references;
    }
    __atomic_store_n(&lifetime_fixture.release,1,__ATOMIC_RELEASE);
    __atomic_store_n(&lifetime_fixture.abort,1,__ATOMIC_RELEASE);
    uint64_t cleanup=clock_monotonic_ns()+REGISTRY_TEST_LIFETIME_NS;
    bool stopped=wait_terminated(reader,cleanup) && wait_terminated(lifetime_fixture.target,cleanup);
    if (!stopped) { fail(18);return false; }
    bool removed=lifetime_removed(lifetime_fixture.target,cleanup);
    bool ok=created && held && killed==TASK_KILL_ACCEPTED && terminal && retained && removed &&
        lifetime_fixture.done && lifetime_fixture.reference_acquires==1 && lifetime_fixture.reference_releases==1 &&
        lifetime_fixture.yields && lifetime_fixture.snapshots==lifetime_fixture.yields;
    if (!ok) fail(19);
    char line[768];
    int length=ksnprintf(line,sizeof(line),"[SCHED_REGISTRY][LIFETIME] schema=1 round=%u task=%llu life=%llu mask=%llu held=%u retained=%u removed=%u cpu_before=%u cpu_after=%u yields=%llu migrations=%llu snapshots=%llu acquired=%llu released=%llu observed_acquires=%llu observed_releases=%llu observed_references=%u\n",
        round,(unsigned long long)lifetime_fixture.target.id,(unsigned long long)lifetime_fixture.target.lifecycle_generation,
        (unsigned long long)observed.mask,held?1u:0u,retained?1u:0u,removed?1u:0u,
        lifetime_fixture.initial_slot,lifetime_fixture.final_slot,(unsigned long long)lifetime_fixture.yields,
        (unsigned long long)lifetime_fixture.migrations,(unsigned long long)lifetime_fixture.snapshots,
        (unsigned long long)lifetime_fixture.reference_acquires,(unsigned long long)lifetime_fixture.reference_releases,
        (unsigned long long)lifetime_fixture.captured_acquires,(unsigned long long)lifetime_fixture.captured_releases,
        lifetime_fixture.captured_references);
    if (length<0 || (size_t)length>=sizeof(line)) { fail(22);return false; }
    serial_write_all(line);
    return ok && !__atomic_load_n(&first_failure,__ATOMIC_ACQUIRE);
}

static bool state_lock_statistics(void)
{
#if HOBBYOS_LOCK_VALIDATOR
    uint64_t sequence,pending,owned;
    if (lock_validator_snapshot(state_statistics,&sequence,&pending,&owned)!=LOCK_OK) return false;
    const lock_statistics_t *s=&state_statistics[LOCK_CLASS_TASK_STATE];
    bool ok=s->acquired>=s->released && s->acquired-s->released==s->owned &&
        s->attempts>=s->acquired && s->attempts-s->acquired>=s->try_failed &&
        s->attempts-s->acquired-s->try_failed==s->pending && s->try_failed &&
        s->contended && s->contended<=s->acquired;
    char line[512];
    int length=ksnprintf(line,sizeof(line),"[TASK_STATE][LOCKS] schema=1 sequence=%llu attempts=%llu acquired=%llu released=%llu failed=%llu contended=%llu pending=%llu owned=%llu\n",
        (unsigned long long)sequence,(unsigned long long)s->attempts,
        (unsigned long long)s->acquired,(unsigned long long)s->released,
        (unsigned long long)s->try_failed,(unsigned long long)s->contended,
        (unsigned long long)s->pending,(unsigned long long)s->owned);
    if (length<0 || (size_t)length>=sizeof(line)) return false;
    serial_write_all(line);
    return ok;
#else
    return false;
#endif
}
static int registry_state_run(bool state_lock)
{
    uint32_t expected=0;
    if (!__atomic_compare_exchange_n(&busy,&expected,1,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return 1;
    first_failure=0;
    uint32_t rounds=0;uint64_t migrations=0;
    bool ok=g_cpu_count>=(state_lock?3u:2u) && local_case(state_lock);
    if (!ok && !first_failure) fail(20);
    while (ok && rounds<REGISTRY_TEST_ROUNDS) {
        ok=lifetime_case(rounds);
        migrations+=lifetime_fixture.migrations;
        if (ok) ++rounds;
    }
    task_registry_stats_t stats={0};
    ok=ok && migrations && (!state_lock || state_lock_statistics()) &&
        task_registry_stats(&stats)==TASK_REGISTRY_OK &&
        stats.references_acquired>=stats.references_released &&
        stats.references_acquired-stats.references_released==stats.references_current &&
        stats.publications>=stats.removals && stats.publications-stats.removals==stats.count;
    if (!ok && !first_failure) fail(21);
    char line[512];
    int length=ksnprintf(line,sizeof(line),"[%s][SUMMARY] schema=1 status=%s rounds=%u migrations=%llu acquired=%llu released=%llu inflight=%llu publications=%llu removals=%llu members=%u generation=%llu first_failure=%u\n",
        state_lock?"TASK_STATE":"SCHED_REGISTRY",ok?"PASS":"FAIL",rounds,(unsigned long long)migrations,
        (unsigned long long)stats.references_acquired,(unsigned long long)stats.references_released,
        (unsigned long long)stats.references_current,(unsigned long long)stats.publications,
        (unsigned long long)stats.removals,stats.count,(unsigned long long)stats.generation,first_failure);
    if (length<0 || (size_t)length>=sizeof(line)) { fail(22);return 1; }
    serial_write_all(line);
    /* A failed fixture remains owned: no second command can overwrite storage
     * whose worker cleanup was not demonstrated. A fresh VM is a separate role. */
    if (ok) __atomic_store_n(&busy,0,__ATOMIC_RELEASE);
    return ok?0:1;
}
int scheduler_registry_test_run(void) { return registry_state_run(false); }
int scheduler_registry_test_state_run(void) { return registry_state_run(true); }
int scheduler_registry_test_state_fault(const char *kind)
{
    static const char *const kinds[]={"order","missing-lock","wrong-lifecycle","wrong-task",
        "missing-reference","extra-reference","double-finish"};
    for (unsigned i=0;i<sizeof(kinds)/sizeof(kinds[0]);++i) {
        if (strcmp(kind,kinds[i])) continue;
        char line[128];
        int length=ksnprintf(line,sizeof(line),"[TASK_STATE][FAULT] schema=1 kind=%s\n",kind);
        if (length<0 || (size_t)length>=sizeof(line)) return 1;
        serial_write_all(line);
        scheduler_task_state_test_fault((scheduler_task_state_fault_t)(i+1u));
    }
    return 1;
}
int scheduler_registry_test_fault(void)
{
    serial_write_all("[SCHED_REGISTRY][FAULT] schema=1 kind=REGISTRY_TO_SCHEDULER\n");
    scheduler_registry_order_fault();
    return 1;
}
