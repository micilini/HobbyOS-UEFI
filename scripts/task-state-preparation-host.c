/* Actual fixture admission and workers. Timer/IRQ/registry/ticket operations
 * are controlled seams; functional locks and guest contention have separate
 * tests. No hosted timer result is presented as a guest observation. */
#define _GNU_SOURCE
#include <assert.h>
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
static bool host_if=true,contender_awake;
static uint32_t count,prepared,sleeps,phase,gets,puts_count,enters,leaves;
static uint64_t now=1;
bool irq_is_enabled(void) { return host_if; }
uint32_t preempt_count(void) { return count; }
irq_flags_t irq_save(void) { bool old=host_if;host_if=false;return old?UINT64_C(0x200):0; }
void irq_restore(irq_flags_t flags) { host_if=(flags&UINT64_C(0x200))!=0; }
void preempt_disable(void) { ++count; }
void preempt_enable(void) { assert(count);--count; }
uint64_t clock_monotonic_ns(void)
{
    if (phase==3 && __atomic_load_n(&local_fixture.contender_ready,__ATOMIC_ACQUIRE)) {
        assert(host_if && count==1 && "awake_contender_retains_its_cpu_with_irqs_enabled");
        contender_awake=true;
        __atomic_store_n(&local_fixture.entered,1,__ATOMIC_RELEASE);
    }
    return now;
}
void timer_sleep(uint64_t milliseconds)
{
    assert(host_if && !count && milliseconds==1);
    ++sleeps;
    assert(prepared==3 && "all_worker_stacks_precede_masked_contention");
    if (!phase) __atomic_store_n(&local_fixture.resources_ready,1,__ATOMIC_RELEASE);
    else {
        contender_awake=true;local_fixture.contender_slot=1;
        __atomic_store_n(&local_fixture.contender_ready,1,__ATOMIC_RELEASE);
    }
}
void schedule_voluntary(void) { assert(!"unexpected_schedule_in_preparation_control"); }
task_registry_result_t task_registry_get(task_handle_t handle,task_registry_reference_t *out)
{
    assert(handle.id==host_probe.id && handle.lifecycle_generation==host_probe.lifecycle_generation);
    *out=(task_registry_reference_t){&host_probe,handle};++gets;return TASK_REGISTRY_OK;
}
task_registry_result_t task_registry_put(task_registry_reference_t *reference)
{
    assert(reference->task==&host_probe && !count);
    *reference=(task_registry_reference_t){0};++puts_count;return TASK_REGISTRY_OK;
}
task_state_result_t task_state_enter(task_t *task,task_handle_t handle,bool try_only,task_state_guard_t *out)
{
    (void)out;
    assert(task==&host_probe && handle.id==host_probe.id && !try_only && !host_if);
    assert(contender_awake && "holder_waits_for_awake_contender_before_masking_bsp");
    if (phase==3) assert(count==1 && local_fixture.contender_ready && local_fixture.contender_slot==1);
    else assert(!count && host_cpu.slot==0 && local_fixture.contender_ready);
    ++enters;__atomic_store_n(&local_fixture.release,1,__ATOMIC_RELEASE);return TASK_STATE_OK;
}
task_state_result_t task_state_leave(task_state_guard_t *guard)
{ (void)guard;++leaves;return TASK_STATE_OK; }
bool scheduler_registry_accounting_hold(uint32_t *entered,const uint32_t *release,uint32_t *slot,uint64_t deadline)
{
    (void)entered;(void)release;(void)slot;(void)deadline;
    assert(!"wrong_test_kind");return false;
}
static void reset_worker(void)
{
    local_fixture=(local_fixture_t){.resources_ready=1,.ready=1,.probe_slot=2,
        .probe_task={37,37},.state_lock=true,.deadline_ns=100};
    first_failure=0;now=1;contender_awake=false;gets=puts_count=enters=leaves=0;
}
int main(void)
{
    host_cpu.self=&host_cpu;assert(syscall(SYS_arch_prctl,ARCH_SET_GS,&host_cpu)==0);
    host_probe.id=37;host_probe.lifecycle_generation=37;
    local_fixture.deadline_ns=100;prepared=3;
    assert(local_workers_ready() && sleeps==1 && "resource_barrier_waits_before_locking");
    assert(local_workers_ready() && sleeps==1);
    local_fixture.release=1;assert(!local_workers_ready());local_fixture.release=0;
    host_if=false;assert(!local_workers_ready());host_if=true;
    count=1;assert(!local_workers_ready());count=0;
    now=100;local_fixture.resources_ready=0;
    assert(!local_workers_ready() && sleeps==1 && "resource_barrier_keeps_original_deadline");

    reset_worker();phase=1;
    assert(local_holder_ready() && sleeps==2 && "holder_requires_awake_contender_admission");
    assert(local_holder_ready() && sleeps==2);
    local_fixture.release=1;assert(!local_holder_ready());local_fixture.release=0;
    host_if=false;assert(!local_holder_ready());host_if=true;
    count=1;assert(!local_holder_ready());count=0;
    now=100;local_fixture.contender_ready=0;
    assert(!local_holder_ready() && sleeps==2 && "holder_keeps_original_deadline");
    local_fixture.state_lock=false;assert(local_holder_ready());

    reset_worker();phase=2;host_cpu.slot=0;local_holder(NULL);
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
    reset_worker();phase=4;host_cpu.slot=1;now=100;local_state_contender(NULL);
    assert(local_fixture.contender_done && local_fixture.contender_ready &&
           !local_fixture.contender_attempted && first_failure==25 && host_if && !count &&
           gets==1 && puts_count==1 && !enters && !leaves);
    puts("TASK_STATE_PREPARATION PASS cases=17 privileged_boundaries=HOSTED guest_boots=0");
    return 0;
}
