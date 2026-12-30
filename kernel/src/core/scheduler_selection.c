#include "scheduler_selection.h"

static bool equal(task_handle_t a, task_handle_t b)
{
    return a.id && a.lifecycle_generation && a.id == b.id &&
        a.lifecycle_generation == b.lifecycle_generation;
}

static task_handle_t identity(const task_t *task)
{
    return (task_handle_t){task->id,task->lifecycle_generation};
}

bool scheduler_selection_candidate_valid(const task_t *task,
    scheduler_selection_rank_t rank)
{
    if ((unsigned)rank >= SCHED_SELECT_RANKS || !task || !task->id || !task->lifecycle_generation ||
        !task->registry_registered || task->reap_claimed ||
        !__atomic_load_n(&task->state_lock_ready,__ATOMIC_ACQUIRE) ||
        task->state_lock_lifecycle != task->lifecycle_generation)
        return false;
    if (rank == SCHED_SELECT_IDLE)
        return (task->flags & TASK_FLAG_IDLE) && task->queue_membership == TASK_QUEUE_NONE &&
            ((task->state == TASK_READY && !task->on_cpu) ||
             (task->state == TASK_RUNNING && task->on_cpu));
    task_queue_membership_t queue = rank == SCHED_SELECT_INTERACTIVE ?
        TASK_QUEUE_RUNQ_INTERACTIVE : TASK_QUEUE_RUNQ_NORMAL;
    int task_class = rank == SCHED_SELECT_INTERACTIVE ? TASK_CLASS_INTERACTIVE : TASK_CLASS_NORMAL;
    return rank < SCHED_SELECT_IDLE && !(task->flags & TASK_FLAG_IDLE) &&
        !task->on_cpu && task->state == TASK_READY && !task->test_ready_hold &&
        task->task_class == task_class && task->queue_membership == queue;
}

scheduler_selection_result_t scheduler_selection_begin(scheduler_selection_t *state,
    task_handle_t owner, uint32_t slot, uint32_t apic, task_t *candidate,
    scheduler_selection_rank_t rank)
{
    if (!state || state->active || !owner.id || !owner.lifecycle_generation ||
        slot >= HOBBYOS_MAX_CPUS || !scheduler_selection_candidate_valid(candidate,rank) ||
        !task_affinity_allows(&candidate->affinity,slot) ||
        (rank == SCHED_SELECT_IDLE && (candidate->last_cpu_slot != slot ||
         (candidate->on_cpu && (candidate->current_cpu_slot != slot ||
                               !equal(owner,identity(candidate)))))))
        return SCHED_SELECT_INVALID;
    if (state->sequence == UINT64_MAX) return SCHED_SELECT_OVERFLOW;
    *state = (scheduler_selection_t){.candidate=candidate,.owner=owner,
        .selected=identity(candidate),.sequence=state->sequence+1,
        .slot=slot,.apic=apic,.acquisitions=1,.rank=rank,.active=1};
    return SCHED_SELECT_OK;
}

scheduler_selection_result_t scheduler_selection_promote(scheduler_selection_t *state,
    task_t *candidate, scheduler_selection_rank_t rank)
{
    if (!state || !state->active || !state->acquisitions ||
        state->rank >= SCHED_SELECT_RANKS || !scheduler_selection_candidate_valid(candidate,rank) ||
        !task_affinity_allows(&candidate->affinity,state->slot))
        return SCHED_SELECT_INVALID;
    if (rank >= state->rank) return SCHED_SELECT_KEEP;
    if (state->acquisitions >= SCHED_SELECT_RANKS) return SCHED_SELECT_EXHAUSTED;
    state->candidate=candidate;
    state->selected=identity(candidate);
    state->rank=rank;
    ++state->acquisitions;
    return SCHED_SELECT_OK;
}

bool scheduler_selection_matches(const scheduler_selection_t *state,
    task_handle_t owner, uint32_t slot, uint32_t apic, task_t *candidate)
{
    return state && state->active && state->sequence && state->acquisitions &&
        state->acquisitions <= SCHED_SELECT_RANKS && equal(state->owner,owner) &&
        state->slot == slot && state->apic == apic && candidate &&
        state->candidate == candidate && equal(state->selected,identity(candidate)) &&
        scheduler_selection_candidate_valid(candidate,state->rank) &&
        task_affinity_allows(&candidate->affinity,slot) &&
        (state->rank != SCHED_SELECT_IDLE || (candidate->last_cpu_slot == slot &&
         (!candidate->on_cpu || (candidate->current_cpu_slot == slot &&
                                equal(owner,identity(candidate))))));
}

scheduler_selection_result_t scheduler_selection_end(scheduler_selection_t *state,
    task_handle_t owner, uint32_t slot, uint32_t apic, uint64_t sequence)
{
    if (!state || !state->active || !sequence || state->sequence != sequence ||
        !equal(state->owner,owner) || state->slot != slot || state->apic != apic)
        return SCHED_SELECT_STALE;
    uint64_t retained=state->sequence;
    *state=(scheduler_selection_t){.sequence=retained};
    return SCHED_SELECT_OK;
}
