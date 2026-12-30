#ifndef HOBBYOS_SCHEDULER_SELECTION_H
#define HOBBYOS_SCHEDULER_SELECTION_H

#include "task.h"
#include "../smp/cpu_limits.h"

typedef enum {
    SCHED_SELECT_INTERACTIVE, SCHED_SELECT_NORMAL, SCHED_SELECT_IDLE,
    SCHED_SELECT_RANKS
} scheduler_selection_rank_t;
typedef enum {
    SCHED_SELECT_OK, SCHED_SELECT_KEEP, SCHED_SELECT_INVALID,
    SCHED_SELECT_STALE, SCHED_SELECT_OVERFLOW, SCHED_SELECT_EXHAUSTED
} scheduler_selection_result_t;
typedef struct {
    task_t *candidate;
    task_handle_t owner, selected;
    uint64_t sequence;
    uint64_t source_generation, membership_generation;
    uint32_t source_slot;
    uint32_t slot, apic, acquisitions;
    scheduler_selection_rank_t rank;
    uint8_t active;
} scheduler_selection_t;

/* The selecting CPU's Q owns the descriptor. The source Q additionally owns
 * the task's membership reservation. Source generation is a diagnostic anchor;
 * unrelated changes on that queue do not invalidate the task placement version.
 * A synchronous reference protects the candidate while Q is released for T.
 * Reservations remain eligible pending work, not physical execution. */
scheduler_selection_result_t scheduler_selection_begin(scheduler_selection_t *,
    task_handle_t, uint32_t, uint32_t, task_t *, scheduler_selection_rank_t);
scheduler_selection_result_t scheduler_selection_promote(scheduler_selection_t *,
    task_t *, scheduler_selection_rank_t);
bool scheduler_selection_matches(const scheduler_selection_t *, task_handle_t,
    uint32_t, uint32_t, task_t *);
scheduler_selection_result_t scheduler_selection_end(scheduler_selection_t *,
    task_handle_t, uint32_t, uint32_t, uint64_t);
bool scheduler_selection_candidate_valid(const task_t *, scheduler_selection_rank_t);

#endif
