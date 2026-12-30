/* Actual laboratory preparation code; scheduling is a controlled hosted CPU
 * return. This proves role eligibility and bounded preparation, not guest IRQs. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <asm/prctl.h>
#ifndef REGISTRY_FIXTURE_IMPLEMENTATION
#define REGISTRY_FIXTURE_IMPLEMENTATION "../kernel/src/core/scheduler_registry_test.c"
#endif
#include REGISTRY_FIXTURE_IMPLEMENTATION

static cpu_local_t area;
static cpu_slot_t bsp, next_slot;
static unsigned yielded;
static uint64_t now_ns;
void preempt_disable(void) { ++area.preempt_count; }
void preempt_enable(void) { assert(area.preempt_count==1);--area.preempt_count; }
cpu_slot_t smp_bsp_cpu_slot(void)
{
    assert(area.preempt_count==1 && "fixture_identity_is_pinned");
    return bsp;
}
uint64_t clock_monotonic_ns(void) { return now_ns; }
uint64_t timer_get_uptime_ms(void) { return now_ns/1000000; }
enum removal_case { PEER, DRAINED, GONE, INVALID, STALE, BROKEN, UNCONFIRMED, LEAKED, LATE };
static enum removal_case scenario;
static unsigned scans,reads,sleeps;
static const task_handle_t target={7,21};
uint32_t scheduler_reap_zombies(uint64_t grace)
{
    assert(!grace && !area.preempt_count && ++scans<=4);
    if (scenario==LATE) now_ns=3000000;
    return 1; /* Some other zombie may have been reaped. */
}
task_registry_result_t task_registry_identity(task_id_t id,task_identity_snapshot_t *out)
{
    assert(id==target.id);
    ++reads;
    if (scenario==INVALID) return TASK_REGISTRY_INVALID;
    if ((scenario==GONE && reads==2) || scenario==LATE ||
        ((scenario==PEER || scenario==DRAINED) && sleeps==1))
        return TASK_REGISTRY_NOT_FOUND;
    out->handle=target;
    if (scenario==STALE) ++out->handle.lifecycle_generation;
    return TASK_REGISTRY_OK;
}
bool scheduler_test_reap_mask(task_id_t id,uint64_t now,uint64_t grace,task_reap_defer_mask_t *mask)
{
    assert(id==target.id && now==timer_get_uptime_ms() && !grace);
    if (scenario==GONE || scenario==UNCONFIRMED) return false;
    *mask=scenario==DRAINED ? 0 : TASK_REAP_DEFER_REGISTRY_REFS;
    if (scenario==BROKEN) *mask|=TASK_REAP_DEFER_QUEUE;
    return true;
}
void timer_sleep(uint64_t ms)
{
    assert(ms==1 && !area.preempt_count);
    now_ns+=1000000;
    ++sleeps;
}
static bool cleanup(enum removal_case which)
{
    scenario=which;scans=reads=sleeps=0;now_ns=0;
    return lifetime_removed(target,3000000);
}
void schedule_voluntary(void)
{
    assert(!area.preempt_count);
    ++yielded;area.slot=next_slot;
}
static void setup(cpu_slot_t initial,cpu_slot_t primary,cpu_slot_t next,uint64_t now)
{
    area.preempt_count=0;area.slot=initial;bsp=primary;next_slot=next;
    yielded=0;now_ns=now;
    local_fixture=(local_fixture_t){.state_lock=true,.deadline_ns=100,
        .residents=STATE_HOLDER|STATE_CONTENDER};
}
int main(void)
{
    unsigned long old_gs;
    assert(syscall(SYS_arch_prctl,ARCH_GET_GS,&old_gs)==0);
    area.self=&area;
    assert(syscall(SYS_arch_prctl,ARCH_SET_GS,&area)==0);
    setup(1,0,1,1);
    assert(local_probe_prepare() && area.preempt_count==1 && yielded==0);
    setup(0,0,1,1);
    assert(local_probe_prepare() && area.slot==1 && yielded==1 &&
           "fixture_excludes_bsp_clockevent_dependency");
    assert(area.preempt_count==1);
    setup(3,3,0,1);
    assert(local_probe_prepare() && area.slot==0 && yielded==1);
    setup(0,0,0,1);
    assert(!local_probe_prepare() && yielded==128 && !area.preempt_count &&
           "fixture_preparation_has_fixed_budget");
    setup(0,0,1,100);
    assert(!local_probe_prepare() && yielded==0 && !area.preempt_count);
    assert(cleanup(PEER) && scans==2 && sleeps==1 && "foreign_reader_can_drain");
    assert(cleanup(DRAINED) && scans==2 && sleeps==1 && "reader_left_before_mask");
    assert(cleanup(GONE) && scans==1 && reads==2 && !sleeps && "confirm_concurrent_removal");
    assert(!cleanup(INVALID) && !sleeps && "registry_error_is_final");
    assert(!cleanup(STALE) && !sleeps && "never_follow_reused_identity");
    assert(!cleanup(BROKEN) && !sleeps && "other_reap_obligations_are_final");
    assert(!cleanup(UNCONFIRMED) && reads==2 && !sleeps && "missing_mask_is_not_absence");
    assert(!cleanup(LEAKED) && scans==3 && sleeps==3 && "leaked_reference_hits_deadline");
    assert(!cleanup(LATE) && scans==1 && !sleeps && "late_removal_is_failure");
    assert(syscall(SYS_arch_prctl,ARCH_SET_GS,old_gs)==0);
    puts("REGISTRY_FIXTURE_PREPARATION PASS cases=14 scheduling=HOSTED physical_cpu_credit=0");
    return 0;
}
