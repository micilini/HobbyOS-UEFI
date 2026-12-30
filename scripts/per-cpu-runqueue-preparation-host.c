/* Actual fixture admission and workers. Timer/IRQ/registry/ticket operations
 * are controlled seams; functional locks and guest contention have separate
 * tests. No hosted timer result is presented as a guest observation. */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <asm/prctl.h>
#include <unistd.h>
#ifndef STATE_FIXTURE_IMPLEMENTATION
#define STATE_FIXTURE_IMPLEMENTATION "../kernel/src/core/scheduler_registry_test.c"
#endif
#include STATE_FIXTURE_IMPLEMENTATION
static cpu_local_t host_cpu;
static task_t host_probe;
static _Thread_local bool host_if=true;
static _Thread_local uint32_t count;
static bool contender_awake;
static uint32_t prepared,yields,phase,gets,puts_count,enters,leaves,waiting,spins;
static uint64_t now=1;
enum { WITHDRAW_STATE = 8, SEAL_STATE, EXPIRED_STATE };
static bool checking_holder;
bool irq_is_enabled(void)
{
    if (count && phase==2) checking_holder=true;
    return host_if;
}
uint32_t preempt_count(void) { return count; }
irq_flags_t irq_save(void) { bool old=host_if;host_if=false;return old?UINT64_C(0x200):0; }
void irq_restore(irq_flags_t flags) { host_if=(flags&UINT64_C(0x200))!=0; }
void preempt_disable(void) { ++count; }
void preempt_enable(void) { assert(count);--count; }
uint64_t clock_monotonic_ns(void)
{
    if (phase==1 || (phase==2 && checking_holder)) {
        assert(host_if && count==1);
        if (++spins==2) {
            contender_awake=true;local_fixture.contender_slot=1;
            __atomic_store_n(&local_fixture.contender_ready,1,__ATOMIC_RELEASE);
        }
    }
    if (phase==4 && local_fixture.contender_ready) return local_fixture.deadline_ns;
    if (phase==WITHDRAW_STATE || phase==SEAL_STATE) {
        assert(host_if && count==1 && "state_offer_requires_live_pin");
        if (++spins==2 && phase==SEAL_STATE)
            __atomic_fetch_or(&local_fixture.residents,STATE_HOLDER,__ATOMIC_ACQ_REL);
        assert(spins<=3 && "short_state_offer");
        return now+(spins-1)*REGISTRY_OFFER_NS;
    }
    if (phase==5) {
        assert(count==1 && host_if && "offer_must_keep_probe_resident");
        now+=REGISTRY_OFFER_NS;
        assert(now<=4*REGISTRY_OFFER_NS+1 && "offer_cannot_pin_until_command_deadline");
    }
    if (phase==3 && __atomic_load_n(&local_fixture.contender_ready,__ATOMIC_ACQUIRE)) {
        assert(host_if && count==1 && "awake_contender_retains_its_cpu_with_irqs_enabled");
        contender_awake=true;
        __atomic_store_n(&local_fixture.entered,1,__ATOMIC_RELEASE);
    }
    return now;
}
void schedule_voluntary(void)
{
    assert(host_if && !count);
    if (phase==6) {
        __atomic_store_n(&waiting,1,__ATOMIC_RELEASE);
        sched_yield();
        return;
    }
    ++yields;
    assert(prepared==3 && "all_worker_stacks_precede_masked_contention");
    if (!phase) __atomic_store_n(&local_fixture.resources_ready,1,__ATOMIC_RELEASE);
    else {
        contender_awake=true;local_fixture.contender_slot=1;
        __atomic_store_n(&local_fixture.contender_ready,1,__ATOMIC_RELEASE);
    }
}
void timer_sleep(uint64_t ms) { (void)ms;assert(!"preparation_must_remain_runnable"); }
task_registry_result_t task_registry_get(task_handle_t handle,task_registry_reference_t *out)
{
    assert(handle.id==host_probe.id && handle.lifecycle_generation==host_probe.lifecycle_generation);
    *out=(task_registry_reference_t){&host_probe,handle};++gets;return TASK_REGISTRY_OK;
}
task_registry_result_t task_registry_put(task_registry_reference_t *reference)
{
    assert(reference->task==&host_probe && count==(phase==2 ? 1u : 0u));
    *reference=(task_registry_reference_t){0};++puts_count;return TASK_REGISTRY_OK;
}
task_state_result_t task_state_enter(task_t *task,task_handle_t handle,bool try_only,task_state_guard_t *out)
{
    (void)out;
    assert(task==&host_probe && handle.id==host_probe.id && !try_only && !host_if);
    assert(contender_awake && "holder_waits_for_awake_contender_before_masking_bsp");
    if (phase==3) assert(count==1 && local_fixture.contender_ready && local_fixture.contender_slot==1);
    else assert(count==1 && host_cpu.slot==0 && local_fixture.contender_ready);
    ++enters;__atomic_store_n(&local_fixture.release,1,__ATOMIC_RELEASE);return TASK_STATE_OK;
}
task_state_result_t task_state_leave(task_state_guard_t *guard)
{ (void)guard;++leaves;return TASK_STATE_OK; }
bool scheduler_registry_accounting_hold(uint32_t *entered,const uint32_t *release,uint32_t *slot,uint64_t deadline,cpu_slot_t target_slot)
{
    assert(phase==6 && "expired_offer_cannot_start_a_hold");
    assert(!host_if && !count && "holder_claim_keeps_interrupts_excluded");
    assert(local_fixture.ready==PROBE_CLAIMED && target_slot==2 && "hold_requires_live_offer");
    assert(deadline==100 && now<deadline && !*release);
    *slot=1;
    __atomic_store_n(entered,1,__ATOMIC_RELEASE);
    while (!__atomic_load_n(release,__ATOMIC_ACQUIRE)) sched_yield();
    return true;
}
static void *queue_holder(void *arg)
{
    if (arg)
        while (!__atomic_load_n(&local_fixture.ready,__ATOMIC_ACQUIRE)) sched_yield();
    local_holder(NULL);
    assert(host_if && !count);
    return NULL;
}
static void reset_worker(void)
{
    local_fixture=(local_fixture_t){.resources_ready=1,.ready=1,.probe_slot=2,
        .probe_task={37,37},.state_lock=true,.deadline_ns=100,
        .residents=STATE_PROBE|STATE_HOLDER};
    checking_holder=false;spins=0;
    first_failure=0;now=1;contender_awake=false;gets=puts_count=enters=leaves=0;
}
static void queue_cases(void)
{
    reset_worker();phase=5;host_cpu.slot=2;
    local_fixture=(local_fixture_t){.deadline_ns=REGISTRY_TEST_HOLD_NS};
    preempt_disable();
    assert(!local_queue_offer() && !local_fixture.ready && "withdraw_before_unpin");
    preempt_enable();
    reset_worker();phase=7;local_fixture.state_lock=false;now=100;
    local_holder(NULL);
    assert(first_failure==7 && !local_fixture.entered && host_if && !count);
    for (unsigned i=0;i<2;++i) {
        reset_worker();phase=6;waiting=0;
        local_fixture=(local_fixture_t){.deadline_ns=100,.resources_ready=1};
        pthread_t holder;
        assert(!pthread_create(&holder,NULL,queue_holder,i?&i:NULL));
        if (!i) while (!__atomic_load_n(&waiting,__ATOMIC_ACQUIRE)) sched_yield();
        preempt_disable();
        assert(local_queue_offer() && local_fixture.ready==PROBE_CLAIMED);
        while (!__atomic_load_n(&local_fixture.entered,__ATOMIC_ACQUIRE)) sched_yield();
        assert(local_fixture.holder_slot==1 && local_fixture.probe_slot==2 && count==1);
        preempt_enable();
        __atomic_store_n(&local_fixture.release,1,__ATOMIC_RELEASE);
        assert(!pthread_join(holder,NULL));
        assert(!first_failure && local_fixture.holder_done && host_if && !count);
    }
}
static void *resident(void *arg)
{
    uint32_t role=*(uint32_t *)arg;
    preempt_disable();
    assert(local_state_offer(role) && "three_role_rendezvous");
    assert(__atomic_load_n(&local_fixture.residents,__ATOMIC_ACQUIRE)==STATE_RESIDENT);
    assert(count==1 && host_if);
    preempt_enable();
    return NULL;
}

static void residence_cases(void)
{
    reset_worker();phase=WITHDRAW_STATE;
    local_fixture.deadline_ns=REGISTRY_TEST_HOLD_NS;
    local_fixture.residents=STATE_CONTENDER;
    preempt_disable();
    assert(!local_state_offer(STATE_PROBE) && spins==2 &&
           local_fixture.residents==STATE_CONTENDER && "withdraw_only_this_pin");
    phase=SEAL_STATE;spins=0;
    assert(local_state_offer(STATE_PROBE) && local_fixture.residents==STATE_RESIDENT &&
           "last_arrival_wins_withdrawal_race");
    preempt_enable();
    reset_worker();phase=EXPIRED_STATE;now=100;
    assert(!local_state_peer(STATE_CONTENDER) && !count && host_if &&
           local_fixture.residents==(STATE_PROBE|STATE_HOLDER) && "expired_state_admission");

    uint32_t roles[]={STATE_PROBE,STATE_HOLDER,STATE_CONTENDER};
    for (unsigned last=0;last<3;++last) {
        reset_worker();local_fixture.residents=0;
        pthread_t a,b;
        assert(!pthread_create(&a,NULL,resident,&roles[(last+1)%3]));
        assert(!pthread_create(&b,NULL,resident,&roles[(last+2)%3]));
        while (__atomic_load_n(&local_fixture.residents,__ATOMIC_ACQUIRE)!=(STATE_RESIDENT^roles[last]))
            sched_yield();
        resident(&roles[last]);
        assert(!pthread_join(a,NULL) && !pthread_join(b,NULL));
        assert(!count && host_if && local_fixture.residents==STATE_RESIDENT);
    }
}

int main(void)
{
    host_cpu.self=&host_cpu;assert(syscall(SYS_arch_prctl,ARCH_SET_GS,&host_cpu)==0);
    host_probe.id=37;host_probe.lifecycle_generation=37;
    local_fixture.deadline_ns=100;prepared=3;
    assert(local_workers_ready() && yields==1 && "resource_barrier_waits_before_locking");
    assert(local_workers_ready() && yields==1);
    local_fixture.release=1;assert(!local_workers_ready());local_fixture.release=0;
    host_if=false;assert(!local_workers_ready());host_if=true;
    count=1;assert(!local_workers_ready());count=0;
    now=100;local_fixture.resources_ready=0;
    assert(!local_workers_ready() && yields==1 && "resource_barrier_keeps_original_deadline");

    reset_worker();phase=1;preempt_disable();
    assert(local_holder_ready() && spins==2 && "holder_requires_awake_contender_admission");
    assert(local_holder_ready() && yields==1);
    local_fixture.release=1;assert(!local_holder_ready());local_fixture.release=0;
    host_if=false;assert(!local_holder_ready());host_if=true;
    count=2;assert(!local_holder_ready());count=1;
    now=100;local_fixture.contender_ready=0;
    assert(!local_holder_ready() && yields==1 && "holder_keeps_original_deadline");
    preempt_enable();assert(!local_holder_ready());
    local_fixture.state_lock=false;assert(local_holder_ready());

    reset_worker();phase=2;host_cpu.slot=0;
    local_fixture.residents=STATE_PROBE|STATE_CONTENDER;
    local_holder(NULL);
    assert(local_fixture.holder_done && !first_failure && host_if && !count &&
           gets==1 && puts_count==1 && enters==1 && leaves==1);
    reset_worker();phase=3;host_cpu.slot=1;local_state_contender(NULL);
    assert(local_fixture.contender_done && local_fixture.contender_ready &&
           local_fixture.contender_attempted && local_fixture.contender_acquired &&
           local_fixture.contender_released && !first_failure && host_if && !count &&
           gets==1 && puts_count==1 && enters==1 && leaves==1);
    reset_worker();phase=3;host_cpu.slot=2;local_state_contender(NULL);
    assert(local_fixture.contender_done && !local_fixture.contender_ready &&
           !local_fixture.contender_attempted && first_failure==31 && host_if && !count &&
           gets==1 && puts_count==1 && !enters && !leaves);
    reset_worker();phase=4;host_cpu.slot=1;local_state_contender(NULL);
    assert(local_fixture.contender_done && local_fixture.contender_ready &&
           !local_fixture.contender_attempted && first_failure==25 && host_if && !count &&
           gets==1 && puts_count==1 && !enters && !leaves);
    queue_cases();
    residence_cases();
    puts("TASK_STATE_PREPARATION PASS cases=27 privileged_boundaries=HOSTED guest_boots=0");
    return 0;
}
