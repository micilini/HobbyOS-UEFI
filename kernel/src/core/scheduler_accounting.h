#ifndef HOBBYOS_SCHEDULER_ACCOUNTING_H
#define HOBBYOS_SCHEDULER_ACCOUNTING_H

#include "task.h"
#include <stdbool.h>

#define SCHEDULER_ACCOUNTING_READ_ATTEMPTS 4u

typedef enum {
    SCHED_ACCOUNT_OK = 0,
    SCHED_ACCOUNT_INVALID,
    SCHED_ACCOUNT_NOT_READY,
    SCHED_ACCOUNT_IDENTITY,
    SCHED_ACCOUNT_REGRESSION,
    SCHED_ACCOUNT_OVERFLOW,
    SCHED_ACCOUNT_BUSY,
    SCHED_ACCOUNT_EXHAUSTED
} scheduler_accounting_result_t;

typedef struct {
    task_handle_t owner;
    uint64_t generation, start_ns, end_ns;
    uint64_t task_base_ns, cpu_base_ns, closed_task_ns;
    uint32_t slot;
    uint8_t active;
} scheduler_accounting_interval_t;

typedef struct {
    uint64_t generation, task_id, lifecycle;
    uint64_t start_ns, end_ns, last_ns, task_base_ns, cpu_base_ns;
    uint64_t task_total_ns, cpu_total_ns, events;
    uint64_t clock_regressions, overflows;
    uint32_t slot, active, first_error;
} scheduler_accounting_sample_t;

typedef struct {
    /* Only owner transitions under the owning runqueue lock modify this anchor.
     * Local tick publication never changes it. A global task snapshot may
     * project it while holding that runqueue lock, without a remote write. */
    scheduler_accounting_interval_t interval;
    /* Only the CPU writer accesses live/write_index. Readers serialize their
     * reader_index with reader_gate. The atomic front exchange transfers the
     * third buffer between those two owners. A reader never waits for a writer. */
    scheduler_accounting_sample_t live;
    scheduler_accounting_sample_t buffers[3];
    uint32_t front, write_index, reader_index, reader_gate, ready, first_error;
} scheduler_accounting_t;

/* Runtime writers require the owning CPU, stable identity and local IF=0.
 * They never acquire a lock. Bootstrap initializes before scheduler release;
 * switch/stop additionally hold the owning runqueue and task-state locks. A current
 * task's execution lifetime protects task_total until its physical handoff. */
scheduler_accounting_result_t scheduler_accounting_initialize(
    scheduler_accounting_t *state, uint32_t slot, task_handle_t owner,
    uint64_t task_base_ns, uint64_t now_ns);
scheduler_accounting_result_t scheduler_accounting_charge(
    scheduler_accounting_t *state, task_handle_t owner,
    uint64_t *task_total, uint64_t now_ns);
scheduler_accounting_result_t scheduler_accounting_switch(
    scheduler_accounting_t *state, task_handle_t outgoing,
    uint64_t *outgoing_total, task_handle_t incoming,
    uint64_t incoming_total, uint64_t now_ns);
scheduler_accounting_result_t scheduler_accounting_stop(
    scheduler_accounting_t *state, task_handle_t owner,
    uint64_t *task_total, uint64_t now_ns);

/* No task pointer is exported. Four bounded attempts to acquire the reader
 * role, then one completed payload copy. Kernel callers serialize that short
 * role with the owning runqueue lock. Acquire/release index exchanges
 * transfer exclusive buffer ownership in both directions; no data race or
 * retry over a writer's partially stored payload is permitted. */
scheduler_accounting_result_t scheduler_accounting_read(
    scheduler_accounting_t *state, scheduler_accounting_sample_t *out);

/* Caller holds the owning runqueue lock, which fixes interval ownership/anchors.
 * Tick writers remain free to update their separate published counters. */
scheduler_accounting_result_t scheduler_accounting_project(
    const scheduler_accounting_t *state, task_handle_t owner,
    uint64_t sample_ns, uint64_t *out);
/* Project a previously protected, immutable anchor copy. The collector must
 * validate its ownership revision at the common sample timestamp. */
scheduler_accounting_result_t scheduler_accounting_project_interval(
    const scheduler_accounting_interval_t *, task_handle_t, uint64_t, uint64_t *);

#endif
