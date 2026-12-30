#ifndef HOBBYOS_TASK_OBSERVATION_H
#define HOBBYOS_TASK_OBSERVATION_H

#include "scheduler.h"
#include "scheduler_accounting.h"
#include "task_registry.h"

#define TASK_OBSERVATION_ATTEMPTS 4u
#define TASK_OBSERVATION_CAPACITY (STACK_TASK_SLOTS + HOBBYOS_MAX_CPUS)

typedef enum {
    TASK_OBSERVE_CAPTURE, TASK_OBSERVE_COPY, TASK_OBSERVE_SAMPLE,
    TASK_OBSERVE_VALIDATE, TASK_OBSERVE_MEMBERSHIP, TASK_OBSERVE_PROJECT,
    TASK_OBSERVE_RELEASE
} task_observation_stage_t;

typedef struct {
    task_snapshot_t value;
    scheduler_accounting_interval_t interval;
    uint64_t revision;
    uint8_t has_interval;
} task_observation_row_t;

typedef struct {
    task_observation_status_t status, first_status;
    task_observation_stage_t first_stage;
    task_handle_t first_task;
    uint32_t attempts;
    task_registry_capture_t registry;
    uint64_t sample_ns;
} task_observation_result_t;

/* Copy supplies a protected row; validation certifies either an unchanged
 * revision or the row's retained cut epoch. Neither consumes the synchronous
 * reference or writes a remote accounting baseline. The common-cut scheduler
 * source saves/reads rows under T/Q and reads names under R. sample executes
 * without task/queue/registry locks and returns that protocol's timestamp. */
typedef struct {
    task_observation_status_t (*copy)(const task_registry_reference_t *,
                                      task_observation_row_t *, void *);
    task_observation_status_t (*validate)(const task_registry_reference_t *,
                                          const task_observation_row_t *, void *);
    uint64_t (*sample)(void *);
    void *context;
} task_observation_source_t;

typedef struct {
    task_observation_status_t (*begin)(const task_registry_reference_t *, uint32_t, void *);
    task_observation_status_t (*end)(void *);
    void *context;
} task_observation_boundary_t;

/* Workspace and output are separate caller-owned storage, allocated outside
 * spinlocks. A whole successful page is published once. Every failed attempt
 * drops its references; only CHANGED/BUSY may retry, at most four times. */
task_observation_result_t task_observation_collect(const task_observation_source_t *,
    task_registry_reference_t *, task_observation_row_t *, uint32_t,
    task_snapshot_t *, uint32_t, uint32_t);

/* A successful boundary begins before copying and ends before releasing any
 * references, on every exit. Its source supplies rows from that common cut. */
task_observation_result_t task_observation_collect_at_cut(const task_observation_source_t *,
    const task_observation_boundary_t *, task_registry_reference_t *,
    task_observation_row_t *, uint32_t, task_snapshot_t *, uint32_t, uint32_t);

#endif
