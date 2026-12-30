#ifndef HOBBYOS_LOCK_VALIDATOR_H
#define HOBBYOS_LOCK_VALIDATOR_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "lock_classes.h"
#ifndef HOBBYOS_LOCK_VALIDATOR
#define HOBBYOS_LOCK_VALIDATOR 0
#endif
#if HOBBYOS_LOCK_VALIDATOR
#include "lock_graph.h"
struct spinlock;
typedef struct { lock_attempt_t attempt; lock_stamp_t before; } lock_validation_token_t;
typedef struct { uint64_t flags; uint32_t cpu, entry; } lock_release_token_t;
typedef struct { uint64_t generation; bool enabled; } lock_timing_state_t;
void lock_validator_context_guard(void);
void lock_validator_initialize(struct spinlock *, lock_class_t);
void lock_validator_task_identity(struct spinlock *, uint64_t, uint64_t);
void lock_validator_runqueue_identity(struct spinlock *, uint32_t);
void lock_validator_task_try_begin(struct spinlock *, struct spinlock *, struct spinlock *);
void lock_validator_task_try_end(struct spinlock *);
void lock_validator_runqueue_try_begin(const lock_runqueue_identity_t *, uint32_t,
    struct spinlock *, struct spinlock *);
void lock_validator_runqueue_try_end(struct spinlock *);
void lock_validator_runqueue_handoff_begin(const lock_runqueue_handoff_t *, uint64_t);
void lock_validator_runqueue_handoff_finish(const lock_runqueue_handoff_t *, uint64_t, bool);
void lock_validator_task_handoff_begin(const lock_task_handoff_t *, uint64_t);
void lock_validator_task_handoff_finish(const lock_task_handoff_t *, uint64_t, bool);
void lock_validator_retire(struct spinlock *);
void lock_validator_retire_range(uintptr_t, size_t);
lock_validation_token_t lock_validator_begin(struct spinlock *, bool, uintptr_t);
lock_stamp_t lock_validator_stamp(void);
#if defined(HOBBYOS_MEASUREMENT_PLAN) || defined(HOBBYOS_SERIAL_WORKLOAD_MEASURE)
unsigned lock_validator_sample_divisor(void);
lock_stamp_t lock_validator_attempt_stamp(uint64_t sequence);
#else
#define lock_validator_attempt_stamp(sequence) lock_validator_stamp()
#endif
/* Timing windows never disable validation or reset counts/history. A control
 * transition requires task context with IF=1 and no external protection.
 * In-flight endpoints from different windows cannot form a valid duration. */
lock_timing_state_t lock_validator_timing_state(void);
lock_error_t lock_validator_timing_set(bool);
void lock_validator_acquired(lock_validation_token_t, bool, bool, lock_stamp_t);
lock_release_token_t lock_validator_release_prepare(struct spinlock *);
void lock_validator_release_finish(lock_release_token_t);
void lock_validator_irqs_enabling(uint64_t);
void lock_validator_irq_enter(uint8_t);
void lock_validator_irq_exit(void);
void lock_validator_exception_enter(uint8_t);
void lock_validator_exception_exit(void);
void lock_validator_handoff_begin(struct spinlock *, uint64_t);
void lock_validator_handoff_finish(struct spinlock *, uint64_t, uint64_t, uint64_t);
void lock_validator_handoff_abort(struct spinlock *, uint64_t);
void lock_validator_panic_report(void);
void scheduler_lock_validator_identity(uint32_t, uint64_t *, uint64_t *);
const char *lock_validator_class_name(uint32_t);
lock_error_t lock_validator_snapshot(lock_statistics_t *, uint64_t *, uint64_t *, uint64_t *);
lock_error_t lock_validator_local_count(lock_context_t *, uint32_t *, uint32_t *, uint64_t *);
#else
#define lock_validator_task_try_begin(queue, first, second) ((void)0)
#define lock_validator_task_try_end(queue) ((void)0)
#define lock_validator_retire(lock) ((void)0)
#define lock_validator_retire_range(address, bytes) ((void)0)
#define lock_validator_irqs_enabling(flags) ((void)0)
#define lock_validator_irq_enter(vector) ((void)0)
#define lock_validator_irq_exit() ((void)0)
#define lock_validator_exception_enter(vector) ((void)0)
#define lock_validator_exception_exit() ((void)0)
#define lock_validator_handoff_begin(lock, seq) ((void)0)
#define lock_validator_handoff_finish(lock, seq, task, life) ((void)0)
#define lock_validator_handoff_abort(lock, seq) ((void)0)
#define lock_validator_panic_report() ((void)0)
#endif
#endif
