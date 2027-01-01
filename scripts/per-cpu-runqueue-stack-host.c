/* Actual source-extracted scheduler adapters with controlled allocation,
 * registry, IRQ and stack-service boundaries. No privileged instruction runs. */
#include <stdio.h>
#include "rcu-host-runtime.h"
#include "../kernel/src/core/rcu.c"
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include <stddef.h>
#include "../kernel/src/core/scheduler.h"
#include "../kernel/src/core/spinlock.h"
#include "../kernel/src/memory/kernel_stack.h"
#include "../kernel/src/core/scheduler_numa.h"
#include "../kernel/src/core/scheduler_placement.h"
static const numa_plan_t *g_scheduler_numa;
static scheduler_placement_t g_placement[1];
bool kernel_stack_physical(uint64_t address,uint64_t bytes,uint64_t *physical)
{ (void)address;(void)bytes;(void)physical;return false; }

#ifdef HOBBYOS_REGISTRY_ACCOUNTING_ADAPTER
#include "../kernel/src/core/task_registry.h"
#endif
#ifdef HOBBYOS_TASK_STATE_ADAPTER
#include "../kernel/src/core/task_state.h"
#include "../kernel/src/core/scheduler_runqueue.h"
#include "../kernel/src/core/task_observation_cut.h"
#include "../kernel/src/core/reschedule_ipi.h"
typedef struct {
    reschedule_notice_t local;
    task_wake_intent_t remote;
    smp_mask_t class_targets;
} scheduler_delivery_t;

typedef struct {
    irq_flags_t flags;
    task_state_guard_t state;
    scheduler_runqueue_guard_t queue;
    bool coordinated;
    scheduler_delivery_t notice;
} scheduler_task_transaction_t;

static reschedule_notice_t scheduler_publish_remote(const task_wake_intent_t *intent)
{
    (void)intent;
    abort(); /* No remote publication during stack creation or reap. */
}
typedef struct {
    scheduler_runqueue_t runqueue;
    reschedule_ipi_t notification;
    bool initialized,online,bootstrap_attached;
} scheduler_cpu_state_t;
static scheduler_cpu_state_t g_scheduler_cpus[1];
/* This extracted creation/reap scenario only admits NORMAL tasks. */
static smp_mask_t scheduler_class_plan_locked(void) { abort(); }
static void scheduler_class_signal(smp_mask_t mask, bool edge)
{
    if (!smp_empty(&mask) || edge) abort();
}
void interrupts_request_reschedule(void) { abort(); }
lapic_delivery_result_t lapic_send_ipi(uint32_t apic,uint32_t vector)
{
    (void)apic;(void)vector;
    abort(); /* Stack create/reap never publishes a wake. */
}
uint32_t g_cpu_count=1;
#endif

#ifndef ASSERT_TASK_GENERATION_OFFSET
#define ASSERT_TASK_GENERATION_OFFSET 184u
#endif
_Static_assert(offsetof(task_t,id)==8u,"assertion observer task ID offset");
_Static_assert(offsetof(task_t,lifecycle_generation)==ASSERT_TASK_GENERATION_OFFSET,
               "assertion observer task lifecycle offset");

#define STACK_SIZE HOBBYOS_KERNEL_STACK_SIZE
#define TASK_REAPER_BATCH_MAX 16u
#define TEST_REAP_HOLD_MAX 16
#define TASK_REAP_EXPECTED_MASK ((uint64_t)TASK_REAP_DEFER_TEST_HOLD|TASK_REAP_DEFER_ON_CPU|TASK_REAP_DEFER_CURRENT|TASK_REAP_DEFER_TIMER_REFS)
#ifdef HOBBYOS_REGISTRY_ACCOUNTING_ADAPTER
#undef TASK_REAP_EXPECTED_MASK
#define TASK_REAP_EXPECTED_MASK ((uint64_t)TASK_REAP_DEFER_TEST_HOLD|TASK_REAP_DEFER_ON_CPU|TASK_REAP_DEFER_CURRENT|TASK_REAP_DEFER_TIMER_REFS|TASK_REAP_DEFER_REGISTRY_REFS)
static bool registry_held;
#endif
#define TASK_REAP_POLICY_MASK ((uint64_t)TASK_REAP_DEFER_GRACE)
static spinlock_t g_scheduler_lock;
static struct list_head g_all_tasks;
static task_id_t g_next_task_id,g_test_reap_hold_ids[TEST_REAP_HOLD_MAX];
static uint64_t g_next_lifecycle_generation;
static uint8_t g_test_hold_next_ready,g_test_hold_next_reap,g_test_quiet_lifecycle;
static task_reaper_stats_t g_reaper_stats;
static uint64_t g_pending_release_bytes;
static unsigned checks,cases,allocated,freed,discarded,retired,published;
static bool host_if,expected_panic,current,mutate_after_claim;
static jmp_buf panic_return;
static const char *panic_reason;
enum failure { NONE, TASK_ALLOC, STACK_ALLOC, BIND, REGISTRY, QUEUE, PUBLISH, RETIRE };
static enum failure failure;
enum { HOST_TASKS=20 };
static task_t tasks[HOST_TASKS];
static unsigned char payloads[HOST_TASKS][STACK_SIZE] __attribute__((aligned(4096)));
static struct { bool acquired,bound,published,released,freed,accounted; uint64_t id,life; } owners[HOST_TASKS];
#define CHECK(x) do {++checks;if(!(x)){fprintf(stderr,"scheduler stack check %u line %u: %s\n",checks,__LINE__,#x);exit(1);}} while(0)

static unsigned task_index(const task_t *task)
{ CHECK(task>=tasks && task<tasks+HOST_TASKS);return (unsigned)(task-tasks); }
static unsigned handle_index(stack_handle_t h)
{ CHECK(h.slot>=128 && h.slot<128+HOST_TASKS && h.generation==7);return h.slot-128; }
static void *kmalloc_shared(size_t bytes)
{ CHECK(!g_scheduler_lock.word && !g_scheduler_cpus[0].runqueue.lock.word && bytes==sizeof(task_t));if(failure==TASK_ALLOC)return NULL;CHECK(allocated<HOST_TASKS);return &tasks[allocated++]; }

/* The heap is a controlled boundary. Only the task lifetime may open and
 * close an account. Neither event may nest inside scheduler locks. */
static void heap_owner_begin(uint64_t id, uint64_t generation)
{
    CHECK(allocated && !host_if && !registry_held && !g_scheduler_lock.word &&
          !g_scheduler_cpus[0].runqueue.lock.word);
    unsigned i=allocated-1;
    CHECK(!owners[i].accounted && !tasks[i].state_lock_ready && owners[i].acquired &&
          id && generation && tasks[i].id==id && tasks[i].lifecycle_generation==generation);
    owners[i].accounted=true;
}
static void heap_owner_end(uint64_t id, uint64_t generation)
{
    CHECK(!registry_held && !g_scheduler_lock.word && !g_scheduler_cpus[0].runqueue.lock.word);
    unsigned i=0;
    while (i<allocated && (tasks[i].id!=id || tasks[i].lifecycle_generation!=generation)) ++i;
    CHECK(i<allocated && owners[i].accounted && !owners[i].released &&
          !tasks[i].state_lock_ready && !tasks[i].registry_registered);
    owners[i].accounted=false;
}
static void kfree(void *p)
{ unsigned i=task_index(p);CHECK(!g_scheduler_lock.word && !g_scheduler_cpus[0].runqueue.lock.word && !owners[i].freed && (!owners[i].acquired || owners[i].released));
#ifdef HOBBYOS_TASK_STATE_ADAPTER
  CHECK(!tasks[i].state_lock_ready && !tasks[i].state_lock.word && !tasks[i].registry_references);
#endif
  owners[i].freed=true;++freed; }
static void thread_wrapper(void) { CHECK(false); }
static void entry(void *arg) { (void)arg;CHECK(false); }
static void serial_write_all(const char *s) { (void)s;CHECK(!g_scheduler_lock.word); }
static void serial_write_hex64_all(uint64_t value) { (void)value;CHECK(!g_scheduler_lock.word); }
static void sched_serial_dec(uint64_t value) { (void)value;CHECK(!g_scheduler_lock.word); }
const char *scheduler_task_exit_reason_to_string(task_exit_reason_t reason) { (void)reason;return "hosted"; }
void kpanic(const char *s) { panic_reason=s;CHECK(expected_panic);longjmp(panic_return,1); }
void spinlock_init(spinlock_t *lock) { CHECK(lock==&coordinator);lock->word=0; }
uint32_t preempt_count(void) { return 0; }
irq_flags_t spin_lock_irqsave(spinlock_t *lock)
{ CHECK((lock==&g_scheduler_lock || lock==&coordinator) && !lock->word);irq_flags_t old=host_if;host_if=false;lock->word=SPINLOCK_HELD;return old; }
void spin_unlock_irqrestore(spinlock_t *lock,irq_flags_t old)
{
    CHECK((lock==&g_scheduler_lock || lock==&coordinator) && lock->word);lock->word=0;host_if=old;
    if(mutate_after_claim && tasks[0].reap_claimed){tasks[0].on_cpu=1;mutate_after_claim=false;}
}
#ifdef HOBBYOS_TASK_STATE_ADAPTER
irq_flags_t irq_save(void) { irq_flags_t old=host_if;host_if=false;return old; }
void irq_restore(irq_flags_t flags)
{
    CHECK((!g_scheduler_lock.word && !registry_held) || (!host_if && !flags));host_if=flags;
    if(mutate_after_claim && tasks[0].reap_claimed){tasks[0].on_cpu=1;mutate_after_claim=false;}
}
void spin_lock(spinlock_t *lock)
{ CHECK(!host_if && (lock==&g_scheduler_lock || lock==&coordinator) && !lock->word);lock->word=SPINLOCK_HELD; }
void spin_unlock(spinlock_t *lock)
{ CHECK(!host_if && (lock==&g_scheduler_lock || lock==&coordinator) && lock->word);lock->word=0; }
/* State locks are a controlled boundary here, as is the registry. Their actual
 * implementations and threaded transfer/claim tests are compiled separately. */
task_state_result_t task_state_init(task_t *task)
{
    CHECK(owners[task_index(task)].accounted);
    CHECK(!host_if && !task->state_lock_ready && task->id && task->lifecycle_generation);
    task->state_lock_ready=1;task->state_lock_lifecycle=task->lifecycle_generation;return TASK_STATE_OK;
}
task_state_result_t task_state_enter(task_t *task,task_handle_t handle,bool nonblocking,task_state_guard_t *guard)
{
    CHECK(!host_if && !g_scheduler_lock.word && !registry_held && !nonblocking &&
          task->state_lock_ready && !task->state_lock.word && task->id==handle.id &&
          task->lifecycle_generation==handle.lifecycle_generation);
    task->state_lock.word=SPINLOCK_HELD;*guard=(task_state_guard_t){.task=task,.handle=handle,.active=1};return TASK_STATE_OK;
}
task_state_result_t task_state_leave(task_state_guard_t *guard)
{
    CHECK(!host_if && !g_scheduler_lock.word && !g_scheduler_cpus[0].runqueue.lock.word && !registry_held && guard->active && guard->task->state_lock.word);
    guard->task->state_lock.word=0;guard->active=0;return TASK_STATE_OK;
}
task_state_result_t task_state_destroy(task_t *task)
{
    CHECK(!host_if && !g_scheduler_lock.word && !g_scheduler_cpus[0].runqueue.lock.word && task->state_lock_ready && !task->state_lock.word &&
          !task->registry_registered && !task->registry_references && !task->on_cpu);
    task->state_lock_ready=0;return TASK_STATE_OK;
}
#endif
bool kernel_stack_acquire(stack_handle_t *h,void **base)
{
    CHECK(!g_scheduler_lock.word && allocated);if(failure==STACK_ALLOC)return false;
    unsigned i=allocated-1;CHECK(!owners[i].acquired);owners[i].acquired=true;
    *h=(stack_handle_t){.generation=7,.slot=128+i};*base=payloads[i];return true;
}
bool kernel_stack_bind_task(stack_handle_t h,uint64_t id,uint64_t life,const char *name)
{
    unsigned i=handle_index(h);CHECK(g_scheduler_lock.word && !host_if && owners[i].acquired && !owners[i].published && id && life && name[0]);
    if(failure==BIND)return false;
    owners[i].bound=true;owners[i].id=id;owners[i].life=life;return true;
}
bool kernel_stack_publish(stack_handle_t h)
{
    unsigned i=handle_index(h);CHECK(g_scheduler_lock.word && owners[i].bound && tasks[i].registry_registered && tasks[i].queue_membership!=TASK_QUEUE_NONE);
    if(failure==PUBLISH)return false;
    owners[i].published=true;++published;return true;
}
void kernel_stack_discard(stack_handle_t h)
{
    unsigned i=handle_index(h);CHECK(!g_scheduler_lock.word && !owners[i].published && owners[i].acquired && !owners[i].released && !tasks[i].registry_registered);
    CHECK(!owners[i].accounted);
    owners[i].released=true;++discarded;
}
void kernel_stack_retire(stack_handle_t h,uint64_t id,uint64_t life)
{
    unsigned i=handle_index(h);CHECK(host_if && !g_scheduler_lock.word && owners[i].published && !owners[i].released &&
        id==owners[i].id && life==owners[i].life && tasks[i].reap_claimed && !tasks[i].registry_registered && !tasks[i].on_cpu);
    CHECK(!owners[i].accounted);
    CHECK(scheduler_pending_release_bytes()==(g_reaper_stats.current_zombies+
          g_reaper_stats.free_inflight)*(sizeof(task_t)+STACK_SIZE));
    if(failure==RETIRE)kpanic("HOSTED retirement remains quarantined");
    owners[i].released=true;++retired;
}
#ifdef HOBBYOS_REGISTRY_ACCOUNTING_ADAPTER
/* Registry is a controlled boundary in this stack-adapter suite. Its actual
 * lifetime implementation has a separate threaded, source-bound C suite. */
static task_registry_guard_t scheduler_registry_enter(void)
{
#ifdef HOBBYOS_TASK_STATE_ADAPTER
  CHECK(!registry_held);irq_flags_t flags=irq_save();registry_held=true;return (task_registry_guard_t){.irq_flags=flags,.active=1};
#else
  CHECK(g_scheduler_lock.word && !host_if && !registry_held);registry_held=true;return (task_registry_guard_t){.active=1};
#endif
}
static void scheduler_registry_leave(task_registry_guard_t *guard)
{ CHECK(registry_held && guard->active);registry_held=false;guard->active=0;
#ifdef HOBBYOS_TASK_STATE_ADAPTER
  host_if=guard->irq_flags;
#else
  CHECK(g_scheduler_lock.word);
#endif
}
static void scheduler_registry_require(task_registry_result_t result)
{ CHECK(result==TASK_REGISTRY_OK); }
struct list_head *task_registry_head(const task_registry_guard_t *guard)
{ CHECK(registry_held && guard->active);return &g_all_tasks; }
task_registry_result_t task_registry_identify(const task_registry_guard_t *guard,task_t *task)
{
    CHECK(registry_held && guard->active && !task->registry_registered);
    if(!g_next_task_id || !g_next_lifecycle_generation)return TASK_REGISTRY_OVERFLOW;
    task->id=g_next_task_id++;task->lifecycle_generation=g_next_lifecycle_generation++;
    return TASK_REGISTRY_OK;
}
task_registry_result_t task_registry_publish(const task_registry_guard_t *guard,task_t *task)
{
    CHECK(registry_held && guard->active && g_scheduler_lock.word && owners[task_index(task)].bound);
    if(failure==REGISTRY)return TASK_REGISTRY_CAPACITY;
    CHECK(!task->registry_registered && !task->registry_references);
    list_add_tail(&task->registry_list,&g_all_tasks);task->registry_registered=1;return TASK_REGISTRY_OK;
}
task_registry_result_t task_registry_unpublish(const task_registry_guard_t *guard,task_t *task)
{
    CHECK(registry_held && guard->active && task->registry_registered && !task->registry_references);
    list_del(&task->registry_list);list_init(&task->registry_list);task->registry_registered=0;return TASK_REGISTRY_OK;
}
task_registry_result_t task_registry_claim(const task_registry_guard_t *guard,task_t *task)
{
    CHECK(registry_held && guard->active && !task->reap_claimed && !task->registry_references);
    CHECK(task->registry_ref_acquires==task->registry_ref_releases);
    task->reap_claimed=1;return task_registry_unpublish(guard,task);
}
#ifdef HOBBYOS_TASK_STATE_ADAPTER
task_registry_result_t task_registry_stats_locked(const task_registry_guard_t *guard,task_registry_stats_t *out)
{
    CHECK(registry_held && guard->active);memset(out,0,sizeof(*out));struct list_head *node;
    list_for_each(node,&g_all_tasks) { ++out->count; }
    return TASK_REGISTRY_OK;
}
task_registry_result_t task_registry_get(task_handle_t handle,task_registry_reference_t *out)
{
    CHECK(!registry_held);task_registry_guard_t guard=scheduler_registry_enter();struct list_head *node;
    task_t *found=NULL;
    list_for_each(node,&g_all_tasks){task_t *task=list_entry(node,task_t,registry_list);if(task->id==handle.id){found=task;break;}}
    CHECK(found && found->lifecycle_generation==handle.lifecycle_generation && !found->reap_claimed);
    ++found->registry_references;++found->registry_ref_acquires;*out=(task_registry_reference_t){found,handle};
    scheduler_registry_leave(&guard);return TASK_REGISTRY_OK;
}
static void scheduler_reference_put(task_registry_reference_t *reference)
{
    CHECK(reference->task && reference->task->registry_references && !g_scheduler_lock.word &&
          !reference->task->state_lock.word && !registry_held);
    --reference->task->registry_references;++reference->task->registry_ref_releases;
    *reference=(task_registry_reference_t){0};
}
task_registry_result_t task_registry_claim_reference(const task_registry_guard_t *guard,task_registry_reference_t *reference)
{
    task_t *task=reference->task;
    CHECK(registry_held && guard->active && g_scheduler_lock.word && task->state_lock.word &&
          task->registry_references==1 && task->registry_ref_acquires==task->registry_ref_releases+1);
    --task->registry_references;++task->registry_ref_releases;*reference=(task_registry_reference_t){0};
    return task_registry_claim(guard,task);
}
#endif
#else
static bool registry_add_locked(task_t *t)
{
    CHECK(g_scheduler_lock.word && owners[task_index(t)].bound);
    if(failure==REGISTRY)return false;
    list_add_tail(&t->registry_list,&g_all_tasks);t->registry_registered=1;return true;
}
static bool registry_remove_locked(task_t *t)
{ CHECK(g_scheduler_lock.word && t->registry_registered);list_del(&t->registry_list);list_init(&t->registry_list);t->registry_registered=0;return true; }
#endif
static bool enqueue_task_locked(task_t *t)
{ CHECK(g_scheduler_lock.word && t->registry_registered);if(failure==QUEUE)return false;t->queue_membership=TASK_QUEUE_RUNQ_NORMAL;return true; }
static uint8_t task_is_current_locked(task_t *t,uint32_t *cpu)
{ (void)t;if(cpu)*cpu=0;return current; }
uint64_t timer_get_uptime_ms(void) { return 10000; }
static uint64_t clock_monotonic_ns(void) { return 10000000000ULL; }

/* Queue/class admission are explicit controlled seams in this stack-service
 * suite. The real queue/validator algorithms have their own threaded tests. */
bool cpu_local_current_slot(cpu_slot_t *out)
{ CHECK(!host_if);*out=0;return true; }
/* The only CPU has completed its handoff. Placement, including both
 * creation checks, comes from the extracted scheduler implementation. */
bool scheduler_is_started(void) { return true; }
bool scheduler_cpu_bootstrap_handoff_complete(cpu_slot_t slot) { return slot==0; }
bool scheduler_cpu_irq_preemption_enabled(cpu_slot_t slot) { return slot==0; }
bool irq_bootstrap_cpu_irq_ready(cpu_slot_t slot) { return slot==0; }
bool irq_is_enabled(void) { return host_if; }
static cpu_slot_t cpu_local_slot_raw(void) { CHECK(!host_if);return 0; }
static void scheduler_coordination_lock(void)
{ CHECK(!registry_held);spin_lock(&g_scheduler_lock); }
static void scheduler_coordination_unlock(void)
{ CHECK(!registry_held);spin_unlock(&g_scheduler_lock); }
static irq_flags_t scheduler_coordination_irqsave(void)
{ irq_flags_t flags=irq_save();scheduler_coordination_lock();return flags; }
static void scheduler_coordination_irqrestore(irq_flags_t flags)
{ scheduler_coordination_unlock();irq_restore(flags); }
static void scheduler_runqueue_require(scheduler_runqueue_result_t result)
{ CHECK(result==SCHED_RUNQ_OK); }
scheduler_runqueue_result_t scheduler_runqueue_enter(scheduler_runqueue_t *queue,bool nonblocking,
                                                       scheduler_runqueue_guard_t *out)
{
    CHECK(!host_if && !nonblocking && !registry_held && !g_scheduler_lock.word &&
          queue==&g_scheduler_cpus[0].runqueue && !queue->lock.word && queue->initialized);
    queue->lock.word=SPINLOCK_HELD;*out=(scheduler_runqueue_guard_t){.queue=queue,.active=1};return SCHED_RUNQ_OK;
}
scheduler_runqueue_result_t scheduler_runqueue_leave(scheduler_runqueue_guard_t *guard)
{
    CHECK(!host_if && !registry_held && !g_scheduler_lock.word && guard->active && guard->queue->lock.word);
    guard->queue->lock.word=0;guard->active=0;return SCHED_RUNQ_OK;
}
scheduler_runqueue_result_t scheduler_runqueue_bind_private(scheduler_runqueue_t *queue,task_t *task)
{
    CHECK(queue->lock.word && task->state_lock.word && !task->registry_registered && !task->runqueue_generation);
    task->runqueue_slot=queue->slot;task->runqueue_generation=1;return SCHED_RUNQ_OK;
}
static scheduler_runqueue_t *scheduler_task_queue(task_t *task)
{
    CHECK(task->state_lock.word && task->runqueue_slot==0 && task->runqueue_generation);
    return &g_scheduler_cpus[0].runqueue;
}
task_state_result_t task_state_read_enter(task_t *task,task_handle_t handle,bool nonblocking,task_state_guard_t *out)
{ return task_state_enter(task,handle,nonblocking,out); }

/* This stack-service fixture starts no observation session. It links the real
 * workspace admission and extracted scheduler hook; an unexpected active
 * capture is rejected rather than replaced with fabricated snapshot data. */
static task_observation_cut_t g_task_observation_cut;
static task_observation_status_t scheduler_fill_observation_locked(task_observation_row_t *out,
    void *context)
{ (void)out;(void)context;CHECK(false);return TASK_OBSERVE_INVALID; }

uint32_t task_registry_population(task_id_t *last)
{
    struct list_head *node;uint32_t count=0;
    *last=0;
    list_for_each(node,&g_all_tasks) { *last=list_entry(node,task_t,registry_list)->id;++count; }
    return count;
}
bool task_registry_after(task_id_t *after,task_id_t limit,task_handle_t *out)
{
    struct list_head *node;
    list_for_each(node,&g_all_tasks) {
        task_t *t=list_entry(node,task_t,registry_list);
        if(t->id>*after && t->id<=limit) {
            *after=t->id;*out=(task_handle_t){t->id,t->lifecycle_generation};return true;
        }
    }
    return false;
}
bool task_registry_counts(task_t *t,uint32_t *refs,uint64_t *gets,uint64_t *puts)
{
    CHECK(registry_held && !gets && !puts);
    *refs=t->registry_references;
    return t->registry_ref_acquires-t->registry_ref_releases==*refs;
}

/* Generated by the host runner from exactly these production functions. */
#define ksnprintf snprintf
#include "stack-scheduler-extracted.h"
#undef ksnprintf

static unsigned reap_and_drain(void)
{
    uint64_t before=scheduler_pending_release_bytes();
    unsigned count=scheduler_reap_zombies(3000);
    CHECK(host_if && !registry_held && g_reaper_stats.retired_pending==count);
    CHECK(scheduler_pending_release_bytes()==before);
    rcu_host_drain();
    CHECK(scheduler_pending_release_bytes()==before-count*(sizeof(task_t)+STACK_SIZE));
    return count;
}

static task_create_options_t options(void)
{ return (task_create_options_t){.name="owned-worker",.task_class=TASK_CLASS_NORMAL,.flags=TASK_FLAG_SYSTEM}; }
static void reset(void)
{
    /* Every fixture is a new boot, including after a terminal longjmp. */
    online=parked=warned=false;announced=requested=completed=reservations=cursor=0;
    memset(readers,0,sizeof(readers));memset(queues,0,sizeof(queues));
    memset(retirements,0,sizeof(retirements));
    CHECK(rcu_host_boot(1));
    memset(g_scheduler_cpus,0,sizeof(g_scheduler_cpus));g_scheduler_cpus[0].initialized=true;g_scheduler_cpus[0].online=true;g_scheduler_cpus[0].runqueue.initialized=1;
    ++cases;memset(tasks,0,sizeof(tasks));memset(owners,0,sizeof(owners));memset(payloads,0xcc,sizeof(payloads));
#ifdef HOBBYOS_REGISTRY_ACCOUNTING_ADAPTER
    registry_held=false;
#endif
    memset(&g_scheduler_lock,0,sizeof(g_scheduler_lock));memset(&g_reaper_stats,0,sizeof(g_reaper_stats));
    scheduler_publish_pending_release();
    CHECK(scheduler_pending_release_bytes()==0);
    memset(g_test_reap_hold_ids,0,sizeof(g_test_reap_hold_ids));list_init(&g_all_tasks);
    allocated=freed=discarded=retired=published=0;g_next_task_id=41;g_next_lifecycle_generation=73;
    g_test_hold_next_ready=g_test_hold_next_reap=0;g_test_quiet_lifecycle=1;host_if=true;
    current=mutate_after_claim=expected_panic=false;failure=NONE;panic_reason=NULL;
}
static void create_ok(void)
{
    task_create_options_t opt=options();task_handle_t out;
    CHECK(thread_create_ex_handle(entry,(void *)(uintptr_t)0x12340,&opt,&out));
    task_t *t=&tasks[allocated-1];CHECK(out.id==t->id && out.lifecycle_generation==t->lifecycle_generation && owners[allocated-1].published);
    CHECK(t->runqueue_slot==0 && task_affinity_allows(&t->affinity,0));
    CHECK(t->kernel_stack_bytes==16384 && t->kernel_stack_guard_bytes==512 && t->kernel_stack_low_watermark==15872);
    CHECK(t->kernel_stack_canary==HOBBYOS_KERNEL_STACK_CANARY && scheduler_task_stack_guard_ok(t) && scheduler_task_stack_rsp_in_bounds(t));
    CHECK(t->rsp==(uintptr_t)t->stack_base+16384-7*8 && !(t->rsp&7));
    const uint64_t *sp=(void *)(uintptr_t)t->rsp;
    CHECK(sp[0]==0 && sp[1]==0 && sp[2]==0x12340 && sp[3]==(uintptr_t)entry && sp[4]==0 && sp[5]==0 && sp[6]==(uintptr_t)thread_wrapper);
    for(unsigned i=0;i<16384-56;++i)CHECK(((unsigned char *)t->stack_base)[i]==0xa5);
}
static void zombie(task_t *t)
{
    CHECK(t->state!=TASK_ZOMBIE);++g_reaper_stats.current_zombies;
    scheduler_publish_pending_release();
    CHECK(scheduler_pending_release_bytes()==g_reaper_stats.current_zombies*(sizeof(task_t)+STACK_SIZE));
    t->state=TASK_ZOMBIE;t->queue_membership=TASK_QUEUE_NONE;
    t->exit_started=t->cleanup_started=t->cleanup_done=t->lifecycle_notify_started=t->lifecycle_notify_completed=1;
    t->exit_reason=TASK_EXIT_NORMAL;t->zombie_generation=9;
    t->exit_started_ns=1000;t->cleanup_completed_ns=2000;t->zombie_entered_ns=3000;t->zombie_since_ms=4;
}
static void creation_failures(void)
{
    for(enum failure f=TASK_ALLOC;f<=QUEUE;++f)for(unsigned irq=0;irq<2;++irq){
        reset();failure=f;host_if=irq;task_create_options_t opt=options();opt.test_reap_hold=1;task_handle_t out={9,9};
        CHECK(!thread_create_ex_handle(entry,NULL,&opt,&out));CHECK(!out.id && !out.lifecycle_generation);
        CHECK(!published && !g_scheduler_lock.word && host_if==irq && list_empty(&g_all_tasks));
        CHECK(freed==allocated && discarded==(f>STACK_ALLOC));
        for(unsigned i=0;i<TEST_REAP_HOLD_MAX;++i)CHECK(!g_test_reap_hold_ids[i]);
    }
    for(unsigned which=0;which<3;++which){
        reset();task_create_options_t opt=options();opt.test_reap_hold=1;task_handle_t out;
        if(which==0)g_next_task_id=0;else if(which==1)g_next_lifecycle_generation=0;
        else for(unsigned i=0;i<TEST_REAP_HOLD_MAX;++i)g_test_reap_hold_ids[i]=100+i;
        CHECK(!thread_create_ex_handle(entry,NULL,&opt,&out));CHECK(freed==1 && discarded==1 && !published && host_if);
    }
    reset();failure=PUBLISH;expected_panic=true;task_create_options_t opt=options();task_handle_t out;
    if(!setjmp(panic_return)){thread_create_ex_handle(entry,NULL,&opt,&out);CHECK(false);}
    CHECK(strstr(panic_reason,"publication") && !freed && !discarded && !published);
    reset();g_next_task_id=UINT64_MAX;g_next_lifecycle_generation=UINT64_MAX;create_ok();
    CHECK(!g_next_task_id && !g_next_lifecycle_generation);CHECK(!thread_create_ex_handle(entry,NULL,&opt,&out));
    CHECK(owners[0].published && !owners[0].released && freed==1 && discarded==1);
}
static void reaper_decisions(void)
{
    reset();for(unsigned i=0;i<17;++i){create_ok();zombie(&tasks[i]);}
    CHECK(reap_and_drain()==16 && retired==16 && freed==16 && g_reaper_stats.reaped==16);
    CHECK(tasks[16].registry_registered && !owners[16].released && !g_reaper_stats.free_inflight);
    CHECK(reap_and_drain()==1 && retired==17 && freed==17 && host_if && list_empty(&g_all_tasks));
    for(unsigned which=0;which<5;++which){
        reset();create_ok();zombie(&tasks[0]);task_t *t=&tasks[0];
        if(which==0){t->on_cpu=1;t->current_cpu_slot=2;}else if(which==1)current=true;
        else if(which==2){t->task_wake_timer_refs=t->timer_ref_acquires=1;}
        else if(which==3)g_test_reap_hold_ids[0]=t->id;else t->zombie_since_ms=9999;
        CHECK(!reap_and_drain() && !retired && !freed && t->registry_registered && host_if);
    }
    for(unsigned which=0;which<5;++which){
        reset();create_ok();zombie(&tasks[0]);task_t *t=&tasks[0];expected_panic=true;
        if(which==0)payloads[0][511]=0;else if(which==1)t->rsp=(uintptr_t)t->stack_base+511;
        else if(which==2)t->cleanup_done=0;else if(which==3)mutate_after_claim=true;else failure=RETIRE;
        if(!setjmp(panic_return)){reap_and_drain();CHECK(false);}
        CHECK(!retired && !freed && !owners[0].released && !g_scheduler_lock.word && host_if);
        CHECK(strstr(panic_reason,which<3?"structural":which==3?"claimed invariant":"quarantined"));
        if(which==4)CHECK(g_reaper_stats.free_inflight==1 && !g_reaper_stats.reaped);
    }
}
int main(void)
{
    creation_failures();reaper_decisions();CHECK(cases==26 && checks>300000);
#ifdef HOBBYOS_REGISTRY_ACCOUNTING_ADAPTER
    reset();create_ok();zombie(&tasks[0]);
    tasks[0].registry_references=1;tasks[0].registry_ref_acquires=1;
    CHECK(!reap_and_drain() && !retired && !freed && tasks[0].registry_registered);
    CHECK(g_reaper_stats.deferred_registry_ref==1 && !g_reaper_stats.deferred_structural);
    tasks[0].registry_references=0;
#ifdef HOBBYOS_TASK_STATE_ADAPTER
    /* The actual reaper acquired and released its own observation reference.
     * Release only the fixture's remaining external reference. */
    ++tasks[0].registry_ref_releases;
#else
    tasks[0].registry_ref_releases=1;
#endif
    CHECK(reap_and_drain()==1 && retired==1 && freed==1);
    reset();create_ok();zombie(&tasks[0]);tasks[0].registry_ref_acquires=1;expected_panic=true;
    if(!setjmp(panic_return)){reap_and_drain();CHECK(false);}
    CHECK(strstr(panic_reason,"structural") && !retired && !freed && !registry_held && !g_scheduler_lock.word);
    CHECK(cases==28);
#ifdef HOBBYOS_TASK_STATE_ADAPTER
    puts("STACK_SCHEDULER_HOST status=PASS source_adapters=2 cases=28 capacity=16384 canary=512 privileged_boundaries=HOSTED registry_boundary=HOSTED state_boundary=HOSTED queue_boundary=HOSTED");return 0;
#else
    puts("STACK_SCHEDULER_HOST status=PASS source_adapters=2 cases=28 capacity=16384 canary=512 privileged_boundaries=HOSTED registry_boundary=HOSTED");return 0;
#endif
#else
    puts("STACK_SCHEDULER_HOST status=PASS source_adapters=2 cases=26 capacity=16384 canary=512 privileged_boundaries=HOSTED");return 0;
#endif
}
