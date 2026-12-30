#ifndef HOBBYOS_SCHEDULER_RUNQUEUE_H
#define HOBBYOS_SCHEDULER_RUNQUEUE_H

#include "task.h"
#include "task_registry.h"
#include "task_state.h"
#include "../smp/cpu_limits.h"

typedef enum {
    SCHED_RUNQ_OK, SCHED_RUNQ_INVALID, SCHED_RUNQ_NOT_HELD, SCHED_RUNQ_BUSY,
    SCHED_RUNQ_STALE, SCHED_RUNQ_MEMBER, SCHED_RUNQ_RESERVED, SCHED_RUNQ_OVERFLOW
} scheduler_runqueue_result_t;

typedef struct {
    spinlock_t lock;
    struct list_head interactive, normal;
    uint64_t generation, lease;
    uint64_t enqueued, dequeued, moved_in, moved_out;
    uint64_t reservations, reservation_commits, reservation_cancels;
    uint32_t slot, holder, interactive_count, normal_count, reserved_count;
    /* Immutable permission at enqueue. Q alone protects this count. */
    uint32_t restricted_interactive;
    uint8_t initialized, class_hint;
#ifdef HOBBYOS_SELFTEST
    uint8_t test_owner_only;
#endif
} scheduler_runqueue_t;

typedef struct {
    scheduler_runqueue_t *queue;
    uint64_t lease;
    uint32_t slot, holder;
    uint8_t active;
} scheduler_runqueue_guard_t;

typedef struct {
    scheduler_runqueue_guard_t guards[2];
    uint32_t count;
} scheduler_runqueue_pair_t;

/* Permanent storage, initialized once before boot admission. All acquisitions
 * require local IF=0 and preserve it. Two queues use immutable slot order.
 * Failure preserves output and releases every partial acquisition. */
scheduler_runqueue_result_t scheduler_runqueue_init(scheduler_runqueue_t *, uint32_t);
scheduler_runqueue_result_t scheduler_runqueue_enter(scheduler_runqueue_t *, bool,
                                                     scheduler_runqueue_guard_t *);
scheduler_runqueue_result_t scheduler_runqueue_leave(scheduler_runqueue_guard_t *);
bool scheduler_runqueue_owned(const scheduler_runqueue_t *);
/* Atomic availability hint only: no list or task access is authorized. A
 * selected queue is still locked and revalidated; class admission remains
 * coordinated separately. A concurrent empty-to-ready transition may be
 * found by the next bounded tick scan. Failure preserves output. */
scheduler_runqueue_result_t scheduler_runqueue_class_hint(const scheduler_runqueue_t *,
                                                         int, bool *);
scheduler_runqueue_result_t scheduler_runqueue_pair_enter(scheduler_runqueue_t *,
    scheduler_runqueue_t *, bool, scheduler_runqueue_pair_t *);
scheduler_runqueue_result_t scheduler_runqueue_pair_leave(scheduler_runqueue_pair_t *);
/* The selector holds only one local queue, or its slot-ordered pair with the
 * source. This closed reverse-order surface never waits for a task ticket. */
task_state_result_t scheduler_runqueue_try_tasks(const scheduler_runqueue_pair_t *,
    scheduler_runqueue_t *, task_t *, task_t *, task_state_pair_t *);

/* Callers stabilize task storage before touching it. Mutations additionally
 * own T, followed by the affected Q instances. These routines neither allocate
 * nor acquire global coordination. Class admission is a separate transaction. */
scheduler_runqueue_result_t scheduler_runqueue_bind_private(scheduler_runqueue_t *, task_t *);
scheduler_runqueue_result_t scheduler_runqueue_enqueue(scheduler_runqueue_t *, task_t *, bool);
scheduler_runqueue_result_t scheduler_runqueue_dequeue(scheduler_runqueue_t *, task_t *);
scheduler_runqueue_result_t scheduler_runqueue_move(scheduler_runqueue_t *,
    scheduler_runqueue_t *, task_t *);
/* Publish an off-CPU, unlinked blocked task exactly once. T and destination Q
 * are required. No source link exists. All refusal checks precede changes to state or membership. */
scheduler_runqueue_result_t scheduler_runqueue_wake(scheduler_runqueue_t *,
    scheduler_runqueue_t *, task_t *);
/* Read-only admission before withdrawing a wait. The caller retains T and
 * S. No runqueue link is accessed. A departure may still be on CPU. */
scheduler_runqueue_result_t scheduler_runqueue_wake_preflight(scheduler_runqueue_t *,
    scheduler_runqueue_t *, task_t *);

/* Reserve under Q with an already acquired synchronous reference. Membership
 * stays on its source queue; reservation is not execution or class admission.
 * No reference is copied into a future callback by these operations. */
scheduler_runqueue_result_t scheduler_runqueue_reserve(scheduler_runqueue_t *,
    const task_registry_reference_t *, uint32_t, uint64_t);
scheduler_runqueue_result_t scheduler_runqueue_unreserve(scheduler_runqueue_t *,
    const task_registry_reference_t *, uint32_t, uint64_t, bool);
bool scheduler_runqueue_reserved(const scheduler_runqueue_t *, const task_t *,
                                 uint32_t, uint64_t);

#endif
