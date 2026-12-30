#ifndef HOBBYOS_RESCHEDULE_IPI_TEST_H
#define HOBBYOS_RESCHEDULE_IPI_TEST_H

#include "reschedule_ipi.h"
#include "task.h"

typedef struct {
    task_handle_t task;
    uint64_t wait_generation, wake_sequence, cell_generation;
    uint32_t cell;
    cpu_slot_t source;
    reschedule_notice_t notice;
} reschedule_publication_t;

bool scheduler_ipi_test_publication(cpu_slot_t slot, reschedule_publication_t *out);
void scheduler_ipi_test_idle(void);
void scheduler_ipi_test_rescue_irq(void);
int scheduler_ipi_test_run(void);
int scheduler_class_test_run(void);
int scheduler_idle_test_run(void);
bool scheduler_idle_test_hold(void);

/* The target alone writes after the release of target_plus_one. All fields
 * are copies. No queue pointer or task lifetime crosses an observation. */
typedef struct {
    uint32_t target_plus_one, measuring, attempts, quiet;
    uint32_t source, local_count, ready, budget, remaining, pass;
    uint64_t previous, membership, moved, assigned, finished, detached;
    task_handle_t idle, selected, arrived;
} idle_pull_observation_t;
extern idle_pull_observation_t g_idle_pull_observation;
uint64_t scheduler_class_test_settled(void);

#endif
