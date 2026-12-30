#ifndef HOBBYOS_TASK_STATE_H
#define HOBBYOS_TASK_STATE_H

#include "task.h"

typedef enum {
    TASK_STATE_OK = 0, TASK_STATE_INVALID, TASK_STATE_STALE,
    TASK_STATE_CLOSED, TASK_STATE_BUSY, TASK_STATE_NOT_HELD,
    TASK_STATE_OVERFLOW, TASK_STATE_LIVE, TASK_STATE_BAD_TRANSFER
} task_state_result_t;

typedef struct {
    task_t *task;
    task_handle_t handle;
    uint64_t lease;
    uint32_t slot;
    uint8_t active, read_only;
} task_state_guard_t;

typedef enum {
    TASK_STATE_PAIR_EMPTY, TASK_STATE_PAIR_HELD,
    TASK_STATE_PAIR_TRANSFERRING, TASK_STATE_PAIR_FINISHED
} task_state_pair_stage_t;

typedef struct {
    task_state_guard_t guards[2];
    task_handle_t outgoing, incoming;
    uint64_t sequence;
    uint32_t count, slot, apic;
    task_state_pair_stage_t stage;
} task_state_pair_t;

typedef struct {
    task_handle_t outgoing;
    uint64_t previous_sequence;
    uint32_t slot, apic;
    uint8_t active;
} task_state_transfer_witness_t;

/* Internal scheduler interface. Init has private, identified storage; destroy
 * has an exclusive unpublished claim. Every acquisition already owns a
 * registry reference, current execution, or a proven scheduler reservation.
 * A handle comparison cannot make a dangling pointer safe. No callback may
 * retain these guards. All operations require local IF=0. */
task_state_result_t task_state_init(task_t *);
task_state_result_t task_state_destroy(task_t *);
task_state_result_t task_state_enter(task_t *, task_handle_t, bool,
                                     task_state_guard_t *);
/* Copy-only observations do not advance the mutation revision and cannot
 * authorize a transition or handoff. Lifetime must already be stabilized. */
task_state_result_t task_state_read_enter(task_t *, task_handle_t, bool,
                                         task_state_guard_t *);
task_state_result_t task_state_revision(const task_state_guard_t *, uint64_t *);
task_state_result_t task_state_leave(task_state_guard_t *);
bool task_state_held(const task_state_guard_t *);
/* The caller already protects lifetime. Used by internal transition assertions;
 * it is not an admission API and must not be polled to acquire a task. */
bool task_state_owned(const task_t *);
task_state_result_t task_state_pair_enter(task_t *, task_t *, bool,
                                          task_state_pair_t *);
/* The only reverse-order surface: an IRQ/deferred selector owns only S, makes
 * two ordered nonblocking attempts, and retains no partial result on refusal. */
task_state_result_t task_state_pair_try_selected(spinlock_t *, task_t *, task_t *,
                                                 task_state_pair_t *);
task_state_result_t task_state_pair_leave(task_state_pair_t *);
/* A synchronous scheduler departure may share its entry physical identity.
 * IF remains clear until transfer; the caller revalidates its local handoff
 * sequence before incrementing it. This token is single-use and contains no
 * live task or CPU-local pointer. Arrival still performs a fresh physical read. */
task_state_result_t task_state_transfer_observe(task_handle_t, uint64_t,
                                               task_state_transfer_witness_t *);
task_state_result_t task_state_transfer_begin_observed(task_state_pair_t *,
    task_t *, task_t *, uint64_t, task_state_transfer_witness_t *);
task_state_result_t task_state_transfer_begin(task_state_pair_t *, task_t *,
                                              task_t *, uint64_t);
task_state_result_t task_state_transfer_finish(task_state_pair_t *, task_t *,
                                               task_t *, uint64_t);

#endif
