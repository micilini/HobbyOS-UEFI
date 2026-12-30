#ifndef HOBBYOS_TASK_OBSERVATION_CUT_H
#define HOBBYOS_TASK_OBSERVATION_CUT_H

#include "task_observation.h"

typedef struct {
    task_handle_t handle;
    uint32_t index;
} task_observation_member_t;

typedef struct {
    task_observation_row_t row;
    task_observation_status_t status;
    uint8_t ready;
} task_observation_saved_t;

/* Permanent storage. Admission protects configuration; each saved row is
 * protected by its task's existing T/Q. No task pointer is retained here. */
typedef struct {
    uint32_t busy, users, count;
    uint64_t sequence, active, sample_ns;
    task_observation_member_t members[TASK_OBSERVATION_CAPACITY];
    task_observation_saved_t saved[TASK_OBSERVATION_CAPACITY];
} task_observation_cut_t;

typedef task_observation_status_t (*task_observation_fill_t)(
    task_observation_row_t *, void *);

task_observation_status_t task_observation_cut_prepare(task_observation_cut_t *,
    const task_registry_reference_t *, uint32_t, uint64_t *);
/* The caller excludes every public state writer during activation only. */
task_observation_status_t task_observation_cut_activate(task_observation_cut_t *,
    uint64_t, uint64_t);
/* Called before mutation with the subject's lifetime and T/Q already held.
 * A reader uses the same protection to save an unchanged row lazily. */
task_observation_status_t task_observation_cut_preserve(task_observation_cut_t *,
    task_handle_t, task_observation_fill_t, void *);
task_observation_status_t task_observation_cut_read(task_observation_cut_t *,
    uint64_t, task_handle_t, task_observation_row_t *);
task_observation_status_t task_observation_cut_finish(task_observation_cut_t *, uint64_t);

#ifdef HOBBYOS_OBSERVATION_CUT_HOST_TEST
/* Hosted scheduling seam, absent from every kernel build role. Atomics and
 * storage publication remain the actual implementation under test. */
void task_observation_cut_test_admission(void);
#endif

#endif
