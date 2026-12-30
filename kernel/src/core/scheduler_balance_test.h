#ifndef HOBBYOS_SCHEDULER_BALANCE_TEST_H
#define HOBBYOS_SCHEDULER_BALANCE_TEST_H
#include "task.h"
#include "../smp/smp_topology.h"

/* A single command owns the permanent copy buffer. No pointers to subjects
 * survive a sample. The S owner publishes each event before returning. */
enum { TRANSFER_LIMIT=16, WAKE_TRIALS=2, REFUSAL_SAMPLE_LIMIT=32 };
typedef struct {
    task_handle_t task;
    uint64_t before, after, time;
    uint32_t from, to, source_load, target_load, tier, due, window, occupied;
} balance_transfer_t;

typedef struct {
    task_handle_t owner;
    uint64_t wait, cell, consumed;
    uint32_t last, waker, target, level, offered, published, deliveries;
} balance_wake_t;

typedef struct {
    cpu_slot_t donor, receiver;
    uint32_t window, moves, stable, denial, refusals, excluded, global;
    task_handle_t normal;
    balance_transfer_t events[TRANSFER_LIMIT];
    balance_wake_t wake[WAKE_TRIALS];
    uint32_t wake_index, hypothetical;
    uint32_t arrived, held, released, busy, before_due, after_due, busy_slot;
    uint32_t samples, local_busy;
    uint64_t generation, preserved;
    uint32_t refs, remaining;
} balance_trace_t;

extern balance_trace_t g_balance_trace;
bool scheduler_load_refuse(task_handle_t owner);
bool scheduler_load_contend(void);
bool scheduler_load_offer(cpu_slot_t slot);
void scheduler_load_watch(uint32_t index,task_handle_t owner);
int scheduler_load_test_run(void);
#endif
