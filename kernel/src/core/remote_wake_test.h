#ifndef HOBBYOS_REMOTE_WAKE_TEST_H
#define HOBBYOS_REMOTE_WAKE_TEST_H

#include "reschedule_ipi_test.h"

typedef struct {
    uint64_t generation, ready, received, decision;
    cpu_slot_t slot;
} remote_wake_receipt_t;

typedef struct {
    task_handle_t subject[2];
    uint64_t wait[2], deadline;
    uint32_t target, held, released, staged, returned, overlap, error;
    uint64_t lease, before, after;
    reschedule_publication_t sent[2];
} remote_wake_hold_t;

extern remote_wake_hold_t g_remote_hold;
bool scheduler_remote_test_hold(void);
bool scheduler_remote_test_current(remote_wake_receipt_t *out);
int scheduler_remote_test_run(void);

#endif
