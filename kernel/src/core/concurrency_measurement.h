#ifndef HOBBYOS_CONCURRENCY_MEASUREMENT_H
#define HOBBYOS_CONCURRENCY_MEASUREMENT_H

#include <stdbool.h>
#include <stdint.h>
#include "task.h"
#include "../smp/cpu_limits.h"

#define CONCURRENCY_WORKER_CAPACITY (4u * HOBBYOS_MAX_CPUS)
#if defined(HOBBYOS_MEASUREMENT_PLAN) || defined(HOBBYOS_SERIAL_WORKLOAD_CONTROL)
/* At 24 interactive workers, even 3 events per sleep at 5..8 ms for
 * three seconds can exceed 32768, before preemptions and normal workers. */
#define CONCURRENCY_EVENT_CAPACITY 65536u
#else
#define CONCURRENCY_EVENT_CAPACITY 32768u
#endif
/* Covers the 30-second completion budget plus the 3-second work window
 * at the unchanged nominal 1-ms tick; exceeding storage still fails closed. */
#define CONCURRENCY_ACCOUNT_CAPACITY 65536u
#define CONCURRENCY_REFERENCE_CAPACITY 512u

#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
#if !defined(HOBBYOS_SELFTEST)
#error "Concurrency measurement requires SELFTEST"
#endif
#include "pvclock.h"
#include "tsc_qualification.h"

typedef enum {
    CONCURRENCY_WAKE = 1, CONCURRENCY_HANDOFF, CONCURRENCY_RESUME,
    CONCURRENCY_OBSOLETE_WAKE
} concurrency_event_kind_t;

typedef struct {
    uint64_t id, lifecycle, wait_generation, wake_sequence, ns;
    uint32_t slot, kind, aux, valid;
} concurrency_event_t;

typedef struct {
    uint64_t before_ns, after_ns, empty_after_ns;
    uint32_t valid;
} concurrency_account_t;

typedef struct {
    uint32_t slot, attempt, outcome;
    pvclock_reference_t previous, current;
    uint64_t native_frequency;
    tsc_reference_t native_previous, native_current;
} concurrency_reference_t;

typedef struct {
    uint64_t blocking_attempts, blocking_completions, contended;
    uint64_t try_attempts, try_successes, try_failures;
    uint64_t eligible_ticks, gate_skips, no_request, irq_try_misses, accounting_calls;
    uint64_t decision_ticks;
    uint64_t interactive_choices, normal_choices, class_violations;
    uint32_t maximum_distance, intervals;
    concurrency_account_t *account;
    uintptr_t backing;
} concurrency_cpu_t;

typedef struct {
    uint64_t generation, begin_ns, end_ns, epoch, hpet_period_fs;
    uint64_t dropped, invalid;
    uint32_t source, cpus, workers, events, references, begin_valid, end_valid;
    task_handle_t identities[CONCURRENCY_WORKER_CAPACITY];
    uint64_t initial_wait[CONCURRENCY_WORKER_CAPACITY];
    concurrency_cpu_t cpu[HOBBYOS_MAX_CPUS];
    concurrency_event_t event[CONCURRENCY_EVENT_CAPACITY];
    concurrency_reference_t reference[CONCURRENCY_REFERENCE_CAPACITY];
} concurrency_snapshot_t;

typedef struct {
    uint64_t token, before_ns;
    uint32_t valid;
} concurrency_interval_t;

bool concurrency_measurement_prepare(const task_handle_t *handles,
                                     const uint64_t *initial_wait,
                                     uint32_t workers);
/* Activation is called with the existing scheduler lock and IF=0. */
bool concurrency_measurement_activate(const void *scheduler_lock);
bool concurrency_measurement_abort_prepared(void);
void concurrency_measurement_close(void);
const concurrency_snapshot_t *concurrency_measurement_snapshot(void);
bool concurrency_measurement_release(void);
uint64_t concurrency_measurement_lock_begin(const void *lock, bool trylock);
void concurrency_measurement_lock_ticket(uint64_t token, uint16_t distance);
void concurrency_measurement_lock_end(uint64_t token, bool trylock, bool success);
void concurrency_measurement_event(concurrency_event_kind_t kind,
    task_id_t id, uint64_t lifecycle, uint64_t wait_generation,
    uint64_t wake_sequence, uint32_t slot, uint32_t aux);
uint64_t concurrency_measurement_tick_begin(uint32_t slot);
void concurrency_measurement_tick_skip(uint64_t token, bool gate_skip, bool try_miss);
void concurrency_measurement_choice(uint32_t slot, int task_class,
                                     bool interactive_pending);
concurrency_interval_t concurrency_measurement_account_begin(uint64_t tick_token);
void concurrency_measurement_account_end(concurrency_interval_t interval);
void concurrency_measurement_tick_complete(uint64_t token);
uint64_t concurrency_measurement_reference_begin(uint32_t slot);
void concurrency_measurement_reference_record(uint64_t token, uint32_t attempt,
    pvclock_reference_status_t outcome, const pvclock_reference_t *previous,
    const pvclock_reference_t *current);
void concurrency_measurement_reference_end(uint64_t token);
void concurrency_measurement_native_reference_record(uint64_t token, uint32_t attempt,
    tsc_reference_result_t outcome, uint64_t frequency,
    const tsc_reference_t *previous, const tsc_reference_t *current);

#endif
#endif
