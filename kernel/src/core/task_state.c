#include "task_state.h"
#include "preempt.h"
#include "../smp/cpu_local.h"
#include "../apic/lapic.h"

static bool handle_matches(task_handle_t handle, const task_t *task)
{
    return task && handle.id && handle.lifecycle_generation &&
        handle.id == task->id && handle.lifecycle_generation == task->lifecycle_generation;
}

static task_handle_t identity(const task_t *task)
{
    return (task_handle_t){task->id, task->lifecycle_generation};
}

static bool before(const task_t *a, const task_t *b)
{
    return a->id < b->id || (a->id == b->id &&
                            a->lifecycle_generation < b->lifecycle_generation);
}

task_state_result_t task_state_init(task_t *task)
{
    if (!task || irq_is_enabled() || !task->id || !task->lifecycle_generation)
        return TASK_STATE_INVALID;
    if (__atomic_load_n(&task->state_lock_ready, __ATOMIC_ACQUIRE) ||
        task->registry_registered || task->registry_references || task->reap_claimed ||
        !spinlock_quiescent(&task->state_lock))
        return TASK_STATE_LIVE;
    spinlock_init_named(&task->state_lock, LOCK_CLASS_TASK_STATE);
#if HOBBYOS_LOCK_VALIDATOR
    lock_validator_task_identity(&task->state_lock, task->id, task->lifecycle_generation);
#endif
    task->state_lock_lifecycle = task->lifecycle_generation;
    task->state_lock_lease = 0;
    task->state_revision = 0;
    task->state_lock_read_only = 0;
    __atomic_store_n(&task->state_lock_owner, TASK_CPU_SLOT_NONE, __ATOMIC_RELAXED);
    __atomic_store_n(&task->state_lock_ready, 1, __ATOMIC_RELEASE);
    return TASK_STATE_OK;
}

task_state_result_t task_state_destroy(task_t *task)
{
    if (!task || irq_is_enabled()) return TASK_STATE_INVALID;
    if (!__atomic_load_n(&task->state_lock_ready, __ATOMIC_ACQUIRE))
        return TASK_STATE_CLOSED;
    if (task->registry_registered || task->registry_references || task->on_cpu ||
        task->queue_membership != TASK_QUEUE_NONE || task->wait_active ||
        task->task_wake_timer_refs || task->deferred_ready ||
        task->wake_intent.stage!=TASK_WAKE_INTENT_NONE)
        return TASK_STATE_LIVE;
    if (!spinlock_quiescent(&task->state_lock) ||
        __atomic_load_n(&task->state_lock_owner, __ATOMIC_ACQUIRE) != TASK_CPU_SLOT_NONE)
        return TASK_STATE_BUSY;
    lock_validator_retire(&task->state_lock);
    __atomic_store_n(&task->state_lock_ready, 0, __ATOMIC_RELEASE);
    return TASK_STATE_OK;
}

static task_state_result_t acquire(task_t *task, task_handle_t handle,
    bool try_only, bool read_only, task_state_guard_t *out)
{
    cpu_slot_t slot;
    if (!task || !out || irq_is_enabled() || !cpu_local_current_slot(&slot) ||
        slot >= HOBBYOS_MAX_CPUS) return TASK_STATE_INVALID;
    if (!handle_matches(handle, task)) return TASK_STATE_STALE;
    if (task->reap_claimed ||
        !__atomic_load_n(&task->state_lock_ready, __ATOMIC_ACQUIRE) ||
        task->state_lock_lifecycle != handle.lifecycle_generation)
        return TASK_STATE_CLOSED;
    if (try_only) {
        if (!spin_trylock(&task->state_lock)) return TASK_STATE_BUSY;
    } else spin_lock(&task->state_lock);
    if (task->state_lock_lease == UINT64_MAX ||
        (!read_only && task->state_revision == UINT64_MAX)) {
        spin_unlock(&task->state_lock);
        return TASK_STATE_OVERFLOW;
    }
    uint64_t lease = task->state_lock_lease + 1;
    if (!read_only) ++task->state_revision;
    task->state_lock_read_only = read_only;
    __atomic_store_n(&task->state_lock_lease, lease, __ATOMIC_RELEASE);
    __atomic_store_n(&task->state_lock_owner, slot, __ATOMIC_RELEASE);
    *out = (task_state_guard_t){task, handle, lease, slot, 1, read_only};
    return TASK_STATE_OK;
}

task_state_result_t task_state_enter(task_t *task, task_handle_t handle,
    bool try_only, task_state_guard_t *out)
{
    return acquire(task, handle, try_only, false, out);
}

task_state_result_t task_state_read_enter(task_t *task, task_handle_t handle,
    bool try_only, task_state_guard_t *out)
{
    return acquire(task, handle, try_only, true, out);
}

bool task_state_held(const task_state_guard_t *guard)
{
    cpu_slot_t slot;
    return guard && guard->active && guard->lease && !irq_is_enabled() &&
        preempt_count() && cpu_local_current_slot(&slot) && slot == guard->slot &&
        handle_matches(guard->handle, guard->task) &&
        __atomic_load_n(&guard->task->state_lock_ready, __ATOMIC_ACQUIRE) &&
        spinlock_owned(&guard->task->state_lock) &&
        __atomic_load_n(&guard->task->state_lock_owner, __ATOMIC_ACQUIRE) == slot &&
        __atomic_load_n(&guard->task->state_lock_lease, __ATOMIC_ACQUIRE) == guard->lease &&
        guard->task->state_lock_read_only == guard->read_only;
}

bool task_state_owned(const task_t *task)
{
    cpu_slot_t slot;
    return task && !irq_is_enabled() && preempt_count() &&
        cpu_local_current_slot(&slot) &&
        __atomic_load_n(&task->state_lock_ready, __ATOMIC_ACQUIRE) &&
        task->state_lock_lifecycle == task->lifecycle_generation &&
        __atomic_load_n(&task->state_lock_owner, __ATOMIC_ACQUIRE) == slot &&
        spinlock_owned(&task->state_lock) &&
        !task->state_lock_read_only;
}

task_state_result_t task_state_revision(const task_state_guard_t *guard, uint64_t *out)
{
    if (!out) return TASK_STATE_INVALID;
    if (!task_state_held(guard)) return TASK_STATE_NOT_HELD;
    *out = guard->task->state_revision;
    return TASK_STATE_OK;
}

task_state_result_t task_state_leave(task_state_guard_t *guard)
{
    if (!task_state_held(guard)) return TASK_STATE_NOT_HELD;
    task_t *task = guard->task;
    *guard = (task_state_guard_t){0};
    task->state_lock_read_only = 0;
    __atomic_store_n(&task->state_lock_owner, TASK_CPU_SLOT_NONE, __ATOMIC_RELEASE);
    spin_unlock(&task->state_lock);
    return TASK_STATE_OK;
}

task_state_result_t task_state_pair_enter(task_t *first, task_t *second,
                                          bool try_only, task_state_pair_t *out)
{
    if (!out || !first || !second) return TASK_STATE_INVALID;
    if (first != second && first->id == second->id &&
        first->lifecycle_generation == second->lifecycle_generation)
        return TASK_STATE_STALE;
    if (before(second, first)) {
        task_t *swap = first; first = second; second = swap;
    }
    task_state_pair_t pair = {0};
    task_state_result_t result = task_state_enter(first, identity(first),
                                                  try_only, &pair.guards[0]);
    if (result != TASK_STATE_OK) return result;
    pair.count = 1;
    if (second != first) {
        result = task_state_enter(second, identity(second), try_only, &pair.guards[1]);
        if (result != TASK_STATE_OK) {
            task_state_result_t released = task_state_leave(&pair.guards[0]);
            return released == TASK_STATE_OK ? result : released;
        }
        pair.count = 2;
    }
    pair.slot = pair.guards[0].slot;
    pair.stage = TASK_STATE_PAIR_HELD;
    *out = pair;
    return TASK_STATE_OK;
}

static bool pair_held(const task_state_pair_t *pair)
{
    if (!pair || !pair->count || pair->count > 2 ||
        !task_state_held(&pair->guards[0]) || pair->guards[0].read_only ||
        pair->guards[0].slot != pair->slot)
        return false;
    if (pair->count == 2 && (!task_state_held(&pair->guards[1]) ||
        pair->guards[1].read_only || pair->guards[1].slot != pair->slot ||
        !before(pair->guards[0].task, pair->guards[1].task))) return false;
    return true;
}

task_state_result_t task_state_pair_try_selected(spinlock_t *queue,
    task_t *first, task_t *second, task_state_pair_t *out)
{
    if (!queue || !first || !second || !out || irq_is_enabled() || preempt_count()!=1u ||
        !spinlock_owned(queue))
        return TASK_STATE_INVALID;
    lock_validator_task_try_begin(queue, &first->state_lock, &second->state_lock);
    task_state_result_t result = task_state_pair_enter(first, second, true, out);
    lock_validator_task_try_end(queue);
    return result;
}

task_state_result_t task_state_pair_leave(task_state_pair_t *pair)
{
    if (!pair_held(pair) || (pair->stage != TASK_STATE_PAIR_HELD &&
                             pair->stage != TASK_STATE_PAIR_FINISHED))
        return TASK_STATE_NOT_HELD;
    for (uint32_t i = pair->count; i; --i) {
        task_state_result_t result = task_state_leave(&pair->guards[i-1]);
        if (result != TASK_STATE_OK) return result;
    }
    *pair = (task_state_pair_t){0};
    return TASK_STATE_OK;
}

static bool pair_members(const task_state_pair_t *pair, task_t *outgoing, task_t *incoming)
{
    return outgoing && incoming && outgoing != incoming && pair->count == 2 &&
        ((pair->guards[0].task == outgoing && pair->guards[1].task == incoming) ||
         (pair->guards[1].task == outgoing && pair->guards[0].task == incoming));
}

static bool transfer_ready(const task_state_pair_t *pair,
    task_t *outgoing, task_t *incoming, uint64_t sequence)
{
    return pair_held(pair) && pair->stage == TASK_STATE_PAIR_HELD && sequence &&
        pair_members(pair, outgoing, incoming) && preempt_count() == pair->count + 1u;
}

static void transfer_publish(task_state_pair_t *pair, task_t *outgoing,
    task_t *incoming, uint64_t sequence, uint32_t apic)
{
    pair->outgoing = identity(outgoing);
    pair->incoming = identity(incoming);
    pair->sequence = sequence;
    pair->apic = apic;
    pair->stage = TASK_STATE_PAIR_TRANSFERRING;
}

task_state_result_t task_state_transfer_observe(task_handle_t outgoing,
    uint64_t previous_sequence, task_state_transfer_witness_t *out)
{
    cpu_slot_t slot;
    if (!out || !outgoing.id || !outgoing.lifecycle_generation ||
        previous_sequence == UINT64_MAX || irq_is_enabled() || preempt_count() ||
        !cpu_local_current_slot(&slot)) return TASK_STATE_INVALID;
    uint32_t apic = lapic_get_id();
    if (apic != cpu_local_apic_raw()) return TASK_STATE_BAD_TRANSFER;
    *out = (task_state_transfer_witness_t){.outgoing=outgoing,
        .previous_sequence=previous_sequence, .slot=slot, .apic=apic, .active=1};
    return TASK_STATE_OK;
}

task_state_result_t task_state_transfer_begin_observed(task_state_pair_t *pair,
    task_t *outgoing, task_t *incoming, uint64_t sequence,
    task_state_transfer_witness_t *witness)
{
    if (!transfer_ready(pair,outgoing,incoming,sequence) || !witness ||
        witness->active != 1 || witness->previous_sequence == UINT64_MAX ||
        sequence != witness->previous_sequence + 1u || witness->slot != pair->slot ||
        witness->slot != cpu_local_slot_raw() || witness->apic != cpu_local_apic_raw() ||
        !handle_matches(witness->outgoing,outgoing)) return TASK_STATE_BAD_TRANSFER;
    transfer_publish(pair,outgoing,incoming,sequence,witness->apic);
    witness->active = 0;
    return TASK_STATE_OK;
}

task_state_result_t task_state_transfer_begin(task_state_pair_t *pair,
    task_t *outgoing, task_t *incoming, uint64_t sequence)
{
    if (!transfer_ready(pair,outgoing,incoming,sequence)) return TASK_STATE_BAD_TRANSFER;
    transfer_publish(pair,outgoing,incoming,sequence,lapic_get_id());
    return TASK_STATE_OK;
}

task_state_result_t task_state_transfer_finish(task_state_pair_t *pair,
    task_t *outgoing, task_t *incoming, uint64_t sequence)
{
    if (!pair_held(pair) || pair->stage != TASK_STATE_PAIR_TRANSFERRING ||
        !pair_members(pair, outgoing, incoming) || !sequence || sequence != pair->sequence ||
        pair->apic != lapic_get_id() || !handle_matches(pair->outgoing, outgoing) ||
        !handle_matches(pair->incoming, incoming) || preempt_count() != pair->count + 1u)
        return TASK_STATE_BAD_TRANSFER;
    pair->stage = TASK_STATE_PAIR_FINISHED;
    return TASK_STATE_OK;
}
