/* Actual semaphore/timer producers. Scheduler outcomes, allocation, IF and
 * terminal panic delivery are hosted boundaries, not kernel execution credit. */
#include <setjmp.h>
#include "../kernel/src/core/scheduler.h"
#include "../kernel/src/core/preempt.h"
#include "../kernel/src/core/semaphore.h"
#include "../kernel/src/core/timers.h"
#define kpanic inherited_boundary_panic
#include "per-cpu-host-boundary.c"
#undef kpanic
#include <string.h>

#define CHECK(value,reason) do { if (!(value)) { \
    fprintf(stderr,"WAKE_PRODUCER_ASSERT %s\n",reason);abort(); } } while (0)
static jmp_buf terminal;
static bool host_if=true;
static const char *panic_message;
static scheduler_wake_status_t outcome;
static uint32_t references,freed,wakes;
static void *allocation;
static semaphore_t semaphore;

irq_flags_t irq_save(void) { irq_flags_t flags=host_if?512u:0;host_if=false;return flags; }
void irq_restore(irq_flags_t flags) { host_if=(flags&512u)!=0; }
bool irq_is_enabled(void) { return host_if; }
void kpanic(const char *message) { panic_message=message;longjmp(terminal,1); }
bool cpu_local_current_slot(cpu_slot_t *slot) { *slot=0;return true; }
cpu_slot_t smp_bsp_cpu_slot(void) { return 0; }
uint64_t timer_get_uptime_ms(void) { return 1000; }
void *kmalloc(size_t size) { CHECK(!allocation,"one_owned_timer_allocation");allocation=malloc(size);return allocation; }
void kfree(void *pointer) { CHECK(pointer==allocation,"free_own_timer_only");free(pointer);allocation=NULL;++freed; }
void console_write_debug(const char *text) { (void)text; }
bool scheduler_task_timer_ref_acquire_by_identity(task_id_t id,uint64_t life,uint64_t wait)
{ CHECK(id==17 && life==29 && wait==3,"timer_reference_identity");++references;return true; }
bool scheduler_task_timer_ref_release_by_identity(task_id_t id,uint64_t life,uint64_t wait)
{ CHECK(id==17 && life==29 && wait==3 && references==1,"timer_release_identity");--references;return true; }
scheduler_wake_status_t scheduler_wake_task_by_identity(task_id_t id,uint64_t life,
    uint64_t wait,task_wake_reason_t reason)
{ CHECK(id==17 && life==29 && wait==3 && reason==TASK_WAKE_TIMEOUT,"timer_dispatch_identity");++wakes;return outcome; }
scheduler_wake_status_t scheduler_wake_one_waiter(wait_queue_t *queue,task_wait_kind_t kind,
    uintptr_t key,task_wake_reason_t reason)
{ CHECK(queue==&semaphore.wait_queue && kind==TASK_WAIT_SEMAPHORE && key==(uintptr_t)&semaphore &&
        reason==TASK_WAKE_SIGNAL,"semaphore_dispatch_identity");++wakes;return outcome; }

static void semaphore_results(void)
{
    for (outcome=SCHED_WAKE_NO_MATCH;outcome<=SCHED_WAKE_REFUSED;++outcome) {
        if (outcome==SCHED_WAKE_FATAL) continue;
        semaphore.count=0;list_init(&semaphore.wait_queue.head);
        spinlock_init_named(&semaphore.lock,LOCK_CLASS_SEMAPHORE);
        panic_message=NULL;wakes=0;
        if (!setjmp(terminal)) {
            sem_signal_result_t result=sem_signal_detailed(&semaphore);
            CHECK(outcome!=SCHED_WAKE_REFUSED,"semaphore_refusal_cannot_add_permit");
            CHECK(result==(outcome==SCHED_WAKE_WON?SEM_SIGNAL_WOKE_WAITER:SEM_SIGNAL_ADDED_PERMIT) &&
                semaphore.count==(outcome==SCHED_WAKE_NO_MATCH),"semaphore_public_results_preserved");
        } else CHECK(outcome==SCHED_WAKE_REFUSED && !semaphore.count &&
            !strcmp(panic_message,"SEM: waiter wake enqueue failed"),"semaphore_refusal_cannot_add_permit");
        CHECK(wakes==1 && host_if && !preempt_count(),"semaphore_refusal_releases_owned_object");
    }
}

/* The hosted UP boundary has one bound, interrupt-ready GS area. */
static cpu_local_t timer_area = {.slot = 0, .bound = 1, .apic_id = 511};
const cpu_local_t *cpu_local_remote(cpu_slot_t slot) { return slot ? NULL : &timer_area; }
bool cpu_local_prepare_timers(cpu_slot_t slot, struct cpu_timer_state *base)
{
    if (slot || !base || timer_area.timers) return false;
    timer_area.timers = base;
    return true;
}
bool irq_bootstrap_cpu_irq_ready(cpu_slot_t slot) { return slot == 0; }
uint32_t lapic_get_id(void) { return 511; }

static void timer_results(void)
{
    for (outcome=SCHED_WAKE_NO_MATCH;outcome<=SCHED_WAKE_REFUSED;++outcome) {
        if (outcome==SCHED_WAKE_FATAL) continue;
        /* Every outcome starts an independent simulated boot. */
        timer_area.timers=NULL;
        timers_init();references=freed=wakes=0;panic_message=NULL;
        timer_handle_t handle;
        CHECK(timers_arm_task_wake(7,17,29,3,TASK_WAKE_TIMEOUT,&handle),"arm_original_timer_deadline");
        irq_flags_t before=irq_save();
        timers_poll_at(0,1006);
        irq_restore(before);
        CHECK(!wakes && !freed && references==1,"wake_does_not_shorten_timer_deadline");
        if (!setjmp(terminal)) {
            (void)irq_save();
            timers_poll_at(0,1007);
            CHECK(outcome!=SCHED_WAKE_REFUSED,"timer_refusal_keeps_dispatch_reference");
            CHECK(!references && freed==1,"completed_timer_releases_once");
        } else CHECK(outcome==SCHED_WAKE_REFUSED && references==1 && !freed &&
            !strcmp(panic_message,"TIMER: task wake context refused"),"timer_refusal_keeps_dispatch_reference");
        CHECK(!host_if && !preempt_count(),"irq_return_preserves_masked_scope");
        irq_restore(before);
        timer_stats_t stats;timers_get_stats(&stats);
        CHECK(wakes==1 && host_if && !preempt_count() &&
            stats.stale_task_wakes==(outcome==SCHED_WAKE_NO_MATCH) &&
            stats.dispatched==(outcome!=SCHED_WAKE_REFUSED),"timer_refusal_is_not_stale_completion");
        /* The kernel terminal path never returns. This host owns the fixture
         * storage still pinned at that boundary and disposes it after proof. */
        if (allocation) {free(allocation);allocation=NULL;references=0;}
    }
}

int main(int argc,char **argv)
{
    CHECK(argc==2,"one_producer_case_required");
    if (!strcmp(argv[1],"semaphore")) semaphore_results();
    else if (!strcmp(argv[1],"timer")) timer_results();
    else CHECK(false,"known_producer_case");
    puts("SCHEDULER_WAKE_PRODUCERS PASS cases=3 guest_boots=0");return 0;
}
