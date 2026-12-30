#ifndef HOBBYOS_TASK_REGISTRY_H
#define HOBBYOS_TASK_REGISTRY_H

#include "task.h"
#include "idt.h"
#include "../smp/cpu_limits.h"

typedef enum {
    TASK_REGISTRY_OK = 0,
    TASK_REGISTRY_NOT_FOUND,
    TASK_REGISTRY_STALE,
    TASK_REGISTRY_INVALID,
    TASK_REGISTRY_NOT_HELD,
    TASK_REGISTRY_REFERENCED,
    TASK_REGISTRY_OVERFLOW,
    TASK_REGISTRY_CAPACITY,
    TASK_REGISTRY_BUSY
} task_registry_result_t;

typedef struct {
    irq_flags_t irq_flags;
    uint64_t lease;
    uint32_t slot;
    uint8_t active;
} task_registry_guard_t;

typedef struct {
    task_t *task;
    task_handle_t handle;
} task_registry_reference_t;

/* Stack-only ownership of an existing delivery reference and its admission
 * gate. Valid only inside the same IF-clear T/Q/S/R transaction. */
typedef struct {
    task_t *task;
    uint64_t lease;
} task_registry_delivery_t;

typedef struct {
    uint64_t generation;
    uint64_t references_acquired, references_released, references_current;
    uint64_t lookups, misses, stale, refused_references;
    uint64_t publications, removals;
    uint32_t count;
} task_registry_stats_t;

typedef struct {
    task_handle_t handle;
    char name[32];
    uint32_t flags;
} task_identity_snapshot_t;

typedef struct {
    uint64_t generation, observation;
    uint32_t total, offset, count;
} task_registry_capture_t;

/* Bootstrap only, before any published task. The registry never allocates. */
bool task_registry_init(void);

/* Intermediate order: object -> task state -> scheduler -> registry. A guard cannot span
 * allocation, serial/clock calls, blocking, cleanup or a physical switch.
 * Publication/removal additionally require the scheduler's state transaction.
 * Locked views are borrowed only until leave; other users acquire a reference. */
task_registry_result_t task_registry_enter(task_registry_guard_t *out);
/* A delivery owns a reference before an IRQ epilogue borrows it by handle.
 * BUSY leaves both the caller's IRQ state and the reference untouched. */
task_registry_result_t task_registry_try_enter(task_registry_guard_t *out);
task_registry_result_t task_registry_put_locked(const task_registry_guard_t *,
    task_registry_reference_t *);
/* One attempt before claiming a remote bit. Failure changes neither argument.
 * Success transfers the pin without decrementing it. Finish exactly once after
 * insertion and cell release, before dropping R. Never wait inside this pair. */
task_registry_result_t task_registry_delivery_try(const task_registry_guard_t *,
    task_registry_reference_t *, task_registry_delivery_t *);
void task_registry_delivery_put(const task_registry_guard_t *, task_registry_delivery_t *);
task_registry_result_t task_registry_leave(task_registry_guard_t *guard);
struct list_head *task_registry_head(const task_registry_guard_t *guard);
task_registry_result_t task_registry_stats_locked(
    const task_registry_guard_t *guard, task_registry_stats_t *out);
/* Pins are obtained under RCU before any scheduler copy. Failed captures
 * unwind their private pins and leave both outputs unchanged. A writer that
 * overlaps the capture or the cut causes STALE. Rename is observation-only. */
task_registry_result_t task_registry_capture(task_registry_reference_t *,
    uint32_t capacity, uint32_t offset, task_registry_capture_t *);
task_registry_result_t task_registry_validate(const task_registry_capture_t *);
uint32_t task_registry_population(task_id_t *ceiling);
bool task_registry_after(task_id_t *cursor, task_id_t ceiling, task_handle_t *out);
/* Caller holds lifetime via a reference, current ownership or T/Q. */
void task_registry_copy_name(task_t *task, char out[32]);
bool task_registry_counts(task_t *task, uint32_t *refs, uint64_t *gets, uint64_t *puts);
uint32_t task_registry_reference_count(const task_t *task);
task_registry_result_t task_registry_capture_locked(const task_registry_guard_t *,
    task_registry_reference_t *, uint32_t, uint32_t, task_registry_capture_t *);
task_registry_result_t task_registry_capture_validate(const task_registry_guard_t *,
    const task_registry_capture_t *);
task_registry_result_t task_registry_identify(
    const task_registry_guard_t *guard, task_t *task);
task_registry_result_t task_registry_publish(
    const task_registry_guard_t *guard, task_t *task);
/* The last creation is staged until guard release or another publication.
 * Unpublish rolls back only this still-private tail under the same guard.
 * Terminal claim instead closes reference acquisition and removes the identity
 * together, after the scheduler has corroborated every reap condition. */
task_registry_result_t task_registry_unpublish(
    const task_registry_guard_t *guard, task_t *task);
task_registry_result_t task_registry_claim(
    const task_registry_guard_t *guard, task_t *task);
/* Converts exactly the caller's sole synchronous reference into an exclusive
 * terminal claim, atomically with removal. The caller has corroborated all
 * terminal state gates under task state + scheduler. Failure retains the ref. */
task_registry_result_t task_registry_claim_reference(
    const task_registry_guard_t *guard, task_registry_reference_t *reference);
task_registry_result_t task_registry_references_locked(
    const task_registry_guard_t *guard, const task_t *task, uint32_t *out);

/* Synchronous references only: acquire before releasing lookup protection;
 * release on every exit. The active caller operation may survive a synchronous
 * yield, preemption or migration with no held registry lock. No future callback may
 * retain this object or its pointer. Failed operations preserve outputs. */
task_registry_result_t task_registry_get(task_handle_t handle,
                                        task_registry_reference_t *out);
task_registry_result_t task_registry_get_id(task_id_t id,
                                           task_registry_reference_t *out);
task_registry_result_t task_registry_put(task_registry_reference_t *reference);
task_registry_result_t task_registry_identity(task_id_t id,
                                             task_identity_snapshot_t *out);
task_registry_result_t task_registry_rename(task_id_t id, const char *name);
task_registry_result_t task_registry_stats(task_registry_stats_t *out);

#endif
