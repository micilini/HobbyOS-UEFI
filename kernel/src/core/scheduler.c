#include "../smp/cpu_local.h"
#include "scheduler.h"
#include "scheduler_accounting.h"
#ifdef HOBBYOS_INPUT_TIMING
#include "input_intervals.h"
#endif
#include "task_registry.h"
#include "rcu_internal.h"
#include "task_state.h"
#include "scheduler_selection.h"
#include "scheduler_balance.h"
#include "scheduler_numa.h"
#include "scheduler_runqueue.h"
#include "reschedule_ipi.h"
#include "remote_wake.h"
#include "irq_bootstrap.h"
#if defined(HOBBYOS_IRQ_LATENCY) && HOBBYOS_IRQ_LATENCY
#include "irq_latency_boundary.h"
#endif
#include "task_observation.h"
#include "task_observation_cut.h"
#ifdef HOBBYOS_SELFTEST
#include "scheduler_runqueue_test.h"
#include "scheduler_balance_test.h"
#include "numa_scheduler_test.h"
balance_trace_t g_balance_trace;
#include "reschedule_ipi_test.h"
#include "remote_wake_test.h"
#endif
#include "preempt.h"
#include "concurrency_measurement.h"
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
static cpu_slot_t current_cpu_slot_pinned_or_panic(void);
#endif
#include "../memory/kernel_stack.h"
#include "task.h"
#include "spinlock.h"
#include "../memory/heap.h"
#include "../graphics/console.h"
#include "../libc/string.h"
#include "../libc/memory.h"
#include "timers.h"
#include "../apic/lapic.h"
#include "../smp/smp_topology.h"
#include "../smp/cpu_limits.h"
#include "../smp/smp_boot.h"

#include "panic.h"
#include "../drivers/serial.h"
#include "interrupts.h"
#include "interrupt_context.h"
#include "clock.h"
#include "task_lifecycle.h"

#include <stdint.h>

#define STACK_SIZE HOBBYOS_KERNEL_STACK_SIZE
#define TASK_REAPER_BATCH_MAX 16u
#define TASK_REAPER_DEFAULT_GRACE_MS 3000u
#define TASK_REAPER_PERIOD_MS 2000u
#define TASK_REAP_EXPECTED_MASK ((uint64_t)TASK_REAP_DEFER_TEST_HOLD|TASK_REAP_DEFER_ON_CPU|TASK_REAP_DEFER_CURRENT|TASK_REAP_DEFER_TIMER_REFS|TASK_REAP_DEFER_REGISTRY_REFS)
#define TASK_REAP_POLICY_MASK ((uint64_t)TASK_REAP_DEFER_GRACE)

extern void thread_wrapper(void);

static spinlock_t g_scheduler_lock = SPINLOCK_INITIALIZER(LOCK_CLASS_SCHEDULER);
static task_observation_cut_t g_task_observation_cut;
static void scheduler_observe_before_write(task_t *task);
static bool scheduler_try_observe_selection(task_t *prev, task_t *next);
/* Transitional authority: class admission, shared wait links and coupled
 * lifecycle statistics. Ordinary queue ownership is in each CPU's Q. */
static uint32_t g_coordination_owner = TASK_CPU_SLOT_NONE;
static uint64_t g_interactive_available, g_interactive_assigned;
static scheduler_wake_stats_t g_wake_stats;
static uint32_t g_scheduler_online_count;
static scheduler_balance_t g_balance[HOBBYOS_MAX_CPUS];
static const numa_plan_t *g_scheduler_numa;

bool scheduler_numa_publish_boot(const numa_plan_t *plan)
{
    if (irq_is_enabled() || scheduler_is_started() || g_scheduler_numa ||
        !plan || !plan->source || plan->inputs.cpus!=g_cpu_count) return false;
    g_scheduler_numa=plan;
    return true;
}
#if __STDC_HOSTED__
static scheduler_placement_t g_placement[HOBBYOS_MAX_CPUS];
#else
#include "../smp/boot_storage.h"
static scheduler_placement_t *g_placement;
#endif
/* S counts READY members that cannot serve each destination separately
 * from the exact global availability and pending authorities. */
static uint32_t g_class_excluded[HOBBYOS_MAX_CPUS];
static task_kill_stats_t g_kill_stats;
#define TEST_REAP_HOLD_MAX 16
static task_id_t g_test_reap_hold_ids[TEST_REAP_HOLD_MAX];
static uint8_t g_test_hold_next_ready;
static uint8_t g_test_hold_next_reap;
static uint8_t g_test_quiet_lifecycle;
static uint32_t g_test_finish_failure;
#ifdef HOBBYOS_SELFTEST
static task_handle_t g_test_state_fault_owner;
static scheduler_task_state_fault_t g_test_state_fault;
#endif
static volatile uint8_t g_test_hold_next_zombie_on_cpu,g_test_release_zombie_on_cpu;

typedef enum
{
    SCHEDULER_BOOT_UNINITIALIZED = 0,
    SCHEDULER_BOOT_GLOBAL_READY,
    SCHEDULER_BOOT_STARTED
} scheduler_boot_state_t;

typedef struct
{
    task_t *prev;
    task_t *next;
    uint64_t sequence;
    uint64_t started_count;
    uint64_t finished_count;
    cpu_slot_t expected_slot;
    uint32_t owner_apic_id;
    task_id_t executing_task_id;
    uint8_t active;
    task_state_pair_t state_pair;
    scheduler_runqueue_guard_t queue_guard;
#if HOBBYOS_LOCK_VALIDATOR
    lock_runqueue_handoff_t lock_transfer;
#endif
} scheduler_switch_handoff_t;

typedef struct scheduler_cpu_state
{
    cpu_slot_t slot;
    uint32_t apic_id;
    scheduler_runqueue_t runqueue;
    uint32_t interactive_available;
    uint32_t excluded[HOBBYOS_MAX_CPUS], restricted;
    uint8_t idle_offer;
    uint8_t interactive_assignment;
    /* S partitions pending deliveries by destination. A service request
     * owns no task. Only the destination settles it under S. */
    uint32_t interactive_arrivals;
    uint64_t class_requested, class_settled;
    task_t *current;
    task_t *idle;
    uint8_t initialized;
    uint8_t timer_ready;
    uint8_t online;
    uint8_t bootstrap_attached;
    uint8_t handoff_complete;
    uint8_t irq_preemption_enabled;
    uint64_t early_preemption_attempts;
    scheduler_accounting_t accounting;
    uint64_t pending_ticks;
    uint64_t received_ticks;
    uint64_t charged_ticks;
    uint64_t deferred_ticks;
    uint64_t deferred_checks;
    uint64_t deferred_misses;
    reschedule_ipi_t notification;
    remote_wake_queue_t inbox;
    uint8_t resident_interactive;
    scheduler_switch_handoff_t handoff;
    scheduler_selection_t selection;
    /* A current task can be prepared for wait or terminal exit before the
     * bounded selector reacquires its two state locks. Local Q protects it. */
    task_handle_t transition_owner;
    uint64_t transition_wait_generation;
    uint8_t transition_kind;
#ifdef HOBBYOS_SELFTEST
    uint64_t test_accounting_ticks, test_queue_try_misses, test_state_try_misses;
    reschedule_publication_t test_ipi_publication;
    bool test_double_state_finish;
#endif
} scheduler_cpu_state_t;

typedef enum {
    PROBE_EMPTY, PROBE_INELIGIBLE, PROBE_BUSY, PROBE_FOUND
} scheduler_probe_result_t;

typedef struct {
    scheduler_runqueue_pair_t queues;
    task_state_pair_t states;
    task_registry_reference_t reference;
    scheduler_runqueue_t *source;
    task_t *next;
    uint64_t sequence;
    scheduler_selection_rank_t rank;
    uint32_t slot;
    uint8_t reserved, try_only, admission_refused, busy, coordinated, idle_observation, idle_pull;
    scheduler_probe_result_t outcome;
} scheduler_dispatch_t;

static scheduler_cpu_state_t g_scheduler_cpus[HOBBYOS_MAX_CPUS];
static remote_wake_cell_t g_wake_cells[STACK_TASK_SLOTS];

static bool scheduler_coordination_owned(void)
{
    cpu_slot_t slot;
    return !irq_is_enabled() && preempt_count() && cpu_local_current_slot(&slot) &&
        __atomic_load_n(&g_coordination_owner,__ATOMIC_ACQUIRE)==slot;
}

static void scheduler_coordination_lock(void)
{
    if (irq_is_enabled() || scheduler_coordination_owned())
        kpanic("SCHED: invalid coordination admission");
    spin_lock(&g_scheduler_lock);
    cpu_slot_t slot;
    if (!cpu_local_current_slot(&slot) || slot>=HOBBYOS_MAX_CPUS)
        kpanic("SCHED: coordination owner has no CPU identity");
    __atomic_store_n(&g_coordination_owner,slot,__ATOMIC_RELEASE);
}

static bool scheduler_coordination_trylock(void)
{
    if (irq_is_enabled()) kpanic("SCHED: coordination try requires IRQ exclusion");
    if (!spin_trylock(&g_scheduler_lock)) return false;
    cpu_slot_t slot;
    if (!cpu_local_current_slot(&slot) || slot>=HOBBYOS_MAX_CPUS)
        kpanic("SCHED: coordination owner has no CPU identity");
    __atomic_store_n(&g_coordination_owner,slot,__ATOMIC_RELEASE);
    return true;
}

static void scheduler_coordination_unlock(void)
{
    if (!scheduler_coordination_owned()) kpanic("SCHED: coordination release without ownership");
    __atomic_store_n(&g_coordination_owner,TASK_CPU_SLOT_NONE,__ATOMIC_RELEASE);
    spin_unlock(&g_scheduler_lock);
}

static irq_flags_t scheduler_coordination_irqsave(void)
{
    irq_flags_t flags=irq_save();scheduler_coordination_lock();return flags;
}

static void scheduler_coordination_irqrestore(irq_flags_t flags)
{
    scheduler_coordination_unlock();irq_restore(flags);
}

static void scheduler_runqueue_require(scheduler_runqueue_result_t result)
{
    if (result!=SCHED_RUNQ_OK) kpanic("SCHED: runqueue ownership protocol violation");
}

static scheduler_runqueue_t *scheduler_task_queue(const task_t *task)
{
    if (!task || !task->runqueue_generation || task->runqueue_slot>=g_cpu_count ||
        !g_scheduler_cpus[task->runqueue_slot].runqueue.initialized)
        kpanic("SCHED: task has no execution domain");
    return &g_scheduler_cpus[task->runqueue_slot].runqueue;
}

uint16_t scheduler_heap_owner_pinned(uint32_t slot)
{
    /* The allocator pins this CPU before reading its cache slot. Only copy
     * the immutable identity of an executing thread. An interrupt borrows
     * that thread's CPU and must not charge its allocations to the thread. */
    if (slot >= HOBBYOS_MAX_CPUS || irq_is_enabled() ||
        !cpu_local_runtime_ready() || !scheduler_is_started())
        return 0;
    cpu_local_t *local = cpu_local_self_raw();
    scheduler_cpu_state_t *cpu = &g_scheduler_cpus[slot];
    interrupt_cpu_snapshot_t context;
    if (local->slot != slot || local->scheduler != cpu || local->exception_depth ||
        !__atomic_load_n(&cpu->initialized, __ATOMIC_ACQUIRE) || cpu->handoff.active ||
        !interrupt_context_snapshot(slot, &context) || context.depth || context.preempt_epilogue)
        return 0;
    const task_t *task = cpu->current;
    if (!task || (task->flags & TASK_FLAG_IDLE) || !task->id || !task->lifecycle_generation ||
        !task->stack_owner.generation || task->stack_owner.slot - STACK_CPU_SLOTS >= STACK_TASK_SLOTS)
        return 0;
    return heap_owner_token(task->id, task->lifecycle_generation);
}

#if HOBBYOS_LOCK_VALIDATOR
static uint8_t g_lock_identity_ready[HOBBYOS_MAX_CPUS];
void scheduler_lock_validator_identity(uint32_t slot, uint64_t *task, uint64_t *lifecycle)
{
    /* Local IRQ masking and the caller's preemption reference protect this
     * current-task lifetime. Bootstrap has no published task identity yet. */
    *task=0;*lifecycle=0;
    if (slot<HOBBYOS_MAX_CPUS && g_lock_identity_ready[slot] && g_scheduler_cpus[slot].initialized &&
        g_scheduler_cpus[slot].current) {
        *task=g_scheduler_cpus[slot].current->id;
        *lifecycle=g_scheduler_cpus[slot].current->lifecycle_generation;
    }
}
#endif
#ifdef HOBBYOS_SELFTEST
static task_handle_t g_preempt_watch_task;
static scheduler_preempt_event_t g_preempt_watch_event;
idle_pull_observation_t g_idle_pull_observation;

static bool scheduler_idle_test_target(cpu_slot_t slot)
{
    return __atomic_load_n(&g_idle_pull_observation.target_plus_one,__ATOMIC_ACQUIRE)==slot+1;
}
static uint32_t g_preempt_switch_reason[HOBBYOS_MAX_CPUS];
static uint32_t g_external_reschedule_reason[HOBBYOS_MAX_CPUS];

bool scheduler_preempt_sample(scheduler_preempt_sample_t *out)
{
    if (!out || irq_is_enabled() || !cpu_local_runtime_ready()) return false;
    cpu_local_t *local = cpu_local_self_raw();
    scheduler_cpu_state_t *cpu = &g_scheduler_cpus[local->slot];
    if (!cpu->current || !cpu->initialized) return false;
    *out = (scheduler_preempt_sample_t){.task=cpu->current->id,
        .lifecycle=cpu->current->lifecycle_generation, .sequence=cpu->handoff.sequence,
        .received=cpu->received_ticks, .charged=cpu->charged_ticks,
        .pending=cpu->pending_ticks, .deferred_ticks=cpu->deferred_ticks,
        .deferred_checks=cpu->deferred_checks, .deferred_misses=cpu->deferred_misses,
        .slot=local->slot,
        .apic=local->apic_id, .count=local->preempt_count,
        .need_resched=local->need_resched, .quantum=cpu->current->quantum};
    return true;
}

bool scheduler_preempt_watch(task_handle_t task)
{
    irq_flags_t flags = scheduler_coordination_irqsave();
    bool available = !g_preempt_watch_task.id;
    if (available) {
        g_preempt_watch_event = (scheduler_preempt_event_t){0};
        g_preempt_watch_task = task;
    }
    scheduler_coordination_irqrestore( flags);
    return available && task.id && task.lifecycle_generation;
}

bool scheduler_preempt_watch_result(scheduler_preempt_event_t *out, bool finish)
{
    if (!out) return false;
    irq_flags_t flags = scheduler_coordination_irqsave();
    *out = g_preempt_watch_event;
    if (finish) g_preempt_watch_task = TASK_HANDLE_INVALID;
    scheduler_coordination_irqrestore( flags);
    return out->sequence != 0;
}

bool scheduler_preempt_test_hold(uint32_t *entered, const uint32_t *release,
                                 uint64_t deadline_ms, cpu_slot_t target)
{
    if (!entered || !release || preempt_count() || !irq_is_enabled()) return false;
    irq_flags_t flags=irq_save();scheduler_runqueue_guard_t queue;
    if(target>=g_cpu_count || target==cpu_local_slot_raw()) {irq_restore(flags);return false;}
    scheduler_runqueue_require(scheduler_runqueue_enter(&g_scheduler_cpus[target].runqueue,false,&queue));
    bool ok=preempt_count()==1 && !irq_is_enabled();
    __atomic_store_n(entered,1,__ATOMIC_RELEASE);
    while (!__atomic_load_n(release,__ATOMIC_ACQUIRE) &&
           clock_monotonic_ms()<deadline_ms) spin_cpu_relax();
    ok=ok && __atomic_load_n(release,__ATOMIC_ACQUIRE) && preempt_count()==1;
    scheduler_runqueue_require(scheduler_runqueue_leave(&queue));irq_restore(flags);
    return ok;
}
#endif
static volatile scheduler_boot_state_t g_scheduler_boot_state = SCHEDULER_BOOT_UNINITIALIZED;

static uint64_t g_next_zombie_generation = 1;
static task_reaper_stats_t g_reaper_stats;
static uint64_t g_pending_release_bytes;

/* The coordination lock serializes changes after boot. A successful claim
 * transfers one zombie to free_inflight, leaving the sum unchanged until
 * the retirement callback returns both the stack and the task object. */
static void scheduler_publish_pending_release(void)
{
    uint64_t tasks = g_reaper_stats.current_zombies + g_reaper_stats.free_inflight;
    __atomic_store_n(&g_pending_release_bytes, tasks * (sizeof(task_t) + STACK_SIZE),
                     __ATOMIC_RELEASE);
}

uint64_t scheduler_pending_release_bytes(void)
{
    return __atomic_load_n(&g_pending_release_bytes, __ATOMIC_ACQUIRE);
}

static uint64_t g_waits_prepared, g_waits_committed, g_waits_aborted;
static uint64_t g_waits_preblock_cancelled, g_waits_prepare_errors;
static scheduler_test_preblock_negative_t g_preblock_negative;
static uint64_t g_wakes_signal, g_wakes_timeout, g_wakes_cancelled, g_stale_wakes;

static uint64_t g_handoff_failures;
static uint64_t g_duplicate_current_failures;
static uint64_t g_stale_cpu_slot_entries;
static uint64_t g_pinned_current_mismatches;
static uint64_t g_finish_wrong_cpu;
static uint64_t g_finish_sequence_mismatch;
static uint64_t g_runqueue_on_cpu_failures;
static uint64_t g_finish_without_pending;
static uint64_t g_pending_overwrite;
static uint8_t g_reaper_negative_reported;
static void scheduler_account_local(uint64_t now_ns);
static void scheduler_account_require(scheduler_accounting_result_t result);
static task_t *current_task_pinned(cpu_slot_t slot);
static bool scheduler_current_state_valid_locked(const scheduler_cpu_state_t *, const task_t *);

#define TASK_ID_DECIMAL_MAX_DIGITS 20u
#define TASK_ID_DECIMAL_BUFFER_SIZE (TASK_ID_DECIMAL_MAX_DIGITS + 1u)

static uint32_t sched_u64_format_decimal(uint64_t value, char *out, uint32_t out_size)
{
    if (!out || out_size == 0)
        return 0;

    char reversed[TASK_ID_DECIMAL_MAX_DIGITS];
    uint32_t digits = 0;
    do
    {
        reversed[digits++] = (char)(48u + (value % 10u));
        value /= 10u;
    } while (value != 0);

    if (out_size <= digits)
    {
        out[0] = 0;
        return 0;
    }

    for (uint32_t i = 0; i < digits; i++)
        out[i] = reversed[digits - 1u - i];
    out[digits] = 0;
    return digits;
}

static void sched_serial_dec(uint64_t value)
{
    char buffer[TASK_ID_DECIMAL_BUFFER_SIZE];
    if (sched_u64_format_decimal(value, buffer, sizeof(buffer)) != 0)
        serial_write_all(buffer);
}

static void sched_copy_name(char *dst, uint32_t dst_size, const char *src)
{
    if (!dst || dst_size == 0)
        return;

    uint32_t i = 0;
    if (src)
    {
        while (src[i] && i < (dst_size - 1))
        {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

static void sched_make_default_name(char *dst, uint32_t dst_size, task_id_t tid)
{
    if (!dst || dst_size == 0)
        return;

    char tmp[21];
    int n = 0;

    if (tid == 0)
    {
        tmp[n++] = '0';
    }
    else
    {
        task_id_t v = tid;
        while (v > 0 && n < (int)sizeof(tmp))
        {
            tmp[n++] = (char)('0' + (v % 10));
            v /= 10;
        }
    }

    const char *prefix = "kthread-";
    uint32_t p = 0;
    while (prefix[p] && p < (dst_size - 1))
    {
        dst[p] = prefix[p];
        p++;
    }

    while (n > 0 && p < (dst_size - 1))
    {
        dst[p++] = tmp[--n];
    }

    dst[p] = '\0';
}

static void sched_make_idle_name(char *dst, uint32_t dst_size, cpu_slot_t slot)
{
    if (!dst || dst_size == 0)
        return;
    sched_copy_name(dst, dst_size, "idle/cpu");
    uint32_t used = 0;
    while (used < dst_size && dst[used])
        used++;
    char digits[10];
    uint32_t count = 0;
    do
    {
        digits[count++] = (char)('0' + (slot % 10u));
        slot /= 10u;
    } while (slot && count < sizeof(digits));
    while (count && used < dst_size - 1)
        dst[used++] = digits[--count];
    dst[used] = '\0';
}

static task_t *create_idle_task(cpu_slot_t slot)
{
    task_t *idle = (task_t *)kmalloc_shared(sizeof(task_t));
    if (!idle)
        return NULL;

    memset(idle, 0, sizeof(task_t));

    idle->id = TASK_ID_INVALID;
    idle->lifecycle_generation = 0;
    idle->state = TASK_RUNNING;
    idle->on_cpu = 1;
    idle->current_cpu_slot = slot;
    idle->stack_base = NULL;
    idle->rsp = 0;

    idle->kernel_stack_bytes = 0;
    idle->kernel_ctx_bytes_est = 0;

    idle->quantum = DEFAULT_QUANTUM;
    idle->quantum_default = DEFAULT_QUANTUM;
    idle->task_class = TASK_CLASS_NORMAL;
    idle->flags = TASK_FLAG_IDLE | TASK_FLAG_SYSTEM | TASK_FLAG_KILL_PROTECTED;
    idle->kill_pending = 0;
    idle->zombie_since_ms = 0;

    idle->runtime_ns_total = 0;
    idle->schedule_count = 0;
    idle->last_cpu_slot = slot;
    idle->affinity.restricted=true;
    if (!task_mask_add(&idle->affinity.allowed,slot)) kpanic("SCHED: invalid idle affinity");

    list_init(&idle->list);
    list_init(&idle->registry_list);
    idle->queue_membership = TASK_QUEUE_NONE;
    idle->registry_registered = 0;
    return idle;
}









static void scheduler_registry_require(task_registry_result_t result)
{
    if (result == TASK_REGISTRY_OK) return;
    if (result == TASK_REGISTRY_OVERFLOW) kpanic("TASK: registry counter overflow");
    if (result == TASK_REGISTRY_NOT_HELD) kpanic("TASK: registry access without guard");
    if (result == TASK_REGISTRY_REFERENCED) kpanic("TASK: registry removal with references");
    kpanic("TASK: registry protocol violation");
}

static task_registry_guard_t scheduler_registry_enter(void)
{
    task_registry_guard_t guard;
    scheduler_registry_require(task_registry_enter(&guard));
    return guard;
}

static void scheduler_registry_leave(task_registry_guard_t *guard)
{
    scheduler_registry_require(task_registry_leave(guard));
}

/* A locked view never escapes the guard. Mutable consumers also hold the
 * scheduler lock; a lookup that leaves this scope must acquire a reference. */
static task_t *scheduler_registry_find(const task_registry_guard_t *guard, task_id_t id)
{
    struct list_head *head=task_registry_head(guard), *node;
    if (!head) kpanic("TASK: registry lookup without guard");
    list_for_each(node,head) {
        task_t *task=list_entry(node,task_t,registry_list);
        if (task->id==id) return task;
    }
    return NULL;
}

static task_t *scheduler_reference_id(task_id_t id, task_registry_reference_t *reference)
{
    *reference=(task_registry_reference_t){0};
    if (id==TASK_ID_INVALID) return NULL;
    task_registry_result_t result=task_registry_get_id(id,reference);
    if (result==TASK_REGISTRY_NOT_FOUND) return NULL;
    scheduler_registry_require(result);
    return reference->task;
}

static void scheduler_reference_put(task_registry_reference_t *reference)
{
    if (reference->task) scheduler_registry_require(task_registry_put(reference));
}

static task_handle_t scheduler_task_identity(const task_t *task)
{
    return (task_handle_t){task->id, task->lifecycle_generation};
}

static void scheduler_state_require(task_state_result_t result)
{
    if (result != TASK_STATE_OK) kpanic("SCHED: task state protocol violation");
}

static void scheduler_state_assert(const task_t *task)
{
    if (!task_state_owned(task)) kpanic("SCHED: task transition without state lock");
}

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

/* The caller supplies a registry reference or current/exclusive lifetime.
 * A null task is permitted for global failure statistics, without a task lock. */
static scheduler_task_transaction_t scheduler_task_enter_mode(task_t *task,
                                                               bool coordinated, bool read_only)
{
    scheduler_task_transaction_t transaction = {.flags=irq_save()};
    if (task) {
        scheduler_state_require(read_only ? task_state_read_enter(task,
            scheduler_task_identity(task), false, &transaction.state) :
            task_state_enter(task,scheduler_task_identity(task),false,&transaction.state));
        scheduler_runqueue_require(scheduler_runqueue_enter(scheduler_task_queue(task),
            false,&transaction.queue));
        if (!read_only) scheduler_observe_before_write(task);
    }
    if (coordinated) {
        scheduler_coordination_lock();transaction.coordinated=true;
    }
    return transaction;
}

static scheduler_task_transaction_t scheduler_task_enter(task_t *task)
{ return scheduler_task_enter_mode(task,false,false); }

static scheduler_task_transaction_t scheduler_task_enter_coordinated(task_t *task)
{ return scheduler_task_enter_mode(task,true,false); }

static scheduler_task_transaction_t scheduler_task_read(task_t *task)
{ return scheduler_task_enter_mode(task,false,true); }

#ifdef HOBBYOS_SELFTEST
static struct {
    task_handle_t owner;
    uint64_t deadline_ns;
    uint32_t active, phase, released, error;
} g_wake_test;

bool scheduler_wake_test_arm(task_handle_t owner, uint64_t deadline_ns)
{
    irq_flags_t flags=scheduler_coordination_irqsave();
    bool ok=owner.id && owner.lifecycle_generation && deadline_ns &&
        !__atomic_load_n(&g_wake_test.active,__ATOMIC_ACQUIRE);
    if (ok) {
        g_wake_test.owner=owner;g_wake_test.deadline_ns=deadline_ns;
        __atomic_store_n(&g_wake_test.phase,0,__ATOMIC_RELAXED);
        __atomic_store_n(&g_wake_test.released,0,__ATOMIC_RELAXED);
        __atomic_store_n(&g_wake_test.error,0,__ATOMIC_RELAXED);
        __atomic_store_n(&g_wake_test.active,1,__ATOMIC_RELEASE);
    }
    scheduler_coordination_irqrestore(flags);return ok;
}

uint32_t scheduler_wake_test_phase(void)
{ return __atomic_load_n(&g_wake_test.phase,__ATOMIC_ACQUIRE); }

uint32_t scheduler_wake_test_error(void)
{ return __atomic_load_n(&g_wake_test.error,__ATOMIC_ACQUIRE); }

void scheduler_wake_test_release(uint32_t phase)
{ __atomic_store_n(&g_wake_test.released,phase,__ATOMIC_RELEASE); }

bool scheduler_wake_test_disarm(void)
{
    /* Caller demonstrates both worker lifetimes terminal before reuse. */
    irq_flags_t flags=scheduler_coordination_irqsave();
    bool ok=__atomic_load_n(&g_wake_test.active,__ATOMIC_ACQUIRE) &&
        scheduler_wake_test_phase()==2 &&
        __atomic_load_n(&g_wake_test.released,__ATOMIC_ACQUIRE)==2 &&
        !__atomic_load_n(&g_wake_test.error,__ATOMIC_ACQUIRE);
    if (ok) __atomic_store_n(&g_wake_test.active,0,__ATOMIC_RELEASE);
    scheduler_coordination_irqrestore(flags);return ok;
}

static void scheduler_wake_test_boundary(const task_t *task, uint32_t phase)
{
    if (!__atomic_load_n(&g_wake_test.active,__ATOMIC_ACQUIRE) ||
        g_wake_test.owner.id!=task->id ||
        g_wake_test.owner.lifecycle_generation!=task->lifecycle_generation) return;
    if (irq_is_enabled() || preempt_count()) kpanic("SCHED: wake fixture boundary retains locks");
    __atomic_store_n(&g_wake_test.phase,phase,__ATOMIC_RELEASE);
    for (uint32_t attempt=0;attempt<10000000u;++attempt) {
        if (__atomic_load_n(&g_wake_test.released,__ATOMIC_ACQUIRE)>=phase) return;
        if (clock_monotonic_ns()>=g_wake_test.deadline_ns) break;
        spin_cpu_relax();
    }
    uint32_t expected=0;
    (void)__atomic_compare_exchange_n(&g_wake_test.error,&expected,phase,false,
                                      __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
}
#endif

static bool scheduler_wake_slot_online(uint32_t slot)
{
    return slot<g_cpu_count && slot<HOBBYOS_MAX_CPUS &&
        __atomic_load_n(&g_scheduler_cpus[slot].online,__ATOMIC_ACQUIRE) &&
        __atomic_load_n(&g_scheduler_cpus[slot].runqueue.initialized,__ATOMIC_ACQUIRE);
}

static uint32_t scheduler_wake_runtime_slot(void)
{
    cpu_slot_t slot;
    return !irq_is_enabled() && cpu_local_runtime_ready() &&
        cpu_local_current_slot(&slot) && scheduler_wake_slot_online(slot) ?
        slot : TASK_CPU_SLOT_NONE;
}

static bool scheduler_usable(cpu_slot_t slot)
{
    return scheduler_wake_slot_online(slot) &&
        scheduler_cpu_bootstrap_handoff_complete(slot) &&
        scheduler_cpu_irq_preemption_enabled(slot) && irq_bootstrap_cpu_irq_ready(slot);
}

/* The initial voluntary attachment is the only execution allowed before
 * interrupt release. Only the attached local CPU owns that exception. */
static bool scheduler_local_admission(cpu_slot_t slot)
{
    return scheduler_usable(slot) || (scheduler_wake_slot_online(slot) &&
        __atomic_load_n(&g_scheduler_cpus[slot].bootstrap_attached,__ATOMIC_ACQUIRE) &&
        !irq_is_enabled() && cpu_local_slot_raw()==slot);
}

static bool scheduler_eligible(const task_t *task, cpu_slot_t slot)
{
    return task_affinity_allows(&task->affinity,slot) && scheduler_usable(slot);
}

static uint32_t scheduler_memory_node(const task_t *task)
{
    if (!task || !task->lifecycle_generation ||
        task->memory_node_lifecycle!=task->lifecycle_generation) return NUMA_NODE_NONE;
#ifdef HOBBYOS_SELFTEST
    if (task->test_numa_disable) return NUMA_NODE_NONE;
#endif
    return task->memory_node;
}

static bool scheduler_memory_prefer(const task_t *task, cpu_slot_t anchor,
                                     cpu_slot_t candidate, cpu_slot_t previous)
{
    if (anchor>=g_cpu_count || candidate>=g_cpu_count || previous>=g_cpu_count ||
        candidate==anchor || previous==anchor) return false;
    const scheduler_placement_t *map=&g_placement[anchor];
    return map->count==g_cpu_count && map->level[candidate]==map->level[previous] &&
        placement_numa_better(g_scheduler_numa,scheduler_memory_node(task),candidate,previous);
}

static cpu_slot_t scheduler_creation_slot(const task_affinity_t *policy, cpu_slot_t creator)
{
    if (creator>=g_cpu_count || creator>=HOBBYOS_MAX_CPUS) return CPU_SLOT_INVALID;
    if (!scheduler_is_started())
        return g_scheduler_cpus[creator].initialized && task_affinity_allows(policy,creator)
            ? creator : CPU_SLOT_INVALID;
    if (task_affinity_allows(policy,creator) && scheduler_local_admission(creator)) return creator;
    for (cpu_slot_t slot=0;slot<g_cpu_count;++slot)
        if (task_affinity_allows(policy,slot) && scheduler_usable(slot)) return slot;
    return CPU_SLOT_INVALID;
}

/* The creator remains the first choice. Only equivalent fallback slots can
 * exchange the old ascending tie; at most N existing eligibility inspections. */
static cpu_slot_t scheduler_creation_destination(const task_t *task, cpu_slot_t creator)
{
    if (!placement_numa_active(g_scheduler_numa) || scheduler_memory_node(task)==NUMA_NODE_NONE ||
        !scheduler_is_started() || (task_affinity_allows(&task->affinity,creator) &&
                                    scheduler_local_admission(creator)))
        return scheduler_creation_slot(&task->affinity,creator);
    cpu_slot_t best=CPU_SLOT_INVALID;
    for (cpu_slot_t slot=0;slot<g_cpu_count;++slot) {
        if (!scheduler_eligible(task,slot)) continue;
        if (best==CPU_SLOT_INVALID || scheduler_memory_prefer(task,creator,slot,best)) best=slot;
    }
    return best;
}

static uint32_t scheduler_wake_preferred_slot(const task_t *task)
{
    if (task->schedule_count && scheduler_eligible(task,task->last_cpu_slot))
        return task->last_cpu_slot;
    uint32_t waker=scheduler_wake_runtime_slot();
    if (!scheduler_eligible(task,waker)) {
        uint32_t best=TASK_CPU_SLOT_NONE;
        for (cpu_slot_t slot=0;slot<g_cpu_count;++slot)
            if (scheduler_eligible(task,slot) &&
                (best==TASK_CPU_SLOT_NONE || scheduler_memory_prefer(task,waker,slot,best))) best=slot;
        return best;
    }
    return waker!=TASK_CPU_SLOT_NONE ? waker : task->runqueue_slot;
}

static scheduler_task_transaction_t scheduler_wake_enter(task_t *task, bool completion)
{
    scheduler_task_transaction_t transaction={.flags=irq_save()};
    if (task) {
        scheduler_state_require(task_state_enter(task,scheduler_task_identity(task),
                                                 false,&transaction.state));
        uint32_t local=scheduler_wake_runtime_slot();
        if (local==TASK_CPU_SLOT_NONE || !scheduler_wake_slot_online(task->runqueue_slot) ||
            (completion && !scheduler_wake_slot_online(task->wake_intent.destination_slot)))
            kpanic("SCHED: wake destination unavailable");
        /* T stabilizes this task's domain. One local Q excludes the cut marker
         * even for a remote wait. Only S owns the shared wait links. */
        scheduler_runqueue_require(scheduler_runqueue_enter(
            &g_scheduler_cpus[local].runqueue,false,&transaction.queue));
        scheduler_observe_before_write(task);
    }
    scheduler_coordination_lock();transaction.coordinated=true;
    return transaction;
}

static void scheduler_task_release_queues(scheduler_task_transaction_t *transaction)
{
    if (transaction->queue.active)
        scheduler_runqueue_require(scheduler_runqueue_leave(&transaction->queue));
}

static reschedule_notice_t scheduler_publish_remote(const task_wake_intent_t *intent);
static bool scheduler_notice_binding(cpu_slot_t source, cpu_slot_t destination);


static bool scheduler_class_due(const scheduler_cpu_state_t *cpu)
{
    return __atomic_load_n(&cpu->class_requested,__ATOMIC_ACQUIRE) != cpu->class_settled;
}

/* S covers both assignment and admission. Between dequeue and finish the
 * resident hint can still describe the outgoing task. Never mistake the
 * incoming assignment for a free slot. */
static bool scheduler_class_capacity(cpu_slot_t slot)
{
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[slot];
    return scheduler_usable(slot) && !cpu->interactive_assignment &&
        !__atomic_load_n(&cpu->resident_interactive,__ATOMIC_ACQUIRE);
}

static bool scheduler_class_open(cpu_slot_t slot)
{
    return scheduler_class_capacity(slot) && !g_scheduler_cpus[slot].interactive_arrivals &&
        (!g_interactive_available || !scheduler_class_due(&g_scheduler_cpus[slot]));
}

/* One bounded census per new READY publication or returned capacity.
 * Count only service still owed by usable CPUs. Arrival hints distribute
 * competing producers but can never hide selectable work. */
static smp_mask_t scheduler_class_plan_locked(void)
{
    if (!scheduler_coordination_owned()) kpanic("SCHED: uncoordinated class plan");
    if (!g_interactive_available || !scheduler_is_started()) return (smp_mask_t){0};
    cpu_slot_t local=scheduler_wake_runtime_slot();
    if (local==TASK_CPU_SLOT_NONE || !irq_bootstrap_cpu_irq_ready(local)) return (smp_mask_t){0};
    uint64_t needed=g_interactive_available;
    smp_mask_t open={0}, incoming={0}, targets={0};
    for (cpu_slot_t slot=0;slot<g_cpu_count;++slot) {
        if (!scheduler_class_capacity(slot) || g_class_excluded[slot]>=g_interactive_available) continue;
        scheduler_cpu_state_t *cpu=&g_scheduler_cpus[slot];
        if (scheduler_class_due(cpu)) {
            if (!--needed) return (smp_mask_t){0};
        } else if (cpu->interactive_arrivals) smp_add(&incoming,slot);
        else smp_add(&open,slot);
    }
    while (needed) {
        smp_mask_t *choices=smp_empty(&open) ? &incoming : &open;
        cpu_slot_t target=smp_has(choices,local) ? local : smp_first(choices);
        if (target==UINT32_MAX) break;
        smp_remove(choices,target);
        scheduler_cpu_state_t *cpu=&g_scheduler_cpus[target];
        if (cpu->class_settled==UINT64_MAX) kpanic("SCHED: class generation exhausted");
        __atomic_store_n(&cpu->class_requested,cpu->class_settled+1,__ATOMIC_RELEASE);
        smp_add(&targets,target);
        --needed;
    }
    return targets;
}

/* A request is settled at the decision, while S still excludes a later
 * publisher. A missed preview or reserved FIFO member leaves a retry. */
static void scheduler_class_decide_locked(scheduler_cpu_state_t *cpu)
{
    if (!scheduler_class_due(cpu)) return;
    if (g_interactive_available && !cpu->interactive_assignment &&
        g_class_excluded[cpu->slot]<g_interactive_available &&
        !__atomic_load_n(&cpu->resident_interactive,__ATOMIC_ACQUIRE)) {
        interrupts_request_reschedule();
        return;
    }
    cpu->class_settled=__atomic_load_n(&cpu->class_requested,__ATOMIC_ACQUIRE);
}

static void scheduler_class_signal(smp_mask_t targets, bool local_edge)
{
    if (smp_empty(&targets)) return;
    cpu_slot_t local=scheduler_wake_runtime_slot();
    while (!smp_empty(&targets)) {
        cpu_slot_t slot=smp_first(&targets);
        smp_remove(&targets,slot);
        if (!scheduler_notice_binding(local,slot))
            kpanic("SCHED: class service lost its binding");
        if (slot==local && !local_edge) {
            interrupts_request_reschedule();
            continue;
        }
        scheduler_cpu_state_t *cpu=&g_scheduler_cpus[slot];
        reschedule_notice_t notice=reschedule_ipi_interrupt(&cpu->notification,slot,cpu->apic_id);
        if (notice.action==RESCHEDULE_SEND &&
            reschedule_ipi_submit(&cpu->notification,notice)!=LAPIC_DELIVERY_SUBMITTED)
            kpanic("SCHED: class service IPI delivery failed");
    }
}

static void scheduler_deliver_notice(const scheduler_delivery_t *delivery)
{
    scheduler_class_signal(delivery->class_targets,false);
    reschedule_notice_t notice = delivery->local;
    if (delivery->remote.stage == TASK_WAKE_INTENT_REMOTE)
        notice = scheduler_publish_remote(&delivery->remote);
    if (notice.action == RESCHEDULE_NONE || notice.action == RESCHEDULE_COALESCED)
        return;
    scheduler_cpu_state_t *target = &g_scheduler_cpus[notice.destination];
    if (notice.action == RESCHEDULE_LOCAL) {
        reschedule_ipi_accept_local(&target->notification, notice.sequence);
        interrupts_request_reschedule();
    } else if (reschedule_ipi_submit(&target->notification, notice) != LAPIC_DELIVERY_SUBMITTED) {
        kpanic("SCHED: reschedule IPI delivery failed");
    }
}

static void scheduler_task_leave(scheduler_task_transaction_t *transaction)
{
    if (transaction->coordinated) scheduler_coordination_unlock();
    scheduler_task_release_queues(transaction);
    if (transaction->state.active)
        scheduler_state_require(task_state_leave(&transaction->state));
    scheduler_deliver_notice(&transaction->notice);
    irq_restore(transaction->flags);
}

static void scheduler_task_leave_reference(scheduler_task_transaction_t *transaction,
                                           task_registry_reference_t *reference)
{
    if (transaction->coordinated) scheduler_coordination_unlock();
    scheduler_task_release_queues(transaction);
    if (transaction->state.active)
        scheduler_state_require(task_state_leave(&transaction->state));
    scheduler_reference_put(reference);
    scheduler_deliver_notice(&transaction->notice);
    irq_restore(transaction->flags);
}

static uint32_t scheduler_registry_population(task_id_t *ceiling)
{
    return task_registry_population(ceiling);
}

/* A bounded scan cursor is an identity, never a borrowed list pointer. A
 * concurrent removal between copy and pin is an explicit empty reference. */
static bool scheduler_reference_after(task_id_t *after, task_id_t ceiling,
                                      task_registry_reference_t *reference)
{
    *reference=(task_registry_reference_t){0};
    task_handle_t handle=TASK_HANDLE_INVALID;
    if (!task_registry_after(after,ceiling,&handle)) return false;
    task_registry_result_t result=task_registry_get(handle,reference);
    if (result!=TASK_REGISTRY_NOT_FOUND && result!=TASK_REGISTRY_STALE)
        scheduler_registry_require(result);
    return true;
}

static uint8_t task_is_idle_locked(task_t *t)
{
    if (!t)
        return 0;

    return (t->flags&TASK_FLAG_IDLE)!=0;
}

static uint8_t task_is_current_locked(task_t *t, uint32_t *out_cpu)
{
    if (!t)
        return 0;

    if (t->on_cpu) {
        if (t->current_cpu_slot!=t->runqueue_slot || t->runqueue_slot>=g_cpu_count ||
            (!task_state_owned(t) &&
             !scheduler_runqueue_owned(&g_scheduler_cpus[t->runqueue_slot].runqueue)))
            kpanic("SCHED: current observation lacks task or queue ownership");
        if (g_scheduler_cpus[t->runqueue_slot].current==t) {
            if (out_cpu) *out_cpu=t->current_cpu_slot;
            return 1;
        }
    }

    if (out_cpu)
        *out_cpu = 0xFFFFFFFFu;
    return 0;
}




static uint8_t task_is_kill_protected_locked(task_t *t)
{
    if (!t)
        return 1;


    return (t->flags & TASK_FLAG_KILL_PROTECTED) != 0;
}

static bool queue_detach_locked(task_t *t);
static bool enqueue_task_locked(task_t *t);
static bool scheduler_switch_locked(cpu_slot_t slot, task_t *next,
                                    scheduler_dispatch_t *dispatch,
                                    task_state_transfer_witness_t *departure
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
                                    , uint64_t measurement_tick
#endif
                                    );
static scheduler_wake_status_t scheduler_wake_task_locked(task_t *t, uint64_t lifecycle,
    uint64_t wait_gen, task_wake_reason_t reason, scheduler_delivery_t *notice);

static bool task_mark_kill_pending_locked(task_t *t, scheduler_delivery_t *notice)
{
    if (!t)
        return false;

    if (t->wait_active)
    {
        scheduler_wake_status_t wake = scheduler_wake_task_locked(t, t->lifecycle_generation,
            t->wait_generation, TASK_WAKE_CANCELLED, notice);
        return wake == SCHED_WAKE_FATAL || wake == SCHED_WAKE_REFUSED;
    }

    /* Every blocked/sleeping producer prepares a generation. An untyped
     * deferred wake would leave finish without a completion owner. */
    if (t->state == TASK_SLEEPING || t->state == TASK_BLOCKED) return true;
    return false;
}

static task_queue_membership_t membership_for_class(int task_class)
{
    return task_class == TASK_CLASS_INTERACTIVE ?
           TASK_QUEUE_RUNQ_INTERACTIVE : TASK_QUEUE_RUNQ_NORMAL;
}

static void scheduler_class_refresh(scheduler_runqueue_t *queue)
{
    if (!scheduler_runqueue_owned(queue) || queue->slot>=g_cpu_count)
        kpanic("SCHED: class availability lacks queue ownership");
    bool acquire=!scheduler_coordination_owned();
    if (acquire) scheduler_coordination_lock();
    uint32_t available=queue->interactive_count;
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[queue->slot];
    if (cpu->restricted) {
        for (uint32_t slot=0;slot<g_cpu_count;++slot) {
            if (g_class_excluded[slot]<cpu->excluded[slot])
                kpanic("SCHED: class permission underflow");
            g_class_excluded[slot]-=cpu->excluded[slot];
            cpu->excluded[slot]=0;
        }
    }
    cpu->restricted=queue->restricted_interactive;
    /* Ordinary production queues have neither restrictions nor test holds.
     * An explicit mask affects eligible targets only. A laboratory hold
     * closes the prefix for both exact availability and targeting. */
    bool census=cpu->restricted!=0;
#ifdef HOBBYOS_SELFTEST
    census=true;
#endif
    if (census) {
        available=0;
        struct list_head *node;
        list_for_each(node,&queue->interactive) {
            task_t *task=list_entry(node,task_t,list);
            if (task->test_ready_hold) break;
            ++available;
            if (!task->affinity.restricted) continue;
            for (uint32_t slot=0;slot<g_cpu_count;++slot) {
                if (task_affinity_allows(&task->affinity,slot)) continue;
                ++cpu->excluded[slot];
                ++g_class_excluded[slot];
            }
        }
    }
    if (g_interactive_available<cpu->interactive_available ||
        UINT64_MAX-(g_interactive_available-cpu->interactive_available)<available)
        kpanic("SCHED: class availability conservation failed");
    g_interactive_available=g_interactive_available-cpu->interactive_available+available;
    cpu->interactive_available=available;
    if (acquire) scheduler_coordination_unlock();
}

static bool queue_detach_locked(task_t *t)
{
    if (!t || t->queue_membership == TASK_QUEUE_NONE)
        return false;
    scheduler_state_assert(t);
    scheduler_runqueue_t *queue=scheduler_task_queue(t);
    if (t->queue_membership==TASK_QUEUE_WAIT) {
        bool acquire=!scheduler_coordination_owned();
        if (acquire) scheduler_coordination_lock();
        list_del(&t->list);list_init(&t->list);t->queue_membership=TASK_QUEUE_NONE;
        if (acquire) scheduler_coordination_unlock();
    } else {
        scheduler_runqueue_result_t result=scheduler_runqueue_dequeue(queue,t);
        if (result!=SCHED_RUNQ_OK) return false;
        if (t->task_class==TASK_CLASS_INTERACTIVE) scheduler_class_refresh(queue);
    }
    return true;
}

static bool waitqueue_attach_locked(wait_queue_t *wq, task_t *t)
{
    if (!wq || !t || t->queue_membership != TASK_QUEUE_NONE)
        return false;
    scheduler_state_assert(t);
    if (!scheduler_coordination_owned() || !scheduler_runqueue_owned(scheduler_task_queue(t)))
        kpanic("SCHED: wait linkage lacks coordination");
    list_add_tail(&t->list, &wq->head);
    t->queue_membership = TASK_QUEUE_WAIT;
    return true;
}

static bool enqueue_task_locked_impl(task_t *t, uint8_t allow_unregistered)
{
    if (t) scheduler_state_assert(t);
    if (!t || t->queue_membership != TASK_QUEUE_NONE || t->on_cpu ||
        t->state != TASK_READY || (t->flags & TASK_FLAG_IDLE) ||
        t->state == TASK_ZOMBIE || (!allow_unregistered && !t->registry_registered))
    {
        if (t && t->on_cpu)
            __atomic_add_fetch(&g_runqueue_on_cpu_failures,1,__ATOMIC_RELAXED);
        return false;
    }
    scheduler_runqueue_t *queue=scheduler_task_queue(t);
    if (scheduler_runqueue_enqueue(queue,t,allow_unregistered!=0)!=SCHED_RUNQ_OK) return false;
    if (t->task_class==TASK_CLASS_INTERACTIVE) scheduler_class_refresh(queue);
    return true;
}

static bool enqueue_task_locked(task_t *t)
{
    return enqueue_task_locked_impl(t, 0);
}



static task_t *scheduler_queue_first(scheduler_runqueue_t *queue,
    scheduler_selection_rank_t rank, cpu_slot_t target, uint64_t sequence)
{
    if (!scheduler_runqueue_owned(queue) || rank>=SCHED_SELECT_IDLE)
        kpanic("SCHED: queue preview lacks ownership");
    struct list_head *head=rank==SCHED_SELECT_INTERACTIVE?&queue->interactive:&queue->normal;
    struct list_head *node;
    list_for_each(node,head) {
        task_t *task=list_entry(node,task_t,list);
#ifdef HOBBYOS_SELFTEST
        if (task->test_cpu_plus_one && !task->test_ready_hold &&
            task->test_cpu_plus_one!=target+1) continue;
#endif
        if (task->test_ready_hold) break;
        if (!task_affinity_allows(&task->affinity,target)) continue;
        if (task->runqueue_slot!=queue->slot || !task->runqueue_generation ||
            task->queue_membership!=membership_for_class(rank==SCHED_SELECT_INTERACTIVE?
                TASK_CLASS_INTERACTIVE:TASK_CLASS_NORMAL) || !task->registry_registered ||
            task->state!=TASK_READY || task->on_cpu || (task->flags&TASK_FLAG_IDLE)) {
            if (task->on_cpu) __atomic_add_fetch(&g_runqueue_on_cpu_failures,1,__ATOMIC_RELAXED);
            kpanic("SCHED: invalid queued selection candidate");
        }
        if (task->reservation_sequence &&
            !scheduler_runqueue_reserved(queue,task,target,sequence)) continue;
        return task;
    }
    return NULL;
}

static void scheduler_dispatch_end_reservation(scheduler_dispatch_t *dispatch, bool commit)
{
    if (!dispatch->reserved) return;
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[dispatch->slot];
    if (dispatch->rank!=SCHED_SELECT_IDLE)
        scheduler_runqueue_require(scheduler_runqueue_unreserve(dispatch->source,
            &dispatch->reference,dispatch->slot,dispatch->sequence,commit));
    if (scheduler_selection_end(&cpu->selection,cpu->selection.owner,dispatch->slot,
        cpu->apic_id,dispatch->sequence)!=SCHED_SELECT_OK)
        kpanic("SCHED: queue reservation completion mismatch");
    dispatch->reserved=0;
}

static void scheduler_dispatch_abort(scheduler_dispatch_t *dispatch)
{
    scheduler_dispatch_end_reservation(dispatch,false);
    if (dispatch->coordinated) scheduler_coordination_unlock();
    if (dispatch->queues.count)
        scheduler_runqueue_require(scheduler_runqueue_pair_leave(&dispatch->queues));
    if (dispatch->states.count)
        scheduler_state_require(task_state_pair_leave(&dispatch->states));
    scheduler_reference_put(&dispatch->reference);
    *dispatch=(scheduler_dispatch_t){0};
}

static bool scheduler_probe_queue(cpu_slot_t slot, scheduler_runqueue_t *source,
    scheduler_selection_rank_t rank, bool blocking, scheduler_dispatch_t *out)
{
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[slot];
    scheduler_runqueue_t *local=&cpu->runqueue;
    scheduler_dispatch_t selected={.source=source,.rank=rank,.slot=slot,.try_only=!blocking,
                                   .idle_pull=out->idle_pull,.outcome=out->outcome};
    scheduler_runqueue_result_t acquired=scheduler_runqueue_pair_enter(local,source,
        !blocking,&selected.queues);
    if (acquired==SCHED_RUNQ_BUSY) {
#ifdef HOBBYOS_SELFTEST
        if (cpu->test_queue_try_misses==UINT64_MAX) kpanic("SCHED: queue contention counter overflow");
        ++cpu->test_queue_try_misses;
#endif
        out->outcome=PROBE_BUSY;out->busy=1;return false;
    }
    scheduler_runqueue_require(acquired);
    REMOTE_WAKE_BOUNDARY(9,source->slot);
    task_t *prev=cpu->current;
    task_t *next=rank==SCHED_SELECT_IDLE?cpu->idle:scheduler_queue_first(source,rank,slot,0);
    if (!next) {
        /* A reversible selection can return this work to the FIFO. */
        if (out->idle_pull && source->reserved_count) out->busy=1;
        if (out->busy) out->outcome=PROBE_BUSY;
        else if (rank==SCHED_SELECT_INTERACTIVE ? source->interactive_count : source->normal_count)
            out->outcome=PROBE_INELIGIBLE;
        scheduler_dispatch_abort(&selected);return false;
    }
    if (!task_affinity_allows(&next->affinity,slot) || !scheduler_local_admission(slot)) {
        scheduler_dispatch_abort(&selected);
        out->busy=1;
        return false;
    }
    if (rank!=SCHED_SELECT_IDLE) selected.outcome=PROBE_FOUND;
    selected.next=next;
    /* Remaining on this CPU's idle task changes no task state or membership.
     * Q stabilizes the current identity and the idle's execution lifetime.
     * Do not admit a fictitious T writer that invalidates remote observers. */
    if (rank==SCHED_SELECT_IDLE && prev==next) {
        if (source!=local || !scheduler_current_state_valid_locked(cpu,prev) ||
            !(prev->flags&TASK_FLAG_IDLE)) kpanic("SCHED: invalid idle observation");
        selected.idle_observation=1;*out=selected;return true;
    }
    /* Q and execution ownership already stabilize these two lifetimes. Use
     * the certified try-only window before paying for a reservation. It never
     * waits for T under Q. Only a BUSY voluntary attempt releases Q and enters
     * the existing pinned, ordered blocking/revalidation transaction below. */
    task_state_result_t state_result=scheduler_runqueue_try_tasks(&selected.queues,
        local,prev,next,&selected.states);
    if (state_result==TASK_STATE_BUSY && !blocking) {
#ifdef HOBBYOS_SELFTEST
        if (cpu->test_state_try_misses==UINT64_MAX) kpanic("SCHED: state contention counter overflow");
        ++cpu->test_state_try_misses;
#endif
        scheduler_dispatch_abort(&selected);out->outcome=PROBE_BUSY;out->busy=1;return false;
    }
    if (state_result!=TASK_STATE_BUSY) scheduler_state_require(state_result);
    else {
        scheduler_registry_require(task_registry_get(scheduler_task_identity(next),&selected.reference));
        if (scheduler_selection_begin(&cpu->selection,scheduler_task_identity(prev),slot,
            cpu->apic_id,next,rank)!=SCHED_SELECT_OK)
            kpanic("SCHED: queue reservation admission refused");
        cpu->selection.source_slot=source->slot;
        cpu->selection.source_generation=source->generation;
        cpu->selection.membership_generation=next->runqueue_generation;
        selected.sequence=cpu->selection.sequence;
        if (rank!=SCHED_SELECT_IDLE)
            scheduler_runqueue_require(scheduler_runqueue_reserve(source,&selected.reference,
                slot,selected.sequence));
        selected.reserved=1;
        scheduler_runqueue_require(scheduler_runqueue_pair_leave(&selected.queues));
        scheduler_state_require(task_state_pair_enter(prev,next,false,&selected.states));
        scheduler_runqueue_require(scheduler_runqueue_pair_enter(local,source,false,&selected.queues));
        if (cpu->current!=prev || cpu_local_slot_raw()!=slot || cpu->apic_id!=lapic_get_id() ||
            cpu->selection.source_slot!=source->slot ||
            cpu->selection.membership_generation!=next->runqueue_generation ||
            (rank!=SCHED_SELECT_IDLE &&
             !scheduler_runqueue_reserved(source,next,slot,selected.sequence)))
            kpanic("SCHED: queue reservation identity changed");
        if (!scheduler_selection_matches(&cpu->selection,scheduler_task_identity(prev),
                slot,cpu->apic_id,next)) {
            scheduler_dispatch_abort(&selected);return false;
        }
    }
    if (blocking) {
        scheduler_observe_before_write(prev);
        if (next!=prev) scheduler_observe_before_write(next);
    } else if (!scheduler_try_observe_selection(prev,next)) {
        out->busy=1;
        scheduler_dispatch_abort(&selected);
        return false;
    }
    if (rank!=SCHED_SELECT_IDLE &&
        (scheduler_queue_first(source,rank,slot,selected.sequence)!=next ||
         (source!=local && scheduler_queue_first(local,rank,slot,0)))) {
        if (out->idle_pull) out->busy=1;
        if (out->busy) out->outcome=PROBE_BUSY;
        scheduler_dispatch_abort(&selected);return false;
    }
    *out=selected;
    return true;
}

/* No queue or task lock on entry. Every probe consumes a fixed population
 * budget, including refusals. A second pass is INTERACTIVE-only after a normal
 * decision was invalidated; reservations never reduce class availability. */
static bool scheduler_select_dispatch(cpu_slot_t slot, bool blocking,
    bool interactive_only, uint32_t *budget, scheduler_dispatch_t *out)
{
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[slot];
    if (irq_is_enabled() || preempt_count() || !budget || !out || cpu->selection.active)
        kpanic("SCHED: invalid distributed selection entry");
    for (uint32_t rank=0;rank<(interactive_only?1u:2u);++rank) {
        /* Per-queue class hints only prune the bounded preview. They never
         * authorize NORMAL: exact global availability is checked under S at
         * commit, including work reserved or published during this scan. */
        for (uint32_t distance=0;distance<g_cpu_count;++distance) {
            const scheduler_placement_t *map=&g_placement[slot];
            cpu_slot_t source=out->idle_pull && map->count==g_cpu_count ?
                map->order[distance] : (slot+distance)%g_cpu_count;
            if (!__atomic_load_n(&g_scheduler_cpus[source].online,__ATOMIC_ACQUIRE)) continue;
            if (*budget<=1u) return false;
            --*budget;
            bool available;
            scheduler_runqueue_require(scheduler_runqueue_class_hint(
                &g_scheduler_cpus[source].runqueue,
                rank==SCHED_SELECT_INTERACTIVE?TASK_CLASS_INTERACTIVE:TASK_CLASS_NORMAL,
                &available));
            /* The hint avoids tickets for empty unrelated queues. It grants
             * no membership authority: Q/T and the exact global class check
             * still validate every candidate before a physical assignment. */
            REMOTE_WAKE_BOUNDARY(11u+rank,source);
            if (!available) continue;
#ifdef HOBBYOS_SELFTEST
            /* Avoid contending with the only eligible CPU between its
             * remote wake publication and its one IRQ scheduling try. */
            if (source!=slot && (__atomic_load_n(&g_scheduler_cpus[source].runqueue.test_owner_only,
                    __ATOMIC_ACQUIRE) & (rank==SCHED_SELECT_INTERACTIVE ? 1u : 2u))) continue;
#endif
            if (scheduler_probe_queue(slot,&g_scheduler_cpus[source].runqueue,
                    (scheduler_selection_rank_t)rank,blocking,out)) return true;
            /* A failed selected ticket is not an empty queue. The nonblocking
             * caller retains its request and uncharged quantum debt. */
            if (out->busy) { out->outcome=PROBE_BUSY;return false; }
        }
    }
    if (!*budget) return false;
    --*budget;
    return scheduler_probe_queue(slot,&cpu->runqueue,SCHED_SELECT_IDLE,blocking,out);
}

static void sched_boot_print_cpu(const char *event, const char *role,
                                 cpu_slot_t slot, uint32_t apic_id)
{
    serial_write_all("[SCHED][BOOT] ");
    serial_write_all(event);
    if (role)
    {
        serial_write_all(" role=");
        serial_write_all(role);
    }
    serial_write_all(" slot=");
    sched_serial_dec(slot);
    serial_write_all(" apic=");
    sched_serial_dec(apic_id);
    serial_write_all("\n");
}

static int scheduler_cpu_init_common(cpu_slot_t slot, const char *role)
{
    if (__atomic_load_n(&g_scheduler_boot_state, __ATOMIC_ACQUIRE) == SCHEDULER_BOOT_UNINITIALIZED)
        return SCHED_BOOT_ERR_GLOBAL_NOT_READY;
    const SmpCpuInfo *topology = smp_cpu_by_slot_const(slot);
    if (slot >= HOBBYOS_MAX_CPUS || !topology)
        return SCHED_BOOT_ERR_INVALID_SLOT;
    if (topology->slot != slot)
        return SCHED_BOOT_ERR_SLOT_TOPOLOGY_MISMATCH;
    if (topology->apic_id != lapic_get_id())
        return SCHED_BOOT_ERR_CURRENT_APIC_MISMATCH;

    scheduler_cpu_state_t *cpu = &g_scheduler_cpus[slot];
    if (cpu->initialized)
        return SCHED_BOOT_ERR_CPU_ALREADY_INITIALIZED;

    sched_boot_print_cpu("CPU_INIT_BEGIN", role, slot, topology->apic_id);
    task_t *idle = create_idle_task(slot);
    if (!idle)
        return SCHED_BOOT_ERR_ALLOCATION;

    idle->state = TASK_RUNNING;
    idle->last_cpu_slot = slot;
    idle->schedule_count = 1;
    list_init(&idle->registry_list);

    irq_flags_t flags = irq_save();
    task_registry_guard_t guard=scheduler_registry_enter();
    task_registry_result_t identity=task_registry_identify(&guard,idle);
    scheduler_registry_leave(&guard);
    if (identity != TASK_REGISTRY_OK)
    {
        irq_restore(flags);
        kfree(idle);
        return SCHED_BOOT_ERR_ALLOCATION;
    }
    scheduler_state_require(task_state_init(idle));
    task_state_guard_t idle_state;
    scheduler_state_require(task_state_enter(idle,scheduler_task_identity(idle),false,&idle_state));
    scheduler_runqueue_guard_t idle_queue;
    scheduler_runqueue_require(scheduler_runqueue_enter(&cpu->runqueue,false,&idle_queue));
    scheduler_runqueue_require(scheduler_runqueue_bind_private(&cpu->runqueue,idle));
    sched_make_idle_name(idle->name, sizeof(idle->name), slot);
    cpu->slot = slot;
    cpu->apic_id = topology->apic_id;
    cpu->idle = idle;
    cpu->current = idle;
    __atomic_store_n(&cpu->resident_interactive,0,__ATOMIC_RELEASE);
    cpu_local_t *local = cpu_local_current();
    if (!local || local->slot != slot || local->apic_id != cpu->apic_id)
        kpanic("SCHED: CPU-local binding is unavailable at initialization");
    local->scheduler = cpu;
    guard=scheduler_registry_enter();
    task_registry_result_t publication=task_registry_publish(&guard,idle);
    scheduler_registry_leave(&guard);
    if (publication != TASK_REGISTRY_OK)
    {
        local->scheduler = NULL;
        cpu->idle = NULL;
        cpu->current = NULL;
        idle->on_cpu=0;
        scheduler_runqueue_require(scheduler_runqueue_leave(&idle_queue));
        scheduler_state_require(task_state_leave(&idle_state));
        scheduler_state_require(task_state_destroy(idle));
        irq_restore(flags);
        kfree(idle);
        return SCHED_BOOT_ERR_ALLOCATION;
    }
    __atomic_store_n(&cpu->initialized, 1, __ATOMIC_RELEASE);
    scheduler_runqueue_require(scheduler_runqueue_leave(&idle_queue));
    scheduler_state_require(task_state_leave(&idle_state));
    irq_restore(flags);
#if HOBBYOS_LOCK_VALIDATOR
    g_lock_identity_ready[slot]=1;
#endif

    serial_write_all("[TASK][CREATE] id=");
    sched_serial_dec(idle->id);
    serial_write_all(" name=");
    serial_write_all(idle->name);
    serial_write_all(" flags=0x");
    serial_write_hex64_all(idle->flags);
    serial_write_all(" class=NORMAL source=idle slot=");
    sched_serial_dec(slot);
    serial_write_all("\n");
    sched_boot_print_cpu("CPU_INIT_OK", role, slot, topology->apic_id);
    serial_write_all("[BOOT][CPU_INIT] PASS slot=");
    sched_serial_dec(slot);
    serial_write_all("\n[BOOT][IDLE] PASS slot=");
    sched_serial_dec(slot);
    serial_write_all(" id=");
    sched_serial_dec(idle->id);
    serial_write_all("\n");
    return SCHED_BOOT_OK;
}

int scheduler_global_init(void)
{
    if (__atomic_load_n(&g_scheduler_boot_state, __ATOMIC_ACQUIRE) != SCHEDULER_BOOT_UNINITIALIZED)
        return SCHED_BOOT_ERR_ALREADY_INITIALIZED;

    serial_write_all("[SCHED][BOOT] GLOBAL_INIT_BEGIN\n");
    spinlock_init_named(&g_scheduler_lock, LOCK_CLASS_SCHEDULER);
    __atomic_store_n(&g_coordination_owner,TASK_CPU_SLOT_NONE,__ATOMIC_RELEASE);
    g_interactive_available=g_interactive_assigned=0;
    memset(g_class_excluded,0,sizeof(g_class_excluded));
    g_wake_stats=(scheduler_wake_stats_t){0};
    memset(g_wake_cells,0,sizeof(g_wake_cells));
    g_scheduler_online_count=0;
#if !__STDC_HOSTED__
    /* The owner samples only admitted peers. This is N by N, not
     * MAX_CPUS by MAX_CPUS on a one-CPU boot. */
    for (uint32_t owner=0;owner<g_cpu_count;++owner) {
        g_balance[owner].sample=smp_boot_array(sizeof(scheduler_load_t));
        if (!g_balance[owner].sample) kpanic("SCHED: insufficient RAM for load samples");
    }
    g_placement=smp_boot_array(sizeof(*g_placement));
    if (!g_placement) kpanic("SCHED: insufficient RAM for CPU placement");
#endif
    if (!task_registry_init()) return SCHED_BOOT_ERR_ALREADY_INITIALIZED;
    g_next_zombie_generation = 1;
    memset(&g_reaper_stats,0,sizeof(g_reaper_stats));
    scheduler_publish_pending_release();
    task_lifecycle_init();
    g_waits_prepared = g_waits_committed = g_waits_aborted = 0;
    g_waits_preblock_cancelled = g_waits_prepare_errors = 0;
    g_wakes_signal = g_wakes_timeout = g_wakes_cancelled = g_stale_wakes = 0;
    g_handoff_failures = 0;
    g_duplicate_current_failures = 0;
    g_runqueue_on_cpu_failures = 0;
    g_finish_without_pending = 0;
    g_pending_overwrite = 0;
    g_stale_cpu_slot_entries = 0;
    g_pinned_current_mismatches = 0;
    g_finish_wrong_cpu = 0;
    g_finish_sequence_mismatch = 0;
    g_reaper_negative_reported=0;
    g_test_hold_next_zombie_on_cpu=0;g_test_release_zombie_on_cpu=0;
    memset(g_scheduler_cpus, 0, sizeof(g_scheduler_cpus));
    irq_flags_t queue_flags=irq_save();
    for (cpu_slot_t slot = 0; slot < HOBBYOS_MAX_CPUS; slot++) {
        g_scheduler_cpus[slot].slot = slot;
        if (slot<g_cpu_count)
            scheduler_runqueue_require(scheduler_runqueue_init(&g_scheduler_cpus[slot].runqueue,slot));
    }
    irq_restore(queue_flags);

    __atomic_store_n(&g_scheduler_boot_state, SCHEDULER_BOOT_GLOBAL_READY, __ATOMIC_RELEASE);
    serial_write_all("[SCHED][BOOT] GLOBAL_INIT_OK max_cpus=");
    sched_serial_dec(HOBBYOS_MAX_CPUS);
    serial_write_all("\n");
    serial_write_all("[BOOT][GLOBAL_INIT] PASS\n");
    return SCHED_BOOT_OK;
}

int scheduler_cpu_init_bsp(cpu_slot_t slot)
{
    const SmpCpuInfo *cpu = smp_cpu_by_slot_const(slot);
    if (!cpu || !cpu->is_bsp)
        return SCHED_BOOT_ERR_SLOT_TOPOLOGY_MISMATCH;
    return scheduler_cpu_init_common(slot, "BSP");
}

int scheduler_cpu_init_ap(cpu_slot_t slot)
{
    const SmpCpuInfo *cpu = smp_cpu_by_slot_const(slot);
    if (!cpu || cpu->is_bsp)
        return SCHED_BOOT_ERR_SLOT_TOPOLOGY_MISMATCH;
    return scheduler_cpu_init_common(slot, "AP");
}

int scheduler_cpu_mark_timer_ready(cpu_slot_t slot)
{
    const SmpCpuInfo *topology = smp_cpu_by_slot_const(slot);
    if (slot >= HOBBYOS_MAX_CPUS || !topology)
        return SCHED_BOOT_ERR_INVALID_SLOT;
    scheduler_cpu_state_t *cpu = &g_scheduler_cpus[slot];
    if (!cpu->initialized || !cpu->idle || !cpu->current)
        return SCHED_BOOT_ERR_CPU_NOT_READY;
    if (cpu->apic_id != lapic_get_id())
        return SCHED_BOOT_ERR_CURRENT_APIC_MISMATCH;
    __atomic_store_n(&cpu->timer_ready, 1, __ATOMIC_RELEASE);
    sched_boot_print_cpu("TIMER_READY", NULL, slot, cpu->apic_id);
    return SCHED_BOOT_OK;
}

bool scheduler_cpu_is_ready(cpu_slot_t slot)
{
    if (slot >= HOBBYOS_MAX_CPUS || !smp_cpu_by_slot_const(slot))
        return false;
    scheduler_cpu_state_t *cpu = &g_scheduler_cpus[slot];
    return __atomic_load_n(&cpu->initialized, __ATOMIC_ACQUIRE) &&
           __atomic_load_n(&cpu->timer_ready, __ATOMIC_ACQUIRE) &&
           cpu->idle; /* Ready publication certifies the initial current task;
                        * runtime current is mutable under this CPU's queue. */
}

bool scheduler_is_started(void)
{
    return __atomic_load_n(&g_scheduler_boot_state, __ATOMIC_ACQUIRE) == SCHEDULER_BOOT_STARTED;
}

int scheduler_start(void)
{
    scheduler_boot_state_t state = __atomic_load_n(&g_scheduler_boot_state, __ATOMIC_ACQUIRE);
    if (state == SCHEDULER_BOOT_UNINITIALIZED)
        return SCHED_BOOT_ERR_GLOBAL_NOT_READY;
    if (state == SCHEDULER_BOOT_STARTED)
        return SCHED_BOOT_ERR_ALREADY_STARTED;

    uint32_t online = 0;
    uint64_t start_ns=clock_monotonic_ns();
    if (!start_ns) return SCHED_BOOT_ERR_CPU_NOT_READY;
    for (cpu_slot_t slot = 0; slot < g_cpu_count; slot++)
    {
        const SmpCpuInfo *topology = smp_cpu_by_slot_const(slot);
        if (topology && __atomic_load_n(&topology->state, __ATOMIC_ACQUIRE) == CPU_STATE_ONLINE)
        {
            if (!scheduler_cpu_is_ready(slot))
                return SCHED_BOOT_ERR_CPU_NOT_READY;
            g_scheduler_cpus[slot].online = 1;
            task_t *task = g_scheduler_cpus[slot].current;
            /* One bootstrap writer before the STARTED release. Runtime
             * publication thereafter belongs exclusively to this CPU. */
            if (scheduler_accounting_initialize(&g_scheduler_cpus[slot].accounting,
                    slot, (task_handle_t){task->id, task->lifecycle_generation},
                    __atomic_load_n(&task->runtime_ns_total, __ATOMIC_SEQ_CST),
                    start_ns) != SCHED_ACCOUNT_OK)
                return SCHED_BOOT_ERR_CPU_NOT_READY;
            online++;
        }
    }
    cpu_slot_t bsp = smp_bsp_cpu_slot();
    if (online == 0 || bsp == CPU_SLOT_INVALID || !scheduler_cpu_is_ready(bsp))
        return SCHED_BOOT_ERR_CPU_NOT_READY;

    for (cpu_slot_t i=0;i<g_cpu_count;++i) placement_read(&g_placement[i],i);
    for (cpu_slot_t i=0;i<g_cpu_count;++i) placement_order(g_placement,i,g_cpu_count);
    g_scheduler_online_count=online;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    __atomic_store_n(&g_scheduler_boot_state, SCHEDULER_BOOT_STARTED, __ATOMIC_RELEASE);
    serial_write_all("[SCHED][BOOT] START_OK online=");
    sched_serial_dec(online);
    serial_write_all(" discovered=");
    sched_serial_dec(g_cpu_count);
    serial_write_all(" failed=");
    sched_serial_dec(smp_failed_cpu_count());
    serial_write_all("\n");
    return SCHED_BOOT_OK;
}

bool scheduler_bootstrap_selftest(void)
{
    bool ok = true;
    if (g_scheduler_boot_state == SCHEDULER_BOOT_UNINITIALIZED)
    {
        ok = scheduler_cpu_init_common(CPU_SLOT_INVALID, "TEST") == SCHED_BOOT_ERR_GLOBAL_NOT_READY;
    }
    else if (g_scheduler_boot_state == SCHEDULER_BOOT_GLOBAL_READY)
    {
        ok = scheduler_global_init() == SCHED_BOOT_ERR_ALREADY_INITIALIZED;
        ok = ok && scheduler_cpu_init_common(HOBBYOS_MAX_CPUS, "TEST") == SCHED_BOOT_ERR_INVALID_SLOT;
        ok = ok && scheduler_cpu_init_common(CPU_SLOT_INVALID, "TEST") == SCHED_BOOT_ERR_INVALID_SLOT;
        cpu_slot_t bsp = smp_bsp_cpu_slot();
        if (bsp != CPU_SLOT_INVALID && g_scheduler_cpus[bsp].initialized)
            ok = ok && scheduler_cpu_init_bsp(bsp) == SCHED_BOOT_ERR_CPU_ALREADY_INITIALIZED;
    }
    serial_write_all(ok ? "[SCHED][SELFTEST] BOOT_GUARDS_OK\n" : "[SCHED][SELFTEST] BOOT_GUARDS_FAIL\n");
    return ok;
}

task_t *get_current_task(void)
{
    irq_flags_t flags = irq_save();
    cpu_slot_t slot = CPU_SLOT_INVALID;
    if (!cpu_local_current_slot(&slot) || slot >= HOBBYOS_MAX_CPUS)
    {
        irq_restore(flags);
        return NULL;
    }
    task_t *task = g_scheduler_cpus[slot].current;
    irq_restore(flags);
    return task;
}

bool scheduler_current_task_handle(task_handle_t *out)
{
    if (!out) return false;
    *out = TASK_HANDLE_INVALID;
    scheduler_cpu_pin_t pin;
    if (!scheduler_cpu_pin(&pin) || !pin.task) return false;
    out->id = pin.task->id;
    out->lifecycle_generation = pin.task->lifecycle_generation;
    bool valid = out->id != TASK_ID_INVALID && out->lifecycle_generation != 0;
    scheduler_cpu_unpin(&pin);
    if (!valid) *out = TASK_HANDLE_INVALID;
    return valid;
}

bool scheduler_emergency_task_handle(task_handle_t *out)
{
    if (!out || irq_is_enabled()) return false;
    *out = TASK_HANDLE_INVALID;
    cpu_slot_t slot;
    if (!cpu_local_emergency_slot(&slot) || slot >= HOBBYOS_MAX_CPUS) return false;
    scheduler_cpu_state_t *cpu = &g_scheduler_cpus[slot];
    if (!__atomic_load_n(&cpu->initialized, __ATOMIC_ACQUIRE)) return false;
    task_t *task = __atomic_load_n(&cpu->current, __ATOMIC_ACQUIRE);
    if (!task) return false;
    out->id = task->id;
    out->lifecycle_generation = task->lifecycle_generation;
    return out->id != TASK_ID_INVALID && out->lifecycle_generation != 0;
}

void thread_set_name(task_t *t, const char *name)
{
    /* Existing callers own the current-task execution lifetime. The identity
     * remains immutable if preemption resumes this task on another CPU. */
    if (t) (void)scheduler_set_task_name_by_id(t->id,name);
}

void thread_set_current_name(const char *name)
{
    task_t *t = get_current_task();
    if (!t)
        return;

    thread_set_name(t, name);
}
bool scheduler_set_task_name_by_id(task_id_t id, const char *name)
{
    if (id==TASK_ID_INVALID) return false;
    char generated[32];
    if (!name || !name[0]) {
        sched_make_default_name(generated,sizeof(generated),id);
        name=generated;
    }
    task_registry_result_t result=task_registry_rename(id,name);
    if (result==TASK_REGISTRY_NOT_FOUND) return false;
    scheduler_registry_require(result);
    return true;
}

bool thread_create_ex_handle(void (*entry_point)(void *),void *arg,const task_create_options_t *options,task_handle_t *out)
{
    if(out)*out=TASK_HANDLE_INVALID;
    if (!entry_point || !options)
        return false;
    if (options->task_class != TASK_CLASS_INTERACTIVE && options->task_class != TASK_CLASS_NORMAL)
        return false;
    task_affinity_t policy;
    if (!task_affinity_copy(&policy,options->affinity,g_cpu_count)) return false;
    if (policy.restricted) {
        irq_flags_t flags=irq_save();
        cpu_slot_t here;
        bool possible=cpu_local_current_slot(&here) &&
            scheduler_creation_slot(&policy,here)!=CPU_SLOT_INVALID;
        irq_restore(flags);
        if (!possible) return false;
    }
    uint32_t creation_flags = options->flags;
    if ((creation_flags & ~TASK_CREATION_FLAGS_MASK) != 0 ||
        ((creation_flags & TASK_FLAG_SYSTEM) && (creation_flags & TASK_FLAG_USER)) ||
        (creation_flags & TASK_FLAG_IDLE) ||
        ((creation_flags & TASK_FLAG_KILL_PROTECTED) && (creation_flags & TASK_FLAG_KILLABLE)) ||
        (!options->cleanup_fn && options->cleanup_ctx))
        return false;
#ifdef HOBBYOS_SELFTEST
    if (options->test_cpu_plus_one &&
        (!irq_is_enabled() || !scheduler_is_started() ||
         options->task_class != TASK_CLASS_NORMAL || creation_flags != TASK_FLAG_SYSTEM ||
         options->test_cpu_plus_one > g_cpu_count ||
         !task_affinity_allows(&policy,options->test_cpu_plus_one-1) ||
         !scheduler_cpu_is_ready(options->test_cpu_plus_one - 1) ||
         !scheduler_cpu_irq_preemption_enabled(options->test_cpu_plus_one - 1)))
        return false;
#endif

    task_t *t = (task_t *)kmalloc_shared(sizeof(task_t));
    if (!t)
        return false;
    memset(t, 0, sizeof(task_t));
    bool stack_acquired;
#ifdef HOBBYOS_SELFTEST
    if (options->test_stack_batch)
        stack_acquired=!options->test_stack_node_plus_one &&
            kernel_stack_test_batch_take(options->test_stack_batch,&t->stack_owner,&t->stack_base);
    else if (options->test_stack_node_plus_one)
        stack_acquired=kernel_stack_test_acquire_node(options->test_stack_node_plus_one-1,
                                                     &t->stack_owner,&t->stack_base);
    else
#endif
        stack_acquired=kernel_stack_acquire(&t->stack_owner,&t->stack_base);
    if (!stack_acquired)
    {
        kfree(t);
        return false;
    }
    memset(t->stack_base, 0xA5, STACK_SIZE);
    t->kernel_stack_guard_bytes=HOBBYOS_KERNEL_STACK_GUARD_BYTES; t->kernel_stack_canary=HOBBYOS_KERNEL_STACK_CANARY; t->kernel_stack_guard_valid=1; t->kernel_stack_low_watermark=STACK_SIZE-HOBBYOS_KERNEL_STACK_GUARD_BYTES;
    t->state = TASK_READY;
    t->on_cpu = 0;
    t->deferred_ready = 0;
    t->current_cpu_slot = TASK_CPU_SLOT_NONE;
    t->task_class = options->task_class;
    t->kernel_stack_bytes = STACK_SIZE;
    t->last_cpu_slot = TASK_CPU_SLOT_NONE;
    t->flags = creation_flags;
    t->affinity = policy;
#ifdef HOBBYOS_SELFTEST
    t->test_cpu_plus_one = options->test_cpu_plus_one;
#endif
    t->cleanup_fn = options->cleanup_fn;
    t->cleanup_ctx = options->cleanup_ctx;
    t->test_ready_hold = __atomic_exchange_n(&g_test_hold_next_ready, 0, __ATOMIC_ACQ_REL);
    t->queue_membership = TASK_QUEUE_NONE;
    list_init(&t->list);
    list_init(&t->registry_list);
    if (t->task_class == TASK_CLASS_INTERACTIVE)
        t->quantum = t->quantum_default = INTERACTIVE_QUANTUM;
    else
        t->quantum = t->quantum_default = DEFAULT_QUANTUM;

    uint64_t *sp = (uint64_t *)((uint8_t *)t->stack_base + STACK_SIZE);
    *--sp = (uint64_t)thread_wrapper;
    *--sp = 0;
    *--sp = 0;
    *--sp = (uint64_t)entry_point;
    *--sp = (uint64_t)arg;
    *--sp = 0;
    *--sp = 0;
    t->rsp = (uint64_t)sp;

    uint64_t stack_physical;
    t->memory_node=NUMA_NODE_NONE;
    if (placement_numa_active(g_scheduler_numa) &&
        kernel_stack_physical((uint64_t)(uintptr_t)t->stack_base,STACK_SIZE,&stack_physical))
        t->memory_node=placement_stack_node(g_scheduler_numa,stack_physical,STACK_SIZE);
#ifdef HOBBYOS_SELFTEST
    t->test_numa_disable=options->test_numa_disable;
    if (options->test_numa_no_hint) t->memory_node=NUMA_NODE_NONE;
#endif

    irq_flags_t lock_flags = irq_save();
    cpu_slot_t creator;
    if (!cpu_local_current_slot(&creator) || creator>=g_cpu_count ||
        !g_scheduler_cpus[creator].initialized)
        kpanic("SCHED: creation CPU has no initialized queue");
    task_registry_guard_t guard=scheduler_registry_enter();
    task_registry_result_t identity=task_registry_identify(&guard,t);
    scheduler_registry_leave(&guard);
    if (identity != TASK_REGISTRY_OK)
    {
        irq_restore(lock_flags);
        kernel_stack_discard(t->stack_owner);
        kfree(t);
        return false;
    }
    if (t->memory_node!=NUMA_NODE_NONE) t->memory_node_lifecycle=t->lifecycle_generation;
    cpu_slot_t destination=scheduler_creation_destination(t,creator);
    if (destination==CPU_SLOT_INVALID) {
        irq_restore(lock_flags);
        kernel_stack_discard(t->stack_owner);
        kfree(t);
        return false;
    }
    heap_owner_begin(t->id, t->lifecycle_generation);
    scheduler_state_require(task_state_init(t));
    task_state_guard_t creation_state;
    scheduler_state_require(task_state_enter(t,scheduler_task_identity(t),false,&creation_state));
#ifdef HOBBYOS_SCHED_NEGATIVE_STALE_SLOT_CAPTURE
    /* Only the fault preparation uses the existing validated test binding
     * for initial placement. Allocation may have migrated its creator; the
     * task is still private and no queue has yet been acquired. */
    if (options->test_cpu_plus_one) destination=options->test_cpu_plus_one-1;
#endif
    scheduler_runqueue_guard_t creation_queue;
    scheduler_runqueue_require(scheduler_runqueue_enter(&g_scheduler_cpus[destination].runqueue,
                                                       false,&creation_queue));
    scheduler_runqueue_require(scheduler_runqueue_bind_private(creation_queue.queue,t));
#ifdef HOBBYOS_SELFTEST
    t->test_numa_initial_slot=destination;
#endif
    scheduler_coordination_lock();
    if (options->test_reap_hold || g_test_hold_next_reap) {
        uint32_t slot=0; while(slot<TEST_REAP_HOLD_MAX&&g_test_reap_hold_ids[slot]!=TASK_ID_INVALID)slot++;
        if (slot == TEST_REAP_HOLD_MAX) {
            g_test_hold_next_reap = 0;
            scheduler_coordination_unlock();
            scheduler_runqueue_require(scheduler_runqueue_leave(&creation_queue));
            scheduler_state_require(task_state_leave(&creation_state));
            scheduler_state_require(task_state_destroy(t));
            irq_restore(lock_flags);
            heap_owner_end(t->id, t->lifecycle_generation);
            kernel_stack_discard(t->stack_owner);
            kfree(t);
            return false;
        }
        g_test_reap_hold_ids[slot]=t->id; g_test_hold_next_reap=0;
    }
    if (options->name && options->name[0])
        sched_copy_name(t->name, sizeof(t->name), options->name);
    else
        sched_make_default_name(t->name, sizeof(t->name), t->id);
    char log_name[32];sched_copy_name(log_name,sizeof(log_name),t->name);
    bool bound=kernel_stack_bind_task(t->stack_owner,t->id,t->lifecycle_generation,t->name);
    guard=scheduler_registry_enter();
    bool published=bound && task_affinity_allows(&t->affinity,destination) &&
        task_registry_publish(&guard,t)==TASK_REGISTRY_OK;
    bool queued=published && enqueue_task_locked(t);
#ifdef HOBBYOS_BACKGROUND_PROBE
    if (queued && options->test_ready_ns)
        __atomic_store_n(options->test_ready_ns, clock_monotonic_ns(), __ATOMIC_RELEASE);
#endif
    if (published && !queued) scheduler_registry_require(task_registry_unpublish(&guard,t));
    if (queued && !kernel_stack_publish(t->stack_owner))
        kpanic("Task stack ownership publication failed");
    /* No reference can escape a rejected creation: insertion and rollback
     * finish under this same guard. Stack allocation/binding stays outside. */
    scheduler_registry_leave(&guard);
    if (!queued)
    {
        for (uint32_t i = 0; i < TEST_REAP_HOLD_MAX; i++)
            if (g_test_reap_hold_ids[i] == t->id)
                g_test_reap_hold_ids[i] = TASK_ID_INVALID;
        scheduler_coordination_unlock();
        scheduler_runqueue_require(scheduler_runqueue_leave(&creation_queue));
        scheduler_state_require(task_state_leave(&creation_state));
        scheduler_state_require(task_state_destroy(t));
        irq_restore(lock_flags);
        heap_owner_end(t->id, t->lifecycle_generation);
        kernel_stack_discard(t->stack_owner);
        kfree(t);
        return false;
    }
    task_handle_t handle={.id=t->id,.lifecycle_generation=t->lifecycle_generation};
    uint32_t log_flags=t->flags;int log_class=t->task_class;
    if(out)*out=handle;
    smp_mask_t class_targets=log_class==TASK_CLASS_INTERACTIVE ? scheduler_class_plan_locked() : (smp_mask_t){0};
    scheduler_coordination_unlock();
    scheduler_runqueue_require(scheduler_runqueue_leave(&creation_queue));
    scheduler_state_require(task_state_leave(&creation_state));
    scheduler_class_signal(class_targets,false);
    irq_restore(lock_flags);

    if (!__atomic_load_n(&g_test_quiet_lifecycle,__ATOMIC_ACQUIRE)) {
        /* The task can already have exited. Format from our private copy
         * after releasing scheduler locks. A single UART submission keeps
         * a simultaneous retirement from splitting the creation record. */
        char line[160];
        int n=ksnprintf(line,sizeof(line),
            "[TASK][CREATE] id=%llu name=%s flags=0x%016llX class=%s source=kthread\n",
            (unsigned long long)handle.id,log_name,(unsigned long long)log_flags,
            log_class==TASK_CLASS_INTERACTIVE ? "INTERACTIVE" : "NORMAL");
        serial_write_all(n>0 && (size_t)n<sizeof(line) ? line :
                         "[TASK][CREATE] status=format-error\n");
    }
    return true;
}

bool thread_create_named_with_class_flags_handle(void (*entry_point)(void *),void *arg,int task_class,const char *name,uint32_t flags,task_handle_t*out)
{
    task_create_options_t options = {.name=name, .task_class=task_class, .flags=flags, .cleanup_fn=NULL, .cleanup_ctx=NULL};
    return thread_create_ex_handle(entry_point,arg,&options,out);
}

bool thread_create_named_with_class_handle(void (*entry_point)(void *),void *arg,int task_class,const char *name,task_handle_t*out)
{
    return thread_create_named_with_class_flags_handle(entry_point,arg,task_class,name,TASK_FLAG_SYSTEM,out);
}

bool thread_create_with_class_handle(void (*entry_point)(void *),void *arg,int task_class,task_handle_t*out)
{
    return thread_create_named_with_class_handle(entry_point,arg,task_class,NULL,out);
}

bool thread_create_named_handle(void (*entry_point)(void *),void *arg,const char *name,task_handle_t*out)
{
    return thread_create_named_with_class_handle(entry_point,arg,TASK_CLASS_NORMAL,name,out);
}

bool thread_create_handle(void (*entry_point)(void *),void *arg,task_handle_t*out)
{
    return thread_create_named_with_class_handle(entry_point,arg,TASK_CLASS_NORMAL,NULL,out);
}
bool thread_create_ex(void(*fn)(void*),void*arg,const task_create_options_t*o){return thread_create_ex_handle(fn,arg,o,NULL);}
bool thread_create_named_with_class_flags(void(*fn)(void*),void*arg,int c,const char*n,uint32_t f){return thread_create_named_with_class_flags_handle(fn,arg,c,n,f,NULL);}
bool thread_create_named_with_class(void(*fn)(void*),void*arg,int c,const char*n){return thread_create_named_with_class_handle(fn,arg,c,n,NULL);}
bool thread_create_with_class(void(*fn)(void*),void*arg,int c){return thread_create_with_class_handle(fn,arg,c,NULL);}
bool thread_create_named(void(*fn)(void*),void*arg,const char*n){return thread_create_named_handle(fn,arg,n,NULL);}
bool thread_create(void(*fn)(void*),void*arg){return thread_create_handle(fn,arg,NULL);}

static cpu_slot_t current_cpu_slot_pinned_or_panic(void)
{
    if (irq_is_enabled()) kpanic("SCHED: CPU-local access without pin");
    cpu_slot_t slot = CPU_SLOT_INVALID;
    if (!cpu_local_current_slot(&slot) || slot >= HOBBYOS_MAX_CPUS)
    {
        /* Panic deliberately denies normal GS access. A peer must join the
         * existing emergency halt before diagnostics can corrupt its owner. */
        extern volatile int g_panic_in_progress;
        if (__atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE))
            panic_halt_secondary();
        serial_write_all("[SCHED][BOOT] ERROR code=UNKNOWN_CPU apic=");
        sched_serial_dec(lapic_get_id());
        serial_write_all("\n");
        kpanic("SCHED: current CPU has no logical slot");
    }
    return slot;
}

static bool task_context_blockable(task_t *t)
{
    return scheduler_is_started() && t && !(t->flags & TASK_FLAG_IDLE) &&
           t->state == TASK_RUNNING && t->on_cpu;
}

bool scheduler_current_context_can_block(void)
{
    if (preempt_count()) return false;
    irq_flags_t flags = irq_save();
    cpu_slot_t slot;
    interrupt_cpu_snapshot_t context;
    bool permitted = cpu_local_current_slot(&slot) &&
        !cpu_local_self_raw()->exception_depth &&
        interrupt_context_snapshot(slot, &context) && !context.depth &&
        !context.preempt_epilogue && task_context_blockable(current_task_pinned(slot));
    extern volatile int g_panic_in_progress;
    permitted = permitted && !__atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE);
    irq_restore(flags);
    return permitted;
}

bool scheduler_wait_admit(scheduler_wait_admission_t *admission,
                          uint32_t object_references)
{
    if (!admission || object_references > 1u) return false;
    *admission = (scheduler_wait_admission_t){0};
    if (!scheduler_current_context_can_block()) return false;
    if (!scheduler_current_task_handle(&admission->owner)) return false;
    admission->object_references = object_references;
    admission->admitted = 1;
    return true;
}

static task_wait_result_t wake_reason_to_result(task_wake_reason_t reason)
{
    switch (reason) {
    case TASK_WAKE_SIGNAL: return TASK_WAIT_RESULT_OK;
    case TASK_WAKE_TIMEOUT: return TASK_WAIT_RESULT_TIMEOUT;
    case TASK_WAKE_CANCELLED: return TASK_WAIT_RESULT_CANCELLED;
    case TASK_WAKE_SPURIOUS: return TASK_WAIT_RESULT_SPURIOUS;
    default: return TASK_WAIT_RESULT_ERROR;
    }
}

static bool task_has_pending_cancellation_locked(const task_t *t)
{
    return t && (t->flags & TASK_FLAG_KILLABLE) &&
           !(t->flags & TASK_FLAG_KILL_PROTECTED) && t->kill_pending &&
           !t->exit_started;
}

static scheduler_block_prepare_result_t scheduler_prepare_block_common(
    wait_queue_t *wq, task_state_t state, task_wait_kind_t kind,
    uintptr_t object_key, task_block_token_t *out_token, bool interruptible,
    const scheduler_wait_admission_t *admission)
{
    if (!out_token || !admission || !admission->admitted || irq_is_enabled() ||
        preempt_count() != admission->object_references || kind == TASK_WAIT_NONE ||
        (state != TASK_BLOCKED && state != TASK_SLEEPING))
        return SCHED_BLOCK_ERROR;
    memset(out_token, 0, sizeof(*out_token));
    cpu_slot_t slot = current_cpu_slot_pinned_or_panic();
    task_t *t = current_task_pinned(slot);
    scheduler_task_transaction_t transaction=scheduler_task_enter_coordinated(t);
    if (!t || t->id != admission->owner.id ||
        t->lifecycle_generation != admission->owner.lifecycle_generation ||
        (t->flags & TASK_FLAG_IDLE) || !t->on_cpu || t->state != TASK_RUNNING ||
        t->queue_membership != TASK_QUEUE_NONE || t->wait_active || t->wait_generation == UINT64_MAX)
    { g_waits_prepare_errors++; scheduler_task_leave(&transaction); return SCHED_BLOCK_ERROR; }
    bool cancel = interruptible && task_has_pending_cancellation_locked(t);
#ifdef HOBBYOS_WAIT_NEGATIVE_IGNORE_PREBLOCK_CANCEL
    if (cancel && g_preblock_negative.armed && !g_preblock_negative.consumed &&
        g_preblock_negative.target.id == t->id &&
        g_preblock_negative.target.lifecycle_generation == t->lifecycle_generation &&
        g_preblock_negative.kind == kind && g_preblock_negative.object_key == object_key) {
        g_preblock_negative.consumed = 1;
        cancel = false;
    }
#endif
    if (cancel) {
        g_waits_preblock_cancelled++;
        scheduler_task_leave(&transaction);
        return SCHED_BLOCK_CANCELLED;
    }
    t->wait_generation++; if (!t->wait_generation) { g_waits_prepare_errors++; scheduler_task_leave(&transaction); return SCHED_BLOCK_ERROR; }
    t->wait_kind = kind; t->wake_reason = TASK_WAKE_NONE; t->wait_active = 1;
    t->wait_object_key = object_key; t->state = state; t->deferred_ready = 0;
    if (wq && !waitqueue_attach_locked(wq, t))
    { t->state = TASK_RUNNING; t->wait_active = 0; t->wait_kind = TASK_WAIT_NONE; t->wake_reason = TASK_WAKE_NONE; t->wait_object_key = 0; t->deferred_ready = 0; g_waits_prepare_errors++; scheduler_task_leave(&transaction); return SCHED_BLOCK_ERROR; }
    out_token->task = t; out_token->lifecycle_generation = t->lifecycle_generation;
    out_token->wait_generation = t->wait_generation; out_token->kind = kind; out_token->prepared = 1;
    out_token->state_guard=transaction.state;
    out_token->queue_guard=transaction.queue;
    g_scheduler_cpus[slot].transition_owner=scheduler_task_identity(t);
    g_scheduler_cpus[slot].transition_wait_generation=t->wait_generation;
    g_scheduler_cpus[slot].transition_kind=TASK_TRANSITION_WAIT;
    g_waits_prepared++;
    scheduler_coordination_unlock();
    return SCHED_BLOCK_PREPARED;
}

bool scheduler_prepare_block(wait_queue_t *wq, task_state_t state,
                             task_wait_kind_t kind, uintptr_t object_key,
                             task_block_token_t *out_token,
                             const scheduler_wait_admission_t *admission)
{
    return scheduler_prepare_block_common(wq, state, kind, object_key,
                                          out_token, false, admission) == SCHED_BLOCK_PREPARED;
}

scheduler_block_prepare_result_t scheduler_prepare_block_interruptible(
    wait_queue_t *wq, task_state_t state, task_wait_kind_t kind,
    uintptr_t object_key, task_block_token_t *out_token,
    const scheduler_wait_admission_t *admission)
{
    return scheduler_prepare_block_common(wq, state, kind, object_key,
                                          out_token, true, admission);
}

void scheduler_wait_stats_snapshot(scheduler_wait_stats_t *out)
{
    if (!out) return;
    irq_flags_t flags = scheduler_coordination_irqsave();
    out->prepared = g_waits_prepared;
    out->committed = g_waits_committed;
    out->aborted = g_waits_aborted;
    out->preblock_cancelled = g_waits_preblock_cancelled;
    out->prepare_errors = g_waits_prepare_errors;
    scheduler_coordination_irqrestore( flags);
}

bool scheduler_test_arm_ignore_preblock_cancel(task_handle_t target,
    task_wait_kind_t kind, uintptr_t object_key)
{
#ifndef HOBBYOS_WAIT_NEGATIVE_IGNORE_PREBLOCK_CANCEL
    (void)target; (void)kind; (void)object_key; return false;
#else
    if (target.id == TASK_ID_INVALID || kind == TASK_WAIT_NONE) return false;
    irq_flags_t flags = scheduler_coordination_irqsave();
    bool ok = !g_preblock_negative.armed;
    if (ok) {
        g_preblock_negative.armed = 1; g_preblock_negative.consumed = 0;
        g_preblock_negative.target = target; g_preblock_negative.kind = kind;
        g_preblock_negative.object_key = object_key; g_preblock_negative.generation++;
    }
    scheduler_coordination_irqrestore( flags); return ok;
#endif
}

void scheduler_test_preblock_negative_snapshot(scheduler_test_preblock_negative_t *out)
{
    if (!out) return;
    irq_flags_t flags = scheduler_coordination_irqsave();
    *out = g_preblock_negative;
    scheduler_coordination_irqrestore( flags);
}

void scheduler_test_clear_preblock_negative(void)
{
    irq_flags_t flags = scheduler_coordination_irqsave();
    uint64_t generation = g_preblock_negative.generation;
    memset(&g_preblock_negative, 0, sizeof(g_preblock_negative));
    g_preblock_negative.generation = generation + 1;
    scheduler_coordination_irqrestore( flags);
}

static cpu_slot_t scheduler_begin_wait_selection(task_block_token_t *token)
{
    if (!token || !token->prepared || !token->task ||
        irq_is_enabled() || preempt_count() != 2u ||
        !task_state_held(&token->state_guard) || token->state_guard.task!=token->task ||
        !scheduler_runqueue_owned(token->queue_guard.queue))
        kpanic("SCHED: block commit retains external protection");
    task_t *t = token->task;
    cpu_slot_t slot = t->current_cpu_slot;
    if (slot >= HOBBYOS_MAX_CPUS || g_scheduler_cpus[slot].current != t ||
        !t->wait_active || t->wait_generation != token->wait_generation ||
        t->lifecycle_generation != token->lifecycle_generation || t->wait_kind != token->kind)
        kpanic("SCHED: prepared wait identity changed");
    scheduler_coordination_lock();++g_waits_committed;scheduler_coordination_unlock();
    /* The current-task transition token survives this bounded selection window.
     * A wake can set deferred_ready, but cannot steal the running task. */
    scheduler_runqueue_require(scheduler_runqueue_leave(&token->queue_guard));
    scheduler_state_require(task_state_leave(&token->state_guard));
#ifdef HOBBYOS_SELFTEST
    scheduler_wake_test_boundary(t,1);
#endif
    return slot;
}

static task_wait_result_t scheduler_complete_wait(task_block_token_t *token)
{
    /* Only the task pointer survives the switch. The old CPU/slot/selection
     * objects are no longer used; current execution owns this task's lifetime. */
    task_t *t=token->task;
    scheduler_task_transaction_t transaction=scheduler_task_enter(t);
    if (current_task_pinned(current_cpu_slot_pinned_or_panic())!=t ||
        t->lifecycle_generation!=token->lifecycle_generation ||
        t->wait_generation!=token->wait_generation || !t->wait_active)
        kpanic("SCHED: resumed wait identity changed");
    task_wake_reason_t reason = t->wake_reason;
    if (reason==TASK_WAKE_NONE || t->deferred_ready || t->wake_intent.stage!=TASK_WAKE_INTENT_NONE)
        kpanic("SCHED: incomplete wake resumed");
    t->wait_active = 0; t->wait_kind = TASK_WAIT_NONE; t->wait_object_key = 0; t->wake_reason = TASK_WAKE_NONE;
    scheduler_task_leave(&transaction);
    token->prepared = 0; token->task = NULL;
    return wake_reason_to_result(reason);
}

task_wait_result_t scheduler_commit_block(task_block_token_t *token)
{
    if (!token || !token->prepared || !token->task) return TASK_WAIT_RESULT_ERROR;
    (void)scheduler_begin_wait_selection(token);
    schedule_voluntary();
    return scheduler_complete_wait(token);
}

void scheduler_abort_block(task_block_token_t *token, task_wake_reason_t reason)
{
    (void)reason;
    if (!token || !token->prepared || !token->task) return;
    task_t *t = token->task;
    if (!task_state_held(&token->state_guard) || token->state_guard.task!=t ||
        current_task_pinned(current_cpu_slot_pinned_or_panic())!=t ||
        t->wait_generation!=token->wait_generation ||
        t->lifecycle_generation!=token->lifecycle_generation)
        kpanic("SCHED: invalid prepared wait abort");
    scheduler_coordination_lock();
    if (t->queue_membership == TASK_QUEUE_WAIT) queue_detach_locked(t);
    t->state = TASK_RUNNING; t->wait_active = 0; t->wait_kind = TASK_WAIT_NONE;
    t->wake_reason = TASK_WAKE_NONE; t->wait_object_key = 0; t->deferred_ready = 0; g_waits_aborted++;
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[t->current_cpu_slot];
    cpu->transition_owner=TASK_HANDLE_INVALID;
    cpu->transition_wait_generation=0;
    cpu->transition_kind=TASK_TRANSITION_NONE;
    token->prepared = 0; token->task = NULL; scheduler_coordination_unlock();
    scheduler_runqueue_require(scheduler_runqueue_leave(&token->queue_guard));
    scheduler_state_require(task_state_leave(&token->state_guard));
}

static uint32_t scheduler_wake_destination_locked(const task_t *task)
{
    uint32_t preferred=scheduler_wake_preferred_slot(task);
    if (!scheduler_eligible(task,preferred)) return TASK_CPU_SLOT_NONE;
    uint32_t waker=scheduler_wake_runtime_slot();
    if (!scheduler_eligible(task,waker)) waker=TASK_CPU_SLOT_NONE;
    if (task->schedule_count && task->last_cpu_slot<g_cpu_count) {
        const scheduler_placement_t *map=&g_placement[task->last_cpu_slot];
        uint32_t best=TASK_CPU_SLOT_NONE;
        for (uint32_t i=0;i<map->count;++i) {
            uint32_t slot=map->order[i];
            if (i && map->level[slot]==PLACEMENT_DISTANT) break;
            if (best!=TASK_CPU_SLOT_NONE && (best==task->last_cpu_slot ||
                map->level[slot]!=map->level[best])) break;
            if (!scheduler_eligible(task,slot)) continue;
#ifdef HOBBYOS_SELFTEST
            if (task->test_cpu_plus_one && task->test_cpu_plus_one!=slot+1) continue;
#endif
            scheduler_cpu_state_t *peer=&g_scheduler_cpus[slot];
            if (__atomic_load_n(&peer->idle_offer,__ATOMIC_ACQUIRE) &&
                !__atomic_load_n(&peer->runqueue.class_hint,__ATOMIC_ACQUIRE) &&
                !remote_wake_pending(&peer->inbox) && scheduler_class_open(slot)) {
                if (best==TASK_CPU_SLOT_NONE ||
                    scheduler_memory_prefer(task,task->last_cpu_slot,slot,best)) best=slot;
            }
        }
        if (best!=TASK_CPU_SLOT_NONE) {
#ifdef HOBBYOS_SELFTEST
                if (g_balance_trace.wake_index) {
                    balance_wake_t *event=&g_balance_trace.wake[g_balance_trace.wake_index-1];
                    if (event->owner.id==task->id && event->owner.lifecycle_generation==task->lifecycle_generation)
                        event->offered=1;
                }
#endif
            return best;
        }
    }
    if (task->task_class==TASK_CLASS_INTERACTIVE) {
        if (scheduler_class_open(preferred)) return preferred;
        if (waker!=TASK_CPU_SLOT_NONE && scheduler_class_open(waker)) return waker;
        uint32_t best=TASK_CPU_SLOT_NONE;
        for (cpu_slot_t slot=0;slot<g_cpu_count;++slot)
            if (scheduler_eligible(task,slot) && scheduler_class_open(slot) &&
                (best==TASK_CPU_SLOT_NONE || scheduler_memory_prefer(task,
                    task->schedule_count ? task->last_cpu_slot : waker,slot,best))) best=slot;
        if (best!=TASK_CPU_SLOT_NONE) return best;
    }
    if (__atomic_load_n(&g_scheduler_cpus[preferred].resident_interactive,
                        __ATOMIC_ACQUIRE) && waker!=TASK_CPU_SLOT_NONE)
        preferred=waker;
    return preferred;
}

static bool scheduler_wake_intent_valid(const task_t *task, task_wake_intent_stage_t stage)
{
    const task_wake_intent_t *intent=&task->wake_intent;
    return intent->stage==stage && intent->owner.id==task->id &&
        intent->owner.lifecycle_generation==task->lifecycle_generation &&
        intent->wait_generation==task->wait_generation && task->wait_active &&
        intent->sequence==task->wake_count && intent->sequence &&
        intent->source_generation==task->runqueue_generation &&
        intent->source_slot==task->runqueue_slot &&
        intent->cell<STACK_TASK_SLOTS && intent->cell_generation &&
        task->stack_owner.slot==STACK_CPU_SLOTS+intent->cell &&
        __atomic_load_n(&g_wake_cells[intent->cell].generation,__ATOMIC_ACQUIRE)==intent->cell_generation &&
        scheduler_wake_slot_online(intent->producer_slot) &&
        scheduler_eligible(task,intent->destination_slot) &&
        intent->reason==task->wake_reason && intent->reason!=TASK_WAKE_NONE &&
        task->deferred_ready && task->queue_membership==TASK_QUEUE_NONE &&
        !task->reservation_sequence && !task->reap_claimed &&
        (task->state==TASK_BLOCKED || task->state==TASK_SLEEPING);
}

/* The immutable topology and binding are available before producers open.
 * A pre-release descriptor remains visible to the first voluntary/idle pass. */
static bool scheduler_notice_binding(cpu_slot_t source, cpu_slot_t destination)
{
    if (source == TASK_CPU_SLOT_NONE || !irq_bootstrap_cpu_irq_ready(source) ||
        !irq_bootstrap_cpu_irq_ready(destination)) return false;
    scheduler_cpu_state_t *cpu = &g_scheduler_cpus[destination];
    const cpu_local_t *binding = cpu_local_remote(destination);
    if (!binding || !__atomic_load_n(&binding->bound, __ATOMIC_ACQUIRE) ||
        binding->slot != destination || binding->apic_id != cpu->apic_id ||
        g_cpus[destination].apic_id != cpu->apic_id ||
        !scheduler_cpu_irq_preemption_enabled(destination) ||
        !scheduler_cpu_bootstrap_handoff_complete(destination))
        kpanic("SCHED: invalid reschedule destination binding");
    return true;
}

#ifdef HOBBYOS_SELFTEST
remote_wake_hold_t g_remote_hold;

/* No production lock or borrowed task pointer survives to this boundary.
 * Both real producers must reach it before either can publish. */
static void scheduler_remote_test_overlap(const task_wake_intent_t *intent)
{
    remote_wake_hold_t *hold=&g_remote_hold;
    if (!__atomic_load_n(&hold->held,__ATOMIC_ACQUIRE) ||
        __atomic_load_n(&hold->released,__ATOMIC_ACQUIRE)) return;
    for (unsigned i=0;i<2;++i) {
        if (intent->owner.id!=hold->subject[i].id ||
            intent->owner.lifecycle_generation!=hold->subject[i].lifecycle_generation ||
            intent->wait_generation!=hold->wait[i] || intent->destination_slot!=hold->target) continue;
        __atomic_fetch_or(&hold->staged,1u<<i,__ATOMIC_ACQ_REL);
        for (unsigned n=0;n<10000000u && clock_monotonic_ns()<hold->deadline;++n) {
            if (__atomic_load_n(&hold->staged,__ATOMIC_ACQUIRE)==3u) {
                __atomic_fetch_or(&hold->overlap,1u<<i,__ATOMIC_RELEASE);
                return;
            }
            spin_cpu_relax();
        }
        __atomic_store_n(&hold->error,1,__ATOMIC_RELEASE);
    }
}

bool scheduler_remote_test_hold(void)
{
    remote_wake_hold_t *hold=&g_remote_hold;
    irq_flags_t flags=irq_save();
    if (preempt_count() || cpu_local_slot_raw()!=hold->target) {
        irq_restore(flags);
        return false;
    }
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[hold->target];
    scheduler_runqueue_guard_t guard;
    scheduler_runqueue_require(scheduler_runqueue_enter(&cpu->runqueue,false,&guard));
    hold->deadline=clock_monotonic_ns()+UINT64_C(3000000000);
    hold->lease=guard.lease;
    hold->before=cpu->inbox.consumed;
    __atomic_store_n(&hold->held,1,__ATOMIC_RELEASE);
    bool ok=false;
    for (unsigned n=0;n<10000000u && clock_monotonic_ns()<hold->deadline;++n) {
        if (__atomic_load_n(&hold->returned,__ATOMIC_ACQUIRE)==3u) {
            ok=scheduler_runqueue_owned(&cpu->runqueue) && guard.lease==cpu->runqueue.lease &&
                !irq_is_enabled() && preempt_count()==1 &&
                __atomic_load_n(&hold->overlap,__ATOMIC_ACQUIRE)==3u;
            for (unsigned i=0;i<2;++i) {
                const reschedule_publication_t *sent=&hold->sent[i];
                uint32_t index=sent->cell;
                if (index>=STACK_TASK_SLOTS ||
                    !(__atomic_load_n(&cpu->inbox.bits[index/64u],__ATOMIC_ACQUIRE)&remote_wake_bit(index)) ||
                    g_wake_cells[index].value.cell_generation!=sent->cell_generation ||
                    g_wake_cells[index].value.owner.id!=hold->subject[i].id) ok=false;
            }
            break;
        }
        spin_cpu_relax();
    }
    hold->after=cpu->inbox.consumed;
    __atomic_store_n(&hold->released,1,__ATOMIC_RELEASE);
    scheduler_runqueue_require(scheduler_runqueue_leave(&guard));
    irq_restore(flags);
    return ok && hold->after==hold->before;
}

bool scheduler_remote_test_current(remote_wake_receipt_t *out)
{
    if (!out || irq_is_enabled() || !cpu_local_runtime_ready()) return false;
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[cpu_local_slot_raw()];
    task_t *task=cpu->current;
    if (!task || !task->on_cpu || task->test_drain_slot!=cpu->slot ||
        !task->test_drain_generation || task->test_drain_generation!=task->wake_intent.cell_generation)
        return false;
    *out=(remote_wake_receipt_t){task->test_drain_generation,task->test_drain_ready,
        task->test_drain_received,task->test_drain_decision,task->test_drain_slot};
    return true;
}
#endif

static reschedule_notice_t scheduler_publish_remote(const task_wake_intent_t *intent)
{
    cpu_slot_t source=scheduler_wake_runtime_slot(), destination=intent->destination_slot;
    if (source!=intent->producer_slot || source==destination || !scheduler_wake_slot_online(destination))
        kpanic("SCHED: remote wake publisher changed");
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[destination];
#ifdef HOBBYOS_SELFTEST
    scheduler_remote_test_overlap(intent);
#endif
    remote_wake_publish(&cpu->inbox,g_wake_cells,intent);
    if (!scheduler_notice_binding(source,destination)) return (reschedule_notice_t){0};
    reschedule_notice_t notice=reschedule_ipi_publish(&cpu->notification,source,destination,cpu->apic_id);
#ifdef HOBBYOS_SELFTEST
    /* Only this sender writes its own observation with IF clear. */
    g_scheduler_cpus[source].test_ipi_publication=(reschedule_publication_t){
        .task=intent->owner,.wait_generation=intent->wait_generation,
        .cell=intent->cell,.cell_generation=intent->cell_generation,
        .wake_sequence=intent->sequence,.source=source,.notice=notice};
#endif
    return notice;
}

static reschedule_notice_t scheduler_wake_notice_locked(task_t *task, cpu_slot_t destination)
{
    scheduler_cpu_state_t *cpu = &g_scheduler_cpus[destination];
    cpu_slot_t source = scheduler_wake_runtime_slot();
    if (source!=destination || !scheduler_runqueue_owned(&cpu->runqueue) || !cpu->current)
        kpanic("SCHED: local wake lacks destination ownership");
    if (!scheduler_notice_binding(source,destination)) return (reschedule_notice_t){0};
    bool interactive = task->task_class == TASK_CLASS_INTERACTIVE;
    if (cpu->current != cpu->idle &&
        (!interactive || cpu->current->task_class == TASK_CLASS_INTERACTIVE))
        return (reschedule_notice_t){0};
    if (!interactive && (g_interactive_available || g_wake_stats.interactive_pending))
        return (reschedule_notice_t){0};
#ifdef HOBBYOS_SELFTEST
    if (!scheduler_queue_first(&cpu->runqueue, interactive ? SCHED_SELECT_INTERACTIVE :
                               SCHED_SELECT_NORMAL, destination, 0))
        return (reschedule_notice_t){0};
#endif
    reschedule_notice_t notice = reschedule_ipi_publish(&cpu->notification, source,
                                                       destination, cpu->apic_id);
#ifdef HOBBYOS_SELFTEST
    cpu->test_ipi_publication = (reschedule_publication_t){
        .task=scheduler_task_identity(task), .wait_generation=task->wait_generation,
        .wake_sequence=task->wake_count, .source=source, .notice=notice};
#endif
    return notice;
}

#ifdef HOBBYOS_SELFTEST
uint64_t scheduler_class_test_settled(void)
{
    if (irq_is_enabled() || !cpu_local_runtime_ready()) return 0;
    return g_scheduler_cpus[cpu_local_slot_raw()].class_settled;
}

bool scheduler_ipi_test_publication(cpu_slot_t slot, reschedule_publication_t *out)
{
    if (!out || !scheduler_wake_slot_online(slot)) return false;
    irq_flags_t flags = irq_save();
    cpu_slot_t source=scheduler_wake_runtime_slot();
    if (source!=TASK_CPU_SLOT_NONE) *out=g_scheduler_cpus[source].test_ipi_publication;
    irq_restore(flags);
    return source!=TASK_CPU_SLOT_NONE && out->notice.sequence && out->notice.destination==slot;
}
#endif

/* This part may run under the delivery gate. Only validate existing ownership,
 * enqueue and write the READY record. Class census and notices follow outside. */
static bool scheduler_wake_publish_locked(task_t *task, uint32_t destination)
{
    scheduler_runqueue_t *source=scheduler_task_queue(task);
    if (!scheduler_eligible(task,destination) || task->wake_intent.destination_slot!=destination) return false;
    scheduler_runqueue_t *target=&g_scheduler_cpus[destination].runqueue;
    if (!scheduler_coordination_owned()) kpanic("SCHED: wake publication lacks coordination");
    if (scheduler_runqueue_wake(source,target,task)!=SCHED_RUNQ_OK) return false;
#ifdef HOBBYOS_SELFTEST
    /* The real enqueue precedes any later load transfer or assignment. */
    if (task->wake_reason == TASK_WAKE_TIMEOUT) {
        task->test_timeout_queue = task->runqueue_slot;
        ++task->test_timeout_publications;
    }
    if (g_balance_trace.wake_index) {
        balance_wake_t *event=&g_balance_trace.wake[g_balance_trace.wake_index-1];
        if (event->owner.id==task->id && event->owner.lifecycle_generation==task->lifecycle_generation) {
            event->consumed=task->wake_intent.cell_generation;
            event->published=destination;
            ++event->deliveries;
        }
    }
#endif
    ++g_wake_stats.ready;
    task->deferred_ready=0;
    task->wake_intent.stage=TASK_WAKE_INTENT_NONE;
    return true;
}

static bool scheduler_wake_publish_local(task_t *task, uint32_t destination,
                                         scheduler_delivery_t *notice)
{
    if (!scheduler_wake_publish_locked(task,destination)) return false;
    if (task->task_class==TASK_CLASS_INTERACTIVE)
        scheduler_class_refresh(&g_scheduler_cpus[destination].runqueue);
    if (notice) {
        notice->local = scheduler_wake_notice_locked(task, destination);
        if (task->task_class==TASK_CLASS_INTERACTIVE)
            notice->class_targets=scheduler_class_plan_locked();
    }
    return true;
}

static void scheduler_wake_stage_remote(task_t *task, scheduler_delivery_t *notice)
{
    task->wake_intent.stage=TASK_WAKE_INTENT_REMOTE;
    task->wake_intent.producer_slot=scheduler_wake_runtime_slot();
    task->deferred_ready=1;
    notice->remote=task->wake_intent;
    ++g_wake_stats.remote_admitted;
}

static void scheduler_wake_release_cell(const task_t *task)
{
    const task_wake_intent_t *intent=&task->wake_intent;
    if (!g_wake_stats.delivery_pins || intent->cell>=STACK_TASK_SLOTS ||
        !remote_wake_release(&g_wake_cells[intent->cell],intent->cell_generation))
        kpanic("SCHED: stale wake retirement");
}

static void scheduler_wake_retire_locked(const task_t *task)
{
    --g_wake_stats.delivery_pins;
    if (task->task_class==TASK_CLASS_INTERACTIVE) {
        if (!g_wake_stats.interactive_pending) kpanic("SCHED: wake class conservation failed");
        scheduler_cpu_state_t *cpu=&g_scheduler_cpus[task->wake_intent.destination_slot];
        if (!cpu->interactive_arrivals) kpanic("SCHED: missing class arrival");
        --cpu->interactive_arrivals;
        --g_wake_stats.interactive_pending;
    }
}

static task_observation_status_t scheduler_delivery_preimage(task_observation_row_t *, void *);

static bool scheduler_wake_matches(const task_t *task, const task_wake_intent_t *value)
{
    const task_wake_intent_t *intent=&task->wake_intent;
    return scheduler_wake_intent_valid(task,TASK_WAKE_INTENT_REMOTE) &&
        !task->on_cpu && task->current_cpu_slot==TASK_CPU_SLOT_NONE &&
        value->stage==intent->stage && value->owner.id==intent->owner.id &&
        value->owner.lifecycle_generation==intent->owner.lifecycle_generation &&
        value->wait_generation==intent->wait_generation && value->sequence==intent->sequence &&
        value->source_generation==intent->source_generation && value->source_slot==intent->source_slot &&
        value->destination_slot==intent->destination_slot && value->producer_slot==intent->producer_slot &&
        value->reason==intent->reason && value->cell==intent->cell &&
        value->cell_generation==intent->cell_generation;
}

static bool scheduler_wake_try_registry(task_registry_guard_t *guard)
{
    task_registry_result_t result=task_registry_try_enter(guard);
    if (result==TASK_REGISTRY_BUSY) return false;
    scheduler_registry_require(result);
    return true;
}

static bool scheduler_wake_consume(scheduler_cpu_state_t *cpu, uint32_t index)
{
    const task_wake_intent_t value=g_wake_cells[index].value;
    if (value.cell!=index || value.destination_slot!=cpu->slot ||
        value.producer_slot==cpu->slot || !value.cell_generation)
        kpanic("SCHED: misdirected wake descriptor");

    /* Reconstitute the already owned reference. Only this CPU can surrender
     * it, so no temporary lookup pin has to be dropped on a failed try. */
    task_registry_guard_t registry;
    if (!scheduler_wake_try_registry(&registry)) return false;
    task_t *task=scheduler_registry_find(&registry,value.owner.id);
    if (!task || task->lifecycle_generation!=value.owner.lifecycle_generation ||
        !task_registry_reference_count(task) || task->reap_claimed)
        kpanic("SCHED: missing wake delivery reference");
    scheduler_registry_leave(&registry);
    task_registry_reference_t pin={task,value.owner};
    task_state_guard_t state;
    task_state_result_t locked=task_state_enter(task,value.owner,true,&state);
    if (locked==TASK_STATE_BUSY) return false;
    scheduler_state_require(locked);
    scheduler_runqueue_guard_t guard;
    scheduler_runqueue_result_t queue=scheduler_runqueue_enter(&cpu->runqueue,true,&guard);
    bool consumed=false;
    smp_mask_t targets={0};
    if (queue==SCHED_RUNQ_BUSY) goto release_task;
    scheduler_runqueue_require(queue);
    if (!scheduler_coordination_trylock()) goto release_queue;
    if (!scheduler_wake_try_registry(&registry)) goto release_coordination;
    if (!scheduler_wake_matches(task,&value))
        kpanic("SCHED: inconsistent live wake identity");
    if (task_observation_cut_preserve(&g_task_observation_cut,value.owner,
                                      scheduler_delivery_preimage,task)!=TASK_OBSERVE_OK)
        kpanic("SCHED: invalid wake observation preimage");
    /* R excludes unlink and rename, but an RCU reader may own admission.
     * Reserve once while the bit is still visible. No fallible try follows. */
    task_registry_delivery_t held;
    task_registry_result_t result=task_registry_delivery_try(&registry,&pin,&held);
    if (result==TASK_REGISTRY_BUSY) goto release_registry;
    scheduler_registry_require(result);
    if (!remote_wake_claim(&cpu->inbox,g_wake_cells,index,value.cell_generation))
        kpanic("SCHED: duplicate wake consumption");
    REMOTE_WAKE_BOUNDARY(4,index);
    if (!scheduler_wake_publish_locked(task,cpu->slot))
        kpanic("SCHED: admitted remote wake publication failed");
    scheduler_wake_release_cell(task);
    task_registry_delivery_put(&registry,&held);
#ifdef HOBBYOS_SELFTEST
    task->test_drain_slot=cpu->slot;
    task->test_drain_generation=value.cell_generation;
    task->test_drain_ready=task->runqueue_generation;
    task->test_drain_received=cpu->notification.received;
    task->test_drain_decision=cpu->notification.due;
#endif
    scheduler_wake_retire_locked(task);
    if (task->task_class==TASK_CLASS_INTERACTIVE) {
        scheduler_class_refresh(&cpu->runqueue);
        targets=scheduler_class_plan_locked();
        /* The drain runs immediately before selection on this CPU. */
        smp_remove(&targets,cpu->slot);
    }
    ++g_wake_stats.remote_ready;
    ++cpu->inbox.consumed;
    consumed=true;
release_registry:
    scheduler_registry_leave(&registry);
release_coordination:
    scheduler_coordination_unlock();
release_queue:
    scheduler_runqueue_require(scheduler_runqueue_leave(&guard));
release_task:
    scheduler_state_require(task_state_leave(&state));
    scheduler_class_signal(targets,false);
    return consumed;
}

static void scheduler_remote_drain(scheduler_cpu_state_t *cpu)
{
    extern volatile int g_panic_in_progress;
    remote_wake_queue_t *inbox=&cpu->inbox;
    interrupt_cpu_snapshot_t context;
    if (irq_is_enabled() || !scheduler_is_started() || preempt_count() ||
        __atomic_load_n(&g_panic_in_progress,__ATOMIC_ACQUIRE) ||
        scheduler_wake_runtime_slot()!=cpu->slot || !cpu->handoff_complete ||
        cpu->handoff.active || !cpu->irq_preemption_enabled || !cpu->current ||
        !cpu_local_self_raw()->preempt_active || cpu_local_self_raw()->exception_depth ||
        !interrupt_context_snapshot(cpu->slot,&context) || context.depth ||
        context.preempt_epilogue) return;
    if (inbox->draining) {
        inbox->due=1;
        interrupts_request_reschedule();
        return;
    }
    inbox->draining=1;
    inbox->due=0;
    uint32_t attempts=0, index;
    uint64_t before=inbox->consumed;
    for (unsigned scan=0;scan<2;++scan) {
        uint32_t remaining=STACK_TASK_SLOTS;
        while (attempts<REMOTE_WAKE_BUDGET && remote_wake_next(inbox,&remaining,&index)) {
            ++attempts;
            if (!scheduler_wake_consume(cpu,index) && inbox->busy!=UINT64_MAX) ++inbox->busy;
        }
        /* After an entirely busy pass on idle, use only the remaining
         * attempts for one fresh traversal. No lock is held between tries. */
        if (scan || !attempts || attempts==REMOTE_WAKE_BUDGET ||
            cpu->current!=cpu->idle || inbox->consumed!=before) break;
        REMOTE_WAKE_BOUNDARY(8,cpu->slot);
    }
    REMOTE_WAKE_BOUNDARY(5,cpu->slot);
    if (remote_wake_pending(inbox)) {
        inbox->due=1;
        if (attempts==REMOTE_WAKE_BUDGET && inbox->budget_exits!=UINT64_MAX) ++inbox->budget_exits;
    }
    REMOTE_WAKE_BOUNDARY(6,cpu->slot);
    inbox->draining=0;
    if (inbox->due) interrupts_request_reschedule();
}

static void scheduler_wake_complete(task_registry_reference_t *reference)
{
    task_t *task=reference->task;
    scheduler_task_transaction_t transaction=scheduler_wake_enter(task,true);
    if (!scheduler_wake_intent_valid(task,TASK_WAKE_INTENT_COMPLETION) || task->on_cpu ||
        task->current_cpu_slot!=TASK_CPU_SLOT_NONE ||
        reference->handle.id!=task->id ||
        reference->handle.lifecycle_generation!=task->lifecycle_generation ||
        !g_wake_stats.completion_references)
        kpanic("SCHED: invalid wake completion obligation");
    uint32_t destination=task->wake_intent.destination_slot;
    if (destination!=scheduler_wake_runtime_slot()) {
        scheduler_wake_stage_remote(task,&transaction.notice);
        *reference=(task_registry_reference_t){0}; /* The descriptor owns the pin. */
    } else {
        if (!scheduler_wake_publish_local(task,destination,&transaction.notice))
            kpanic("SCHED: deferred wake publication failed");
        scheduler_wake_release_cell(task);
        scheduler_reference_put(reference);
        scheduler_wake_retire_locked(task);
    }
    ++g_wake_stats.completed;
    --g_wake_stats.completion_references;
    scheduler_task_leave(&transaction);
}

void scheduler_wake_stats_snapshot(scheduler_wake_stats_t *out)
{
    if (!out) return;
    irq_flags_t flags=scheduler_coordination_irqsave();
    *out=g_wake_stats;
    scheduler_coordination_irqrestore(flags);
}

static scheduler_wake_status_t scheduler_wake_task_locked(task_t *t, uint64_t lifecycle,
    uint64_t wait_gen, task_wake_reason_t reason, scheduler_delivery_t *notice)
{
    if (!scheduler_coordination_owned()) kpanic("SCHED: wake winner lacks coordination");
    if (g_wake_stats.requested==UINT64_MAX) return SCHED_WAKE_FATAL;
    ++g_wake_stats.requested;
    if (t) scheduler_state_assert(t);
    /* Exit cleanup and lifecycle callbacks may wait before the final ZOMBIE
     * transition. Their live wait generations retain ordinary wake rights. */
    if (!t || t->lifecycle_generation != lifecycle || !t->wait_active ||
        t->wait_generation != wait_gen || t->wake_reason != TASK_WAKE_NONE ||
        t->reap_claimed ||
        (t->state != TASK_BLOCKED && t->state != TASK_SLEEPING) ||
        reason == TASK_WAKE_NONE || reason>TASK_WAKE_ERROR)
    {
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
        if (t) concurrency_measurement_event(CONCURRENCY_OBSOLETE_WAKE,
            t->id, lifecycle, wait_gen, t->wake_count,
            current_cpu_slot_pinned_or_panic(), (uint32_t)reason);
#endif
        if (t) t->duplicate_wake_count++;
        g_stale_wakes++;
        ++g_wake_stats.obsolete;
        return SCHED_WAKE_NO_MATCH;
    }
    if (t->wake_intent.stage!=TASK_WAKE_INTENT_NONE || t->deferred_ready ||
        t->reservation_sequence || t->wake_count==UINT64_MAX ||
        (t->queue_membership!=TASK_QUEUE_NONE && t->queue_membership!=TASK_QUEUE_WAIT))
        return SCHED_WAKE_FATAL;
    uint32_t destination=scheduler_wake_destination_locked(t);
    if (!scheduler_eligible(t,destination)) {
        ++g_wake_stats.refused;
        return SCHED_WAKE_REFUSED;
    }
    cpu_slot_t producer=scheduler_wake_runtime_slot();
    bool asynchronous=t->on_cpu || destination!=producer;
    scheduler_runqueue_result_t admission=scheduler_runqueue_wake_preflight(
        scheduler_task_queue(t),&g_scheduler_cpus[destination].runqueue,t);
    if (admission==SCHED_RUNQ_OVERFLOW) {
        ++g_wake_stats.refused;
        return SCHED_WAKE_REFUSED;
    }
    if (admission!=SCHED_RUNQ_OK || g_wake_stats.winners==UINT64_MAX) return SCHED_WAKE_FATAL;
    uint32_t cell=t->stack_owner.slot-STACK_CPU_SLOTS;
    uint64_t generation=g_wake_stats.winners+1;
    if (asynchronous) {
        if (cell>=STACK_TASK_SLOTS || !t->stack_owner.generation ||
            !remote_wake_reserve(&g_wake_cells[cell],generation)) return SCHED_WAKE_FATAL;
        task_registry_reference_t pin={0};
        task_registry_result_t result=task_registry_get(scheduler_task_identity(t),&pin);
        if (result!=TASK_REGISTRY_OK) {
            if (!remote_wake_release(&g_wake_cells[cell],generation)) return SCHED_WAKE_FATAL;
            if (result!=TASK_REGISTRY_OVERFLOW) return SCHED_WAKE_FATAL;
            ++g_wake_stats.refused;
            return SCHED_WAKE_REFUSED;
        }
        /* Transfer only the identity. No asynchronous owner retains pin.task. */
        ++g_wake_stats.delivery_pins;
    }
    t->wake_reason = reason; t->wake_count++;
    ++g_wake_stats.winners;
    if (reason == TASK_WAKE_SIGNAL) g_wakes_signal++; else if (reason == TASK_WAKE_TIMEOUT) g_wakes_timeout++;
    else if (reason == TASK_WAKE_CANCELLED) g_wakes_cancelled++;
    if (t->queue_membership == TASK_QUEUE_WAIT) queue_detach_locked(t);
    t->wake_intent=(task_wake_intent_t){.owner=scheduler_task_identity(t),
        .wait_generation=wait_gen,.sequence=t->wake_count,
        .source_generation=t->runqueue_generation,.source_slot=t->runqueue_slot,
        .cell=asynchronous ? cell : UINT32_MAX,.cell_generation=asynchronous ? generation : 0,
        .producer_slot=producer,.destination_slot=destination,.reason=reason};
#ifdef HOBBYOS_SELFTEST
    if (g_balance_trace.wake_index) {
        balance_wake_t *event=&g_balance_trace.wake[g_balance_trace.wake_index-1];
        if (event->owner.id==t->id && event->owner.lifecycle_generation==t->lifecycle_generation) {
            event->last=t->last_cpu_slot;
            event->waker=producer;
            event->target=destination;
            event->wait=wait_gen;
            event->cell=t->wake_intent.cell_generation;
            event->level=g_placement[t->last_cpu_slot].level[destination];
        }
    }
#endif
    if (t->on_cpu) {
        t->deferred_ready = 1;
        t->wake_intent.stage=TASK_WAKE_INTENT_DEPARTURE;
        ++g_wake_stats.deferred;
    } else if (destination!=producer) {
        if (t->task_class==TASK_CLASS_INTERACTIVE) {
            ++g_scheduler_cpus[destination].interactive_arrivals;
            ++g_wake_stats.interactive_pending;
        }
        scheduler_wake_stage_remote(t,notice);
    } else if (!scheduler_wake_publish_local(t,destination,notice)) return SCHED_WAKE_FATAL;
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
    concurrency_measurement_event(CONCURRENCY_WAKE, t->id, lifecycle,
        wait_gen, t->wake_count, current_cpu_slot_pinned_or_panic(),
        (uint32_t)reason | ((uint32_t)t->deferred_ready << 8));
#endif
    return SCHED_WAKE_WON;
}

scheduler_wake_status_t scheduler_wake_task_by_identity(task_id_t id, uint64_t lifecycle, uint64_t wait_gen, task_wake_reason_t reason)
{
    irq_flags_t flags=irq_save();
    if (scheduler_wake_runtime_slot()==TASK_CPU_SLOT_NONE) {
        irq_restore(flags);return SCHED_WAKE_REFUSED;
    }
    task_registry_reference_t reference;
    task_t *t=scheduler_reference_id(id,&reference);
    scheduler_task_transaction_t transaction=scheduler_wake_enter(t,false);
    scheduler_wake_status_t status=scheduler_wake_task_locked(t,lifecycle,wait_gen,reason,
                                                            &transaction.notice);
    scheduler_task_leave_reference(&transaction,&reference);
    irq_restore(flags);
    if (status==SCHED_WAKE_FATAL) kpanic("SCHED: wake enqueue failed");
    return status;
}

scheduler_wake_status_t scheduler_wake_one_waiter(wait_queue_t *wq, task_wait_kind_t kind, uintptr_t key, task_wake_reason_t reason)
{
    if (!wq || kind==TASK_WAIT_NONE || reason==TASK_WAKE_NONE) return SCHED_WAKE_NO_MATCH;
    irq_flags_t flags=irq_save();
    if (scheduler_wake_runtime_slot()==TASK_CPU_SLOT_NONE) {
        irq_restore(flags);return SCHED_WAKE_REFUSED;
    }
    scheduler_coordination_lock();
    uint32_t remaining=0;
    struct list_head *node;
    list_for_each(node,&wq->head) {
        if (remaining==UINT32_MAX) kpanic("SCHED: waiter population overflow");
        ++remaining;
    }
    scheduler_wake_status_t status=SCHED_WAKE_NO_MATCH;
    /* Object ownership excludes new admissions in production consumers. A
     * concurrent timeout/kill may withdraw a member while S is dropped, so
     * revalidate its exact generation under T + S. Each refusal consumes one
     * member of this initial finite population, never a time-based retry. */
    while (remaining--) {
        task_t *selected=NULL;
        list_for_each(node,&wq->head) {
            task_t *task=list_entry(node,task_t,list);
            if (task->wait_active && task->wait_kind==kind && task->wait_object_key==key) {
                selected=task;break;
            }
        }
        if (!selected) break;
        task_handle_t identity=scheduler_task_identity(selected);
        uint64_t generation=selected->wait_generation;
        task_registry_reference_t reference={0};
        scheduler_registry_require(task_registry_get(identity,&reference));
        scheduler_coordination_unlock();
        scheduler_task_transaction_t transaction=scheduler_wake_enter(reference.task,false);
        if (selected->queue_membership==TASK_QUEUE_WAIT && selected->wait_active &&
            selected->wait_generation==generation && selected->wait_kind==kind &&
            selected->wait_object_key==key)
            status=scheduler_wake_task_locked(selected,identity.lifecycle_generation,generation,
                                              reason,&transaction.notice);
        scheduler_task_leave_reference(&transaction,&reference);
        if (status!=SCHED_WAKE_NO_MATCH) { irq_restore(flags);return status; }
        scheduler_coordination_lock();
    }
    scheduler_coordination_unlock();
    irq_restore(flags);
    return status;
}

void thread_block(wait_queue_t *wq, task_state_t state)
{
    scheduler_wait_admission_t admission;
    if (!scheduler_wait_admit(&admission,0))
        kpanic("SCHED: block outside an eligible task context");
    irq_flags_t flags=irq_save();
    task_block_token_t token;
    if (!scheduler_prepare_block(wq,state,TASK_WAIT_GENERIC,(uintptr_t)wq,&token,&admission))
        kpanic("SCHED: generic block preparation failed");
    task_wait_result_t result=scheduler_commit_block(&token);
    irq_restore(flags);
    if (result!=TASK_WAIT_RESULT_OK && result!=TASK_WAIT_RESULT_CANCELLED)
        kpanic("SCHED: generic block completion failed");
}

void thread_wake(task_t *task)
{
    /* Legacy synchronous API: the caller must already own storage lifetime.
     * Runtime asynchronous consumers use ID/lifecycle and registry references. */
    if (!task) return;
    scheduler_task_transaction_t transaction=scheduler_wake_enter(task,false);
    scheduler_wake_status_t result=scheduler_wake_task_locked(task,
        task->lifecycle_generation,task->wait_generation,TASK_WAKE_SIGNAL,&transaction.notice);
    scheduler_task_leave(&transaction);
    if (result==SCHED_WAKE_FATAL || result==SCHED_WAKE_REFUSED)
        kpanic("SCHED: generic wake enqueue failed");
}

int thread_wake_one(wait_queue_t *wq)
{
    scheduler_wake_status_t result=scheduler_wake_one_waiter(wq,TASK_WAIT_GENERIC,
        (uintptr_t)wq,TASK_WAKE_SIGNAL);
    if (result==SCHED_WAKE_FATAL || result==SCHED_WAKE_REFUSED)
        kpanic("SCHED: generic waiter wake enqueue failed");
    return result==SCHED_WAKE_WON;
}

bool scheduler_task_stack_guard_ok(const task_t *task)
{
    if(!task || !task->stack_base) return task && (task->flags&TASK_FLAG_IDLE);
    if(task->kernel_stack_guard_bytes!=HOBBYOS_KERNEL_STACK_GUARD_BYTES)return false;
    const uint8_t *p=(const uint8_t*)task->stack_base;
    uint32_t offset=0;
    /* Copying into an integer permits unaligned byte storage without aliasing.
     * Every load remains inside the guard; the tail preserves full coverage. */
    for (;task->kernel_stack_guard_bytes-offset>=sizeof(uint64_t);offset+=sizeof(uint64_t)) {
        uint64_t word;
        __builtin_memcpy(&word,p+offset,sizeof(word));
        if (word!=UINT64_C(0xa5a5a5a5a5a5a5a5)) return false;
    }
    for (;offset<task->kernel_stack_guard_bytes;++offset)
        if (p[offset]!=0xA5) return false;
    return true;
}

bool scheduler_task_stack_rsp_in_bounds(const task_t *task)
{
    if(!task || !task->stack_base)return task && (task->flags&TASK_FLAG_IDLE);
    uintptr_t low=(uintptr_t)task->stack_base+task->kernel_stack_guard_bytes;
    uintptr_t top=(uintptr_t)task->stack_base+task->kernel_stack_bytes;
    return task->rsp>=low&&task->rsp<=top;
}

static bool scheduler_task_stack_ok(const task_t *task)
{
    return scheduler_task_stack_guard_ok(task)&&scheduler_task_stack_rsp_in_bounds(task);
}

void scheduler_report_stack_usage(void)
{
    task_id_t after=0, ceiling=0;
    uint32_t remaining=scheduler_registry_population(&ceiling);
    while (remaining--) {
        task_registry_reference_t reference;
        if (!scheduler_reference_after(&after,ceiling,&reference)) break;
        if (!reference.task) continue;
        task_t *task=reference.task;
        scheduler_task_transaction_t transaction=scheduler_task_enter(task);
        bool has_stack=task->stack_base!=NULL;
        uint32_t used=0, free_bytes=0;
        bool guard_ok=false;
        if (has_stack) {
            uint32_t usable=task->kernel_stack_bytes-task->kernel_stack_guard_bytes;
            uint8_t *bytes=(uint8_t *)task->stack_base;
            while (free_bytes<usable && bytes[task->kernel_stack_guard_bytes+free_bytes]==0xA5)
                ++free_bytes;
            used=usable-free_bytes;
            if (used>task->kernel_stack_low_watermark) task->kernel_stack_low_watermark=used;
            guard_ok=scheduler_task_stack_guard_ok(task);
        }
        scheduler_task_leave_reference(&transaction,&reference);
        if (!has_stack) continue;
        serial_write_all("[TASK][STACK] id="); sched_serial_dec(after);
        serial_write_all(" used="); sched_serial_dec(used);
        serial_write_all(" free="); sched_serial_dec(free_bytes);
        serial_write_all(" guard="); serial_write_all(guard_ok ? "OK\n" : "FAIL\n");
    }
}

static bool task_exit_reason_valid(task_exit_reason_t reason)
{
    return reason == TASK_EXIT_NORMAL || reason == TASK_EXIT_KILLED ||
           reason == TASK_EXIT_INIT_FAILURE || reason == TASK_EXIT_INTERNAL_ERROR;
}

bool scheduler_task_timer_ref_acquire_locked(task_t*t,uint64_t lifecycle,uint64_t wait_generation)
{
    if(t) scheduler_state_assert(t);
    bool acquire=!scheduler_coordination_owned();
    if (acquire) scheduler_coordination_lock();
    bool ok=false;
    if(t&&t->lifecycle_generation==lifecycle&&t->wait_active&&t->wait_generation==wait_generation&&
       (t->state==TASK_SLEEPING||t->state==TASK_BLOCKED)&&!t->reap_claimed&&t->task_wake_timer_refs!=UINT32_MAX){
        t->task_wake_timer_refs++;t->timer_ref_acquires++;g_reaper_stats.refs_acquired++;
        if (g_reaper_stats.refs_current==UINT64_MAX) kpanic("REAPER: timer references overflow");
        ++g_reaper_stats.refs_current;
        if(t->task_wake_timer_refs>g_reaper_stats.max_refs_per_task)
            g_reaper_stats.max_refs_per_task=t->task_wake_timer_refs;
        ok=true;
    }
    if (acquire) scheduler_coordination_unlock();
    return ok;
}
bool scheduler_task_timer_ref_acquire_by_identity(task_id_t id,uint64_t lifecycle,uint64_t wait_generation)
{
    task_registry_reference_t reference;
    task_t *t=scheduler_reference_id(id,&reference);
    scheduler_task_transaction_t transaction=scheduler_wake_enter(t,false);
    bool ok=scheduler_task_timer_ref_acquire_locked(t,lifecycle,wait_generation);
    scheduler_task_leave_reference(&transaction,&reference);
    return ok;
}

bool scheduler_task_timer_ref_release_by_identity(task_id_t id,uint64_t lifecycle,uint64_t wait_generation)
{
    (void)wait_generation;
    task_registry_reference_t reference;
    task_t *t=scheduler_reference_id(id,&reference);
    scheduler_task_transaction_t transaction=scheduler_wake_enter(t,false);
    bool ok=false, underflow=false;
    if (t && t->lifecycle_generation==lifecycle) {
        if (!t->task_wake_timer_refs) { ++g_reaper_stats.timer_ref_underflows; underflow=true; }
        else {
            if (!g_reaper_stats.refs_current) kpanic("REAPER: timer references underflow");
            --g_reaper_stats.refs_current;
            --t->task_wake_timer_refs; ++t->timer_ref_releases; ++g_reaper_stats.refs_released; ok=true;
        }
    }
    scheduler_task_leave_reference(&transaction,&reference);
    if (underflow) kpanic("TASK: timer ref underflow");
    return ok;
}

void thread_exit_with_reason(task_exit_reason_t reason)
{
    if (!scheduler_current_context_can_block())
        kpanic("TASK: exit outside an eligible task context");
    if (!task_exit_reason_valid(reason)) kpanic("TASK: invalid exit reason");
    task_cleanup_fn cleanup = NULL;
    void *cleanup_ctx = NULL;
    irq_flags_t flags = irq_save();
    cpu_slot_t slot = current_cpu_slot_pinned_or_panic();
    task_t *current = current_task_pinned(slot);
    scheduler_task_transaction_t transaction=scheduler_task_enter_coordinated(current);
    transaction.flags=flags;
    if (!current) { scheduler_task_leave(&transaction); kpanic("TASK: exit without current"); }
    if (current == g_scheduler_cpus[slot].idle || current->state != TASK_RUNNING || !current->on_cpu) { scheduler_task_leave(&transaction); kpanic("TASK: invalid exit"); }
    if (current->exit_started) { g_kill_stats.exit_duplicate_attempts++; scheduler_task_leave(&transaction); kpanic("TASK: duplicate exit"); }
    if (reason == TASK_EXIT_NORMAL && current->kill_pending &&
        (current->flags & TASK_FLAG_KILLABLE) &&
        !(current->flags & TASK_FLAG_KILL_PROTECTED))
        reason = TASK_EXIT_KILLED;
    __atomic_store_n(&current->exit_started,1,__ATOMIC_RELEASE);
    current->exit_started_ns = clock_monotonic_ns();
    current->exit_reason = reason;
    current->cleanup_started = 1;
    cleanup = current->cleanup_fn;
    cleanup_ctx = current->cleanup_ctx;
    current->cleanup_fn = NULL;
    current->cleanup_ctx = NULL;
    g_kill_stats.exit_phases_started++;
    g_kill_stats.cleanup_started++;
    if (reason == TASK_EXIT_KILLED) { current->cancellation_points++; g_kill_stats.cancellation_points++; }
    if (reason == TASK_EXIT_NORMAL) g_kill_stats.exits_normal++;
    else if (reason == TASK_EXIT_KILLED) g_kill_stats.exits_killed++;
    else if (reason == TASK_EXIT_INIT_FAILURE) g_kill_stats.exits_init_failure++;
    else g_kill_stats.exits_internal_error++;
    scheduler_task_leave(&transaction);
    if (cleanup) cleanup(cleanup_ctx);
    flags = irq_save();
    uint64_t now_ns = clock_monotonic_ns();
    slot = current_cpu_slot_pinned_or_panic();
    transaction=scheduler_task_enter_coordinated(current);transaction.flags=flags;
    if (current_task_pinned(slot) != current || !current->exit_started || current->cleanup_done || !current->on_cpu || current->current_cpu_slot != slot) { g_kill_stats.cleanup_duplicate_attempts++; scheduler_task_leave(&transaction); kpanic("TASK: invalid cleanup completion slot"); }
    scheduler_account_local(now_ns);
    if (cleanup) { current->cleanup_invocations++; g_kill_stats.cleanup_callbacks_invoked++; }
    current->cleanup_done = 1;
    current->cleanup_completed_ns = now_ns;
    current->lifecycle_notify_started = 1;
    if(!g_next_zombie_generation){scheduler_task_leave(&transaction);kpanic("TASK: zombie generation exhausted");}
    current->zombie_generation=g_next_zombie_generation++;
    g_kill_stats.cleanup_completed++;
    g_kill_stats.exit_phases_completed++;
    task_lifecycle_exit_event_t event;
    memset(&event,0,sizeof(event));event.task_id=current->id;event.lifecycle_generation=current->lifecycle_generation;
    event.zombie_generation=current->zombie_generation;event.reason=current->exit_reason;event.kill_requested_ns=current->kill_requested_ns;
    event.runtime_ns_total=__atomic_load_n(&current->runtime_ns_total,__ATOMIC_SEQ_CST);event.exit_started_ns=current->exit_started_ns;
    event.cleanup_completed_ns=current->cleanup_completed_ns;event.notification_ns=clock_monotonic_ns();event.flags=current->flags;
    event.last_cpu_slot=current->last_cpu_slot;
    task_registry_copy_name(current,event.name);
    scheduler_task_leave(&transaction);
    bool notified=task_lifecycle_publish_exit(&event);
    flags=irq_save();slot=current_cpu_slot_pinned_or_panic();transaction=scheduler_task_enter_coordinated(current);transaction.flags=flags;
    if(current_task_pinned(slot)!=current||!current->exit_started||!current->cleanup_done||!current->lifecycle_notify_started||
       current->state!=TASK_RUNNING||current->queue_membership!=TASK_QUEUE_NONE||current->wait_active||
       current->wait_kind!=TASK_WAIT_NONE||current->wait_object_key||current->deferred_ready){
        scheduler_task_leave(&transaction);kpanic("TASK: invalid zombie commit");}
    if(!notified){current->lifecycle_notify_failed=1;g_reaper_stats.notification_failures++;scheduler_task_leave(&transaction);kpanic("TASK: lifecycle publish failed");}
    scheduler_account_require(scheduler_accounting_stop(
        &g_scheduler_cpus[slot].accounting,
        (task_handle_t){current->id,current->lifecycle_generation},
        &current->runtime_ns_total,clock_monotonic_ns()));
    current->last_run_end_ns=g_scheduler_cpus[slot].accounting.interval.end_ns;
    current->last_run_slot=slot;
    current->lifecycle_notify_completed=1;current->lifecycle_notify_count++;current->state=TASK_ZOMBIE;
    if (g_reaper_stats.current_zombies==UINT64_MAX) kpanic("REAPER: zombie population overflow");
    ++g_reaper_stats.current_zombies;
    scheduler_publish_pending_release();
    if (g_reaper_stats.current_zombies>g_reaper_stats.max_zombie_backlog)
        g_reaper_stats.max_zombie_backlog=g_reaper_stats.current_zombies;
    extern uint64_t timer_get_uptime_ms(void);current->zombie_since_ms=timer_get_uptime_ms();current->zombie_entered_ns=clock_monotonic_ns();
    g_scheduler_cpus[slot].transition_owner=scheduler_task_identity(current);
    g_scheduler_cpus[slot].transition_wait_generation=0;
    g_scheduler_cpus[slot].transition_kind=TASK_TRANSITION_EXIT;
    bool hold_on_cpu=__atomic_exchange_n(&g_test_hold_next_zombie_on_cpu,0,__ATOMIC_ACQ_REL)!=0;
    if(hold_on_cpu){__atomic_store_n(&g_test_release_zombie_on_cpu,0,__ATOMIC_RELEASE);transaction.flags=0;scheduler_task_leave(&transaction);while(!__atomic_load_n(&g_test_release_zombie_on_cpu,__ATOMIC_ACQUIRE))spin_cpu_relax();irq_restore(flags);}
    else scheduler_task_leave(&transaction);
    schedule_voluntary();
    while (1) __asm__ volatile("cli; hlt");
}
void thread_exit_normal(void) { thread_exit_with_reason(TASK_EXIT_NORMAL); }
void thread_exit(void) { thread_exit_with_reason(task_cancel_requested() ? TASK_EXIT_KILLED : TASK_EXIT_NORMAL); }
bool task_cancel_requested(void)
{
    task_t *t = get_current_task();
    if (!t || __atomic_load_n(&t->exit_started, __ATOMIC_ACQUIRE)) return false;
    uint32_t flags = t->flags;
    return (flags & TASK_FLAG_KILLABLE) && !(flags & TASK_FLAG_KILL_PROTECTED) &&
           __atomic_load_n(&t->kill_pending, __ATOMIC_ACQUIRE);
}
void task_cancel_point(void)
{
    if (!task_cancel_requested()) return;
    task_t *t = get_current_task();
    if (!t || __atomic_load_n(&t->exit_started, __ATOMIC_ACQUIRE)) return;
    thread_exit_with_reason(TASK_EXIT_KILLED);
}

static void scheduler_charge_pending_ticks_locked(scheduler_cpu_state_t *cpu)
{
    /* Debt belongs to the task that received the ticks, including a task that
     * has prepared a wait but has not yet left this CPU. Never carry it across
     * the physical handoff and charge the arriving task instead. */
    if (cpu->current && cpu->current!=cpu->idle) scheduler_state_assert(cpu->current);
    else if (!scheduler_runqueue_owned(&cpu->runqueue) || cpu->slot!=cpu_local_slot_raw())
        kpanic("SCHED: idle debt lacks local queue ownership");
    uint64_t ticks = cpu->pending_ticks;
    cpu->pending_ticks = 0;
    if (UINT64_MAX - cpu->charged_ticks < ticks)
        kpanic("SCHED: charged tick counter overflow");
    cpu->charged_ticks += ticks;
    task_t *task = cpu->current;
    if (task && task != cpu->idle) {
        if (ticks >= (uint64_t)(task->quantum > 0 ? task->quantum : 0))
            task->quantum = 0;
        else task->quantum -= (int)ticks;
    }
}

static bool scheduler_switch_locked(cpu_slot_t slot, task_t *next,
                                    scheduler_dispatch_t *dispatch,
                                    task_state_transfer_witness_t *departure
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
                                    , uint64_t measurement_tick
#endif
                                    )
{
    task_state_pair_t *pair=&dispatch->states;
    if (irq_is_enabled() || cpu_local_slot_raw()!=slot || dispatch->slot!=slot ||
        dispatch->next!=next || pair->stage!=TASK_STATE_PAIR_HELD ||
        !dispatch->coordinated || !scheduler_coordination_owned() ||
        preempt_count()!=pair->count+dispatch->queues.count+1u)
        kpanic("SCHED: switch requires the local selection lock set");
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[slot];
    scheduler_state_assert(cpu->current);scheduler_state_assert(next);
    task_t *prev=cpu->current;
    if (!task_affinity_allows(&next->affinity,slot) || !scheduler_local_admission(slot))
        kpanic("SCHED: ineligible physical assignment");
    if (prev==next) return false;
    uint64_t nrsp=next->rsp;
    bool next_stack_ok=scheduler_task_stack_ok(next);
    bool idle=(next->flags&TASK_FLAG_IDLE)!=0;
    if (nrsp<0x100000ULL ||
        (nrsp>=0x0000800000000000ULL && nrsp<0xFFFF800000000000ULL) ||
        !next_stack_ok || next->on_cpu || next->state!=TASK_READY ||
        (idle?next->queue_membership!=TASK_QUEUE_NONE:
              next->queue_membership!=membership_for_class(next->task_class))) {
        task_id_t id=next->id;
        uintptr_t low=(uintptr_t)next->stack_base+next->kernel_stack_guard_bytes;
        uintptr_t top=(uintptr_t)next->stack_base+next->kernel_stack_bytes;
        __atomic_add_fetch(&g_handoff_failures,1,__ATOMIC_RELAXED);
        scheduler_dispatch_abort(dispatch);
        if (!next_stack_ok) {
            serial_write_all("[TASK][STACK] CORRUPTION id=");sched_serial_dec(id);
            serial_write_all(" rsp=");serial_write_hex64_all(nrsp);
            serial_write_all(" low=");serial_write_hex64_all(low);
            serial_write_all(" top=");serial_write_hex64_all(top);
            serial_write_all(" guard_offset=0\n");
        }
        kpanic("SCHED: invalid next context");
    }
    if (!idle && next->task_class==TASK_CLASS_NORMAL &&
        (g_interactive_available || g_wake_stats.interactive_pending)) {
#ifdef HOBBYOS_SELFTEST
        balance_trace_t *trace=&g_balance_trace;
        if (__atomic_load_n(&trace->denial,__ATOMIC_ACQUIRE) && slot==trace->receiver &&
            next->id==trace->normal.id && next->lifecycle_generation==trace->normal.lifecycle_generation &&
            g_class_excluded[slot] && g_class_excluded[slot]==g_interactive_available &&
            !__atomic_load_n(&trace->refusals,__ATOMIC_RELAXED)) {
            trace->excluded=g_class_excluded[slot];
            trace->global=(uint32_t)g_interactive_available;
            __atomic_store_n(&trace->refusals,1,__ATOMIC_RELEASE);
        }
#endif
        dispatch->admission_refused=1;return false;
    }
    scheduler_switch_handoff_t *handoff=&cpu->handoff;
    if (handoff->active) {__atomic_add_fetch(&g_pending_overwrite,1,__ATOMIC_RELAXED);kpanic("SCHED: pending handoff overwrite");}
    if (!departure || !departure->active ||
        departure->previous_sequence!=handoff->sequence)
        kpanic("SCHED: stale departure identity observation");
    if (handoff->sequence==UINT64_MAX || handoff->started_count==UINT64_MAX ||
        cpu->interactive_assignment ||
        (!idle && next->task_class==TASK_CLASS_INTERACTIVE && g_interactive_assigned==UINT64_MAX))
        kpanic("SCHED: handoff identity or assignment exhausted");
    scheduler_dispatch_end_reservation(dispatch,true);
    if (!idle && dispatch->source!=&cpu->runqueue) {
        scheduler_runqueue_require(scheduler_runqueue_move(dispatch->source,&cpu->runqueue,next));
#ifdef HOBBYOS_SELFTEST
        if (dispatch->idle_pull && scheduler_idle_test_target(slot) &&
            g_idle_pull_observation.measuring && next->runqueue_slot==slot)
            g_idle_pull_observation.moved=next->runqueue_generation;
#endif
        if (next->task_class==TASK_CLASS_INTERACTIVE) {
            scheduler_class_refresh(dispatch->source);scheduler_class_refresh(&cpu->runqueue);
        }
    }
    if (!idle && !queue_detach_locked(next)) kpanic("SCHED: selected task lost queue membership");
    if (!idle && next->task_class==TASK_CLASS_INTERACTIVE) {
        ++g_interactive_assigned;cpu->interactive_assignment=1;
    }
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
    if (!idle) concurrency_measurement_choice(slot,next->task_class,
        g_interactive_available!=0 || g_wake_stats.interactive_pending!=0);
#endif
    scheduler_class_decide_locked(cpu);
    handoff->prev=prev;handoff->next=next;++handoff->sequence;
    handoff->expected_slot=slot;handoff->owner_apic_id=0;
    handoff->executing_task_id=prev->id;handoff->active=1;++handoff->started_count;
    handoff->state_pair=*pair;
#ifdef HOBBYOS_SELFTEST
    if (dispatch->idle_pull && scheduler_idle_test_target(slot) &&
        g_idle_pull_observation.measuring && next->queue_membership==TASK_QUEUE_NONE) {
        g_idle_pull_observation.assigned=handoff->sequence;
        g_idle_pull_observation.detached=next->runqueue_generation;
    }
    scheduler_task_state_fault_t fault=0;
    if (g_test_state_fault && g_test_state_fault_owner.id==prev->id &&
        g_test_state_fault_owner.lifecycle_generation==prev->lifecycle_generation) {
        fault=g_test_state_fault;g_test_state_fault=0;g_test_state_fault_owner=TASK_HANDLE_INVALID;
    }
#endif
    scheduler_reference_put(&dispatch->reference);
    scheduler_coordination_unlock();
    dispatch->coordinated=0;
    for (uint32_t i=0;i<dispatch->queues.count;++i) {
        scheduler_runqueue_guard_t *guard=&dispatch->queues.guards[i];
        if (guard->queue==&cpu->runqueue) handoff->queue_guard=*guard;
        else scheduler_runqueue_require(scheduler_runqueue_leave(guard));
    }
    *dispatch=(scheduler_dispatch_t){0};
    scheduler_state_require(task_state_transfer_begin_observed(
        &handoff->state_pair,prev,next,handoff->sequence,departure));
    /* Entry sampled physical APIC in this uninterrupted IF-clear departure.
     * Its handoff sequence was revalidated before commit; typed begin consumes
     * the witness once. Arrival independently checks the physical APIC. */
    handoff->owner_apic_id=handoff->state_pair.apic;
#if HOBBYOS_LOCK_VALIDATOR
    handoff->lock_transfer=(lock_runqueue_handoff_t){
        .queue={(uintptr_t)&cpu->runqueue.lock,cpu->runqueue.lock.validator_generation,slot},
        .outgoing={(uintptr_t)&prev->state_lock,prev->state_lock.validator_generation,
                   prev->id,prev->lifecycle_generation},
        .incoming={(uintptr_t)&next->state_lock,next->state_lock.validator_generation,
                   next->id,next->lifecycle_generation}};
    lock_validator_runqueue_handoff_begin(&handoff->lock_transfer,handoff->sequence);
#endif
#ifdef HOBBYOS_SELFTEST
    if (fault) {
        if (fault==TASK_STATE_TEST_MISSING_LOCK) handoff->state_pair.guards[0].active=0;
        else if (fault==TASK_STATE_TEST_WRONG_LIFECYCLE) ++handoff->state_pair.incoming.lifecycle_generation;
        else if (fault==TASK_STATE_TEST_WRONG_TASK) {
            for (uint32_t i=0;i<2;++i)
                if (handoff->state_pair.guards[i].task==next) handoff->state_pair.guards[i].task=prev;
        } else if (fault==TASK_STATE_TEST_MISSING_REFERENCE) preempt_enable_no_resched();
        else if (fault==TASK_STATE_TEST_EXTRA_REFERENCE) preempt_disable();
        else if (fault==TASK_STATE_TEST_DOUBLE_FINISH) cpu->test_double_state_finish=true;
        else kpanic("SCHED: unknown task state fault");
    }
#endif
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
    concurrency_measurement_tick_complete(measurement_tick);
#endif
    reschedule_ipi_decide(&cpu->notification);
    switch_context(prev,next,cpu,handoff->sequence);
    return true;
}


/* IRQ and deferred callers test refusal only. Idle must distinguish a
 * completed observation from returning to this stack after a handoff. */
typedef enum {
    SCHED_REFUSED=0, SCHED_CONTINUED, SCHED_IDLE_OBSERVED, SCHED_SWITCHED, SCHED_GUARDED
} scheduler_attempt_t;

enum { SCHEDULER_IDLE_PULL=2 };

static scheduler_attempt_t schedule_impl_at(int voluntary, uint64_t now_ns,
                             bool wait_for_lock
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
                             , uint64_t measurement_tick
#endif
                             )
{
    bool idle_pull=voluntary==SCHEDULER_IDLE_PULL && !wait_for_lock;
    if (!scheduler_is_started()) return SCHED_CONTINUED;
    if (preempt_count()) {
        if (wait_for_lock) kpanic("SCHED: voluntary switch with external protection");
        return SCHED_REFUSED;
    }
#ifdef HOBBYOS_SCHED_NEGATIVE_STALE_SLOT_CAPTURE
    if (wait_for_lock && irq_is_enabled() && scheduler_test_stale_slot_subject()) {
        cpu_slot_t before = CPU_SLOT_INVALID;
        if (cpu_local_current_slot(&before)) {
            cpu_slot_t after=CPU_SLOT_INVALID;
            if (scheduler_test_stale_slot_capture(before,&after)) {
                __atomic_add_fetch(&g_stale_cpu_slot_entries,1,__ATOMIC_RELAXED);
                serial_write_all("[SCHED][NEGATIVE] STALE_CPU_SLOT_CAPTURE_DETECTED before=");
                sched_serial_dec(before);
                serial_write_all(" after=");
                sched_serial_dec(after);
                serial_write_all("\n[SCHED][NEGATIVE] STALE_SLOT_DETECTED\n");
                return SCHED_CONTINUED;
            }
        }
        serial_write_all("[SCHED][NEGATIVE] STALE_SLOT_MISSED causal-preparation\n");
        return SCHED_CONTINUED;
    }
#endif
    irq_flags_t flags = irq_save();
    if (cpu_local_self_raw()->exception_depth)
        kpanic("SCHED: switch from exception context");
#ifdef HOBBYOS_SELFTEST
    uint32_t reason = (wait_for_lock || idle_pull) ? 1u : (now_ns ? 2u : 3u);
    cpu_slot_t reason_slot = cpu_local_slot_raw();
    if (g_external_reschedule_reason[reason_slot]) {
        reason = g_external_reschedule_reason[reason_slot];
        g_external_reschedule_reason[reason_slot] = 0;
    }
#endif
    bool notification_boundary=!wait_for_lock && !idle_pull && !now_ns;
    if (!now_ns) {
        now_ns = clock_monotonic_ns();
        scheduler_account_local(now_ns);
    }
    cpu_slot_t slot = current_cpu_slot_pinned_or_panic();
    task_t *pinned_current = current_task_pinned(slot);
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[slot];
    task_t *prev=cpu->current;
    task_state_transfer_witness_t departure={0};
    task_state_result_t observed=task_state_transfer_observe(
        prev?scheduler_task_identity(prev):TASK_HANDLE_INVALID,
        cpu->handoff.sequence,&departure);
    bool physical_identity=observed==TASK_STATE_OK && departure.slot==slot &&
        departure.apic==cpu->apic_id;
    if (cpu->slot!=slot || !physical_identity)
        __atomic_add_fetch(&g_stale_cpu_slot_entries,1,__ATOMIC_RELAXED);
    if (prev!=pinned_current) __atomic_add_fetch(&g_pinned_current_mismatches,1,__ATOMIC_RELAXED);
    if (cpu->slot!=slot || !physical_identity || !cpu->initialized || !cpu->online ||
        !prev || prev!=pinned_current || !cpu->idle || cpu->handoff.active ||
        !prev->on_cpu || prev->current_cpu_slot!=slot || !scheduler_task_stack_ok(prev)) {
        __atomic_add_fetch(&g_handoff_failures,1,__ATOMIC_RELAXED);
        irq_restore(flags);kpanic("SCHED: invalid switch begin state");
    }
    /* After epilogue consumption and before selection or accounting debt
     * commit. No drain guard or delivery lock can cross the switch. */
    if (!task_affinity_allows(&prev->affinity,slot) || !scheduler_local_admission(slot))
        kpanic("SCHED: ineligible current owner");
    __atomic_store_n(&cpu->idle_offer,0,__ATOMIC_RELEASE);
    uint64_t consumed_before=cpu->inbox.consumed;
    bool check_publication=wait_for_lock || idle_pull;
    if (cpu->inbox.due || (check_publication && remote_wake_pending(&cpu->inbox)))
        scheduler_remote_drain(cpu);
    /* Publication precedes the notice. A busy cell still owns its pin.
     * Do not decide its notice or sleep on a partial drain. */
    if (idle_pull && (cpu->inbox.due || remote_wake_pending(&cpu->inbox)))
        goto refused;
    uint32_t budget=3u*g_scheduler_online_count+1u;
    scheduler_selection_rank_t recheck=SCHED_SELECT_IDLE;
    bool quantum_charged=false;
    for (uint32_t pass=0;pass<2u;++pass) {
        scheduler_dispatch_t dispatch={.idle_pull=idle_pull};
        if (recheck!=SCHED_SELECT_IDLE) {
            /* Spend the second pass on one fresh local head. No candidate,
             * membership or lock from the refused preview survives here. */
            if (!budget) break;
            --budget;
            if (!scheduler_probe_queue(slot,&cpu->runqueue,recheck,false,&dispatch)) break;
        } else if (!scheduler_select_dispatch(slot,wait_for_lock,pass!=0,&budget,&dispatch)) break;
        /* A promotion revisits INTERACTIVE only. NORMAL may still be
         * present even if another CPU already served that promotion. */
        if (idle_pull && pass && dispatch.idle_observation) {
            scheduler_dispatch_abort(&dispatch);
            break;
        }
        /* Admission and quantum consumption are one decision. A failed IRQ
         * try must leave the outgoing task's debt available to its successor
         * attempt, even when contention starts after queue selection. */
        if (wait_for_lock) scheduler_coordination_lock();
        else if (!scheduler_coordination_trylock()) {
            /* A remote publication can complete and still collide with
             * unrelated class coordination. Reconsider only that boundary.
             * Q/T misses and unsuccessful drains keep the original exit. */
            bool local_delivery=!pass && notification_boundary && cpu->notification.due &&
                cpu->inbox.consumed!=consumed_before && dispatch.source==&cpu->runqueue &&
                dispatch.rank!=SCHED_SELECT_IDLE;
            recheck=dispatch.rank;
            scheduler_dispatch_abort(&dispatch);
            if (!local_delivery) break;
            REMOTE_WAKE_BOUNDARY(10,slot);
            continue;
        }
        dispatch.coordinated=1;
        if (dispatch.idle_observation) {
            if (prev!=cpu->idle || dispatch.next!=prev || dispatch.source!=&cpu->runqueue ||
                dispatch.rank!=SCHED_SELECT_IDLE || dispatch.reserved || dispatch.states.count ||
                dispatch.queues.count!=1 || preempt_count()!=2 ||
                !scheduler_runqueue_owned(&cpu->runqueue) ||
                !scheduler_current_state_valid_locked(cpu,prev))
                kpanic("SCHED: invalid idle observation commit");
            /* Only CPU-local debt changes. A real task transition below still
             * requires its ordered T set and the exact physical handoff. */
            scheduler_charge_pending_ticks_locked(cpu);
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
            concurrency_measurement_tick_complete(measurement_tick);
#endif
            scheduler_class_decide_locked(cpu);
            /* Empty READY queues cannot settle a still-busy remote wake. */
            if (!cpu->inbox.due) reschedule_ipi_decide(&cpu->notification);
            scheduler_dispatch_abort(&dispatch);irq_restore(flags);return SCHED_IDLE_OBSERVED;
        }
        scheduler_charge_pending_ticks_locked(cpu);
        if (!voluntary && prev!=cpu->idle && prev->state==TASK_RUNNING) {
            if (wait_for_lock && !quantum_charged && prev->quantum>0) --prev->quantum;
            quantum_charged=true;
            bool interactive=g_interactive_available!=0 || g_wake_stats.interactive_pending!=0;
            if (prev->quantum>0 && (prev->task_class==TASK_CLASS_INTERACTIVE || !interactive)) {
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
                concurrency_measurement_tick_complete(measurement_tick);
#endif
                scheduler_class_decide_locked(cpu);
                reschedule_ipi_decide(&cpu->notification);
                scheduler_dispatch_abort(&dispatch);irq_restore(flags);return SCHED_CONTINUED;
            }
        }
#ifdef HOBBYOS_SELFTEST
        if (idle_pull && scheduler_idle_test_target(slot) && g_idle_pull_observation.measuring) {
            idle_pull_observation_t *sample=&g_idle_pull_observation;
            task_t *subject=dispatch.next;
            sample->selected=scheduler_task_identity(subject);
            sample->source=dispatch.source->slot;
            sample->membership=subject->runqueue_generation;
            sample->budget=3u*g_scheduler_online_count+1u;
            sample->remaining=budget;
            sample->pass=pass;
            sample->local_count=cpu->runqueue.normal_count+cpu->runqueue.interactive_count;
            sample->ready=subject->state==TASK_READY && !subject->on_cpu &&
                !subject->reservation_sequence && subject->task_class==TASK_CLASS_NORMAL &&
                subject->queue_membership==TASK_QUEUE_RUNQ_NORMAL &&
                subject->runqueue_slot==dispatch.source->slot && !subject->test_cpu_plus_one &&
                !subject->test_ready_hold && !g_interactive_available &&
                !g_wake_stats.interactive_pending && dispatch.try_only;
        }
        g_preempt_switch_reason[slot]=reason;
#endif
        if (scheduler_switch_locked(slot,dispatch.next,&dispatch,&departure
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
                                    , measurement_tick
#endif
                                    )) {
            /* The resumed task may be on another CPU. No saved CPU, Q or
             * dispatch pointer is accessed after the physical call returns. */
            irq_restore(flags);return SCHED_SWITCHED;
        }
        bool promoted=dispatch.admission_refused!=0,busy=dispatch.busy!=0;
        scheduler_dispatch_abort(&dispatch);
#ifdef HOBBYOS_SELFTEST
        g_preempt_switch_reason[slot]=0;
#endif
        if (promoted) continue;
        if (!busy) {
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
            concurrency_measurement_tick_complete(measurement_tick);
#endif
            reschedule_ipi_decide(&cpu->notification);
            irq_restore(flags);return SCHED_CONTINUED;
        }
        break;
    }
refused:
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
    concurrency_measurement_tick_skip(measurement_tick,false,true);
#endif
    cpu_local_self_raw()->need_resched=1;
    if (cpu->notification.due) ++cpu->notification.deferred;
    if (wait_for_lock && prev->state!=TASK_RUNNING)
        kpanic("SCHED: prepared transition exhausted its idle handoff");
    irq_restore(flags);return SCHED_REFUSED;
}

void schedule_impl(int voluntary)
{
    if (preempt_count()) kpanic("SCHED: schedule inside a non-preemptible section");
    (void)schedule_impl_at(voluntary, 0, true
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
                           , 0
#endif
                           );
}

void scheduler_finish_switch(void *cpu_state, uint64_t expected_sequence)
{
    uintptr_t base = (uintptr_t)&g_scheduler_cpus[0];
    uintptr_t end = (uintptr_t)&g_scheduler_cpus[HOBBYOS_MAX_CPUS];
    uintptr_t ptr = (uintptr_t)cpu_state;
    bool pointer_valid = ptr >= base && ptr < end &&
                         ((ptr - base) % sizeof(scheduler_cpu_state_t)) == 0;
    scheduler_cpu_state_t *cpu = pointer_valid ? (scheduler_cpu_state_t *)cpu_state : NULL;
    if (!pointer_valid) {
        serial_write_all("[SCHED][FINISH_FAULT] invalid cpu pointer\n");
        kpanic("SCHED: invalid switch finish CPU pointer");
    }
    cpu_slot_t slot = (cpu_slot_t)((ptr - base) / sizeof(scheduler_cpu_state_t));
    scheduler_switch_handoff_t *handoff = &cpu->handoff;
    cpu_slot_t actual_slot = CPU_SLOT_INVALID;
    bool actual_valid = !irq_is_enabled() && cpu_local_current_slot(&actual_slot) &&
                        actual_slot < HOBBYOS_MAX_CPUS;
    bool owns_handoff = handoff->active && handoff->sequence == expected_sequence &&
        handoff->queue_guard.active && handoff->queue_guard.queue==&cpu->runqueue &&
        handoff->queue_guard.slot==slot && handoff->queue_guard.lease==cpu->runqueue.lease &&
        handoff->queue_guard.holder==slot && scheduler_runqueue_owned(&cpu->runqueue);
    task_t *prev = handoff->prev;
    task_t *next = handoff->next;
    enum { FF_ACTIVE=1u<<0,FF_PREV=1u<<1,FF_NEXT=1u<<2,FF_DISTINCT=1u<<3,FF_PREV_CPU=1u<<4,FF_PREV_SLOT=1u<<5,FF_CURRENT=1u<<6,FF_NEXT_OFF=1u<<7,FF_NEXT_QUEUE=1u<<8,FF_NEXT_READY=1u<<9,FF_PREV_STACK=1u<<10,FF_NEXT_STACK=1u<<11,FF_CPU_POINTER=1u<<12,FF_WRONG_CPU=1u<<13,FF_WRONG_APIC=1u<<14,FF_SEQUENCE=1u<<15,FF_LOCK_OWNERSHIP=1u<<16,FF_TASK_STATE=1u<<17 };
    uint32_t failed=0;
    bool state_transfer_valid=owns_handoff && task_state_transfer_finish(
        &handoff->state_pair,prev,next,expected_sequence)==TASK_STATE_OK;
    if (!state_transfer_valid) failed|=FF_TASK_STATE;
    if (!pointer_valid) failed |= FF_CPU_POINTER;
    if (!actual_valid || actual_slot != slot || handoff->expected_slot != slot) failed |= FF_WRONG_CPU;
    if (actual_valid && cpu_local_self_raw()->scheduler != cpu) failed |= FF_WRONG_CPU;
    /* A valid task transfer has just checked its witness against a fresh
     * physical APIC read on arrival. A failed check above remains fatal. */
    if (handoff->owner_apic_id != handoff->state_pair.apic) failed |= FF_WRONG_APIC;
    if (handoff->sequence != expected_sequence) failed |= FF_SEQUENCE;
    if (!owns_handoff) failed |= FF_LOCK_OWNERSHIP;
    if (failed & FF_WRONG_CPU) __atomic_add_fetch(&g_finish_wrong_cpu,1,__ATOMIC_RELAXED);
    if (failed & FF_SEQUENCE) __atomic_add_fetch(&g_finish_sequence_mismatch,1,__ATOMIC_RELAXED);
    if(!handoff->active)failed|=FF_ACTIVE;
    if(!prev)failed|=FF_PREV;
    if(!next)failed|=FF_NEXT;
    if(prev&&next&&prev==next)failed|=FF_DISTINCT;
    if(prev&&!prev->on_cpu)failed|=FF_PREV_CPU;
    if(prev&&prev->current_cpu_slot!=slot)failed|=FF_PREV_SLOT;
    if(cpu->current!=prev)failed|=FF_CURRENT;
    if(next&&next->on_cpu)failed|=FF_NEXT_OFF;
    if(next&&next->queue_membership!=TASK_QUEUE_NONE)failed|=FF_NEXT_QUEUE;
    if(next&&next->state!=TASK_READY)failed|=FF_NEXT_READY;
    if (next && (!task_affinity_allows(&next->affinity,slot) ||
                 !scheduler_local_admission(slot))) failed|=FF_NEXT_READY;
    if(prev&&!scheduler_task_stack_ok(prev))failed|=FF_PREV_STACK;
    if(next&&!scheduler_task_stack_ok(next))failed|=FF_NEXT_STACK;
    failed |= __atomic_exchange_n(&g_test_finish_failure, 0, __ATOMIC_ACQ_REL);
    if(failed)
    {
        task_id_t prev_id=prev?prev->id:0,next_id=next?next->id:0,current_id=cpu->current?cpu->current->id:0;uint64_t seq=handoff->sequence;
        if (!handoff->active)__atomic_add_fetch(&g_finish_without_pending,1,__ATOMIC_RELAXED);
        __atomic_add_fetch(&g_handoff_failures,1,__ATOMIC_RELAXED);if (owns_handoff && state_transfer_valid) {
#if HOBBYOS_LOCK_VALIDATOR
            lock_validator_runqueue_handoff_finish(&handoff->lock_transfer,expected_sequence,true);
#endif
            scheduler_runqueue_require(scheduler_runqueue_leave(&handoff->queue_guard));
            scheduler_state_require(task_state_pair_leave(&handoff->state_pair));
        }
        serial_write_all("[SCHED][FINISH_FAULT] slot=");serial_write_hex64_all(slot);serial_write_all(" seq=");serial_write_hex64_all(seq);serial_write_all(" failed=");serial_write_hex64_all(failed);serial_write_all(" current=");serial_write_hex64_all(current_id);serial_write_all(" prev=");serial_write_hex64_all(prev_id);serial_write_all(" next=");serial_write_hex64_all(next_id);serial_write_all("\n");
        kpanic("SCHED: invalid switch finish state");
    }

    scheduler_account_require(scheduler_accounting_switch(&cpu->accounting,
        (task_handle_t){prev->id,prev->lifecycle_generation},
        &prev->runtime_ns_total,
        (task_handle_t){next->id,next->lifecycle_generation},
        __atomic_load_n(&next->runtime_ns_total,__ATOMIC_SEQ_CST),
        clock_monotonic_ns()));
    /* The outgoing interval ends exactly where the incoming one starts.
     * A zombie already stopped accounting during exit. */
    if (prev->state!=TASK_ZOMBIE) {
        prev->last_run_end_ns=cpu->accounting.interval.start_ns;
        prev->last_run_slot=slot;
    }
#if HOBBYOS_LOCK_VALIDATOR
    lock_validator_runqueue_handoff_finish(&handoff->lock_transfer,expected_sequence,false);
#endif
    cpu->current = next;
    /* Replacement owns both T and local Q. The release publishes the exact
     * occupancy fact without exporting a borrowed current-task pointer. */
    __atomic_store_n(&cpu->resident_interactive,
        next!=cpu->idle && next->task_class==TASK_CLASS_INTERACTIVE,__ATOMIC_RELEASE);
    bool finish_fatal = false;
    smp_mask_t class_targets={0};
    task_registry_reference_t wake_completion={0};
#ifdef HOBBYOS_SELFTEST
    /* The reason is owner-local under the transferred local Q with IF=0.
     * Voluntary handoffs cannot publish a preemption event. Avoid taking S
     * for that impossible observation; IRQ/deferred watches keep the same
     * coordinated identity, sequence and exact transferred-set checks. */
    if (g_preempt_switch_reason[slot] >= 2u) {
        uint32_t transfer_references=preempt_count();
        scheduler_coordination_lock();
        if (g_preempt_watch_task.id == prev->id &&
            g_preempt_watch_task.lifecycle_generation == prev->lifecycle_generation &&
            !g_preempt_watch_event.sequence && g_preempt_switch_reason[slot] >= 2u) {
            g_preempt_watch_event = (scheduler_preempt_event_t){
                .task=prev->id, .lifecycle=prev->lifecycle_generation,
                .next_task=next->id, .next_lifecycle=next->lifecycle_generation,
                .sequence=handoff->sequence, .received=cpu->received_ticks,
                .charged=cpu->charged_ticks, .pending=cpu->pending_ticks,
                .checks=cpu->deferred_checks, .misses=cpu->deferred_misses,
                .slot=slot, .apic=cpu->apic_id,
                .count=transfer_references, .reason=g_preempt_switch_reason[slot],
                .state_locks=handoff->state_pair.count,
                .lock_set_verified=state_transfer_valid};
        }
        scheduler_coordination_unlock();
    }
    g_preempt_switch_reason[slot] = 0;
#endif
    prev->on_cpu = 0;
    prev->current_cpu_slot = TASK_CPU_SLOT_NONE;
    if (prev->deferred_ready && (prev->state == TASK_BLOCKED || prev->state == TASK_SLEEPING))
    {
        if (!scheduler_wake_intent_valid(prev,TASK_WAKE_INTENT_DEPARTURE))
            kpanic("SCHED: invalid departure wake obligation");
        /* The departure winner already pinned this exact identity. */
        wake_completion=(task_registry_reference_t){prev,scheduler_task_identity(prev)};
        prev->wake_intent.stage=TASK_WAKE_INTENT_COMPLETION;
        prev->quantum = prev->quantum_default;
        scheduler_coordination_lock();
        ++g_wake_stats.completion_references;
        if (prev->task_class==TASK_CLASS_INTERACTIVE) {
            ++g_scheduler_cpus[prev->wake_intent.destination_slot].interactive_arrivals;
            ++g_wake_stats.interactive_pending;
        }
        scheduler_coordination_unlock();
    }
    else if (prev->state == TASK_RUNNING)
    {
        prev->state = TASK_READY;
        prev->quantum = prev->quantum_default;
        if (!(prev->flags & TASK_FLAG_IDLE) && !enqueue_task_locked(prev))
        { __atomic_add_fetch(&g_handoff_failures,1,__ATOMIC_RELAXED); finish_fatal = true; }
    }

    next->state = TASK_RUNNING;
    next->on_cpu = 1;
    next->current_cpu_slot = slot;
    next->last_cpu_slot = slot;
    if (next->schedule_count==UINT64_MAX) kpanic("SCHED: dispatch count overflow");
    next->schedule_count++;
    if (next->quantum <= 0)
        next->quantum = next->quantum_default;
    if (cpu->interactive_assignment || prev->task_class==TASK_CLASS_INTERACTIVE) {
        scheduler_coordination_lock();
        if (cpu->interactive_assignment) {
            if (!g_interactive_assigned || next->task_class!=TASK_CLASS_INTERACTIVE)
                kpanic("SCHED: physical class assignment mismatch");
            --g_interactive_assigned;cpu->interactive_assignment=0;
        }
        class_targets=scheduler_class_plan_locked();
        scheduler_coordination_unlock();
    }
    cpu->transition_owner=TASK_HANDLE_INVALID;
    cpu->transition_wait_generation=0;
    cpu->transition_kind=0;

    handoff->prev = NULL;
    handoff->next = NULL;
    handoff->active = 0;
    handoff->finished_count++;
    if (!cpu_local_self_raw()->first_switch_sequence)
        cpu_local_self_raw()->first_switch_sequence = handoff->sequence;
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
    concurrency_measurement_event(CONCURRENCY_HANDOFF, next->id,
        next->lifecycle_generation, next->wait_generation, next->wake_count,
        slot, (uint32_t)next->task_class);
#endif
#ifdef HOBBYOS_SELFTEST
    if (scheduler_idle_test_target(slot) && g_idle_pull_observation.measuring &&
        state_transfer_valid && next->on_cpu && next->state==TASK_RUNNING &&
        next->current_cpu_slot==slot && !prev->on_cpu && prev==cpu->idle) {
        g_idle_pull_observation.finished=expected_sequence;
        g_idle_pull_observation.arrived=scheduler_task_identity(next);
        g_idle_pull_observation.measuring=0;
    }
    bool double_finish=cpu->test_double_state_finish;
    cpu->test_double_state_finish=false;
#endif
    scheduler_runqueue_require(scheduler_runqueue_leave(&handoff->queue_guard));
    scheduler_state_require(task_state_pair_leave(&handoff->state_pair));
    rcu_quiescent();
    scheduler_class_signal(class_targets,next!=cpu->idle);
    /* Physical finish is complete. No transferred guard, CPU-local pointer
     * from departure or external lock is used by this separate transaction. */
    if (wake_completion.task) {
#ifdef HOBBYOS_SELFTEST
        scheduler_wake_test_boundary(wake_completion.task,2);
#endif
        scheduler_wake_complete(&wake_completion);
    }
#ifdef HOBBYOS_SELFTEST
    if (double_finish) scheduler_finish_switch(cpu,expected_sequence);
#endif
    if (finish_fatal) kpanic("SCHED: finish requeue failed");
}

void schedule(void)
{
    schedule_impl(0);
}

void schedule_voluntary(void)
{
    schedule_impl(1);
}

/* Only this CPU changes its idle ownership, under IF exclusion. Q
 * validates the actual current task again at observation or assignment. */
static scheduler_cpu_state_t *scheduler_idle_owner(void)
{
    extern volatile int g_panic_in_progress;
    if (!scheduler_is_started() || !cpu_local_runtime_ready() || irq_is_enabled() ||
        preempt_count() || __atomic_load_n(&g_panic_in_progress,__ATOMIC_ACQUIRE))
        return NULL;
    cpu_slot_t slot=scheduler_wake_runtime_slot();
    if (slot==TASK_CPU_SLOT_NONE || !irq_bootstrap_cpu_irq_ready(slot)) return NULL;
    cpu_local_t *local=cpu_local_self_raw();
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[slot];
    interrupt_cpu_snapshot_t context;
    if (!local->bound || local->slot!=slot || local->scheduler!=cpu ||
        local->apic_id!=cpu->apic_id || !local->preempt_active || local->exception_depth ||
        !interrupt_context_snapshot(slot,&context) || context.depth || context.preempt_epilogue ||
        cpu->slot!=slot || !cpu->initialized || !cpu->bootstrap_attached ||
        !cpu->handoff_complete || !cpu->irq_preemption_enabled || cpu->handoff.active ||
        cpu->selection.active || cpu->inbox.draining || cpu->transition_kind ||
        !cpu->idle || cpu->current!=cpu->idle || !(cpu->idle->flags&TASK_FLAG_IDLE) ||
        !cpu->idle->on_cpu || cpu->idle->current_cpu_slot!=slot || cpu->idle->state!=TASK_RUNNING)
        return NULL;
    return cpu;
}

static bool scheduler_idle_pending(const scheduler_cpu_state_t *cpu)
{
    return interrupts_reschedule_pending() || cpu->inbox.due || cpu->inbox.draining ||
        scheduler_class_due(cpu) || remote_wake_pending(&cpu->inbox) ||
        cpu->notification.due ||
        __atomic_load_n(&cpu->notification.outstanding,__ATOMIC_ACQUIRE);
}

static scheduler_attempt_t scheduler_idle_attempt(void)
{
    scheduler_cpu_state_t *offering=scheduler_idle_owner();
    if (!offering) return SCHED_GUARDED;
    __atomic_store_n(&offering->idle_offer,0,__ATOMIC_RELEASE);
#ifdef HOBBYOS_SELFTEST
    if (scheduler_idle_test_target(cpu_local_slot_raw())) {
        scheduler_cpu_state_t *owner=&g_scheduler_cpus[cpu_local_slot_raw()];
        idle_pull_observation_t *sample=&g_idle_pull_observation;
        if (!sample->measuring && !scheduler_idle_pending(owner) &&
            !__atomic_load_n(&owner->runqueue.class_hint,__ATOMIC_ACQUIRE) &&
            scheduler_idle_test_hold()) {
            sample->measuring=1;
            sample->previous=owner->handoff.sequence;
            sample->idle=scheduler_task_identity(owner->idle);
            sample->quiet=!scheduler_idle_pending(owner) &&
                !__atomic_load_n(&owner->runqueue.class_hint,__ATOMIC_ACQUIRE);
        }
        if (sample->measuring) ++sample->attempts;
    }
#endif
    (void)interrupts_consume_reschedule();
    scheduler_attempt_t result=schedule_impl_at(SCHEDULER_IDLE_PULL, 0, false
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
                                                , 0
#endif
                                                );
    if (result!=SCHED_IDLE_OBSERVED) return result;
    REMOTE_WAKE_BOUNDARY(13,cpu_local_slot_raw());
    scheduler_cpu_state_t *fresh=scheduler_idle_owner();
    if (!fresh || scheduler_idle_pending(fresh)) return SCHED_REFUSED;
    __atomic_store_n(&fresh->idle_offer,1,__ATOMIC_RELEASE);
    return SCHED_IDLE_OBSERVED;
}

void scheduler_idle_wait(void)
{
    /* Both boot loops call here again after a refusal or a resumed switch.
     * The instruction after STI must complete before the next CLI. */
    irq_flags_t flags=irq_save();
    scheduler_attempt_t result=scheduler_idle_attempt();
    if (result==SCHED_GUARDED) {
        irq_restore(flags);
        return;
    }
    lock_validator_irqs_enabling(512u);
    if (result==SCHED_IDLE_OBSERVED) {
        rcu_quiescent();
#ifdef HOBBYOS_SELFTEST
        scheduler_ipi_test_idle();
#endif
#ifdef HOBBYOS_IDLE_PULL_HOST_TEST
        idle_pull_host_resume(true);
#else
#if defined(HOBBYOS_IRQ_LATENCY) && HOBBYOS_IRQ_LATENCY
        irq_latency_idle_publish();
#endif
#ifdef HOBBYOS_INPUT_TIMING
        input_intervals_restore(512u);
#endif
        __asm__ volatile("sti; hlt" ::: "memory");
#endif
    } else {
#ifdef HOBBYOS_IDLE_PULL_HOST_TEST
        idle_pull_host_resume(false);
#else
#if defined(HOBBYOS_IRQ_LATENCY) && HOBBYOS_IRQ_LATENCY
        irq_latency_idle_publish();
#endif
#ifdef HOBBYOS_INPUT_TIMING
        input_intervals_restore(512u);
#endif
        __asm__ volatile("sti; nop" ::: "memory");
#endif
    }
}

static bool scheduler_bootstrap_rsp_valid(uint64_t rsp)
{
    if (rsp < 0x100000ULL)
        return false;
    return rsp < 0x0000800000000000ULL || rsp >= 0xFFFF800000000000ULL;
}

bool scheduler_bootstrap_handoff_current_cpu(void)
{
    if (!scheduler_is_started())
        return false;

    irq_flags_t flags = irq_save();
    cpu_slot_t slot = CPU_SLOT_INVALID;
    uint64_t observed_rsp = 0;
    __asm__ volatile("mov %%rsp, %0" : "=r"(observed_rsp));
    if (!cpu_local_current_slot(&slot) || slot >= g_cpu_count) {
        irq_restore(flags);
        return false;
    }

    interrupt_cpu_snapshot_t interrupt_snapshot;
    if (!interrupt_context_snapshot(slot, &interrupt_snapshot) ||
        interrupt_snapshot.depth != 0) {
        irq_restore(flags);
        return false;
    }

    scheduler_cpu_state_t *cpu = &g_scheduler_cpus[slot];
    task_t *idle = cpu->idle;
    scheduler_task_transaction_t transaction=scheduler_task_enter(idle);
    bool valid = cpu->initialized && cpu->online && idle &&
                 cpu->current == idle && idle->on_cpu &&
                 idle->current_cpu_slot == slot && !cpu->handoff.active &&
                 scheduler_bootstrap_rsp_valid(observed_rsp);
    if (!valid) {
        scheduler_task_leave(&transaction);
        irq_restore(flags);
        return false;
    }
    if (!idle->rsp)
        idle->rsp = observed_rsp;
    __atomic_store_n(&cpu->bootstrap_attached, 1, __ATOMIC_RELEASE);
    scheduler_task_leave(&transaction);
    irq_restore(flags);

    /* A voluntary switch, when runnable work exists, makes switch_context
       capture the exact bootstrap stack.  With an empty runqueue the explicit
       attachment above is sufficient; the first later switch overwrites rsp
       with the normal callee-saved frame before the idle context is resumed. */
    schedule_voluntary();

    flags = irq_save();
    cpu = &g_scheduler_cpus[slot];
    idle = cpu->idle;
    transaction=scheduler_task_read(idle);
    valid = cpu->current == idle && idle && idle->on_cpu &&
            idle->current_cpu_slot == slot &&
            scheduler_bootstrap_rsp_valid(idle->rsp) &&
            !cpu->handoff.active;
    if (valid)
        __atomic_store_n(&cpu->handoff_complete, 1, __ATOMIC_RELEASE);
    uint64_t idle_rsp = idle ? idle->rsp : 0;
    scheduler_task_leave(&transaction);
    irq_restore(flags);
    if (!valid)
        return false;

    char line[128] = "[SCHED][BOOTSTRAP_HANDOFF] PASS slot=";
    char decimal[TASK_ID_DECIMAL_BUFFER_SIZE];
    if (!sched_u64_format_decimal(slot, decimal, sizeof(decimal)))
        return false;
    strcat(line, decimal);
    strcat(line, " idle=");
    if (!sched_u64_format_decimal(idle->id, decimal, sizeof(decimal)))
        return false;
    strcat(line, decimal);
    strcat(line, " rsp_valid=");
    if (!sched_u64_format_decimal(
            scheduler_bootstrap_rsp_valid(idle_rsp) ? 1u : 0u,
            decimal, sizeof(decimal)))
        return false;
    strcat(line, decimal);
    strcat(line, "\n");
    serial_write_all(line);
    return true;
}

bool scheduler_cpu_enable_irq_preemption(cpu_slot_t slot)
{
    irq_flags_t flags = irq_save();
    cpu_slot_t current_slot = CPU_SLOT_INVALID;
    bool current_valid = cpu_local_current_slot(&current_slot) &&
                         current_slot == slot && slot < g_cpu_count;
    interrupt_cpu_snapshot_t interrupt_snapshot;
    bool interrupt_valid = current_valid &&
        interrupt_context_snapshot(slot, &interrupt_snapshot) &&
        interrupt_snapshot.depth == 0;
    if (!interrupt_valid) {
        irq_restore(flags);
        return false;
    }
    scheduler_cpu_state_t *cpu = &g_scheduler_cpus[slot];
    if (!__atomic_load_n(&cpu->bootstrap_attached, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&cpu->handoff_complete, __ATOMIC_ACQUIRE)) {
        __atomic_add_fetch(&cpu->early_preemption_attempts, 1,
                           __ATOMIC_RELAXED);
        irq_restore(flags);
        return false;
    }
    if (!preempt_activate_local()) {
        irq_restore(flags);
        return false;
    }
    __atomic_store_n(&cpu->irq_preemption_enabled, 1, __ATOMIC_RELEASE);
    scheduler_coordination_lock();
    /* IRQ readiness is published after this boundary. Retain boot work
     * locally so the first eligible return/idle check cannot miss it. */
    bool pending=g_interactive_available || remote_wake_pending(&cpu->inbox);
    scheduler_coordination_unlock();
    if (pending) interrupts_request_reschedule();
    irq_restore(flags);
    return true;
}

bool scheduler_cpu_irq_preemption_enabled(cpu_slot_t slot)
{
    return slot < g_cpu_count &&
        __atomic_load_n(&g_scheduler_cpus[slot].irq_preemption_enabled,
                        __ATOMIC_ACQUIRE) != 0;
}

bool scheduler_cpu_bootstrap_handoff_complete(cpu_slot_t slot)
{
    return slot < g_cpu_count &&
        __atomic_load_n(&g_scheduler_cpus[slot].handoff_complete,
                        __ATOMIC_ACQUIRE) != 0;
}

bool scheduler_preemption_snapshot(cpu_slot_t slot,
                                   scheduler_preemption_snapshot_t *out)
{
    if (!out || slot >= g_cpu_count)
        return false;
    scheduler_cpu_state_t *cpu = &g_scheduler_cpus[slot];
    irq_flags_t flags=irq_save();scheduler_runqueue_guard_t queue;
    scheduler_runqueue_require(scheduler_runqueue_enter(&cpu->runqueue,false,&queue));
    task_t *idle = cpu->idle;
    *out = (scheduler_preemption_snapshot_t){
        .idle_rsp = idle ? __atomic_load_n(&idle->rsp, __ATOMIC_ACQUIRE) : 0,
        .early_preemption_attempts = __atomic_load_n(
            &cpu->early_preemption_attempts, __ATOMIC_ACQUIRE),
        .bootstrap_attached = __atomic_load_n(
            &cpu->bootstrap_attached, __ATOMIC_ACQUIRE),
        .handoff_complete = __atomic_load_n(
            &cpu->handoff_complete, __ATOMIC_ACQUIRE),
        .irq_preemption_enabled = __atomic_load_n(
            &cpu->irq_preemption_enabled, __ATOMIC_ACQUIRE)};
    out->idle_rsp_valid = scheduler_bootstrap_rsp_valid(out->idle_rsp);
    scheduler_runqueue_require(scheduler_runqueue_leave(&queue));irq_restore(flags);
    return true;
}

bool scheduler_preemption_gate_selftest(void)
{
    uint8_t attached = 0;
    uint8_t handoff = 0;
    bool allowed = attached && handoff;
    attached = 1;
    allowed = allowed || (attached && handoff);
    handoff = 1;
    allowed = allowed || (attached && handoff);
    return allowed && scheduler_bootstrap_rsp_valid(0xFFFF800000100000ULL) &&
           !scheduler_bootstrap_rsp_valid(0);
}

static uint32_t scheduler_load_locked(scheduler_cpu_state_t *cpu)
{
    scheduler_runqueue_t *q=&cpu->runqueue;
    uint64_t ready=(uint64_t)q->interactive_count+q->normal_count;
    if (!scheduler_runqueue_owned(q) || !cpu->current || cpu->handoff.active ||
        ready>STACK_TASK_SLOTS || q->reserved_count>ready)
        kpanic("SCHED: invalid load observation");
    return (uint32_t)ready-q->reserved_count+(cpu->current!=cpu->idle);
}

static task_t *scheduler_balance_head(scheduler_runqueue_t *q, cpu_slot_t target,
                                      scheduler_selection_rank_t *rank)
{
    for (uint32_t r=0;r<SCHED_SELECT_IDLE;++r) {
        *rank=(scheduler_selection_rank_t)r;
        task_t *head=scheduler_queue_first(q,*rank,target,0);
        if (head) return head;
    }
    return NULL;
}

static bool scheduler_balance_sample(scheduler_cpu_state_t *cpu, scheduler_balance_t *state,
                                     const scheduler_placement_t *map)
{
    memset(state->sample,0,g_cpu_count*sizeof(*state->sample));
    for (uint32_t i=0;i<map->count;++i) {
        cpu_slot_t source=map->order[i];
        if (i && (!(state->due & (1u<<map->level[source])) || !scheduler_usable(source))) continue;
        scheduler_cpu_state_t *peer=&g_scheduler_cpus[source];
        scheduler_runqueue_guard_t guard;
        scheduler_runqueue_result_t result=scheduler_runqueue_enter(&peer->runqueue,true,&guard);
        if (result==SCHED_RUNQ_BUSY) {
#ifdef HOBBYOS_SELFTEST
            if (__atomic_load_n(&g_balance_trace.held,__ATOMIC_ACQUIRE)==1 &&
                cpu->slot==g_balance_trace.receiver) g_balance_trace.busy_slot=source;
#endif
            return false;
        }
        scheduler_runqueue_require(result);
        scheduler_load_t *row=&state->sample[source];
        row->load=scheduler_load_locked(peer);
        row->generation=peer->runqueue.generation;
        if (i) {
            scheduler_load_t *group=&state->sample[map->group[source]];
            group->total+=row->load;
            ++group->capacity;
            if (balance_excess(row->load,state->sample[cpu->slot].load)) {
                task_t *head=scheduler_balance_head(&peer->runqueue,cpu->slot,&row->rank);
                if (head) {
                    row->handle=scheduler_task_identity(head);
                    row->membership=head->runqueue_generation;
                }
            }
        }
        scheduler_runqueue_require(scheduler_runqueue_leave(&guard));
    }
    return true;
}

static scheduler_balance_result_t scheduler_balance_move(scheduler_cpu_state_t *cpu,
    const scheduler_balance_t *state, cpu_slot_t donor)
{
    cpu_slot_t target=cpu->slot;
    scheduler_cpu_state_t *peer=&g_scheduler_cpus[donor];
    scheduler_runqueue_t *from=&peer->runqueue,*to=&cpu->runqueue;
    const scheduler_load_t *expected=&state->sample[donor];
    scheduler_runqueue_pair_t queues;
    task_state_pair_t tasks={0};
    scheduler_runqueue_result_t locked=scheduler_runqueue_pair_enter(to,from,true,&queues);
    if (locked==SCHED_RUNQ_BUSY) return BALANCE_BUSY;
    scheduler_runqueue_require(locked);
    scheduler_balance_result_t result=BALANCE_STALE;
    scheduler_selection_rank_t rank;
    task_t *head=scheduler_balance_head(from,target,&rank);
    if (!head || rank!=expected->rank || head->id!=expected->handle.id ||
        head->lifecycle_generation!=expected->handle.lifecycle_generation ||
        head->runqueue_generation!=expected->membership || head->reservation_sequence ||
        head->reap_claimed || from->generation!=expected->generation ||
        to->generation!=state->sample[target].generation || !scheduler_eligible(head,target) ||
        !scheduler_usable(donor) || !balance_excess(scheduler_load_locked(peer),
                                                   scheduler_load_locked(cpu))) goto release;
    task_t *current=cpu->current;
    result=BALANCE_BUSY;
    task_state_result_t pair=scheduler_runqueue_try_tasks(&queues,to,current,head,&tasks);
    if (pair==TASK_STATE_BUSY) goto release;
    scheduler_state_require(pair);
    if (!scheduler_try_observe_selection(current,head) || !scheduler_coordination_trylock())
        goto release;
    result=BALANCE_STALE;
    if (scheduler_current_state_valid_locked(cpu,current) && current->state==TASK_RUNNING &&
        current!=cpu->idle && head->state==TASK_READY && !head->on_cpu &&
        head->registry_registered && !head->reap_claimed && !head->reservation_sequence &&
        head->runqueue_slot==donor && scheduler_eligible(head,target) &&
        head->queue_membership==membership_for_class(head->task_class) &&
        (rank==SCHED_SELECT_INTERACTIVE || (!g_interactive_available &&
                                           !g_wake_stats.interactive_pending))) {
        scheduler_runqueue_require(scheduler_runqueue_move(from,to,head));
        if (rank==SCHED_SELECT_INTERACTIVE) {
            scheduler_class_refresh(from);
            scheduler_class_refresh(to);
        }
#ifdef HOBBYOS_SELFTEST
        balance_trace_t *trace=&g_balance_trace;
        uint32_t window=__atomic_load_n(&trace->window,__ATOMIC_ACQUIRE);
        if (window && head->affinity.restricted && donor!=target &&
            (donor==trace->donor || donor==trace->receiver) &&
            (target==trace->donor || target==trace->receiver)) {
            uint32_t index=__atomic_load_n(&trace->moves,__ATOMIC_RELAXED);
            if (index<TRANSFER_LIMIT) {
                trace->events[index]=(balance_transfer_t){
                    .task=expected->handle,.before=expected->membership,
                    .after=head->runqueue_generation,.from=donor,.to=target,
                    .source_load=expected->load,.target_load=state->sample[target].load,
                    .tier=g_placement[target].level[donor],.due=state->due,
                    .time=state->last,.window=window,.occupied=peer->current!=peer->idle};
            }
            if (index<=TRANSFER_LIMIT) __atomic_store_n(&trace->moves,index+1,__ATOMIC_RELEASE);
        }
#endif
        result=BALANCE_MOVED;
    }
    scheduler_coordination_unlock();
release:
    scheduler_runqueue_require(scheduler_runqueue_pair_leave(&queues));
    if (tasks.count) scheduler_state_require(task_state_pair_leave(&tasks));
    return result;
}

static scheduler_balance_result_t scheduler_balance_service(scheduler_cpu_state_t *cpu)
{
    cpu_slot_t owner=cpu->slot;
    const scheduler_placement_t *map=&g_placement[owner];
    scheduler_balance_t *state=&g_balance[owner];
    if (!state->due || map->count<2 || cpu->current==cpu->idle) return BALANCE_QUIET;
    if (irq_is_enabled() || preempt_count() || owner!=cpu_local_slot_raw() ||
        !scheduler_usable(owner) || cpu->selection.active || cpu->handoff.active ||
        cpu->transition_kind || cpu->inbox.draining) return BALANCE_BUSY;
    if (!scheduler_balance_sample(cpu,state,map)) return BALANCE_BUSY;
    cpu_slot_t donor=balance_select(state,map);
    if (donor==CPU_SLOT_INVALID) {
#ifdef HOBBYOS_SELFTEST
        balance_trace_t *trace=&g_balance_trace;
        if (__atomic_load_n(&trace->window,__ATOMIC_ACQUIRE)==2 && owner==trace->receiver &&
            (state->due & (1u<<map->level[trace->donor])) &&
            state->sample[owner].load>=4 &&
            state->sample[owner].load==state->sample[trace->donor].load)
            __atomic_add_fetch(&trace->stable,1,__ATOMIC_RELEASE);
#endif
        return BALANCE_QUIET;
    }
    return scheduler_balance_move(cpu,state,donor);
}

void scheduler_preempt_from_irq(uint64_t now_ns)
{
    if (!interrupt_context_consume_preempt_epilogue())
        return;
    if (!scheduler_is_started())
        return;
    cpu_slot_t slot = CPU_SLOT_INVALID;
    if (!cpu_local_current_slot(&slot) || slot >= g_cpu_count)
        return;
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
    uint64_t measurement_tick = concurrency_measurement_tick_begin(slot);
#endif
    scheduler_cpu_state_t *cpu = &g_scheduler_cpus[slot];
    extern volatile int g_panic_in_progress;
    if (g_panic_in_progress || !cpu->online || !cpu->current ||
        !__atomic_load_n(&cpu->handoff_complete, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&cpu->irq_preemption_enabled, __ATOMIC_ACQUIRE))
    {
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
        concurrency_measurement_tick_skip(measurement_tick, true, false);
#endif
        return;
    }
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
    concurrency_interval_t interval = concurrency_measurement_account_begin(measurement_tick);
#endif
    scheduler_account_local(now_ns);
#ifdef HOBBYOS_SELFTEST
    if (cpu->test_accounting_ticks==UINT64_MAX) kpanic("SCHED: local test accounting counter overflow");
    ++cpu->test_accounting_ticks;
#endif
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
    concurrency_measurement_account_end(interval);
#endif
    if (cpu->pending_ticks == UINT64_MAX || cpu->received_ticks == UINT64_MAX)
        kpanic("SCHED: local tick debt overflow");
    ++cpu->pending_ticks;
    ++cpu->received_ticks;
    balance_mark(&g_balance[slot],now_ns);
    if (preempt_count()) {
        ++cpu->deferred_ticks;
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
        concurrency_measurement_tick_skip(measurement_tick, true, false);
#endif
        return;
    }
    /* The outer tick return owns this CPU with IF clear. Periodic work
     * cannot settle an outstanding dispatch, inbox or class request. */
    if (g_balance[slot].due)
        balance_settle(&g_balance[slot],scheduler_balance_service(cpu));
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
    bool requested = interrupts_consume_reschedule();
    if (!requested) concurrency_measurement_tick_skip(measurement_tick, false, false);
    if (requested && !schedule_impl_at(0, now_ns, false, measurement_tick))
#else
    if (interrupts_consume_reschedule() &&
        !schedule_impl_at(0, now_ns, false))
#endif
    {
        /* A hard IRQ must not join a preempted ticket-lock convoy. Preserve
           the pending request and retry at the next scheduling boundary. */
        interrupts_request_reschedule();
    }
}

static void scheduler_preempt_request(uint8_t vector)
{
    if (irq_is_enabled() || preempt_count() || !scheduler_is_started() ||
        !interrupts_reschedule_pending()) return;
    cpu_slot_t slot = cpu_local_slot_raw();
    scheduler_cpu_state_t *cpu = &g_scheduler_cpus[slot];
    if (!cpu->online || !cpu->current || cpu->handoff.active ||
        !cpu->handoff_complete || !cpu->irq_preemption_enabled) return;
    ++cpu->deferred_checks;
    if (!interrupts_consume_reschedule()) return;
#ifdef HOBBYOS_SELFTEST
    if (vector)
        g_external_reschedule_reason[slot] = vector == INT_VECTOR_RESCHEDULE ? 4u : 5u;
#else
    (void)vector;
#endif
    if (!schedule_impl_at(0, 0, false
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
                                                           , 0
#endif
                                                           )) {
        /* Failure did not switch: this CPU still owns the captured pointer. */
        ++cpu->deferred_misses;
        interrupts_request_reschedule();
    }
}

void scheduler_preempt_deferred(void)
{
    scheduler_preempt_request(0);
}

/* Called with IF clear, after binding the physical destination at boot. */
bool scheduler_reschedule_irq_pending(void)
{
    if (!cpu_local_runtime_ready() || !scheduler_is_started()) return false;
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[cpu_local_slot_raw()];
    return cpu->notification.due || cpu->inbox.due;
}

void scheduler_reschedule_irq_receive(void)
{
    cpu_slot_t slot;
    if (!cpu_local_runtime_ready() || !cpu_local_current_slot(&slot) ||
        !scheduler_wake_slot_online(slot) || !irq_bootstrap_cpu_irq_ready(slot))
        kpanic("SCHED: reschedule interrupt before runtime readiness");
    reschedule_ipi_t *notification = &g_scheduler_cpus[slot].notification;
    if (reschedule_ipi_receive(notification)) g_scheduler_cpus[slot].inbox.due=1;
    if (notification->due || g_scheduler_cpus[slot].inbox.due) interrupts_request_reschedule();
}

void scheduler_preempt_reschedule_irq(uint8_t vector, uint64_t interrupted_flags)
{
    extern volatile int g_panic_in_progress;
    if (!interrupt_context_consume_preempt_epilogue()) return;
    if (!(interrupted_flags & 512u) || irq_is_enabled() ||
        __atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE) ||
        !cpu_local_runtime_ready() || !scheduler_is_started()) return;
    cpu_local_t *local = cpu_local_self_raw();
    if (preempt_count() || !local->preempt_active || local->exception_depth) {
        if (g_scheduler_cpus[local->slot].notification.due)
            ++g_scheduler_cpus[local->slot].notification.deferred;
        return;
    }
    scheduler_preempt_request(vector);
}

static void scheduler_account_require(scheduler_accounting_result_t result)
{
    switch (result) {
    case SCHED_ACCOUNT_OK: return;
    case SCHED_ACCOUNT_REGRESSION: kpanic("SCHED: local accounting clock regression");
    case SCHED_ACCOUNT_OVERFLOW: kpanic("SCHED: local accounting overflow");
    case SCHED_ACCOUNT_IDENTITY: kpanic("SCHED: local accounting identity mismatch");
    case SCHED_ACCOUNT_EXHAUSTED: kpanic("SCHED: accounting observation exhausted");
    default: kpanic("SCHED: invalid accounting publication");
    }
}

static void scheduler_account_local(uint64_t now_ns)
{
    if (irq_is_enabled()) kpanic("SCHED: accounting requires local IRQ exclusion");
    cpu_local_t *local = cpu_local_self_raw();
    scheduler_cpu_state_t *cpu = local->scheduler;
    if (!cpu || cpu->slot != local->slot || cpu->apic_id != local->apic_id ||
        !cpu->current || cpu->handoff.active)
        kpanic("SCHED: accounting owner is not stable");
    task_t *task = cpu->current;
    scheduler_account_require(scheduler_accounting_charge(&cpu->accounting,
        (task_handle_t){task->id,task->lifecycle_generation},
        &task->runtime_ns_total,now_ns));
}

#ifdef HOBBYOS_SELFTEST
bool scheduler_local_accounting_sample(scheduler_local_accounting_sample_t *out)
{
    if (!out || irq_is_enabled() || !scheduler_is_started()) return false;
    cpu_local_t *local=cpu_local_self_raw();
    scheduler_cpu_state_t *cpu=local->scheduler;
    if (!cpu || cpu->slot!=local->slot || cpu->apic_id!=local->apic_id ||
        !cpu->current || cpu->handoff.active || !cpu->accounting.ready) return false;
    const scheduler_accounting_sample_t *sample=&cpu->accounting.live;
    if (sample->first_error || sample->task_id!=cpu->current->id ||
        sample->lifecycle!=cpu->current->lifecycle_generation) return false;
    *out=(scheduler_local_accounting_sample_t){
        .task={sample->task_id,sample->lifecycle}, .runtime_ns=sample->task_total_ns,
        .cpu_ns=sample->cpu_total_ns, .events=sample->events, .last_ns=sample->last_ns,
        .received=cpu->received_ticks, .charged=cpu->charged_ticks, .pending=cpu->pending_ticks,
        .accounting_ticks=cpu->test_accounting_ticks, .queue_try_misses=cpu->test_queue_try_misses,
        .state_try_misses=cpu->test_state_try_misses,
        .slot=local->slot, .apic=local->apic_id};
    return true;
}

bool scheduler_registry_accounting_hold(uint32_t *entered, const uint32_t *release,
                                         uint32_t *owner_slot, uint64_t deadline_ns, cpu_slot_t target)
{
    /* The fixture excludes IRQs from the successful claim through release. */
    if (!entered || !release || !owner_slot || irq_is_enabled() || preempt_count() ||
        target>=g_cpu_count || target==cpu_local_slot_raw()) return false;
    scheduler_runqueue_guard_t queue;
    scheduler_runqueue_require(scheduler_runqueue_enter(&g_scheduler_cpus[target].runqueue,false,&queue));
    if (clock_monotonic_ns()>=deadline_ns || __atomic_load_n(release,__ATOMIC_ACQUIRE)) {
        scheduler_runqueue_require(scheduler_runqueue_leave(&queue));
        return false;
    }
    __atomic_store_n(owner_slot,cpu_local_slot_raw(),__ATOMIC_RELAXED);
    __atomic_store_n(entered,1,__ATOMIC_RELEASE);
    while (!__atomic_load_n(release,__ATOMIC_ACQUIRE) && clock_monotonic_ns()<deadline_ns)
        spin_cpu_relax();
    bool ok=__atomic_load_n(release,__ATOMIC_ACQUIRE) && clock_monotonic_ns()<deadline_ns &&
        preempt_count()==1 && !irq_is_enabled();
    scheduler_runqueue_require(scheduler_runqueue_leave(&queue));
    return ok;
}

void scheduler_registry_order_fault(void)
{
#if HOBBYOS_LOCK_VALIDATOR
    task_registry_guard_t guard=scheduler_registry_enter();
    scheduler_coordination_lock();
    scheduler_coordination_unlock();
    scheduler_registry_leave(&guard);
#endif
    kpanic("TASK: registry order fault was not rejected");
}

static void scheduler_test_finish_drain(void)
{
    /* The outgoing task can resume remotely after its ticket is released but
     * before the original CPU runs the duplicate-finish injection. Give that
     * CPU a bounded unprotected interval; never retry the injected switch. */
    if (!irq_is_enabled() || preempt_count())
        kpanic("SCHED: task state finish drain requires unprotected interrupts");
    uint64_t begin=clock_monotonic_ns();
    if (!begin || begin>UINT64_MAX-1000000000ULL)
        kpanic("SCHED: invalid task state finish drain deadline");
    uint64_t deadline=begin+1000000000ULL;
    while (clock_monotonic_ns()<deadline) spin_cpu_relax();
}

void scheduler_task_state_test_fault(scheduler_task_state_fault_t kind)
{
    if (kind<TASK_STATE_TEST_ORDER || kind>TASK_STATE_TEST_DOUBLE_FINISH)
        kpanic("SCHED: invalid task state fault request");
    irq_flags_t flags=irq_save();
    task_t *task=current_task_pinned(current_cpu_slot_pinned_or_panic());
    scheduler_coordination_lock();
    if (kind==TASK_STATE_TEST_ORDER) {
        task_state_guard_t guard;
        (void)task_state_enter(task,scheduler_task_identity(task),false,&guard);
        kpanic("SCHED: inverse task state order was accepted");
    }
    if (g_test_state_fault) kpanic("SCHED: task state fault already armed");
    g_test_state_fault_owner=scheduler_task_identity(task);
    g_test_state_fault=kind;
    scheduler_coordination_unlock();
    schedule_voluntary();
    irq_restore(flags);
    if (kind==TASK_STATE_TEST_DOUBLE_FINISH) scheduler_test_finish_drain();
    kpanic("SCHED: task state fault was not rejected");
}
#endif

void scheduler_account_time(uint64_t now_ns)
{
    irq_flags_t flags=irq_save();
    if (scheduler_is_started()) scheduler_account_local(now_ns);
    irq_restore(flags);
}

static uint64_t scheduler_runtime_at_locked(const task_t *task, uint64_t now_ns)
{
    uint64_t total;
    if (scheduler_is_started() && task->on_cpu) {
        if (task->current_cpu_slot >= g_cpu_count ||
            g_scheduler_cpus[task->current_cpu_slot].current != task)
            kpanic("SCHED: accounting snapshot owner mismatch");
        scheduler_account_require(scheduler_accounting_project(
            &g_scheduler_cpus[task->current_cpu_slot].accounting,
            (task_handle_t){task->id,task->lifecycle_generation},now_ns,&total));
    } else total=__atomic_load_n(&task->runtime_ns_total,__ATOMIC_SEQ_CST);
    return total;
}

static void scheduler_snapshot_transition_locked(const task_t *task, task_snapshot_t *out)
{
    out->schema=TASK_SNAPSHOT_SCHEMA;
    out->transition=TASK_TRANSITION_NONE;
    out->transition_generation=0;
    out->wake_intent=task->wake_intent;
    if (!task->on_cpu) {
        if (task->wake_intent.stage==TASK_WAKE_INTENT_COMPLETION ||
            task->wake_intent.stage==TASK_WAKE_INTENT_REMOTE) {
            out->transition=scheduler_wake_intent_valid(task,task->wake_intent.stage) ?
                TASK_TRANSITION_WAKE : TASK_TRANSITION_INVALID;
            out->transition_generation=task->wake_intent.sequence;
        } else if (task->deferred_ready || task->wake_intent.stage!=TASK_WAKE_INTENT_NONE)
            out->transition=TASK_TRANSITION_INVALID;
        return;
    }
    if (task->current_cpu_slot>=HOBBYOS_MAX_CPUS ||
        !scheduler_current_state_valid_locked(&g_scheduler_cpus[task->current_cpu_slot],task)) {
        out->transition=TASK_TRANSITION_INVALID;
        return;
    }
    const scheduler_cpu_state_t *cpu=&g_scheduler_cpus[task->current_cpu_slot];
    out->transition=(task_transition_t)cpu->transition_kind;
    if (out->transition==TASK_TRANSITION_WAIT) out->transition_generation=task->wait_generation;
    else if (out->transition==TASK_TRANSITION_EXIT) out->transition_generation=task->zombie_generation;
}

static void scheduler_fill_test_snapshot_locked(task_t *t, task_snapshot_t *out)
{
    if (!out || !t) return;
    memset(out, 0, sizeof(*out));
    out->id=t->id; out->state=t->state; out->schedule_count=t->schedule_count; out->on_cpu=t->on_cpu; out->current_cpu_slot=t->current_cpu_slot;
    out->flags=t->flags; out->kill_pending=t->kill_pending!=0; out->exit_started=t->exit_started;
    out->cleanup_started=t->cleanup_started;out->cleanup_done=t->cleanup_done; out->exit_reason=t->exit_reason; out->kill_requested_ns=t->kill_requested_ns;
    out->kill_request_count=t->kill_request_count; out->cancellation_points=t->cancellation_points;
    out->lifecycle_generation=t->lifecycle_generation; out->wait_generation=t->wait_generation;
    out->wait_kind=t->wait_kind; out->wake_reason=t->wake_reason; out->wait_active=t->wait_active; out->queue_membership=t->queue_membership;
    out->lifecycle_notify_started=t->lifecycle_notify_started;out->lifecycle_notify_completed=t->lifecycle_notify_completed;out->lifecycle_notify_failed=t->lifecycle_notify_failed;
    out->reap_claimed=t->reap_claimed;out->task_wake_timer_refs=t->task_wake_timer_refs;out->zombie_generation=t->zombie_generation;
    out->exit_started_ns=t->exit_started_ns;out->cleanup_completed_ns=t->cleanup_completed_ns;out->zombie_entered_ns=t->zombie_entered_ns;
    out->wait_object_key=t->wait_object_key;out->deferred_ready=t->deferred_ready;out->timer_ref_acquires=t->timer_ref_acquires;out->timer_ref_releases=t->timer_ref_releases;out->reap_defer_mask_last=t->reap_defer_mask_last;
    scheduler_snapshot_transition_locked(t,out);
}

static void scheduler_fill_snapshot_impl(task_t *task, task_snapshot_t *out, bool registry_held)
{
    scheduler_fill_test_snapshot_locked(task,out);
    if (registry_held) memcpy(out->name,task->name,sizeof(out->name));
    else task_registry_copy_name(task,out->name);
    out->name[sizeof(out->name)-1]=0;
    out->task_class=task->task_class;out->quantum=task->quantum;
    out->quantum_default=task->quantum_default;out->rsp=task->rsp;
    out->stack_base=task->stack_base;out->kernel_stack_bytes=task->kernel_stack_bytes;
    out->kernel_ctx_bytes_est=task->kernel_ctx_bytes_est;
    out->kernel_mem_est_bytes=(uint64_t)sizeof(task_t)+task->kernel_stack_bytes+task->kernel_ctx_bytes_est;
    out->is_idle=task_is_idle_locked(task);
    out->is_current=task_is_current_locked(task,&out->current_cpu);
    if (!out->is_current) out->current_cpu=UINT32_MAX;
    out->last_cpu_slot=task->last_cpu_slot;
    out->last_run_end_ns=task->last_run_end_ns;
    out->last_run_slot=task->last_run_end_ns ? task->last_run_slot : TASK_CPU_SLOT_NONE;
    if (out->is_idle) {
        out->affinity_restricted=1;
        out->allowed_count=1;
        out->first_allowed_cpu=(uint16_t)task->last_cpu_slot;
    } else if (!task->affinity.restricted) {
        out->allowed_count=(uint16_t)g_cpu_count;
    } else {
        out->affinity_restricted=1;
        for (unsigned w=0; w<CPU_TOPOLOGY_MASK_WORDS; ++w) {
            uint64_t bits=task->affinity.allowed.words[w];
            if (!bits) continue;
            if (!out->allowed_count)
                out->first_allowed_cpu=(uint16_t)(64u*w+(unsigned)__builtin_ctzll(bits));
            /* Fixed-cost population count without a compiler runtime or POPCNT. */
            bits-=(bits>>1)&UINT64_C(0x5555555555555555);
            bits=(bits&UINT64_C(0x3333333333333333))+((bits>>2)&UINT64_C(0x3333333333333333));
            bits=(bits+(bits>>4))&UINT64_C(0x0f0f0f0f0f0f0f0f);
            out->allowed_count+=(uint16_t)((bits*UINT64_C(0x0101010101010101))>>56);
        }
    }
    out->runqueue_slot=task->runqueue_slot;out->runqueue_generation=task->runqueue_generation;
}

static void scheduler_snapshot_reference(task_registry_reference_t *reference, task_snapshot_t *out)
{
    scheduler_task_transaction_t transaction=scheduler_task_read(reference->task);
    uint64_t now_ns=clock_monotonic_ns();
    scheduler_fill_snapshot_impl(reference->task,out,false);
    out->runtime_ns_total=scheduler_runtime_at_locked(reference->task,now_ns);
    scheduler_task_leave_reference(&transaction,reference);
}

static task_observation_status_t scheduler_fill_observation_impl(task_observation_row_t *out,
    void *context, bool registry_held)
{
    task_t *task=context;
    task_observation_row_t row={0};
    scheduler_fill_snapshot_impl(task,&row.value,registry_held);
    task_observation_status_t status=TASK_OBSERVE_OK;
    if (row.value.is_current!=task->on_cpu ||
        (task->on_cpu && row.value.current_cpu!=task->current_cpu_slot) ||
        row.value.transition==TASK_TRANSITION_INVALID)
        status=TASK_OBSERVE_INVALID;
    if (scheduler_is_started() && task->on_cpu && status==TASK_OBSERVE_OK) {
        scheduler_accounting_t *account=&g_scheduler_cpus[task->current_cpu_slot].accounting;
        if (!__atomic_load_n(&account->ready,__ATOMIC_ACQUIRE) ||
            __atomic_load_n(&account->first_error,__ATOMIC_ACQUIRE)) status=TASK_OBSERVE_ACCOUNTING;
        else {row.interval=account->interval;row.has_interval=1;}
    } else row.value.runtime_ns_total=__atomic_load_n(&task->runtime_ns_total,__ATOMIC_SEQ_CST);
    if (status==TASK_OBSERVE_OK) *out=row;
    return status;
}

static task_observation_status_t scheduler_fill_observation_locked(task_observation_row_t *out,
    void *context)
{
    return scheduler_fill_observation_impl(out,context,false);
}

static task_observation_status_t scheduler_delivery_preimage(task_observation_row_t *out,
    void *context)
{
    return scheduler_fill_observation_impl(out,context,true);
}

static void scheduler_observe_before_write(task_t *task)
{
    task_observation_status_t status=task_observation_cut_preserve(&g_task_observation_cut,
        scheduler_task_identity(task),scheduler_fill_observation_locked,task);
    if (status!=TASK_OBSERVE_OK) kpanic("SCHED: invalid observation writer admission");
}

static bool scheduler_try_observe_selection(task_t *prev, task_t *next)
{
    /* The marker needs every online Q. No new cut can activate between
     * this check and the selection decision under the local Q. An existing
     * cut may finish. Preserve its first rows through the normal epoch
     * protocol, taking at most one try on R for both names before S. */
    if (!__atomic_load_n(&g_task_observation_cut.active,__ATOMIC_SEQ_CST)) return true;
    task_registry_guard_t registry;
    task_registry_result_t acquired=task_registry_try_enter(&registry);
    if (acquired==TASK_REGISTRY_BUSY) return false;
    scheduler_registry_require(acquired);
    task_observation_status_t status=task_observation_cut_preserve(&g_task_observation_cut,
        scheduler_task_identity(prev),scheduler_delivery_preimage,prev);
    if (status==TASK_OBSERVE_OK && next!=prev)
        status=task_observation_cut_preserve(&g_task_observation_cut,
            scheduler_task_identity(next),scheduler_delivery_preimage,next);
    scheduler_registry_leave(&registry);
    if (status!=TASK_OBSERVE_OK) kpanic("SCHED: invalid selection preimage");
    return true;
}

typedef struct { uint64_t sequence; } scheduler_observation_context_t;

static task_observation_status_t scheduler_cut_begin(const task_registry_reference_t *references,
    uint32_t count, void *context)
{
    if (!context || !g_cpu_count || g_cpu_count>HOBBYOS_MAX_CPUS) return TASK_OBSERVE_INVALID;
    scheduler_observation_context_t *capture=context;
    uint64_t sequence;
    task_observation_status_t status=task_observation_cut_prepare(&g_task_observation_cut,
        references,count,&sequence);
    if (status!=TASK_OBSERVE_OK) return status;
    /* Successful cut_prepare grants exclusive use until cut_finish. */
    static scheduler_runqueue_guard_t queues[HOBBYOS_MAX_CPUS];
    uint32_t held=0;
    irq_flags_t flags=irq_save();
    /* Only the marker excludes all queue writers. No row copy, registry/task
     * acquisition, allocation or output occurs while this set is held. */
    for (cpu_slot_t slot=0;slot<g_cpu_count;++slot) {
        if (!__atomic_load_n(&g_scheduler_cpus[slot].initialized,__ATOMIC_ACQUIRE)) continue;
        scheduler_runqueue_require(scheduler_runqueue_enter(&g_scheduler_cpus[slot].runqueue,
            false,&queues[held++]));
    }
    status=task_observation_cut_activate(&g_task_observation_cut,sequence,clock_monotonic_ns());
    while (held) scheduler_runqueue_require(scheduler_runqueue_leave(&queues[--held]));
    irq_restore(flags);
    if (status==TASK_OBSERVE_OK) capture->sequence=sequence;
    else if (task_observation_cut_finish(&g_task_observation_cut,sequence)!=TASK_OBSERVE_OK)
        status=TASK_OBSERVE_INVALID;
    return status;
}

static task_observation_status_t scheduler_cut_end(void *context)
{
    scheduler_observation_context_t *capture=context;
    task_observation_status_t status=task_observation_cut_finish(&g_task_observation_cut,capture->sequence);
    capture->sequence=0;
    return status;
}

static task_observation_status_t scheduler_cut_copy(const task_registry_reference_t *reference,
    task_observation_row_t *out, void *context)
{
    scheduler_observation_context_t *capture=context;
    scheduler_task_transaction_t transaction=scheduler_task_read(reference->task);
    task_observation_status_t status=task_observation_cut_preserve(&g_task_observation_cut,
        reference->handle,scheduler_fill_observation_locked,reference->task);
    if (status==TASK_OBSERVE_OK)
        status=task_observation_cut_read(&g_task_observation_cut,capture->sequence,reference->handle,out);
    scheduler_task_leave(&transaction);
    return status;
}

static task_observation_status_t scheduler_cut_validate(const task_registry_reference_t *reference,
    const task_observation_row_t *row, void *context)
{
    scheduler_observation_context_t *capture=context;
    return capture->sequence && row->revision==capture->sequence &&
        row->value.id==reference->handle.id &&
        row->value.lifecycle_generation==reference->handle.lifecycle_generation &&
        __atomic_load_n(&g_task_observation_cut.active,__ATOMIC_SEQ_CST)==capture->sequence ?
        TASK_OBSERVE_OK:TASK_OBSERVE_INVALID;
}

static uint64_t scheduler_cut_time(void *context)
{
    scheduler_observation_context_t *capture=context;
    return capture->sequence?g_task_observation_cut.sample_ns:clock_monotonic_ns();
}

bool scheduler_snapshot_task_by_id(task_id_t id, task_snapshot_t *out)
{
    if (id==TASK_ID_INVALID || !out) return false;
    task_registry_reference_t reference;
    if (!scheduler_reference_id(id,&reference)) return false;
    task_snapshot_t copy;
    scheduler_snapshot_reference(&reference,&copy);
    *out=copy;
    return true;
}

bool scheduler_snapshot_affinity(task_handle_t handle, task_affinity_t *out)
{
    if (!out || !handle.id || !handle.lifecycle_generation) return false;
    task_registry_reference_t ref;
    if (task_registry_get(handle,&ref)!=TASK_REGISTRY_OK) return false;
    /* The lifetime pin protects storage. Use the task read transaction
     * for the idle slot, which is also written at handoff. */
    scheduler_task_transaction_t transaction=scheduler_task_read(ref.task);
    task_affinity_t value=ref.task->affinity;
    if (ref.task->flags&TASK_FLAG_IDLE) {
        value=(task_affinity_t){.restricted=true};
        task_mask_add(&value.allowed,ref.task->last_cpu_slot);
    }
    scheduler_task_leave_reference(&transaction,&ref);
    *out=value;
    return true;
}

bool scheduler_snapshot_task_by_handle(task_handle_t handle, task_snapshot_t *out)
{
    if (!out || handle.id==TASK_ID_INVALID || !handle.lifecycle_generation) return false;
    task_registry_reference_t reference;
    task_registry_result_t result=task_registry_get(handle,&reference);
    if (result==TASK_REGISTRY_NOT_FOUND || result==TASK_REGISTRY_STALE) return false;
    scheduler_registry_require(result);
    task_snapshot_t copy;
    scheduler_snapshot_reference(&reference,&copy);
    *out=copy;
    return true;
}

static task_kill_result_t scheduler_request_kill_locked(task_t *t, task_id_t id,
    uint64_t now_ns, bool *wake_fatal, uint32_t *flags_value, scheduler_delivery_t *notice)
{
    if(t) scheduler_state_assert(t);
    g_kill_stats.requests++;
    if (id==TASK_ID_INVALID) return TASK_KILL_ERR_INVALID;
    if (!t) { g_kill_stats.not_found++; return TASK_KILL_ERR_NOT_FOUND; }
    if (task_is_kill_protected_locked(t)) { if(flags_value)*flags_value=t->flags; g_kill_stats.protected_rejections++; return TASK_KILL_ERR_PROTECTED; }
    if (t->state==TASK_ZOMBIE) { g_kill_stats.already_zombie++; return TASK_KILL_ALREADY_ZOMBIE; }
#ifndef HOBBYOS_KILL_NEGATIVE_ACCEPT_EXITING
    if (t->exit_started) { g_kill_stats.already_exiting++; return TASK_KILL_ALREADY_EXITING; }
#endif
#ifndef HOBBYOS_KILL_NEGATIVE_IGNORE_KILLABLE
    if (!(t->flags&TASK_FLAG_KILLABLE)) { g_kill_stats.not_killable_rejections++; return TASK_KILL_ERR_NOT_KILLABLE; }
#endif
    if (t->kill_pending) { g_kill_stats.already_pending++; return TASK_KILL_ALREADY_PENDING; }
    __atomic_store_n(&t->kill_pending,1,__ATOMIC_RELEASE); t->kill_requested_ns=now_ns; t->kill_request_count++;
    if (wake_fatal) *wake_fatal=task_mark_kill_pending_locked(t,notice);
    g_kill_stats.accepted++;
    return TASK_KILL_ACCEPTED;
}

static void scheduler_log_kill_result(task_id_t id, task_kill_result_t result, uint32_t flags_value)
{
    if (__atomic_load_n(&g_test_quiet_lifecycle,__ATOMIC_ACQUIRE)) return;
    serial_write_all("[TASK][KILL] result=");
    serial_write_all(scheduler_task_kill_result_to_string(result));
    serial_write_all(" id=");sched_serial_dec(id);if(flags_value){serial_write_all(" flags=0x");serial_write_hex64_all(flags_value);}serial_write_all("\n");
}

task_kill_result_t scheduler_request_kill(task_id_t id)
{
    uint64_t now_ns=clock_monotonic_ns(); bool wake_fatal=false; uint32_t flags_value=0;
    task_registry_reference_t reference;
    task_t *t=scheduler_reference_id(id,&reference);
    scheduler_task_transaction_t transaction=scheduler_wake_enter(t,false);
    task_kill_result_t result=scheduler_request_kill_locked(t,id,now_ns,&wake_fatal,
                                                           &flags_value,&transaction.notice);
    scheduler_task_leave_reference(&transaction,&reference);
    if(wake_fatal)kpanic("SCHED: kill wake enqueue failed");
    scheduler_log_kill_result(id,result,flags_value);
    return result;
}

const char *scheduler_task_kill_result_to_string(task_kill_result_t result)
{
    switch (result)
    {
    case TASK_KILL_ACCEPTED: return "ACCEPTED";
    case TASK_KILL_ALREADY_PENDING: return "ALREADY_PENDING";
    case TASK_KILL_ALREADY_ZOMBIE: return "ALREADY_ZOMBIE";
    case TASK_KILL_ALREADY_EXITING: return "ALREADY_EXITING";
    case TASK_KILL_ERR_PROTECTED: return "PROTECTED";
    case TASK_KILL_ERR_NOT_KILLABLE: return "NOT_KILLABLE";
    case TASK_KILL_ERR_NOT_FOUND: return "NOT_FOUND";
    default: return "INVALID";
    }
}

static bool scheduler_test_match_locked(task_t *t, task_test_match_t match)
{
    if (!t) return false;
    if (match==TASK_TEST_MATCH_READY_OFF_CPU) return t->schedule_count==0 && t->state==TASK_READY && !t->on_cpu && (t->queue_membership==TASK_QUEUE_RUNQ_NORMAL || t->queue_membership==TASK_QUEUE_RUNQ_INTERACTIVE);
    if (match==TASK_TEST_MATCH_RUNNING_ON_CPU) return t->state==TASK_RUNNING && t->on_cpu && t->queue_membership==TASK_QUEUE_NONE;
    if (match==TASK_TEST_MATCH_SLEEPING_WAIT) return t->state==TASK_SLEEPING && t->wait_active && t->wait_kind==TASK_WAIT_TIMER_SLEEP;
    if (match==TASK_TEST_MATCH_BLOCKED_WAIT) return t->state==TASK_BLOCKED && t->wait_active && t->wait_kind==TASK_WAIT_SEMAPHORE && t->queue_membership==TASK_QUEUE_WAIT;
    if (match==TASK_TEST_MATCH_ZOMBIE) return t->state==TASK_ZOMBIE;
    if (match==TASK_TEST_MATCH_EXITING) return t->exit_started && t->state!=TASK_ZOMBIE;
    return false;
}

task_test_request_status_t scheduler_test_request_kill_when(task_id_t id, task_test_match_t match, task_kill_result_t *out_result, task_snapshot_t *out_observed)
{
    uint64_t now_ns=clock_monotonic_ns(); bool wake_fatal=false; uint32_t flags_value=0; task_kill_result_t result=TASK_KILL_ERR_INVALID;
    task_registry_reference_t reference;
    task_t *t=scheduler_reference_id(id,&reference);
    /* Only the READY fixture changes a real queue's held FIFO prefix. */
    scheduler_task_transaction_t transaction=match==TASK_TEST_MATCH_READY_OFF_CPU ?
        scheduler_task_enter_coordinated(t) : scheduler_wake_enter(t,false);
    if (!t) { scheduler_task_leave_reference(&transaction,&reference); if(out_result)*out_result=TASK_KILL_ERR_NOT_FOUND; return TASK_TEST_REQUEST_GONE; }
    if (!scheduler_test_match_locked(t,match)) { scheduler_fill_test_snapshot_locked(t,out_observed); scheduler_task_leave_reference(&transaction,&reference); return TASK_TEST_REQUEST_NOT_READY; }
    scheduler_fill_test_snapshot_locked(t,out_observed);
    result=scheduler_request_kill_locked(t,id,now_ns,&wake_fatal,&flags_value,&transaction.notice);
    if(out_observed){out_observed->kill_pending=t->kill_pending;out_observed->kill_requested_ns=t->kill_requested_ns;out_observed->kill_request_count=t->kill_request_count;}
    if (match==TASK_TEST_MATCH_READY_OFF_CPU) {
        t->test_ready_hold=0;
        if (t->task_class==TASK_CLASS_INTERACTIVE) {
            scheduler_class_refresh(scheduler_task_queue(t));
            transaction.notice.class_targets=scheduler_class_plan_locked();
        }
    }
    scheduler_task_leave_reference(&transaction,&reference); if(wake_fatal)kpanic("SCHED: test kill wake failed"); if(out_result)*out_result=result; scheduler_log_kill_result(id,result,flags_value); return TASK_TEST_REQUEST_APPLIED;
}

void scheduler_test_hold_next_ready_creation(void){__atomic_store_n(&g_test_hold_next_ready,1,__ATOMIC_RELEASE);}
void scheduler_test_hold_reap_next_creation(void){irq_flags_t f=scheduler_coordination_irqsave();g_test_hold_next_reap=1;scheduler_coordination_irqrestore(f);}
void scheduler_test_cancel_hold_reap_next_creation(void){irq_flags_t f=scheduler_coordination_irqsave();g_test_hold_next_reap=0;scheduler_coordination_irqrestore(f);}
void scheduler_test_set_lifecycle_log_quiet(bool quiet){__atomic_store_n(&g_test_quiet_lifecycle,quiet?1:0,__ATOMIC_RELEASE);}
void scheduler_test_force_finish_validation_failure(uint32_t bit){__atomic_store_n(&g_test_finish_failure,bit,__ATOMIC_RELEASE);}
bool scheduler_test_corrupt_stack_guard(task_id_t id,uint32_t offset)
{
    task_registry_reference_t reference;
    task_t *t=scheduler_reference_id(id,&reference);
    scheduler_task_transaction_t transaction=scheduler_task_enter(t);
    bool ok=t && !t->on_cpu && t->stack_base && offset<t->kernel_stack_guard_bytes;
    if (ok) ((uint8_t *)t->stack_base)[offset]^=1u;
    scheduler_task_leave_reference(&transaction,&reference);
    if (ok) serial_write_all("[TASK][STACK][NEGATIVE] STACK_GUARD_CORRUPTION_DETECTED\n");
    return ok;
}

bool scheduler_test_hold_reap(task_id_t id, bool hold)
{
    task_registry_reference_t reference={0};
    task_t *t=hold ? scheduler_reference_id(id,&reference) : NULL;
    irq_flags_t flags=scheduler_coordination_irqsave(); bool ok=false;
    if(hold&&id!=TASK_ID_INVALID&&t){for(uint32_t i=0;i<TEST_REAP_HOLD_MAX;i++){if(g_test_reap_hold_ids[i]==id){ok=true;break;}if(g_test_reap_hold_ids[i]==TASK_ID_INVALID){g_test_reap_hold_ids[i]=id;ok=true;break;}}}
    else if(!hold){for(uint32_t i=0;i<TEST_REAP_HOLD_MAX;i++)if(id==TASK_ID_INVALID||g_test_reap_hold_ids[i]==id){g_test_reap_hold_ids[i]=TASK_ID_INVALID;ok=true;}}
    scheduler_reference_put(&reference);
    scheduler_coordination_irqrestore(flags); return ok;
}
uint32_t scheduler_test_reap_holds(void){uint32_t n=0;for(uint32_t i=0;i<TEST_REAP_HOLD_MAX;i++)if(__atomic_load_n(&g_test_reap_hold_ids[i],__ATOMIC_ACQUIRE)!=TASK_ID_INVALID)n++;return n;}
bool scheduler_test_set_reap_grace_hold(task_id_t id,bool hold){return scheduler_test_hold_reap(id,hold);}
void scheduler_test_hold_next_zombie_on_cpu(void){__atomic_store_n(&g_test_release_zombie_on_cpu,0,__ATOMIC_RELEASE);__atomic_store_n(&g_test_hold_next_zombie_on_cpu,1,__ATOMIC_RELEASE);}
void scheduler_test_release_zombie_on_cpu(void){__atomic_store_n(&g_test_release_zombie_on_cpu,1,__ATOMIC_RELEASE);}
bool scheduler_test_reset_zombie_age(task_id_t id)
{
    extern uint64_t timer_get_uptime_ms(void);
    task_registry_reference_t reference;
    task_t *t=scheduler_reference_id(id,&reference);
    scheduler_task_transaction_t transaction=scheduler_task_enter(t);
    bool ok=t && t->state==TASK_ZOMBIE && !t->reap_claimed;
    if (ok) {
        t->zombie_since_ms=timer_get_uptime_ms();
        t->zombie_entered_ns=clock_monotonic_ns();
        if (t->zombie_entered_ns<t->cleanup_completed_ns) t->zombie_entered_ns=t->cleanup_completed_ns;
    }
    scheduler_task_leave_reference(&transaction,&reference);
    return ok;
}

void scheduler_kill_stats_snapshot(task_kill_stats_t *out){if(!out)return;irq_flags_t f=scheduler_coordination_irqsave();*out=g_kill_stats;scheduler_coordination_irqrestore(f);}
int scheduler_current_task_should_exit(void)
{
    task_t *t = get_current_task();
    if (!t)
        return 0;

    return task_cancel_requested()?1:0;
}

const char *scheduler_task_exit_reason_to_string(task_exit_reason_t r){switch(r){case TASK_EXIT_NORMAL:return "NORMAL";case TASK_EXIT_KILLED:return "KILLED";case TASK_EXIT_INIT_FAILURE:return "INIT_FAILURE";case TASK_EXIT_INTERNAL_ERROR:return "INTERNAL_ERROR";default:return "NONE";}}
const char *scheduler_task_kill_state_to_string(const task_snapshot_t *t){if(!t)return "NO";if(t->state==TASK_ZOMBIE)return "ZOMB";if(t->flags&TASK_FLAG_KILL_PROTECTED)return "PROT";if(!(t->flags&TASK_FLAG_KILLABLE))return "NO";if(t->exit_started)return "EXIT";if(t->kill_pending)return "PEND";return "-";}
bool scheduler_cancellation_selftest(void){task_create_options_t bad={.name="bad",.task_class=TASK_CLASS_NORMAL,.flags=TASK_FLAG_SYSTEM|TASK_FLAG_KILLABLE|TASK_FLAG_KILL_PROTECTED};bool ok=!thread_create_ex((void (*)(void *))1,NULL,&bad);ok=ok&&!strcmp(scheduler_task_exit_reason_to_string(TASK_EXIT_NORMAL),"NORMAL")&&!strcmp(scheduler_task_exit_reason_to_string(TASK_EXIT_KILLED),"KILLED");task_snapshot_t s={.flags=TASK_FLAG_SYSTEM};ok=ok&&!strcmp(scheduler_task_kill_state_to_string(&s),"NO");s.flags=TASK_FLAG_SYSTEM|TASK_FLAG_KILL_PROTECTED;ok=ok&&!strcmp(scheduler_task_kill_state_to_string(&s),"PROT");s.flags=TASK_FLAG_SYSTEM|TASK_FLAG_KILLABLE;s.id=UINT64_MAX;ok=ok&&!strcmp(scheduler_task_kill_state_to_string(&s),"-");s.flags=TASK_FLAG_SYSTEM;s.state=TASK_ZOMBIE;ok=ok&&!strcmp(scheduler_task_kill_state_to_string(&s),"ZOMB");serial_write_all(ok?"[TASK][SELFTEST] CANCELLATION_GUARDS_OK\n":"[TASK][SELFTEST] CANCELLATION_GUARDS_FAIL\n");return ok;}

const char *scheduler_task_state_to_string(task_state_t state)
{
    switch (state)
    {
    case TASK_READY:
        return "READY";
    case TASK_RUNNING:
        return "RUNNING";
    case TASK_BLOCKED:
        return "BLOCKED";
    case TASK_SLEEPING:
        return "SLEEPING";
    case TASK_ZOMBIE:
        return "ZOMBIE";
    default:
        return "UNKNOWN";
    }
}

size_t scheduler_snapshot_workspace_bytes(uint32_t capacity)
{
    if (capacity>TASK_OBSERVATION_CAPACITY) capacity=TASK_OBSERVATION_CAPACITY;
    return (size_t)capacity*(sizeof(task_registry_reference_t)+sizeof(task_observation_row_t));
}

task_snapshot_result_t scheduler_snapshot_buffered(task_snapshot_t *out_entries,
    uint32_t capacity, uint32_t offset, void *workspace, size_t bytes)
{
    task_snapshot_result_t result={.offset=offset,.schema=TASK_SNAPSHOT_SCHEMA};
    if (preempt_count() || (capacity && !out_entries)) {
        result.status=TASK_OBSERVE_INVALID;
        return result;
    }
    if (capacity>TASK_OBSERVATION_CAPACITY) capacity=TASK_OBSERVATION_CAPACITY;
    _Static_assert(sizeof(task_registry_reference_t)%_Alignof(task_observation_row_t)==0,
                   "snapshot row alignment");
    if (capacity && (!workspace || bytes<scheduler_snapshot_workspace_bytes(capacity) ||
        (uintptr_t)workspace%_Alignof(task_registry_reference_t) ||
        (uintptr_t)workspace%_Alignof(task_observation_row_t))) {
        result.status=TASK_OBSERVE_CAPACITY;
        return result;
    }
    task_registry_reference_t *references=workspace;
    task_observation_row_t *rows=capacity ? (void *)(references+capacity) : NULL;
    scheduler_observation_context_t capture={0};
    const task_observation_source_t source={scheduler_cut_copy,scheduler_cut_validate,
                                           scheduler_cut_time,&capture};
    const task_observation_boundary_t boundary={scheduler_cut_begin,scheduler_cut_end,&capture};
    /* Preserve local observer identity and deferred scheduling/tick debt for
     * this bounded inspection. Pinning excludes neither remote writers nor
     * IRQ accounting; each row restores IF and releases T/Q independently. */
    preempt_disable();
    task_observation_result_t observed=task_observation_collect_at_cut(&source,&boundary,references,rows,
        capacity,out_entries,capacity,offset);
    preempt_enable();
    result.status=observed.status;result.attempts=observed.attempts;
    result.first_status=observed.first_status;result.first_stage=observed.first_stage;
    result.first_task=observed.first_task;
    if (observed.status==TASK_OBSERVE_OK) {
        result.written=observed.registry.count;result.total=observed.registry.total;
        result.registry_generation=observed.registry.generation;
        result.sample_time_ns=observed.sample_ns;
        result.truncated=(uint64_t)offset+result.written<result.total;
    }
    return result;
}

task_snapshot_result_t scheduler_snapshot_tasks(task_snapshot_t *out_entries,
                                                uint32_t capacity, uint32_t offset)
{
    if (!capacity || !out_entries || preempt_count())
        return scheduler_snapshot_buffered(out_entries,capacity,offset,NULL,0);
    size_t bytes=scheduler_snapshot_workspace_bytes(capacity);
    void *workspace=kmalloc(bytes);
    task_snapshot_result_t result=scheduler_snapshot_buffered(out_entries,capacity,offset,
                                                               workspace,bytes);
    if (workspace) kfree(workspace);
    return result;
}

static bool scheduler_current_state_valid_locked(const scheduler_cpu_state_t *cpu,
                                                  const task_t *task)
{
    if (!task || cpu->current!=task || !task->on_cpu ||
        !task_affinity_allows(&task->affinity,cpu->slot) ||
        task->current_cpu_slot!=cpu->slot) return false;
    if (task->state==TASK_RUNNING)
        return task->queue_membership==TASK_QUEUE_NONE &&
            cpu->transition_kind==TASK_TRANSITION_NONE;
    if (cpu->transition_owner.id!=task->id ||
        cpu->transition_owner.lifecycle_generation!=task->lifecycle_generation)
        return false;
    if (cpu->transition_kind==TASK_TRANSITION_WAIT)
        return task->wait_active && task->wait_generation &&
            task->wait_generation==cpu->transition_wait_generation &&
            task->wait_kind!=TASK_WAIT_NONE &&
            (task->state==TASK_BLOCKED || task->state==TASK_SLEEPING) &&
            (task->queue_membership==TASK_QUEUE_NONE || task->queue_membership==TASK_QUEUE_WAIT) &&
            ((task->wake_reason!=TASK_WAKE_NONE)==(task->deferred_ready!=0)) &&
            (!task->deferred_ready || scheduler_wake_intent_valid(task,TASK_WAKE_INTENT_DEPARTURE));
    if (cpu->transition_kind==TASK_TRANSITION_EXIT)
        return task->state==TASK_ZOMBIE && task->exit_started && task->cleanup_done &&
            task->lifecycle_notify_completed && !task->lifecycle_notify_failed &&
            !task->wait_active && task->wait_kind==TASK_WAIT_NONE &&
            !task->wait_object_key && !task->deferred_ready &&
            task->queue_membership==TASK_QUEUE_NONE && !cpu->transition_wait_generation;
    return false;
}

bool scheduler_validate_runtime_invariants(scheduler_runtime_stats_t *out_stats)
{
    scheduler_runtime_stats_t stats={0};bool ok=true;
    task_snapshot_t *tasks=kmalloc(TASK_OBSERVATION_CAPACITY*sizeof(*tasks));
    if (!tasks) {
        stats.failure_code=8;stats.snapshot.status=TASK_OBSERVE_CAPACITY;
        stats.snapshot.first_status=TASK_OBSERVE_CAPACITY;
        if(out_stats)*out_stats=stats;
        return false;
    }
    task_snapshot_result_t captured=scheduler_snapshot_tasks(tasks,TASK_OBSERVATION_CAPACITY,0);
    stats.snapshot=captured;
    if (captured.status!=TASK_OBSERVE_OK || captured.truncated || captured.written!=captured.total) {
        kfree(tasks);stats.failure_code=8;if(out_stats)*out_stats=stats;return false;
    }
    stats.tasks=captured.total;
    smp_mask_t occupied={0};
    for (uint32_t i=0;i<captured.written;++i) {
        const task_snapshot_t *task=&tasks[i];
        if ((task->flags&TASK_FLAG_KILLABLE) && !(task->flags&TASK_FLAG_KILL_PROTECTED) &&
            task->kill_pending && !task->exit_started && task->wait_active &&
            task->wake_reason==TASK_WAKE_NONE) {
            ++stats.pending_cancel_wait_violations;ok=false;
            if (!stats.failure_code)stats.failure_code=4;
        }
        bool invalid=!task->id || !task->lifecycle_generation || task->reap_claimed ||
            task->transition==TASK_TRANSITION_INVALID ||
            task->runqueue_slot>=g_cpu_count || !task->runqueue_generation ||
            task->is_current!=task->on_cpu ||
            (task->on_cpu && (task->current_cpu_slot!=task->runqueue_slot ||
                task->current_cpu!=task->current_cpu_slot || task->transition==TASK_TRANSITION_INVALID)) ||
            (!task->on_cpu && task->current_cpu_slot!=TASK_CPU_SLOT_NONE) ||
            ((task->queue_membership==TASK_QUEUE_RUNQ_INTERACTIVE ||
              task->queue_membership==TASK_QUEUE_RUNQ_NORMAL) &&
             (task->state!=TASK_READY || task->on_cpu || (task->flags&TASK_FLAG_IDLE))) ||
            ((task->state==TASK_ZOMBIE || (task->flags&TASK_FLAG_IDLE)) &&
             task->queue_membership!=TASK_QUEUE_NONE) ||
            (task->wait_active && (!task->wait_generation || task->wait_kind==TASK_WAIT_NONE ||
             (task->wake_reason==TASK_WAKE_NONE && task->state!=TASK_BLOCKED && task->state!=TASK_SLEEPING) ||
             (task->wake_reason!=TASK_WAKE_NONE && task->state!=TASK_READY && !task->on_cpu &&
              task->transition!=TASK_TRANSITION_WAKE))) ||
            (!task->wait_active && task->wait_kind!=TASK_WAIT_NONE) ||
            (!(task->flags&TASK_FLAG_IDLE) && task->state==TASK_READY &&
             task->queue_membership==TASK_QUEUE_NONE && !task->on_cpu);
        if (invalid) {ok=false;if(!stats.failure_code)stats.failure_code=3;}
        if (task->on_cpu && task->current_cpu_slot<HOBBYOS_MAX_CPUS) {
            if (smp_has(&occupied,task->current_cpu_slot)) {ok=false;if(!stats.failure_code)stats.failure_code=2;}
            smp_add(&occupied,task->current_cpu_slot);
        }
        for (uint32_t j=0;j<i;++j)
            if(tasks[j].id==task->id) {ok=false;if(!stats.failure_code)stats.failure_code=4;}
    }
    kfree(tasks);
    /* Each permanent queue is corroborated independently. These copies do not
     * pretend to be a second simultaneous system-wide task snapshot. */
    for (cpu_slot_t slot=0;slot<g_cpu_count;++slot) {
        scheduler_cpu_state_t *cpu=&g_scheduler_cpus[slot];
        if (!__atomic_load_n(&cpu->online,__ATOMIC_ACQUIRE))continue;
        irq_flags_t flags=irq_save();scheduler_runqueue_guard_t guard;
        scheduler_runqueue_require(scheduler_runqueue_enter(&cpu->runqueue,false,&guard));
        ++stats.cpus;
        if (UINT64_MAX-stats.started<cpu->handoff.started_count ||
            UINT64_MAX-stats.finished<cpu->handoff.finished_count)
            kpanic("SCHED: handoff aggregate overflow");
        stats.started+=cpu->handoff.started_count;stats.finished+=cpu->handoff.finished_count;
        if(cpu->handoff.active)++stats.pending;
        if (!cpu->idle || !scheduler_current_state_valid_locked(cpu,cpu->current)) {
            ok=false;if(!stats.failure_code)stats.failure_code=1;
        }
        if (cpu->selection.active) {
            task_registry_guard_t registry=scheduler_registry_enter();
            task_t *candidate=scheduler_registry_find(&registry,cpu->selection.selected.id);
            bool valid=candidate && candidate==cpu->selection.candidate &&
                candidate->lifecycle_generation==cpu->selection.selected.lifecycle_generation &&
                task_registry_reference_count(candidate) && cpu->selection.source_slot<g_cpu_count &&
                cpu->selection.source_generation && cpu->selection.membership_generation &&
                cpu->selection.slot==slot && cpu->selection.apic==cpu->apic_id &&
                cpu->selection.owner.id==cpu->current->id &&
                cpu->selection.owner.lifecycle_generation==cpu->current->lifecycle_generation;
            scheduler_registry_leave(&registry);
            if(!valid){ok=false;if(!stats.failure_code)stats.failure_code=6;}
        }
        struct list_head *heads[2]={&cpu->runqueue.interactive,&cpu->runqueue.normal};
        uint32_t expected[2]={cpu->runqueue.interactive_count,cpu->runqueue.normal_count};
        for(uint32_t q=0;q<2;++q) {
            bool available=false;
            if (scheduler_runqueue_class_hint(&cpu->runqueue,
                q?TASK_CLASS_NORMAL:TASK_CLASS_INTERACTIVE,&available)!=SCHED_RUNQ_OK ||
                available!=(expected[q]!=0)) ok=false;
            uint32_t seen=0;struct list_head *node;
            list_for_each(node,heads[q]) {
                if (++seen>TASK_OBSERVATION_CAPACITY) {ok=false;break;}
                task_t *task=list_entry(node,task_t,list);
                if(task->runqueue_slot!=slot || !task->runqueue_generation ||
                    task->queue_membership!=membership_for_class(q?TASK_CLASS_NORMAL:TASK_CLASS_INTERACTIVE) ||
                    task->state!=TASK_READY || task->on_cpu || !task->registry_registered ||
                    (task->flags&TASK_FLAG_IDLE))ok=false;
            }
            if(seen!=expected[q])ok=false;
            if(!ok && !stats.failure_code)stats.failure_code=5;
        }
        if(cpu->runqueue.enqueued<cpu->runqueue.dequeued ||
            cpu->runqueue.enqueued-cpu->runqueue.dequeued!=(uint64_t)expected[0]+expected[1] ||
            cpu->runqueue.reservations!=cpu->runqueue.reservation_commits+
                cpu->runqueue.reservation_cancels+cpu->runqueue.reserved_count) {
            ok=false;if(!stats.failure_code)stats.failure_code=5;
        }
        scheduler_runqueue_require(scheduler_runqueue_leave(&guard));irq_restore(flags);
    }
    stats.stale_cpu_slot_entries=__atomic_load_n(&g_stale_cpu_slot_entries,__ATOMIC_RELAXED);
    stats.pinned_current_mismatches=__atomic_load_n(&g_pinned_current_mismatches,__ATOMIC_RELAXED);
    stats.finish_wrong_cpu=__atomic_load_n(&g_finish_wrong_cpu,__ATOMIC_RELAXED);
    stats.finish_sequence_mismatch=__atomic_load_n(&g_finish_sequence_mismatch,__ATOMIC_RELAXED);
    stats.finish_without_pending=__atomic_load_n(&g_finish_without_pending,__ATOMIC_RELAXED);
    stats.pending_overwrite=__atomic_load_n(&g_pending_overwrite,__ATOMIC_RELAXED);
    stats.violations=__atomic_load_n(&g_handoff_failures,__ATOMIC_RELAXED)+
        __atomic_load_n(&g_duplicate_current_failures,__ATOMIC_RELAXED)+
        __atomic_load_n(&g_runqueue_on_cpu_failures,__ATOMIC_RELAXED)+
        stats.finish_without_pending+stats.pending_overwrite;
    if(stats.pending || stats.started!=stats.finished || stats.violations)ok=false;
    if(out_stats)*out_stats=stats;
    return ok;
}

void scheduler_accounting_stats_snapshot(scheduler_accounting_stats_t *out)
{
    if(!out) return;
    scheduler_accounting_stats_t total={0};
    if (!scheduler_is_started()) { *out=total; return; }
    for(cpu_slot_t slot=0;slot<HOBBYOS_MAX_CPUS;slot++) {
        if (!__atomic_load_n(&g_scheduler_cpus[slot].online,__ATOMIC_ACQUIRE)) continue;
        scheduler_accounting_sample_t sample;
        /* Serialize only the short reader role. The CPU writer never takes
         * this lock; interrupts are restored between individual CPU copies. */
        irq_flags_t flags=irq_save();
        scheduler_runqueue_guard_t queue;
        scheduler_runqueue_require(scheduler_runqueue_enter(&g_scheduler_cpus[slot].runqueue,false,&queue));
        scheduler_accounting_result_t result=scheduler_accounting_read(
            &g_scheduler_cpus[slot].accounting,&sample);
        scheduler_runqueue_require(scheduler_runqueue_leave(&queue));
        irq_restore(flags);
        scheduler_account_require(result);
        if (UINT64_MAX-total.accounting_events < sample.events ||
            UINT64_MAX-total.runtime_ns_accounted < sample.cpu_total_ns ||
            UINT64_MAX-total.runtime_overflows < sample.overflows ||
            UINT64_MAX-total.clock_regressions < sample.clock_regressions)
            kpanic("SCHED: accounting statistics overflow");
        total.accounting_events+=sample.events;
        total.runtime_ns_accounted+=sample.cpu_total_ns;
        total.runtime_overflows+=sample.overflows;
        total.clock_regressions+=sample.clock_regressions;
    }
    *out=total;
}

task_id_parse_result_t task_id_parse_decimal_ex(const char *text,
                                                 task_id_t *out_id)
{
    if (!text || !out_id)
        return TASK_ID_PARSE_INVALID_ARGUMENT;
    if (!text[0])
        return TASK_ID_PARSE_EMPTY;
    if (text[0] == '-' || text[0] == '+')
        return TASK_ID_PARSE_SIGN;
    task_id_t value = 0;
    for (const char *p = text; *p; p++)
    {
        if ((uint8_t)*p < 48u || (uint8_t)*p > 57u)
            return TASK_ID_PARSE_NON_DECIMAL;
        task_id_t digit = (task_id_t)((uint8_t)*p - 48u);
        if (value > (UINT64_MAX - digit) / 10u)
            return TASK_ID_PARSE_OVERFLOW;
        value = value * 10u + digit;
    }
    *out_id = value;
    return value == TASK_ID_INVALID ? TASK_ID_PARSE_ZERO : TASK_ID_PARSE_OK;
}

const char *task_id_parse_result_to_string(task_id_parse_result_t result)
{
    switch (result)
    {
    case TASK_ID_PARSE_OK: return "OK";
    case TASK_ID_PARSE_ZERO: return "ZERO";
    case TASK_ID_PARSE_EMPTY: return "EMPTY";
    case TASK_ID_PARSE_SIGN: return "SIGN";
    case TASK_ID_PARSE_NON_DECIMAL: return "NON_DECIMAL";
    case TASK_ID_PARSE_OVERFLOW: return "OVERFLOW";
    default: return "INVALID_ARGUMENT";
    }
}

bool task_id_parse_decimal(const char *text, task_id_t *out_id)
{
    task_id_parse_result_t result = task_id_parse_decimal_ex(text, out_id);
    return result == TASK_ID_PARSE_OK || result == TASK_ID_PARSE_ZERO;
}

static scheduler_task_transaction_t scheduler_private_test_enter(task_t *task)
{
    scheduler_task_transaction_t transaction={.flags=irq_save()};
    scheduler_state_require(task_state_enter(task,scheduler_task_identity(task),false,&transaction.state));
    scheduler_runqueue_t *queue=&g_scheduler_cpus[current_cpu_slot_pinned_or_panic()].runqueue;
    scheduler_runqueue_require(scheduler_runqueue_enter(queue,false,&transaction.queue));
    scheduler_runqueue_require(scheduler_runqueue_bind_private(queue,task));
    scheduler_coordination_lock();transaction.coordinated=true;
    return transaction;
}

static bool task_identity_selftests(void)
{
    static task_t protected_task;
    static task_t ordinary_task;
    memset(&protected_task, 0, sizeof(protected_task));
    memset(&ordinary_task, 0, sizeof(ordinary_task));
    protected_task.flags = TASK_FLAG_KILL_PROTECTED;
    sched_copy_name(protected_task.name, sizeof(protected_task.name), "ordinary");
    sched_copy_name(ordinary_task.name, sizeof(ordinary_task.name), "reaper");
    bool flags_ok = task_is_kill_protected_locked(&protected_task) &&
                    !task_is_kill_protected_locked(&ordinary_task);
    sched_copy_name(protected_task.name, sizeof(protected_task.name), "renamed");
    flags_ok = flags_ok && task_is_kill_protected_locked(&protected_task);
    serial_write_all(flags_ok ? "[TASK][SELFTEST] FLAGS_RENAME_OK\n" :
                                  "[TASK][SELFTEST] FLAGS_RENAME_FAIL\n");

    static task_t registry_task;
    memset(&registry_task, 0, sizeof(registry_task));
    list_init(&registry_task.registry_list);
    irq_flags_t lock_flags = scheduler_coordination_irqsave();
    task_registry_guard_t guard=scheduler_registry_enter();
    task_registry_stats_t registry;
    scheduler_registry_require(task_registry_stats_locked(&guard,&registry));
    uint32_t count_before=registry.count;
    uint64_t generation_before=registry.generation;
    bool registry_ok=task_registry_identify(&guard,&registry_task)==TASK_REGISTRY_OK;
    registry_ok=registry_ok && task_state_init(&registry_task)==TASK_STATE_OK;
    registry_ok=registry_ok && task_registry_publish(&guard,&registry_task)==TASK_REGISTRY_OK;
    scheduler_registry_require(task_registry_stats_locked(&guard,&registry));
    uint32_t count_added=registry.count;
    uint64_t generation_added=registry.generation;
    registry_ok=registry_ok && task_registry_publish(&guard,&registry_task)==TASK_REGISTRY_INVALID;
    scheduler_registry_require(task_registry_stats_locked(&guard,&registry));
    registry_ok=registry_ok && count_added==registry.count && generation_added==registry.generation;
    registry_ok=registry_ok && task_registry_unpublish(&guard,&registry_task)==TASK_REGISTRY_OK;
    scheduler_registry_require(task_registry_stats_locked(&guard,&registry));
    uint64_t generation_removed=registry.generation;
    registry_ok=registry_ok && registry.count==count_before &&
        task_registry_unpublish(&guard,&registry_task)==TASK_REGISTRY_INVALID;
    scheduler_registry_require(task_registry_stats_locked(&guard,&registry));
    registry_ok=registry_ok && registry.count==count_before && count_added==count_before+1 &&
        generation_added==generation_before+1 && generation_removed==generation_added+1 &&
        registry.generation==generation_removed;
    scheduler_registry_leave(&guard);
    scheduler_state_require(task_state_destroy(&registry_task));
    scheduler_coordination_irqrestore( lock_flags);
    serial_write_all(registry_ok ? "[TASK][SELFTEST] REGISTRY_GUARDS_OK\n" :
                                     "[TASK][SELFTEST] REGISTRY_GUARDS_FAIL\n");

    static task_t queue_task;
    wait_queue_t test_wait;
    memset(&queue_task, 0, sizeof(queue_task));
    list_init(&queue_task.list);
    wait_queue_init(&test_wait);
    queue_task.task_class = TASK_CLASS_NORMAL;
    lock_flags=irq_save();
    guard=scheduler_registry_enter();
    scheduler_registry_require(task_registry_identify(&guard,&queue_task));
    scheduler_registry_leave(&guard);
    scheduler_state_require(task_state_init(&queue_task));
    scheduler_task_transaction_t queue_transaction=scheduler_private_test_enter(&queue_task);
    bool queue_ok = enqueue_task_locked_impl(&queue_task, 1);
    queue_ok = queue_ok && !enqueue_task_locked_impl(&queue_task, 1);
    queue_ok = queue_ok && queue_detach_locked(&queue_task);
    queue_ok = queue_ok && waitqueue_attach_locked(&test_wait, &queue_task);
    queue_ok = queue_ok && !enqueue_task_locked_impl(&queue_task, 1);
    queue_ok = queue_ok && queue_detach_locked(&queue_task) &&
               queue_task.queue_membership == TASK_QUEUE_NONE;
    scheduler_task_leave(&queue_transaction);
    scheduler_state_require(task_state_destroy(&queue_task));
    irq_restore(lock_flags);
    serial_write_all(queue_ok ? "[TASK][SELFTEST] QUEUE_GUARDS_OK\n" :
                                  "[TASK][SELFTEST] QUEUE_GUARDS_FAIL\n");

    static task_snapshot_t page[2];
    task_snapshot_result_t first = scheduler_snapshot_tasks(page, 1, 0);
    task_snapshot_result_t end = scheduler_snapshot_tasks(page, 2, first.total);
    bool snapshot_ok = first.status==TASK_OBSERVE_OK && end.status==TASK_OBSERVE_OK && first.total > 1 && first.written == 1 && first.offset == 0 &&
                       first.truncated && end.written == 0 && !end.truncated &&
                       end.offset == first.total;
    serial_write_all(snapshot_ok ? "[TASK][SELFTEST] SNAPSHOT_CONTRACT_OK\n" :
                                     "[TASK][SELFTEST] SNAPSHOT_CONTRACT_FAIL\n");

    task_id_t parsed = 0;
    bool p1 = task_id_parse_decimal("1", &parsed) && parsed == 1;
    bool p0 = task_id_parse_decimal("0", &parsed) && parsed == 0;
    bool pmax = task_id_parse_decimal("18446744073709551615", &parsed) && parsed == UINT64_MAX;
    bool pover = !task_id_parse_decimal("18446744073709551616", &parsed);
    bool pminus = !task_id_parse_decimal("-1", &parsed);
    bool pplus = !task_id_parse_decimal("+1", &parsed);
    bool ptrail = !task_id_parse_decimal("1x", &parsed);
    bool pempty = !task_id_parse_decimal("", &parsed);
    bool parse_ok = p1 && p0 && pmax && pover && pminus && pplus && ptrail && pempty;
    if (!parse_ok)
    {
        serial_write_all("[TASK][SELFTEST] ID_PARSE_CASES bits=");
        serial_putc_all(p1 ? '1' : '0'); serial_putc_all(p0 ? '1' : '0');
        serial_putc_all(pmax ? '1' : '0'); serial_putc_all(pover ? '1' : '0');
        serial_putc_all(pminus ? '1' : '0'); serial_putc_all(pplus ? '1' : '0');
        serial_putc_all(ptrail ? '1' : '0'); serial_putc_all(pempty ? '1' : '0');
        serial_write_all("\n");
    }
    serial_write_all(parse_ok ? "[TASK][SELFTEST] ID_PARSE_OK\n" :
                                  "[TASK][SELFTEST] ID_PARSE_FAIL\n");

    static const struct
    {
        uint64_t value;
        const char *expected;
    } format_cases[] = {
        {0u, "0"},
        {1u, "1"},
        {9u, "9"},
        {10u, "10"},
        {9999999999ULL, "9999999999"},
        {10000000000ULL, "10000000000"},
        {9999999999999999ULL, "9999999999999999"},
        {10000000000000000ULL, "10000000000000000"},
        {UINT64_MAX, "18446744073709551615"},
    };
    bool format_ok = true;
    char formatted[TASK_ID_DECIMAL_BUFFER_SIZE];
    for (uint32_t i = 0; i < sizeof(format_cases) / sizeof(format_cases[0]); i++)
    {
        uint32_t length = sched_u64_format_decimal(format_cases[i].value,
                                                    formatted, sizeof(formatted));
        if (length == 0 || strcmp(formatted, format_cases[i].expected) != 0)
            format_ok = false;
    }
    char too_small[TASK_ID_DECIMAL_MAX_DIGITS];
    format_ok = format_ok &&
                sched_u64_format_decimal(UINT64_MAX, too_small, sizeof(too_small)) == 0 &&
                too_small[0] == 0 &&
                sched_u64_format_decimal(1u, NULL, TASK_ID_DECIMAL_BUFFER_SIZE) == 0 &&
                sched_u64_format_decimal(1u, formatted, 0) == 0;
    serial_write_all(format_ok ? "[TASK][SELFTEST] ID_FORMAT_OK\n" :
                                   "[TASK][SELFTEST] ID_FORMAT_FAIL\n");
    static task_t guard_task;
    memset(&guard_task, 0, sizeof(guard_task));
    list_init(&guard_task.list);
    guard_task.state = TASK_READY;
    lock_flags=irq_save();
    guard=scheduler_registry_enter();
    scheduler_registry_require(task_registry_identify(&guard,&guard_task));
    scheduler_registry_leave(&guard);
    scheduler_state_require(task_state_init(&guard_task));
    queue_transaction=scheduler_private_test_enter(&guard_task);
    guard_task.on_cpu = 1;
    bool switch_guards_ok = !enqueue_task_locked_impl(&guard_task, 1);
    if (switch_guards_ok)
        __atomic_sub_fetch(&g_runqueue_on_cpu_failures,1,__ATOMIC_RELAXED);
    guard_task.on_cpu = 0;
    guard_task.state = TASK_ZOMBIE;
    switch_guards_ok = switch_guards_ok && !enqueue_task_locked_impl(&guard_task, 1);
    scheduler_task_leave(&queue_transaction);
    scheduler_state_require(task_state_destroy(&guard_task));
    irq_restore(lock_flags);
    scheduler_switch_handoff_t test_handoff;
    memset(&test_handoff, 0, sizeof(test_handoff));
    test_handoff.active = 1;
    switch_guards_ok = switch_guards_ok && test_handoff.active;
    serial_write_all(switch_guards_ok ? "[SCHED][SELFTEST] SWITCH_GUARDS_OK\n" :
                                         "[SCHED][SELFTEST] SWITCH_GUARDS_FAIL\n");
    return flags_ok && registry_ok && queue_ok && snapshot_ok && parse_ok && format_ok && switch_guards_ok;
}

bool scheduler_validate_task_identity(void)
{
    if (!task_identity_selftests())
    {
        serial_write_all("[TASK][IDENTITY] VALIDATION_FAIL code=SELFTEST\n");
        return false;
    }

    bool ok = true;
    uint32_t real_count = 0;
    uint32_t idle_count = 0;
    irq_flags_t flags = scheduler_coordination_irqsave();
    task_registry_guard_t guard=scheduler_registry_enter();
    task_registry_stats_t registry;
    scheduler_registry_require(task_registry_stats_locked(&guard,&registry));
    struct list_head *pos = NULL;
    list_for_each(pos, task_registry_head(&guard))
    {
        task_t *t = list_entry(pos, task_t, registry_list);
        real_count++;
        if (!t->registry_registered || t->id == TASK_ID_INVALID)
            ok = false;
        struct list_head *other_pos = pos->next;
        while (other_pos != task_registry_head(&guard))
        {
            task_t *other = list_entry(other_pos, task_t, registry_list);
            if (other->id == t->id)
                ok = false;
            other_pos = other_pos->next;
        }
        if (t->flags & TASK_FLAG_IDLE)
        {
            idle_count++;
            if ((t->flags & (TASK_FLAG_SYSTEM | TASK_FLAG_KILL_PROTECTED)) !=
                (TASK_FLAG_SYSTEM | TASK_FLAG_KILL_PROTECTED))
                ok = false;
            char expected[32];
            sched_make_idle_name(expected, sizeof(expected), t->last_cpu_slot);
            if (strcmp(t->name, expected) != 0)
                ok = false;
        }
    }
    uint32_t online = smp_online_cpu_count();
    ok = ok && real_count == registry.count && idle_count == online;
    uint64_t generation = registry.generation;
    scheduler_registry_leave(&guard);
    scheduler_coordination_irqrestore( flags);

    if (!ok)
    {
        serial_write_all("[TASK][IDENTITY] VALIDATION_FAIL code=INVARIANT\n");
        return false;
    }
    serial_write_all("[TASK][IDENTITY] VALIDATION_OK total=");
    sched_serial_dec(real_count);
    serial_write_all(" idles=");
    sched_serial_dec(idle_count);
    serial_write_all(" unique=");
    sched_serial_dec(real_count);
    serial_write_all(" generation=");
    sched_serial_dec(generation);
    serial_write_all("\n");
    return true;
}

static task_reap_defer_mask_t task_reap_mask_with_reference_locked(const task_t*t,uint64_t now,uint64_t grace,
                                                                  const task_registry_reference_t *owned)
{
    /* T and the owner Q stabilize state. S owns holds and statistics.
     * R stabilizes membership. The object gate protects the count sample
     * and the later claim rechecks it under that gate. Discount only this
     * synchronous observer/claim reference. */
    uint64_t m=0;
    if(t->state!=TASK_ZOMBIE) m|=TASK_REAP_DEFER_NOT_ZOMBIE;
    for(uint32_t i=0;i<TEST_REAP_HOLD_MAX;i++)
        if(t->id==g_test_reap_hold_ids[i]) m|=TASK_REAP_DEFER_TEST_HOLD;
    if(t->flags&TASK_FLAG_IDLE) m|=TASK_REAP_DEFER_IDLE;
    if(!t->exit_started) m|=TASK_REAP_DEFER_EXIT_NOT_STARTED;
    if(!t->cleanup_started||!t->cleanup_done) m|=TASK_REAP_DEFER_CLEANUP_NOT_DONE;
    if(!task_exit_reason_valid(t->exit_reason)) m|=TASK_REAP_DEFER_INVALID_REASON;
    if(!t->lifecycle_notify_started) m|=TASK_REAP_DEFER_NOTIFY_NOT_STARTED;
    if(!t->lifecycle_notify_completed||t->lifecycle_notify_failed) m|=TASK_REAP_DEFER_NOTIFY_NOT_DONE;
    uint32_t cpu;
    if(t->on_cpu) m|=TASK_REAP_DEFER_ON_CPU;
    if(task_is_current_locked((task_t*)t,&cpu)) m|=TASK_REAP_DEFER_CURRENT;
    if(t->current_cpu_slot!=TASK_CPU_SLOT_NONE) m|=TASK_REAP_DEFER_CPU_SLOT;
    if(t->queue_membership!=TASK_QUEUE_NONE) m|=TASK_REAP_DEFER_QUEUE;
    if(t->wait_active) m|=TASK_REAP_DEFER_WAIT_ACTIVE;
    if(t->wait_kind!=TASK_WAIT_NONE) m|=TASK_REAP_DEFER_WAIT_KIND;
    if(t->wait_object_key) m|=TASK_REAP_DEFER_WAIT_OBJECT;
    if(t->deferred_ready || t->wake_intent.stage!=TASK_WAKE_INTENT_NONE)
        m|=TASK_REAP_DEFER_DEFERRED_READY;
    if(t->task_wake_timer_refs) m|=TASK_REAP_DEFER_TIMER_REFS;
    uint32_t own=owned && owned->task==t && owned->handle.id==t->id &&
        owned->handle.lifecycle_generation==t->lifecycle_generation ? 1u : 0u;
    uint32_t refs;
    if (!task_registry_counts((task_t *)t,&refs,NULL,NULL) || refs<own)
        m|=TASK_REAP_DEFER_REGISTRY_ACCOUNTING;
    else if (refs>own) m|=TASK_REAP_DEFER_REGISTRY_REFS;
    if(!scheduler_task_stack_guard_ok(t)) m|=TASK_REAP_DEFER_STACK_GUARD;
    if(!scheduler_task_stack_rsp_in_bounds(t)) m|=TASK_REAP_DEFER_RSP_BOUNDS;
    if(t->reap_claimed) m|=TASK_REAP_DEFER_ALREADY_CLAIMED;
    if(!t->zombie_generation) m|=TASK_REAP_DEFER_ZOMBIE_GENERATION;
    if(!t->exit_started_ns||!t->cleanup_completed_ns||!t->zombie_since_ms||!t->zombie_entered_ns) m|=TASK_REAP_DEFER_NO_TIMESTAMP;
    if(t->cleanup_completed_ns<t->exit_started_ns||t->zombie_entered_ns<t->cleanup_completed_ns) m|=TASK_REAP_DEFER_TIMESTAMP_ORDER;
    if(t->timer_ref_acquires!=t->timer_ref_releases+t->task_wake_timer_refs) m|=TASK_REAP_DEFER_TIMER_ACCOUNTING;
    if(t->zombie_since_ms&&now<t->zombie_since_ms) m|=TASK_REAP_DEFER_CLOCK;
    else if(now-t->zombie_since_ms<grace) m|=TASK_REAP_DEFER_GRACE;
    return (task_reap_defer_mask_t)m;
}

bool scheduler_test_set_zombie_since_ms(task_id_t id,uint64_t since_ms)
{
    task_registry_reference_t reference;
    task_t *t=scheduler_reference_id(id,&reference);
    scheduler_task_transaction_t transaction=scheduler_task_enter_coordinated(t);bool held=false;
    for(uint32_t i=0;i<TEST_REAP_HOLD_MAX;i++)if(g_test_reap_hold_ids[i]==id)held=true;
    bool ok=t&&held&&t->state==TASK_ZOMBIE&&!t->reap_claimed;if(ok)t->zombie_since_ms=since_ms;
    scheduler_task_leave_reference(&transaction,&reference);return ok;
}
bool scheduler_test_reap_mask(task_id_t id,uint64_t now_ms,uint64_t grace_ms,task_reap_defer_mask_t *out)
{
    if (!out) return false;
    task_registry_reference_t reference;
    task_t *task=scheduler_reference_id(id,&reference);
    scheduler_task_transaction_t transaction=scheduler_task_enter_mode(task,true,true);
    bool found=task!=NULL;
    if (found) {
        task_registry_guard_t guard=scheduler_registry_enter();
        *out=task_reap_mask_with_reference_locked(task,now_ms,grace_ms,&reference);
        scheduler_registry_leave(&guard);
    }
    scheduler_task_leave_reference(&transaction,&reference);
    return found;
}

static bool scheduler_test_reap_observe(task_id_t id,uint64_t now_ms,
                                         uint64_t grace_ms,bool sample_now,
                                         scheduler_test_reap_observation_t *out)
{
    extern uint64_t timer_get_uptime_ms(void);
    if (!out) return false;
    scheduler_test_reap_observation_t value={0};
    task_registry_reference_t reference;
    task_t *task=scheduler_reference_id(id,&reference);
    scheduler_task_transaction_t transaction=scheduler_task_enter_mode(task,true,true);
    value.observed_now_ms=sample_now?timer_get_uptime_ms():now_ms;
    for (uint32_t i=0;i<TEST_REAP_HOLD_MAX;i++) {
        if (g_test_reap_hold_ids[i]==TASK_ID_INVALID) continue;
        ++value.total_holds;
        if (g_test_reap_hold_ids[i]==id) value.held=1;
    }
    if (task) {
        value.found=1;
        value.zombie_since_ms=task->zombie_since_ms;
        scheduler_fill_test_snapshot_locked(task,&value.snapshot);
        task_registry_guard_t guard=scheduler_registry_enter();
        value.mask=task_reap_mask_with_reference_locked(task,value.observed_now_ms,
                                                        grace_ms,&reference);
        scheduler_registry_leave(&guard);
    }
    scheduler_task_leave_reference(&transaction,&reference);
    *out=value;
    return value.found!=0;
}

bool scheduler_test_reap_observe_at(task_id_t id,uint64_t now_ms,uint64_t grace_ms,
                                    scheduler_test_reap_observation_t *out)
{ return scheduler_test_reap_observe(id,now_ms,grace_ms,false,out); }

bool scheduler_test_reap_observe_now(task_id_t id,uint64_t grace_ms,
                                     scheduler_test_reap_observation_t *out)
{ return scheduler_test_reap_observe(id,0,grace_ms,true,out); }

void scheduler_reaper_stats_snapshot(task_reaper_stats_t *out)
{
    if (!out) return;
    irq_flags_t flags=scheduler_coordination_irqsave();
    if (g_reaper_stats.refs_released>g_reaper_stats.refs_acquired ||
        g_reaper_stats.refs_acquired-g_reaper_stats.refs_released!=g_reaper_stats.refs_current)
        kpanic("REAPER: timer reference statistics mismatch");
    if (g_reaper_stats.reaped>g_reaper_stats.claimed ||
        g_reaper_stats.claimed-g_reaper_stats.reaped!=g_reaper_stats.free_inflight ||
        g_reaper_stats.retired_pending+g_reaper_stats.free_running!=g_reaper_stats.free_inflight)
        kpanic("REAPER: retirement conservation");
    *out=g_reaper_stats;
    scheduler_coordination_irqrestore(flags);
}

/* Permanent nodes are separate from storage which the callback frees.
 * A recycled stack slot must reserve this node again after callback return. */
typedef struct {
    rcu_head_t callback;
    task_t *exclusive;
    task_handle_t identity;
} task_retirement_t;

static task_retirement_t retirements[STACK_REGION_SLOTS];

/* A deferred destructor can run alongside any command. Format before
 * taking the serial lock so it cannot leave a prefix on a command row. */
static void scheduler_log_retirement(const task_t *t)
{
    char line[160];
    int length=ksnprintf(line,sizeof(line),
        "[REAPER] FREE id=%llu generation=%llu reason=%s stack_bytes=%llu\n",
        (unsigned long long)t->id,(unsigned long long)t->zombie_generation,
        scheduler_task_exit_reason_to_string(t->exit_reason),
        (unsigned long long)t->kernel_stack_bytes);
    if (length<=0 || (size_t)length>=sizeof(line))
        kpanic("REAPER: retirement record overflow");
    serial_write_all(line);
}

static void scheduler_finish_retirement(rcu_head_t *head)
{
    task_retirement_t *owner=(task_retirement_t *)head;
    task_t *t=owner->exclusive;
    if (!irq_is_enabled() || preempt_count() || !t || !t->reap_claimed ||
        t->registry_registered || t->state!=TASK_ZOMBIE || t->on_cpu ||
        t->id!=owner->identity.id || t->lifecycle_generation!=owner->identity.lifecycle_generation ||
        t->current_cpu_slot!=TASK_CPU_SLOT_NONE || t->queue_membership!=TASK_QUEUE_NONE ||
        t->wait_active || t->wait_kind!=TASK_WAIT_NONE || t->wait_object_key ||
        t->deferred_ready || t->wake_intent.stage!=TASK_WAKE_INTENT_NONE ||
        !t->exit_started || !t->cleanup_started || !t->cleanup_done ||
        !t->lifecycle_notify_started || !t->lifecycle_notify_completed ||
        t->lifecycle_notify_failed || !task_exit_reason_valid(t->exit_reason) ||
        t->registry_references || t->registry_ref_acquires!=t->registry_ref_releases ||
        t->task_wake_timer_refs || t->timer_ref_acquires!=t->timer_ref_releases ||
        !scheduler_task_stack_guard_ok(t) || !scheduler_task_stack_rsp_in_bounds(t) ||
        !t->zombie_generation || !t->exit_started_ns || t->cleanup_completed_ns<t->exit_started_ns ||
        t->zombie_entered_ns<t->cleanup_completed_ns)
        kpanic("REAPER: claimed invariant changed");
    irq_flags_t f=scheduler_coordination_irqsave();
    if (!g_reaper_stats.retired_pending) kpanic("REAPER: retired underflow");
    --g_reaper_stats.retired_pending;
    ++g_reaper_stats.free_running;
    scheduler_coordination_irqrestore(f);

    f=irq_save();
    scheduler_state_require(task_state_destroy(t));
    irq_restore(f);
    if (!__atomic_load_n(&g_test_quiet_lifecycle,__ATOMIC_ACQUIRE))
        scheduler_log_retirement(t);
    owner->exclusive=NULL;
    heap_owner_end(t->id, t->lifecycle_generation);
    if (t->stack_base) kernel_stack_retire(t->stack_owner,t->id,t->lifecycle_generation);
    kfree(t);
    f=scheduler_coordination_irqsave();
    if (!g_reaper_stats.free_inflight || !g_reaper_stats.free_running)
        kpanic("REAPER: free inflight underflow");
    --g_reaper_stats.free_running;
    --g_reaper_stats.free_inflight;
    ++g_reaper_stats.reaped;
    scheduler_publish_pending_release();
    scheduler_coordination_irqrestore(f);
}

uint32_t scheduler_reap_zombies(uint64_t grace_ms)
{
    extern uint64_t timer_get_uptime_ms(void);
    if (!irq_is_enabled() || preempt_count()) return 0;
    uint32_t n=0,zombies=0;
    task_id_t structural_id=0,after=0,ceiling=0;
    uint64_t structural_mask=0;
    const char *negative_message=NULL;
    uint32_t remaining=scheduler_registry_population(&ceiling);
    irq_flags_t f=scheduler_coordination_irqsave();
    ++g_reaper_stats.scans;
    scheduler_coordination_irqrestore(f);
    /* A full batch already owns terminal objects. Do not admit another task
     * ticket before releasing their stacks: that task can delay reclamation
     * even though it cannot join this batch. */
    while (remaining-- && n<TASK_REAPER_BATCH_MAX) {
        task_registry_reference_t reference;
        if (!scheduler_reference_after(&after,ceiling,&reference)) break;
        if (!reference.task) continue;
        task_t *t=reference.task;
        /* Inspect live members without admitting a state writer. The same
         * reference spans the later lock reacquisition for a zombie candidate;
         * it preserves storage, not the mutable state checked again below. */
        scheduler_task_transaction_t transaction=scheduler_task_read(t);
        if (t->state!=TASK_ZOMBIE) {
            scheduler_task_leave_reference(&transaction,&reference);
            continue;
        }
        scheduler_task_leave(&transaction);
        transaction=scheduler_task_enter_coordinated(t);
        if (t->state!=TASK_ZOMBIE) {
            scheduler_task_leave_reference(&transaction,&reference);
            continue;
        }
        uint64_t now=timer_get_uptime_ms(),claim_ns=clock_monotonic_ns();
        rcu_reservation_t reservation={0};
        bool pressure=false;
        task_registry_guard_t guard=scheduler_registry_enter();
        zombies++;g_reaper_stats.candidates++;
        uint64_t m=task_reap_mask_with_reference_locked(t,now,grace_ms,&reference);
        t->reap_defer_mask_last=m;
#ifdef HOBBYOS_REAPER_NEGATIVE_AGE_ONLY
        if(!g_reaper_negative_reported&&(m&~TASK_REAP_POLICY_MASK)){g_reaper_negative_reported=1;negative_message="[REAPTEST][NEGATIVE] AGE_ONLY_REAPER_DETECTED\n";goto observed;}
#endif
#ifdef HOBBYOS_REAPER_NEGATIVE_IGNORE_TIMER_REF
        if(!g_reaper_negative_reported&&(m&TASK_REAP_DEFER_TIMER_REFS)){g_reaper_negative_reported=1;negative_message="[REAPTEST][NEGATIVE] TIMER_REF_IGNORED_DETECTED\n";goto observed;}
#endif
#ifdef HOBBYOS_REAPER_NEGATIVE_ON_CPU
        if(!g_reaper_negative_reported&&(m&(TASK_REAP_DEFER_ON_CPU|TASK_REAP_DEFER_CURRENT))){g_reaper_negative_reported=1;negative_message="[REAPTEST][NEGATIVE] ON_CPU_REAP_DETECTED\n";goto observed;}
#endif
        uint64_t expected=m&TASK_REAP_EXPECTED_MASK;
        if((m&TASK_REAP_DEFER_CPU_SLOT)&&(m&(TASK_REAP_DEFER_ON_CPU|TASK_REAP_DEFER_CURRENT)))expected|=TASK_REAP_DEFER_CPU_SLOT;
        uint64_t structural=m&~(expected|TASK_REAP_POLICY_MASK);
        if(expected||structural){g_reaper_stats.deferred_safety++;if(expected)g_reaper_stats.deferred_expected++;if(structural){g_reaper_stats.deferred_structural++;g_reaper_stats.invariant_failures++;}
            if(m&TASK_REAP_DEFER_TEST_HOLD) g_reaper_stats.deferred_test_hold++;
            if(m&TASK_REAP_DEFER_CURRENT) g_reaper_stats.deferred_current++;
            if(m&TASK_REAP_DEFER_ON_CPU) g_reaper_stats.deferred_on_cpu++;
            if(m&TASK_REAP_DEFER_QUEUE) g_reaper_stats.deferred_queue++;
            if(m&(TASK_REAP_DEFER_WAIT_ACTIVE|TASK_REAP_DEFER_WAIT_KIND|TASK_REAP_DEFER_WAIT_OBJECT))g_reaper_stats.deferred_wait++;
            if(m&TASK_REAP_DEFER_TIMER_REFS) g_reaper_stats.deferred_timer_ref++;
            if(m&TASK_REAP_DEFER_REGISTRY_REFS) g_reaper_stats.deferred_registry_ref++;
            if(m&TASK_REAP_DEFER_NOTIFY_NOT_DONE) g_reaper_stats.deferred_notification++;
            if(m&TASK_REAP_DEFER_CLEANUP_NOT_DONE) g_reaper_stats.deferred_cleanup++;
            if(m&(TASK_REAP_DEFER_STACK_GUARD|TASK_REAP_DEFER_RSP_BOUNDS)) g_reaper_stats.deferred_stack++;
            if(structural){g_reaper_stats.structural_faults++;structural_id=t->id;structural_mask=structural;goto observed;}goto observed;}
        if(m&TASK_REAP_DEFER_GRACE){g_reaper_stats.deferred_grace++;goto observed;}if(n==TASK_REAPER_BATCH_MAX)goto observed;
        if (t->stack_owner.slot>=STACK_REGION_SLOTS) kpanic("REAPER: invalid stack slot");
        task_retirement_t *owner=&retirements[t->stack_owner.slot];
        if (rcu_reserve(&owner->callback,scheduler_finish_retirement,&reservation)!=RCU_OK) {
            if (g_reaper_stats.reservation_refusals!=UINT64_MAX)
                ++g_reaper_stats.reservation_refusals;
            pressure=true;
            goto observed;
        }
        task_registry_result_t claim=task_registry_claim_reference(&guard,&reference);
        if (claim!=TASK_REGISTRY_OK && rcu_cancel(&reservation)!=RCU_OK)
            kpanic("REAPER: lost callback reservation");
        if (claim==TASK_REGISTRY_REFERENCED) {
            /* A new pin won after classification and before closure. */
            t->reap_defer_mask_last=TASK_REAP_DEFER_REGISTRY_REFS;
            ++g_reaper_stats.deferred_registry_ref;
            ++g_reaper_stats.deferred_safety;
            ++g_reaper_stats.deferred_expected;
            goto observed;
        }
        if (claim!=TASK_REGISTRY_OK) {
            ++g_reaper_stats.claim_failures;
            scheduler_registry_require(claim);
        }
        t->reap_claimed_ns=claim_ns;
        if (!g_reaper_stats.current_zombies) kpanic("REAPER: zombie population underflow");
        --g_reaper_stats.current_zombies;
        ++g_reaper_stats.claimed;
        ++g_reaper_stats.free_inflight;
        ++g_reaper_stats.retired_pending;
        owner->exclusive=t;
        owner->identity=scheduler_task_identity(t);
        ++n;
observed:
        scheduler_registry_leave(&guard);
        bool claimed=!reference.task;
        /* Exclusive claim has replaced the reference. Release the embedded
         * lock before retiring its instance or freeing its storage. */
        scheduler_coordination_unlock();
        scheduler_runqueue_require(scheduler_runqueue_leave(&transaction.queue));
        scheduler_state_require(task_state_leave(&transaction.state));
        if (!claimed) scheduler_reference_put(&reference);
        irq_restore(transaction.flags);
        if (claimed && rcu_publish(&reservation)!=RCU_OK)
            kpanic("REAPER: lost exclusive retirement");
        if (negative_message || structural_id || pressure) break;
    }
    f=scheduler_coordination_irqsave();
    /* Terminal publication and exclusive claim change this conserved count
     * under S. A full batch does not omit unvisited zombies from the backlog. */
    uint64_t backlog=g_reaper_stats.current_zombies;
    if (UINT64_MAX-backlog<n) kpanic("REAPER: zombie backlog overflow");
    backlog+=n;
    if(zombies>backlog)backlog=zombies;
    if(backlog>g_reaper_stats.max_zombie_backlog)g_reaper_stats.max_zombie_backlog=backlog;
    if(n)g_reaper_stats.batches++;
    scheduler_coordination_irqrestore(f);
    if(structural_id){serial_write_all("[REAPER][STRUCTURAL_FAULT] id=");sched_serial_dec(structural_id);serial_write_all(" mask=0x");serial_write_hex64_all(structural_mask);serial_write_all("\n");kpanic("REAPER: structural zombie fault");}
    if(negative_message) serial_write_all(negative_message);
    return n;
}

void reaper_thread_entry(void *arg)
{
    (void)arg;

    extern void timer_sleep(uint64_t ms);

    serial_write_all("[REAPER] Reaper thread started.\n");

    while (1)
    {

        timer_sleep(TASK_REAPER_PERIOD_MS);
        scheduler_reap_zombies(TASK_REAPER_DEFAULT_GRACE_MS);
    }
}

static task_t *current_task_pinned(cpu_slot_t slot)
{
    if (irq_is_enabled()) kpanic("SCHED: current access without pin");
    if (slot >= HOBBYOS_MAX_CPUS) return NULL;
    return g_scheduler_cpus[slot].current;
}

bool scheduler_cpu_pin(scheduler_cpu_pin_t *pin)
{
    if (!pin) return false;
    memset(pin, 0, sizeof(*pin));
    irq_flags_t flags = irq_save();
    cpu_slot_t slot = CPU_SLOT_INVALID;
    uint32_t apic_id = lapic_get_id();
    if (!cpu_local_current_slot(&slot) || slot >= HOBBYOS_MAX_CPUS) {
        irq_restore(flags);
        return false;
    }
    pin->irq_flags = flags;
    pin->slot = slot;
    pin->apic_id = apic_id;
    pin->task = current_task_pinned(slot);
    pin->active = 1;
    return true;
}

bool scheduler_cpu_pin_validate(const scheduler_cpu_pin_t *pin)
{
    if (!pin || !pin->active || irq_is_enabled() || pin->slot >= HOBBYOS_MAX_CPUS)
        return false;
    scheduler_cpu_state_t *cpu = &g_scheduler_cpus[pin->slot];
    scheduler_runqueue_guard_t queue;
    scheduler_runqueue_require(scheduler_runqueue_enter(&cpu->runqueue,false,&queue));
    bool valid = cpu->slot == pin->slot && cpu->apic_id == pin->apic_id &&
                 cpu->current == pin->task && pin->task && pin->task->on_cpu &&
                 pin->task->current_cpu_slot == pin->slot;
    scheduler_runqueue_require(scheduler_runqueue_leave(&queue));
    return valid;
}

void scheduler_cpu_unpin(scheduler_cpu_pin_t *pin)
{
    if (!pin || !pin->active) kpanic("SCHED: duplicate or invalid CPU unpin");
    irq_flags_t flags = pin->irq_flags;
    pin->active = 0;
    pin->slot = CPU_SLOT_INVALID;
    pin->task = NULL;
    irq_restore(flags);
}

#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
bool scheduler_concurrency_measure_activate(void)
{
    irq_flags_t flags = scheduler_coordination_irqsave();
    bool active = concurrency_measurement_activate(&g_scheduler_lock);
    scheduler_coordination_irqrestore( flags);
    return active;
}

void scheduler_concurrency_measure_resume(void)
{
    irq_flags_t flags = irq_save();
    cpu_slot_t slot = current_cpu_slot_pinned_or_panic();
    task_t *task = current_task_pinned(slot);
    concurrency_measurement_event(CONCURRENCY_RESUME, task->id,
        task->lifecycle_generation, task->wait_generation, task->wake_count,
        slot, 0);
    irq_restore(flags);
}
#endif

#ifdef HOBBYOS_SCALING_PROBE
bool scheduler_notice_counters(cpu_slot_t slot, scheduler_notice_counters_t *out)
{
    if (!out || slot >= g_cpu_count || !scheduler_cpu_is_ready(slot)) return false;
    reschedule_ipi_t *n = &g_scheduler_cpus[slot].notification;
    /* Leave the destination-private decision state untouched. The delivery
     * interrupt can reach the CPU before the sender commits its count. */
#define NOTICE(field) __atomic_load_n(&n->field, __ATOMIC_RELAXED)
    *out = (scheduler_notice_counters_t){
        NOTICE(published), NOTICE(local_requests), NOTICE(coalesced),
        NOTICE(submitted), NOTICE(received), NOTICE(redundant),
        NOTICE(pre_timeout), NOTICE(send_failed), NOTICE(indeterminate)};
#undef NOTICE
    return true;
}
#endif

bool scheduler_queue_snapshot(cpu_slot_t slot, scheduler_queue_snapshot_t *out)
{
    if (!out || slot>=g_cpu_count || !scheduler_is_started()) return false;
    irq_flags_t flags=irq_save();
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[slot];
    scheduler_runqueue_guard_t guard;
    scheduler_runqueue_require(scheduler_runqueue_enter(&cpu->runqueue,false,&guard));
    scheduler_runqueue_t *queue=&cpu->runqueue;
    bool interactive=false,normal=false;
    bool valid=scheduler_runqueue_class_hint(queue,TASK_CLASS_INTERACTIVE,&interactive)==SCHED_RUNQ_OK &&
        scheduler_runqueue_class_hint(queue,TASK_CLASS_NORMAL,&normal)==SCHED_RUNQ_OK &&
        interactive==(queue->interactive_count!=0) && normal==(queue->normal_count!=0) &&
        cpu->initialized && cpu->online && cpu->current && cpu->idle &&
        !cpu->handoff.active && queue->enqueued>=queue->dequeued &&
        queue->enqueued-queue->dequeued==(uint64_t)queue->interactive_count+queue->normal_count &&
        queue->reservations>=queue->reservation_commits &&
        queue->reservations-queue->reservation_commits>=queue->reservation_cancels &&
        queue->reservations-queue->reservation_commits-queue->reservation_cancels==queue->reserved_count;
    scheduler_queue_snapshot_t row={0};
    if (valid) row=(scheduler_queue_snapshot_t){
        .generation=queue->generation,.enqueued=queue->enqueued,.dequeued=queue->dequeued,
        .moved_in=queue->moved_in,.moved_out=queue->moved_out,.reservations=queue->reservations,
        .committed=queue->reservation_commits,.cancelled=queue->reservation_cancels,
        .handoffs=cpu->handoff.finished_count,.current=scheduler_task_identity(cpu->current),
        .idle=scheduler_task_identity(cpu->idle),.slot=slot,.apic=cpu->apic_id,
        .interactive=queue->interactive_count,.normal=queue->normal_count,.reserved=queue->reserved_count};
    scheduler_runqueue_require(scheduler_runqueue_leave(&guard));irq_restore(flags);
    if (valid) *out=row;
    return valid;
}

#ifdef HOBBYOS_SELFTEST
static task_t g_queue_test_members[2];

void scheduler_queue_test_error(scheduler_queue_test_pair_t *pair, uint32_t error)
{
    uint32_t expected=0;
    __atomic_compare_exchange_n(&pair->first_error,&expected,error,false,
                                __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
}

static bool scheduler_queue_test_barrier(scheduler_queue_test_pair_t *pair,
                                         const uint32_t *arrivals, uint32_t round)
{
    while ((__atomic_load_n(&arrivals[0],__ATOMIC_ACQUIRE)<round ||
            __atomic_load_n(&arrivals[1],__ATOMIC_ACQUIRE)<round) &&
           !__atomic_load_n(&pair->first_error,__ATOMIC_ACQUIRE) &&
           clock_monotonic_ns()<pair->deadline_ns) spin_cpu_relax();
    return __atomic_load_n(&arrivals[0],__ATOMIC_ACQUIRE)>=round &&
           __atomic_load_n(&arrivals[1],__ATOMIC_ACQUIRE)>=round &&
           !__atomic_load_n(&pair->first_error,__ATOMIC_ACQUIRE);
}

bool scheduler_queue_test_member(scheduler_queue_test_pair_t *pair, uint32_t member)
{
    if (!pair || member>=2 || !irq_is_enabled() || !preempt_count() ||
        !__atomic_load_n(&pair->resources_ready,__ATOMIC_ACQUIRE)) return false;
    task_t *task=&g_queue_test_members[member];
    memset(task,0,sizeof(*task));list_init(&task->list);list_init(&task->registry_list);
    task->state=TASK_READY;task->task_class=TASK_CLASS_NORMAL;
    task->current_cpu_slot=TASK_CPU_SLOT_NONE;
    irq_flags_t flags=irq_save();
    task_registry_guard_t registry=scheduler_registry_enter();
    scheduler_registry_require(task_registry_identify(&registry,task));
    scheduler_registry_leave(&registry);
    scheduler_state_require(task_state_init(task));
    task_state_guard_t state;
    scheduler_state_require(task_state_enter(task,scheduler_task_identity(task),false,&state));
    cpu_slot_t slot=cpu_local_slot_raw();
    scheduler_runqueue_t *queue=&g_scheduler_cpus[slot].runqueue;
    scheduler_runqueue_guard_t guard;
    scheduler_runqueue_require(scheduler_runqueue_enter(queue,false,&guard));
    scheduler_runqueue_require(scheduler_runqueue_bind_private(queue,task));
    scheduler_runqueue_require(scheduler_runqueue_leave(&guard));
    scheduler_state_require(task_state_leave(&state));irq_restore(flags);
    pair->slot[member]=slot;pair->identity[member]=scheduler_task_identity(task);
    __atomic_store_n(&pair->prepared[member],1,__ATOMIC_RELEASE);
    bool ready=scheduler_queue_test_barrier(pair,pair->prepared,1);
    if (!ready) scheduler_queue_test_error(pair,1);
    else if (pair->slot[0]==pair->slot[1]) scheduler_queue_test_error(pair,5);
    bool ok=false;
    for (uint32_t round=1;round<=SCHEDULER_QUEUE_TEST_ROUNDS &&
            !__atomic_load_n(&pair->first_error,__ATOMIC_ACQUIRE);++round) {
        pair->attempts[member]=round;
        flags=irq_save();
        /* Both pinned workers exclude IRQ delivery before either holds Q.
         * Remote wake no longer needs the peer Q. The fixture still requires
         * a common IRQ-excluded interval with no T/Q at this barrier. */
        __atomic_store_n(&pair->irq_ready[member],round,__ATOMIC_RELEASE);
        if (!scheduler_queue_test_barrier(pair,pair->irq_ready,round)) {
            scheduler_queue_test_error(pair,1);irq_restore(flags);break;
        }
        scheduler_state_require(task_state_enter(task,scheduler_task_identity(task),false,&state));
        scheduler_runqueue_result_t admission=scheduler_runqueue_enter(queue,true,&guard);
        bool acquired=admission==SCHED_RUNQ_OK;
        if (admission==SCHED_RUNQ_BUSY) {
            ++pair->busy[member];
            scheduler_state_require(task_state_leave(&state));
        } else {
            scheduler_runqueue_require(admission);
            pair->generation_before[member]=queue->generation;
            __atomic_store_n(&pair->entered[member],round,__ATOMIC_RELEASE);
        }
        __atomic_store_n(&pair->admitted[member],acquired,__ATOMIC_RELAXED);
        __atomic_store_n(&pair->attempted[member],round,__ATOMIC_RELEASE);
        ready=scheduler_queue_test_barrier(pair,pair->attempted,round);
        if (!ready) scheduler_queue_test_error(pair,1);
        ok=ready && __atomic_load_n(&pair->admitted[0],__ATOMIC_ACQUIRE) &&
            __atomic_load_n(&pair->admitted[1],__ATOMIC_ACQUIRE);
        if (ok) {
            pair->overlap[member]=1;
            for (uint32_t i=0;i<32u;++i) {
                if (!enqueue_task_locked_impl(task,1) || !queue_detach_locked(task)) {
                    scheduler_queue_test_error(pair,6);ok=false;break;
                }
                ++pair->operations[member];
            }
            __atomic_store_n(&pair->completed[member],round,__ATOMIC_RELEASE);
            if (!scheduler_queue_test_barrier(pair,pair->completed,round)) {
                scheduler_queue_test_error(pair,1);ok=false;
            }
        }
        if (acquired) {
            pair->generation_after[member]=queue->generation;
            /* The private member never escapes Q. A failed mutation is terminal
             * rather than publishing an unregistered fixture to a selector. */
            if (task->queue_membership!=TASK_QUEUE_NONE)
                kpanic("SCHED: private queue fixture retained membership");
            scheduler_runqueue_require(scheduler_runqueue_leave(&guard));
            scheduler_state_require(task_state_leave(&state));
        }
        /* A peer may need this Q to finish its unrelated ordered acquisition.
         * Restore IRQs only after both members have released T/Q. No T/Q is
         * retained while admitting the next bounded round. */
        __atomic_store_n(&pair->released[member],round,__ATOMIC_RELEASE);
        if (!scheduler_queue_test_barrier(pair,pair->released,round)) {
            scheduler_queue_test_error(pair,1);ok=false;
        }
        irq_restore(flags);
        if (ok) break;
    }
    if (!ok) scheduler_queue_test_error(pair,2);
    flags=irq_save();scheduler_state_require(task_state_destroy(task));irq_restore(flags);
    return ok && !__atomic_load_n(&pair->first_error,__ATOMIC_ACQUIRE);
}
#endif

#ifdef HOBBYOS_SELFTEST
/* Join with both IRQ states excluded before holding T/Q. The owner carries
 * the synchronous lifetime across the rendezvous. No participant needs a
 * timer, allocation or another blocking transaction to leave the interval. */
static bool scheduler_load_wait(const uint32_t *word,uint32_t value)
{
    for (uint32_t i=0;i<10000000u;++i) {
        if (__atomic_load_n(word,__ATOMIC_ACQUIRE)==value) return true;
        spin_cpu_relax();
    }
    return false;
}

bool scheduler_load_refuse(task_handle_t owner)
{
    task_registry_reference_t ref={0};
    irq_flags_t flags=irq_save();
    balance_trace_t *trace=&g_balance_trace;
    if (task_registry_get(owner,&ref)!=TASK_REGISTRY_OK) {
        irq_restore(flags);
        return false;
    }
    __atomic_fetch_or(&trace->arrived,1,__ATOMIC_ACQ_REL);
    bool joined=scheduler_load_wait(&trace->arrived,3);
    scheduler_task_transaction_t observation=scheduler_task_read(ref.task);
    const task_t *t=ref.task;
    trace->generation=t->runqueue_generation;
    trace->refs=task_registry_reference_count(t);
    bool ready=t->runqueue_slot==trace->donor && !t->on_cpu && t->state==TASK_READY &&
        t->queue_membership==TASK_QUEUE_RUNQ_NORMAL && !t->reservation_sequence;
    __atomic_store_n(&trace->held,1,__ATOMIC_RELEASE);
    bool observed=joined && scheduler_load_wait(&trace->released,1);
    trace->preserved=t->runqueue_generation;
    trace->remaining=task_registry_reference_count(t);
    ready=ready && t->runqueue_slot==trace->donor && !t->on_cpu && t->state==TASK_READY &&
        t->queue_membership==TASK_QUEUE_RUNQ_NORMAL && !t->reservation_sequence;
    scheduler_task_leave_reference(&observation,&ref);
    __atomic_store_n(&trace->held,2,__ATOMIC_RELEASE);
    irq_restore(flags);
    return observed && ready && trace->refs && trace->refs==trace->remaining &&
        trace->generation==trace->preserved && trace->busy && trace->busy_slot==trace->donor;
}

/* The receiver has been resident with interrupts enabled. Only the real
 * clockevent may have marked work due. This attempt cannot synthesize debt. */
bool scheduler_load_contend(void)
{
    balance_trace_t *trace=&g_balance_trace;
    irq_flags_t flags=irq_save();
    preempt_enable_no_resched();
    cpu_slot_t slot=cpu_local_slot_raw();
    scheduler_balance_t *state=&g_balance[slot];
    __atomic_fetch_or(&trace->arrived,2,__ATOMIC_ACQ_REL);
    bool ok=slot==trace->receiver && scheduler_load_wait(&trace->held,1);
    if (ok) {
        trace->before_due=state->due;
        ok=false;
        /* The first queue sampled is the receiver itself. A real local
         * refusal precedes any donor access. Record every such sample
         * under the same held donor and original rendezvous budget. */
        for (unsigned i=0;i<REFUSAL_SAMPLE_LIMIT;++i) {
            trace->busy_slot=CPU_SLOT_INVALID;
            ++trace->samples;
            scheduler_balance_result_t result=scheduler_balance_service(&g_scheduler_cpus[slot]);
            balance_settle(state,result);
            trace->after_due=state->due;
            trace->busy=result==BALANCE_BUSY;
            if (!trace->busy || !trace->before_due || trace->before_due!=trace->after_due ||
                __atomic_load_n(&trace->moves,__ATOMIC_ACQUIRE) ||
                __atomic_load_n(&trace->held,__ATOMIC_ACQUIRE)!=1) break;
            if (trace->busy_slot!=slot) {
                ok=trace->busy_slot==trace->donor;
                break;
            }
            ++trace->local_busy;
            for (unsigned pause=0;pause<64;++pause) spin_cpu_relax();
        }
    }
    __atomic_store_n(&trace->released,1,__ATOMIC_RELEASE);
    ok=scheduler_load_wait(&trace->held,2) && ok;
    irq_restore(flags);
    return ok;
}

bool scheduler_load_offer(cpu_slot_t slot)
{
    return slot<g_cpu_count && __atomic_load_n(&g_scheduler_cpus[slot].idle_offer,__ATOMIC_ACQUIRE);
}

bool scheduler_numa_test_equivalent(uint32_t anchor,uint32_t a,uint32_t b,uint32_t *level)
{
    if (!level || anchor>=g_cpu_count || a>=g_cpu_count || b>=g_cpu_count ||
        a==anchor || b==anchor || a==b) return false;
    const scheduler_placement_t *map=&g_placement[anchor];
    if (map->count!=g_cpu_count || map->level[a]!=map->level[b]) return false;
    *level=map->level[a];return true;
}

void scheduler_load_watch(uint32_t index,task_handle_t owner)
{
    balance_trace_t *trace=&g_balance_trace;
    irq_flags_t flags=scheduler_coordination_irqsave();
    if (index==1) {
        /* A forbidden history is unreachable on a real immutable task.
         * Feed this private, unpublished value to the same selector. */
        static task_t value;
        value.schedule_count=1;
        value.last_cpu_slot=trace->donor;
        value.task_class=TASK_CLASS_NORMAL;
        value.affinity.restricted=true;
        task_mask_add(&value.affinity.allowed,trace->receiver);
        trace->hypothetical=scheduler_wake_destination_locked(&value);
    }
    if (index>WAKE_TRIALS) kpanic("SCHED: invalid wake observation index");
    trace->wake_index=index;
    /* Each owner starts a fresh observation under S. Disarming retains the
     * completed row so the caller can validate and export it afterward. */
    if (index) trace->wake[index-1]=(balance_wake_t){.owner=owner};
    scheduler_coordination_irqrestore(flags);
}
#endif
