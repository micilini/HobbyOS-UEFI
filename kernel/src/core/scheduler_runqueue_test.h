#ifndef HOBBYOS_SCHEDULER_RUNQUEUE_TEST_H
#define HOBBYOS_SCHEDULER_RUNQUEUE_TEST_H

#include "scheduler.h"

/* Bounded SELFTEST fixture; never linked into production. Both participants
 * exclude IRQs before either takes T/Q and release every T/Q before restoring
 * IRQs or admitting another round. The deadline is shared. */
#define SCHEDULER_QUEUE_TEST_ROUNDS 8u
typedef struct {
    uint32_t prepared[2], entered[2], completed[2], done[2], slot[2];
    uint32_t attempted[2], admitted[2], released[2], attempts[2], busy[2];
    uint32_t irq_ready[2];
    uint64_t generation_before[2], generation_after[2];
    task_handle_t identity[2];
    uint32_t operations[2], overlap[2], first_error, resources_ready;
    uint64_t setup_deadline_ns, deadline_ns;
} scheduler_queue_test_pair_t;

bool scheduler_queue_test_member(scheduler_queue_test_pair_t *pair, uint32_t member);
void scheduler_queue_test_error(scheduler_queue_test_pair_t *pair, uint32_t error);
int scheduler_runqueue_test_run(void);
int scheduler_runqueue_test_dump(void);

#endif
