#include "scheduler_runqueue.h"
#include "task_state.h"
#include "preempt.h"
#include "../smp/cpu_local.h"

static bool ready(const scheduler_runqueue_t *queue)
{
    return queue && __atomic_load_n(&queue->initialized, __ATOMIC_ACQUIRE) &&
        queue->slot < HOBBYOS_MAX_CPUS;
}

static void publish_classes(scheduler_runqueue_t *queue)
{
    uint8_t mask=(queue->interactive_count ? 1u : 0u) |
                 (queue->normal_count ? 2u : 0u);
#ifdef HOBBYOS_SELFTEST
    /* Q protects the member and its lifetime. A test binding is immutable.
     * Never prune a mixed class, even when its first member is bound. */
    uint8_t local=0;
    if (queue->interactive_count==1 &&
        list_entry(queue->interactive.next,task_t,list)->test_cpu_plus_one==queue->slot+1)
        local|=1u;
    if (queue->normal_count==1 &&
        list_entry(queue->normal.next,task_t,list)->test_cpu_plus_one==queue->slot+1)
        local|=2u;
    __atomic_store_n(&queue->test_owner_only,local,__ATOMIC_RELEASE);
#endif
    __atomic_store_n(&queue->class_hint,mask,__ATOMIC_RELEASE);
}

scheduler_runqueue_result_t scheduler_runqueue_class_hint(const scheduler_runqueue_t *queue,
                                                         int task_class, bool *out)
{
    if (!out || !ready(queue) ||
        (task_class!=TASK_CLASS_INTERACTIVE && task_class!=TASK_CLASS_NORMAL))
        return SCHED_RUNQ_INVALID;
    uint8_t mask=__atomic_load_n(&queue->class_hint,__ATOMIC_ACQUIRE);
    if (mask & ~3u) return SCHED_RUNQ_INVALID;
    *out=(mask & (task_class==TASK_CLASS_INTERACTIVE ? 1u : 2u))!=0;
    return SCHED_RUNQ_OK;
}

scheduler_runqueue_result_t scheduler_runqueue_init(scheduler_runqueue_t *queue,
                                                    uint32_t slot)
{
    if (!queue || slot >= HOBBYOS_MAX_CPUS || irq_is_enabled()) return SCHED_RUNQ_INVALID;
    if (__atomic_load_n(&queue->initialized, __ATOMIC_ACQUIRE) || queue->generation ||
        queue->lease || !spinlock_quiescent(&queue->lock)) return SCHED_RUNQ_BUSY;
#if HOBBYOS_LOCK_VALIDATOR
    if (queue->lock.validator_generation) return SCHED_RUNQ_BUSY;
#endif
    *queue = (scheduler_runqueue_t){.slot=slot, .holder=TASK_CPU_SLOT_NONE, .generation=1};
    list_init(&queue->interactive);
    list_init(&queue->normal);
    spinlock_init_named(&queue->lock, LOCK_CLASS_RUNQUEUE);
#if HOBBYOS_LOCK_VALIDATOR
    lock_validator_runqueue_identity(&queue->lock, slot);
#endif
    __atomic_store_n(&queue->initialized, 1, __ATOMIC_RELEASE);
    return SCHED_RUNQ_OK;
}

bool scheduler_runqueue_owned(const scheduler_runqueue_t *queue)
{
    cpu_slot_t holder;
    return ready(queue) && !irq_is_enabled() && preempt_count() &&
        cpu_local_current_slot(&holder) &&
        __atomic_load_n(&queue->holder, __ATOMIC_ACQUIRE) == holder &&
        spinlock_owned(&queue->lock);
}

scheduler_runqueue_result_t scheduler_runqueue_enter(scheduler_runqueue_t *queue,
    bool try_only, scheduler_runqueue_guard_t *out)
{
    cpu_slot_t holder;
    if (!out || !ready(queue) || irq_is_enabled() ||
        !cpu_local_current_slot(&holder) || holder >= HOBBYOS_MAX_CPUS)
        return SCHED_RUNQ_INVALID;
    if (try_only) {
        if (!spin_trylock(&queue->lock)) return SCHED_RUNQ_BUSY;
    } else spin_lock(&queue->lock);
    if (queue->lease == UINT64_MAX) {
        spin_unlock(&queue->lock);
        return SCHED_RUNQ_OVERFLOW;
    }
    ++queue->lease;
    __atomic_store_n(&queue->holder, holder, __ATOMIC_RELEASE);
    *out = (scheduler_runqueue_guard_t){queue, queue->lease, queue->slot, holder, 1};
    return SCHED_RUNQ_OK;
}

scheduler_runqueue_result_t scheduler_runqueue_leave(scheduler_runqueue_guard_t *guard)
{
    if (!guard || !guard->active || !scheduler_runqueue_owned(guard->queue) ||
        guard->slot != guard->queue->slot || guard->lease != guard->queue->lease ||
        guard->holder != __atomic_load_n(&guard->queue->holder, __ATOMIC_ACQUIRE))
        return SCHED_RUNQ_NOT_HELD;
    scheduler_runqueue_t *queue = guard->queue;
    *guard = (scheduler_runqueue_guard_t){0};
    __atomic_store_n(&queue->holder, TASK_CPU_SLOT_NONE, __ATOMIC_RELEASE);
    spin_unlock(&queue->lock);
    return SCHED_RUNQ_OK;
}

scheduler_runqueue_result_t scheduler_runqueue_pair_enter(scheduler_runqueue_t *a,
    scheduler_runqueue_t *b, bool try_only, scheduler_runqueue_pair_t *out)
{
    if (!out || !ready(a) || !ready(b) || (a != b && a->slot == b->slot))
        return SCHED_RUNQ_INVALID;
    if (b->slot < a->slot) {
        scheduler_runqueue_t *swap = a; a = b; b = swap;
    }
    scheduler_runqueue_pair_t pair = {0};
    scheduler_runqueue_result_t result = scheduler_runqueue_enter(a, try_only, &pair.guards[0]);
    if (result != SCHED_RUNQ_OK) return result;
    pair.count = 1;
    if (b != a) {
        result = scheduler_runqueue_enter(b, try_only, &pair.guards[1]);
        if (result != SCHED_RUNQ_OK) {
            scheduler_runqueue_result_t released = scheduler_runqueue_leave(&pair.guards[0]);
            return released == SCHED_RUNQ_OK ? result : released;
        }
        pair.count = 2;
    }
    *out = pair;
    return SCHED_RUNQ_OK;
}

scheduler_runqueue_result_t scheduler_runqueue_pair_leave(scheduler_runqueue_pair_t *pair)
{
    if (!pair || !pair->count || pair->count > 2) return SCHED_RUNQ_INVALID;
    /* Validate the complete set before releasing any member. */
    for (uint32_t i = 0; i < pair->count; ++i) {
        const scheduler_runqueue_guard_t *guard = &pair->guards[i];
        if (!guard->active || !scheduler_runqueue_owned(guard->queue) ||
            guard->lease != guard->queue->lease || guard->slot != guard->queue->slot ||
            guard->holder != __atomic_load_n(&guard->queue->holder, __ATOMIC_ACQUIRE) ||
            (i && pair->guards[i-1].slot >= guard->slot)) return SCHED_RUNQ_NOT_HELD;
    }
    for (uint32_t i = pair->count; i; --i) {
        scheduler_runqueue_result_t result = scheduler_runqueue_leave(&pair->guards[i-1]);
        if (result != SCHED_RUNQ_OK) return result;
    }
    *pair = (scheduler_runqueue_pair_t){0};
    return SCHED_RUNQ_OK;
}

static bool task_owned(const scheduler_runqueue_t *queue, const task_t *task)
{
    return task && scheduler_runqueue_owned(queue) && task_state_owned(task) &&
        task->runqueue_generation && task->runqueue_slot == queue->slot;
}

task_state_result_t scheduler_runqueue_try_tasks(const scheduler_runqueue_pair_t *queues,
    scheduler_runqueue_t *local, task_t *outgoing, task_t *incoming, task_state_pair_t *out)
{
    cpu_slot_t slot;
    if (!queues || !out || !outgoing || !incoming || !ready(local) ||
        irq_is_enabled() || !cpu_local_current_slot(&slot) || local->slot != slot ||
        !queues->count || queues->count > 2u || preempt_count() != queues->count)
        return TASK_STATE_INVALID;
    bool found = false;
#if HOBBYOS_LOCK_VALIDATOR
    lock_runqueue_identity_t identities[2] = {0};
#endif
    for (uint32_t i = 0; i < queues->count; ++i) {
        const scheduler_runqueue_guard_t *guard = &queues->guards[i];
        if (!guard->active || !scheduler_runqueue_owned(guard->queue) ||
            guard->slot != guard->queue->slot || guard->holder != slot ||
            guard->lease != guard->queue->lease ||
            (i && queues->guards[i-1].slot >= guard->slot)) return TASK_STATE_NOT_HELD;
        found = found || guard->queue == local;
#if HOBBYOS_LOCK_VALIDATOR
        identities[i] = (lock_runqueue_identity_t){(uintptr_t)&guard->queue->lock,
            guard->queue->lock.validator_generation, guard->slot};
#endif
    }
    if (!found) return TASK_STATE_NOT_HELD;
#if HOBBYOS_LOCK_VALIDATOR
    lock_validator_runqueue_try_begin(identities, queues->count,
        &outgoing->state_lock, &incoming->state_lock);
#endif
    task_state_result_t result = task_state_pair_enter(outgoing, incoming, true, out);
#if HOBBYOS_LOCK_VALIDATOR
    lock_validator_runqueue_try_end(&local->lock);
#endif
    return result;
}

static bool class_valid(const task_t *task)
{
    return task->task_class == TASK_CLASS_INTERACTIVE || task->task_class == TASK_CLASS_NORMAL;
}

static task_queue_membership_t membership(const task_t *task)
{
    return task->task_class == TASK_CLASS_INTERACTIVE ? TASK_QUEUE_RUNQ_INTERACTIVE : TASK_QUEUE_RUNQ_NORMAL;
}

static struct list_head *head(scheduler_runqueue_t *queue, const task_t *task)
{
    return task->task_class == TASK_CLASS_INTERACTIVE ? &queue->interactive : &queue->normal;
}

static uint32_t *count(scheduler_runqueue_t *queue, const task_t *task)
{
    return task->task_class == TASK_CLASS_INTERACTIVE ? &queue->interactive_count : &queue->normal_count;
}

static bool linked(const task_t *task)
{
    return task->list.next != &task->list && task->list.prev != &task->list &&
        task->list.next->prev == &task->list && task->list.prev->next == &task->list;
}

scheduler_runqueue_result_t scheduler_runqueue_bind_private(scheduler_runqueue_t *queue, task_t *task)
{
    if (!task || !scheduler_runqueue_owned(queue) || !task_state_owned(task))
        return SCHED_RUNQ_NOT_HELD;
    if (!task_affinity_allows(&task->affinity,queue->slot) ||
        task->registry_registered || task->registry_references || task->reap_claimed ||
        task->runqueue_generation || task->queue_membership != TASK_QUEUE_NONE)
        return SCHED_RUNQ_MEMBER;
    task->runqueue_slot = queue->slot;
    task->runqueue_generation = 1;
    task->reservation_slot = TASK_CPU_SLOT_NONE;
    task->reservation_sequence = task->reservation_generation = 0;
    return SCHED_RUNQ_OK;
}

/* Q still has exactly one writer. Producers read three scalars without Q
 * only to exclude the exhausted tail. Ordinary operations stop at its start.
 * All wake admissions and wake insertions are serialized by S. The first
 * insertion beyond that point therefore closes new admissions before another
 * wake can reserve. At most STACK_TASK_SLOTS admitted tasks can remain. */
#define WAKE_GENERATION_LIMIT (UINT64_MAX - STACK_TASK_SLOTS)
#define WAKE_COUNT_LIMIT (UINT32_MAX - STACK_TASK_SLOTS)

static void publish_increment(uint64_t *counter)
{
    __atomic_store_n(counter, *counter + 1, __ATOMIC_RELEASE);
}

static void publish_count(uint32_t *counter, int change)
{
    __atomic_store_n(counter, *counter + change, __ATOMIC_RELEASE);
}

scheduler_runqueue_result_t scheduler_runqueue_enqueue(scheduler_runqueue_t *queue,
                                                        task_t *task, bool private_test)
{
    if (!task_owned(queue, task)) return SCHED_RUNQ_NOT_HELD;
    if (!task_affinity_allows(&task->affinity,queue->slot) ||
        !class_valid(task) || task->queue_membership != TASK_QUEUE_NONE ||
        task->list.next != &task->list || task->list.prev != &task->list ||
        task->on_cpu || task->state != TASK_READY || task->reap_claimed ||
        (task->flags & TASK_FLAG_IDLE) || (!private_test && !task->registry_registered))
        return SCHED_RUNQ_MEMBER;
    if (task->reservation_sequence) return SCHED_RUNQ_RESERVED;
    if (*count(queue, task) >= WAKE_COUNT_LIMIT || queue->generation >= WAKE_GENERATION_LIMIT ||
        queue->enqueued >= WAKE_GENERATION_LIMIT || task->runqueue_generation == UINT64_MAX)
        return SCHED_RUNQ_OVERFLOW;
    list_add_tail(&task->list, head(queue, task));
    if (task->task_class==TASK_CLASS_INTERACTIVE && task->affinity.restricted) {
        ++queue->restricted_interactive;
    }
    task->queue_membership = membership(task);
    publish_count(count(queue, task), 1); publish_increment(&queue->generation); publish_increment(&queue->enqueued); ++task->runqueue_generation;
    publish_classes(queue);
    return SCHED_RUNQ_OK;
}

scheduler_runqueue_result_t scheduler_runqueue_dequeue(scheduler_runqueue_t *queue, task_t *task)
{
    if (!task_owned(queue, task)) return SCHED_RUNQ_NOT_HELD;
    if (!class_valid(task) || task->queue_membership != membership(task) ||
        !linked(task) || !*count(queue, task) || task->on_cpu || task->state != TASK_READY)
        return SCHED_RUNQ_MEMBER;
    if (task->reservation_sequence) return SCHED_RUNQ_RESERVED;
    if (queue->generation >= WAKE_GENERATION_LIMIT || queue->dequeued == UINT64_MAX ||
        task->runqueue_generation == UINT64_MAX) return SCHED_RUNQ_OVERFLOW;
    list_del(&task->list); list_init(&task->list);
    if (task->task_class==TASK_CLASS_INTERACTIVE && task->affinity.restricted) {
        --queue->restricted_interactive;
    }
    task->queue_membership = TASK_QUEUE_NONE;
    publish_count(count(queue, task), -1); publish_increment(&queue->generation); ++queue->dequeued; ++task->runqueue_generation;
    publish_classes(queue);
    return SCHED_RUNQ_OK;
}

scheduler_runqueue_result_t scheduler_runqueue_move(scheduler_runqueue_t *source,
    scheduler_runqueue_t *destination, task_t *task)
{
    if (!task_owned(source, task) || !scheduler_runqueue_owned(destination))
        return SCHED_RUNQ_NOT_HELD;
    if (!class_valid(task) || task->queue_membership != membership(task) ||
        !linked(task) || !*count(source, task) || task->on_cpu || task->state != TASK_READY)
        return SCHED_RUNQ_MEMBER;
    if (task->reservation_sequence) return SCHED_RUNQ_RESERVED;
    if (!task_affinity_allows(&task->affinity,destination->slot) ||
        (task->flags & TASK_FLAG_IDLE) || task->reap_claimed || !task->registry_registered)
        return SCHED_RUNQ_MEMBER;
    if (source == destination) return SCHED_RUNQ_OK;
    if (source->slot == destination->slot) return SCHED_RUNQ_INVALID;
    if (*count(destination, task) >= WAKE_COUNT_LIMIT ||
        source->generation >= WAKE_GENERATION_LIMIT || destination->generation >= WAKE_GENERATION_LIMIT ||
        source->dequeued == UINT64_MAX || destination->enqueued >= WAKE_GENERATION_LIMIT ||
        source->moved_out == UINT64_MAX || destination->moved_in == UINT64_MAX ||
        task->runqueue_generation == UINT64_MAX) return SCHED_RUNQ_OVERFLOW;
    list_del(&task->list); list_add_tail(&task->list, head(destination, task));
    if (task->task_class==TASK_CLASS_INTERACTIVE && task->affinity.restricted) {
        --source->restricted_interactive;
        ++destination->restricted_interactive;
    }
    publish_count(count(source, task), -1); publish_count(count(destination, task), 1);
    publish_increment(&source->generation); publish_increment(&destination->generation);
    ++source->dequeued; publish_increment(&destination->enqueued);
    ++source->moved_out; ++destination->moved_in;
    task->runqueue_slot = destination->slot; ++task->runqueue_generation;
    publish_classes(source);
    publish_classes(destination);
    return SCHED_RUNQ_OK;
}

static scheduler_runqueue_result_t wake_preflight(scheduler_runqueue_t *source,
    scheduler_runqueue_t *destination, task_t *task, bool linked_wait)
{
    if (!ready(source) || !ready(destination) || !task || !task_state_owned(task) ||
        task->runqueue_slot != source->slot || !task->runqueue_generation ||
        (!linked_wait && !scheduler_runqueue_owned(destination)))
        return SCHED_RUNQ_NOT_HELD;
    if (!task_affinity_allows(&task->affinity,destination->slot) ||
        !class_valid(task) || (!linked_wait && task->on_cpu) || task->reap_claimed ||
        !task->registry_registered || (task->flags & TASK_FLAG_IDLE) ||
        (task->state!=TASK_BLOCKED && task->state!=TASK_SLEEPING) ||
        (task->queue_membership!=TASK_QUEUE_NONE &&
         !(linked_wait && task->queue_membership==TASK_QUEUE_WAIT)) ||
        (task->queue_membership==TASK_QUEUE_NONE &&
         (task->list.next!=&task->list || task->list.prev!=&task->list)))
        return SCHED_RUNQ_MEMBER;
    if (task->reservation_sequence) return SCHED_RUNQ_RESERVED;
    uint64_t tail = linked_wait ? STACK_TASK_SLOTS : 1u;
    if (__atomic_load_n(count(destination,task),__ATOMIC_ACQUIRE) > UINT32_MAX-tail ||
        __atomic_load_n(&destination->generation,__ATOMIC_ACQUIRE) > UINT64_MAX-tail ||
        __atomic_load_n(&destination->enqueued,__ATOMIC_ACQUIRE) > UINT64_MAX-tail ||
        task->runqueue_generation==UINT64_MAX)
        return SCHED_RUNQ_OVERFLOW;
    return SCHED_RUNQ_OK;
}

scheduler_runqueue_result_t scheduler_runqueue_wake_preflight(scheduler_runqueue_t *source,
    scheduler_runqueue_t *destination, task_t *task)
{
    return wake_preflight(source,destination,task,true);
}

scheduler_runqueue_result_t scheduler_runqueue_wake(scheduler_runqueue_t *source,
    scheduler_runqueue_t *destination, task_t *task)
{
    scheduler_runqueue_result_t status=wake_preflight(source,destination,task,false);
    if (status!=SCHED_RUNQ_OK) return status;
    /* No source queue entry exists. Queue migration counters count READY
     * removal/insertion pairs only; this is one new destination publication. */
    task->runqueue_slot=destination->slot;
    task->state=TASK_READY;
    list_add_tail(&task->list,head(destination,task));
    if (task->task_class==TASK_CLASS_INTERACTIVE && task->affinity.restricted) {
        ++destination->restricted_interactive;
    }
    task->queue_membership=membership(task);
    publish_count(count(destination,task), 1); publish_increment(&destination->generation);
    publish_increment(&destination->enqueued); ++task->runqueue_generation;
    publish_classes(destination);
    return SCHED_RUNQ_OK;
}

static bool reference_matches(const task_registry_reference_t *reference)
{
    return reference && reference->task && reference->handle.id &&
        reference->handle.id == reference->task->id && reference->handle.lifecycle_generation &&
        reference->handle.lifecycle_generation == reference->task->lifecycle_generation;
}

scheduler_runqueue_result_t scheduler_runqueue_reserve(scheduler_runqueue_t *queue,
    const task_registry_reference_t *reference, uint32_t target, uint64_t sequence)
{
    if (!scheduler_runqueue_owned(queue)) return SCHED_RUNQ_NOT_HELD;
    if (!reference_matches(reference) || target >= HOBBYOS_MAX_CPUS || !sequence ||
        target != __atomic_load_n(&queue->holder, __ATOMIC_ACQUIRE))
        return SCHED_RUNQ_INVALID;
    task_t *task = reference->task;
    if (!task_affinity_allows(&task->affinity,target) ||
        !task->runqueue_generation || task->runqueue_slot != queue->slot ||
        !class_valid(task) || task->queue_membership != membership(task) || !linked(task) ||
        task->state != TASK_READY || task->on_cpu || !task->registry_registered ||
        task->reap_claimed || (task->flags & TASK_FLAG_IDLE) || task->test_ready_hold)
        return SCHED_RUNQ_MEMBER;
    if (task->reservation_sequence) return SCHED_RUNQ_RESERVED;
    if (queue->reserved_count == UINT32_MAX || queue->generation >= WAKE_GENERATION_LIMIT ||
        queue->reservations == UINT64_MAX) return SCHED_RUNQ_OVERFLOW;
    task->reservation_slot = target;
    task->reservation_sequence = sequence;
    task->reservation_generation = task->runqueue_generation;
    ++queue->reserved_count; ++queue->reservations; publish_increment(&queue->generation);
    return SCHED_RUNQ_OK;
}

bool scheduler_runqueue_reserved(const scheduler_runqueue_t *queue, const task_t *task,
                                 uint32_t target, uint64_t sequence)
{
    return scheduler_runqueue_owned(queue) && task && sequence &&
        task_affinity_allows(&task->affinity,target) &&
        task->runqueue_slot == queue->slot && task->reservation_slot == target &&
        task->reservation_sequence == sequence &&
        task->reservation_generation == task->runqueue_generation;
}

scheduler_runqueue_result_t scheduler_runqueue_unreserve(scheduler_runqueue_t *queue,
    const task_registry_reference_t *reference, uint32_t target, uint64_t sequence, bool commit)
{
    if (!scheduler_runqueue_owned(queue)) return SCHED_RUNQ_NOT_HELD;
    if (!reference_matches(reference) ||
        !scheduler_runqueue_reserved(queue, reference->task, target, sequence) ||
        target != __atomic_load_n(&queue->holder, __ATOMIC_ACQUIRE) ||
        !queue->reserved_count) return SCHED_RUNQ_STALE;
    uint64_t *events = commit ? &queue->reservation_commits : &queue->reservation_cancels;
    if (*events == UINT64_MAX || queue->generation >= WAKE_GENERATION_LIMIT) return SCHED_RUNQ_OVERFLOW;
    task_t *task = reference->task;
    task->reservation_slot = TASK_CPU_SLOT_NONE;
    task->reservation_sequence = task->reservation_generation = 0;
    --queue->reserved_count; ++*events; publish_increment(&queue->generation);
    return SCHED_RUNQ_OK;
}
