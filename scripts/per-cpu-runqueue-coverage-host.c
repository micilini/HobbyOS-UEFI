/* The runner extracts the current scheduler selector; CPU identity and the
 * already locked queue-detach operation are explicit hosted substitutes. */
#include "../kernel/src/core/scheduler.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <setjmp.h>
#include "../kernel/src/core/scheduler_runqueue.h"
#include "../kernel/src/core/scheduler_selection.h"
static scheduler_runqueue_t queue;
static uint64_t g_runqueue_on_cpu_failures;
static bool expected_panic;
static jmp_buf panic_return;
void kpanic(const char *reason)
{ assert(expected_panic && !strcmp(reason,"SCHED: invalid queued selection candidate"));longjmp(panic_return,1); }
bool scheduler_runqueue_owned(const scheduler_runqueue_t *value) { return value==&queue; }
bool scheduler_runqueue_reserved(const scheduler_runqueue_t *value,const task_t *task,
                                 uint32_t target,uint64_t sequence)
{ return value==&queue && task->reservation_slot==target && task->reservation_sequence==sequence; }

static cpu_slot_t host_cpu;
static bool identified = true;
static unsigned queries;
bool smp_current_cpu_slot(cpu_slot_t *out)
{ ++queries; if (!identified) return false; *out = host_cpu; return true; }
/* Current accessor boundary; historical lookup fixtures remain explicit. */
bool cpu_local_current_slot(cpu_slot_t *out) { return smp_current_cpu_slot(out); }

static bool queue_detach_locked(task_t *t)
{
    assert(t->queue_membership != TASK_QUEUE_NONE);
    list_del(&t->list); list_init(&t->list);
    t->queue_membership = TASK_QUEUE_NONE; return true;
}
#include "scheduler-selector.host.c"
#ifdef HOBBYOS_TASK_STATE_ADAPTER
/* The actual queue preview receives a stable target from its scheduler transaction.
 * This suite hosts that caller and queue detach; full reservation/transfer
 * semantics run in per-cpu-runqueue-scheduler-host.c with the actual scheduler. */
static task_t *host_select(void)
{
    if (!identified) return NULL;
    task_t *task=scheduler_queue_first(&queue,SCHED_SELECT_INTERACTIVE,host_cpu,1);
    if (!task) task=scheduler_queue_first(&queue,SCHED_SELECT_NORMAL,host_cpu,1);
    if (task) assert(queue_detach_locked(task));
    return task;
}
#define runqueue_take_next_locked host_select
#endif

static task_t tasks[64];
static void reset(void)
{
    memset(tasks, 0, sizeof(tasks));
    memset(&queue,0,sizeof(queue));list_init(&queue.interactive);list_init(&queue.normal);
    g_runqueue_on_cpu_failures=0;
    queries = 0; identified = true; host_cpu = 0;
}
static void enqueue(unsigned index, unsigned target, bool interactive)
{
    task_t *t = &tasks[index];
    t->runqueue_slot=0;t->runqueue_generation=1;
    t->id = index + 1; t->state = TASK_READY; t->registry_registered = 1;
    t->test_cpu_plus_one = target;
    t->queue_membership = interactive ? TASK_QUEUE_RUNQ_INTERACTIVE : TASK_QUEUE_RUNQ_NORMAL;
    list_add_tail(&t->list, interactive ? &queue.interactive : &queue.normal);
}
int main(void)
{
    reset(); enqueue(0, 0, false); enqueue(1, 0, false);
    assert(runqueue_take_next_locked() == &tasks[0]);
    assert(runqueue_take_next_locked() == &tasks[1] && !queries);
    reset();
    for (unsigned cpu = 0; cpu < 24; ++cpu) enqueue(cpu, cpu + 1, false);
    enqueue(24, 0, false);
    for (host_cpu = 23; host_cpu < 24; --host_cpu) {
        assert(runqueue_take_next_locked() == &tasks[host_cpu]);
        assert(tasks[host_cpu].test_cpu_plus_one == host_cpu + 1);
    }
    host_cpu=0;
    assert(runqueue_take_next_locked() == &tasks[24]);
    assert(!runqueue_take_next_locked());
    reset(); enqueue(0, 2, true); enqueue(1, 0, false);
    assert(runqueue_take_next_locked() == &tasks[1]);
    assert(!runqueue_take_next_locked() && tasks[0].queue_membership != TASK_QUEUE_NONE);
    host_cpu = 1; assert(runqueue_take_next_locked() == &tasks[0]);
    reset(); enqueue(0, 2, false); enqueue(1, 1, false);
    identified = false;
    assert(!runqueue_take_next_locked());
    assert(tasks[0].queue_membership != TASK_QUEUE_NONE && tasks[1].queue_membership != TASK_QUEUE_NONE);
    identified = true; assert(runqueue_take_next_locked() == &tasks[1]);
    reset(); enqueue(0, 2, false); enqueue(1, 1, false);
    tasks[0].test_ready_hold = 1;
    assert(!runqueue_take_next_locked());
    reset(); enqueue(0, 1, false); enqueue(1, 1, false);
    tasks[0].on_cpu = 1;
#ifdef HOBBYOS_TASK_STATE_ADAPTER
    expected_panic=true;
    if (!setjmp(panic_return)) { (void)host_select();assert(false); }
    assert(g_runqueue_on_cpu_failures==1 && tasks[0].queue_membership!=TASK_QUEUE_NONE &&
           tasks[1].queue_membership!=TASK_QUEUE_NONE);
#else
    assert(runqueue_take_next_locked() == &tasks[1] && g_runqueue_on_cpu_failures == 1);
#endif
    puts("IRQ coverage actual scheduler selection: PASS target_identity=CHECKED ordinary_FIFO=RETAINED");
}
