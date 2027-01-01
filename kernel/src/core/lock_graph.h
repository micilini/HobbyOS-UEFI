#ifndef HOBBYOS_LOCK_GRAPH_H
#define HOBBYOS_LOCK_GRAPH_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "../smp/cpu_limits.h"
#include "../memory/stack_domain.h"

#define LOCK_GRAPH_CLASSES 64u
/* Retain the original object budget and cover every stack-backed task plus
 * bootstrap/idle identities. Task locks must not reduce task admission. */
#define LOCK_GRAPH_INSTANCES (1024u + STACK_TASK_SLOTS + 4u * HOBBYOS_MAX_CPUS)
#define LOCK_GRAPH_DEPTH 32u
#define LOCK_GRAPH_CONTEXTS (HOBBYOS_MAX_CPUS + 1u)
/* The common-cut timestamp can need one clock lock above every runqueue. */
#define LOCK_GRAPH_MARKER_DEPTH (HOBBYOS_MAX_CPUS + 1u)

typedef enum {
    LOCK_OK, LOCK_BAD_CLASS, LOCK_CLASS_CAPACITY, LOCK_INSTANCE_CAPACITY,
    LOCK_DEPTH_CAPACITY, LOCK_STALE, LOCK_LIVE_INSTANCE, LOCK_RECURSIVE,
    LOCK_INSTANCE_ORDER, LOCK_CYCLE, LOCK_IRQ_CONFLICT, LOCK_BAD_CONTEXT,
    LOCK_NOT_OWNED, LOCK_BAD_TRANSFER, LOCK_COUNTER_OVERFLOW, LOCK_BAD_SAMPLE
} lock_error_t;

typedef struct {
    uint32_t cpu, apic, depth, vector;
    uint64_t task, lifecycle, interrupt;
    bool irq, enabled;
} lock_context_t;

typedef struct {
    uint64_t ns, epoch, collection;
    uint32_t source, cpu;
    bool valid;
} lock_stamp_t;

typedef struct {
    uint64_t attempts, acquired, released, contended, try_failed;
    uint64_t wait_total, wait_max, hold_max;
    uint64_t wait_valid, wait_invalid, wait_unavailable;
    uint64_t hold_valid, hold_invalid, hold_unavailable;
    uint64_t pending, owned; /* Filled only in a coherent copy-only snapshot. */
#if defined(HOBBYOS_MEASUREMENT_PLAN) || defined(HOBBYOS_SERIAL_WORKLOAD_MEASURE)
    /* Per-collection maxima are separate from the permanent boot counters. */
    uint64_t collection, recent_wait_max, recent_hold_max, hold_total;
#endif
} lock_statistics_t;

typedef struct {
    uintptr_t address;
    uint64_t generation;
    uint64_t order_id, order_lifecycle;
    uint32_t class_id, pending, owned;
    bool retired;
} lock_instance_t;

typedef enum { LOCK_ATTEMPT, LOCK_HELD, LOCK_TRANSFER, LOCK_RELEASING } lock_entry_state_t;
typedef struct {
    uint64_t sequence, generation, transfer_sequence;
    uintptr_t origin;
    lock_context_t context;
    lock_stamp_t acquired;
    uint32_t instance;
    lock_entry_state_t state;
    bool try_only;
} lock_held_t;

typedef struct {
    uint64_t token;
    uint32_t cpu;
} lock_attempt_t;

typedef struct {
    uintptr_t address;
    uint64_t generation, task, lifecycle;
} lock_task_identity_t;

/* Exactly the global queue lock and the two distinct task-state instances.
 * This is an internal physical-switch contract, not a generic lock bundle. */
typedef struct {
    uintptr_t scheduler;
    uint64_t scheduler_generation;
    lock_task_identity_t outgoing, incoming;
} lock_task_handoff_t;

typedef struct {
    uintptr_t address;
    uint64_t generation;
    uint32_t slot;
} lock_runqueue_identity_t;

/* The local permanent queue and two distinct task locks. A source queue used
 * during selection must be released before this physical transfer begins. */
typedef struct {
    lock_runqueue_identity_t queue;
    lock_task_identity_t outgoing, incoming;
} lock_runqueue_handoff_t;

typedef struct {
    uintptr_t scheduler, first, second;
    uint64_t scheduler_generation, first_generation, second_generation;
    lock_runqueue_identity_t queues[2];
    uint32_t queue_count;
    lock_context_t context;
    bool active, per_cpu;
} lock_task_try_window_t;

typedef struct {
    lock_error_t error;
    uint32_t from, to, cpu, held_count;
    uintptr_t address, origin;
    uint64_t generation, sequence;
    lock_context_t context;
    lock_held_t held[LOCK_GRAPH_MARKER_DEPTH];
} lock_failure_t;

typedef struct {
    uint32_t gate;
    uint64_t classes, irq_classes, enabled_classes;
    uint64_t edges[LOCK_GRAPH_CLASSES], reachable[LOCK_GRAPH_CLASSES];
    uint64_t generation, sequence, snapshot_sequence;
    lock_instance_t instances[LOCK_GRAPH_INSTANCES];
    lock_held_t held[LOCK_GRAPH_CONTEXTS][LOCK_GRAPH_DEPTH];
    /* A single common-cut marker may hold all ordered runqueues.
     * Keep all ordinary contexts at their original nesting limit. */
    lock_held_t marker[LOCK_GRAPH_MARKER_DEPTH - LOCK_GRAPH_DEPTH];
    uint32_t marker_owner;
    uint32_t count[LOCK_GRAPH_CONTEXTS];
    lock_task_try_window_t task_try[LOCK_GRAPH_CONTEXTS];
    lock_statistics_t statistics[LOCK_GRAPH_CLASSES];
    lock_failure_t failure;
} lock_graph_t;

static inline lock_held_t *lock_graph_held(lock_graph_t *g, uint32_t cpu, uint32_t n)
{
    return n < LOCK_GRAPH_DEPTH ? &g->held[cpu][n] : &g->marker[n-LOCK_GRAPH_DEPTH];
}

/* These real-C operations own their internal atomic gate. The architectural
 * caller masks IRQs, excludes exception/NMI/panic, and stabilizes CPU identity.
 * No public spinlock, allocation or output occurs under this gate. The
 * architectural release adapter may read the audited bounded clock seam after
 * prepare; hosted tests supply that stamp without executing privileged code. */
lock_error_t lock_graph_class(lock_graph_t *, uint32_t);
lock_error_t lock_graph_register(lock_graph_t *, uintptr_t, uint32_t, uint64_t *);
lock_error_t lock_graph_register_context(lock_graph_t *, uintptr_t, uint32_t, uint64_t *,
    const lock_context_t *, uintptr_t);
lock_error_t lock_graph_ensure(lock_graph_t *, uintptr_t, uint32_t, uint64_t *);
lock_error_t lock_graph_task_identity(lock_graph_t *, uintptr_t, uint64_t,
    uint64_t, uint64_t);
lock_error_t lock_graph_runqueue_identity(lock_graph_t *, uintptr_t, uint64_t,
    uint32_t);
lock_error_t lock_graph_task_try_begin(lock_graph_t *, uintptr_t, uintptr_t,
    uintptr_t, const lock_context_t *);
lock_error_t lock_graph_task_try_end(lock_graph_t *, uintptr_t, const lock_context_t *);
lock_error_t lock_graph_runqueue_try_begin(lock_graph_t *,
    const lock_runqueue_identity_t *, uint32_t, uintptr_t, uintptr_t,
    const lock_context_t *);
lock_error_t lock_graph_runqueue_try_end(lock_graph_t *, uintptr_t, const lock_context_t *);
lock_error_t lock_graph_retire(lock_graph_t *, uintptr_t, uint64_t);
lock_error_t lock_graph_retire_range(lock_graph_t *, uintptr_t, size_t);
lock_error_t lock_graph_begin(lock_graph_t *, uintptr_t, uint64_t, uint32_t,
    const lock_context_t *, uintptr_t, bool, lock_attempt_t *);
lock_error_t lock_graph_acquired(lock_graph_t *, lock_attempt_t,
    const lock_context_t *, bool, bool, lock_stamp_t, lock_stamp_t);
/* Release prepare retains the private gate across the caller's two real ticket
 * stores. Finish removes metadata before another owner can publish it. */
lock_error_t lock_graph_release_prepare(lock_graph_t *, uintptr_t, uint64_t,
    const lock_context_t *, uint32_t *);
lock_error_t lock_graph_release_sample(lock_graph_t *, uint32_t, uint32_t, lock_stamp_t);
void lock_graph_release_finish(lock_graph_t *, uint32_t, uint32_t);
lock_error_t lock_graph_enable_irqs(lock_graph_t *, const lock_context_t *);
lock_error_t lock_graph_transfer_begin(lock_graph_t *, uintptr_t,
    const lock_context_t *, uint64_t);
lock_error_t lock_graph_transfer_finish(lock_graph_t *, uintptr_t,
    const lock_context_t *, uint64_t, uint64_t, uint64_t);
lock_error_t lock_graph_task_transfer_begin(lock_graph_t *,
    const lock_task_handoff_t *, const lock_context_t *, uint64_t);
lock_error_t lock_graph_task_transfer_finish(lock_graph_t *,
    const lock_task_handoff_t *, const lock_context_t *, uint64_t, bool);
lock_error_t lock_graph_runqueue_transfer_begin(lock_graph_t *,
    const lock_runqueue_handoff_t *, const lock_context_t *, uint64_t);
lock_error_t lock_graph_runqueue_transfer_finish(lock_graph_t *,
    const lock_runqueue_handoff_t *, const lock_context_t *, uint64_t, bool);
lock_error_t lock_graph_snapshot(lock_graph_t *, lock_statistics_t *, uint32_t,
    uint64_t *, uint64_t *, uint64_t *);
lock_error_t lock_graph_local_count(lock_graph_t *, const lock_context_t *,
    uint32_t *, uint32_t *, uint64_t *);

#endif
