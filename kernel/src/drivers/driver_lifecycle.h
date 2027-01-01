#ifndef DRIVER_LIFECYCLE_H
#define DRIVER_LIFECYCLE_H

#include <stdbool.h>
#include <stdint.h>

#define DRIVER_GENERATION_LIMIT UINT32_MAX
#define DRIVER_ACTIVITY_LIMIT 32767u

typedef enum {
    DRIVER_FOUND, DRIVER_WAITING, DRIVER_STARTING, DRIVER_READY,
    DRIVER_STOPPING, DRIVER_STOPPED, DRIVER_FAILED, DRIVER_REMOVED
} driver_state_t;

typedef enum {
    DRIVER_FAILURE_NONE, DRIVER_FAILURE_DRIVER, DRIVER_FAILURE_TIMEOUT,
    DRIVER_FAILURE_STOP_PROOF, DRIVER_FAILURE_QUARANTINE
} driver_failure_t;

typedef enum {
    DRIVER_ACTIVITY_IRQ, DRIVER_ACTIVITY_WORK
} driver_activity_kind_t;

typedef struct {
    bool irq_masked, irq_drained, workers_drained;
    bool controller_halted, bus_master_off, dma_released, dma_quarantined;
} driver_stop_proof_t;

typedef struct {
    uint32_t owner_id;
    uint64_t generation;
    driver_state_t state;
    uint64_t since_ns, last_ns, deadline_ns;
    unsigned irq_active, work_active;
    driver_stop_proof_t proof;
    driver_failure_t failure;
    driver_state_t failed_state;
    uint32_t stage, error;
    uint64_t failure_generation, failure_ns, failed_deadline_ns;
} driver_snapshot_t;

/* Zero-initialize each instance exactly once. Keep the object itself alive
 * for delayed callbacks even after retiring all of its driver resources. */
typedef struct {
    driver_snapshot_t snapshot;
    uint64_t gate;
    unsigned control;
} driver_lifecycle_t;

/* A zero-initialized, address-bound admission. Do not move an active token. */
typedef struct driver_activity {
    driver_lifecycle_t *instance;
    struct driver_activity *self;
    uint64_t generation;
    driver_activity_kind_t kind;
} driver_activity_t;

/* Monotonic nanoseconds, exclusive absolute deadlines. A transition never
 * waits for concurrent control or observation. False (zero for start)
 * denies it. Last failure survives successful cleanup and recovery. */
bool driver_lifecycle_init(driver_lifecycle_t *life, uint32_t id, uint64_t now_ns);
bool driver_lifecycle_wait(driver_lifecycle_t *life, uint64_t now_ns, uint64_t deadline_ns);
uint64_t driver_lifecycle_start(driver_lifecycle_t *life, uint64_t now_ns, uint64_t deadline_ns);
bool driver_lifecycle_ready(driver_lifecycle_t *life, uint64_t generation, uint64_t now_ns);
bool driver_lifecycle_fail(driver_lifecycle_t *life, uint64_t generation, uint64_t now_ns,
                           uint32_t stage, uint32_t error);
bool driver_lifecycle_stop(driver_lifecycle_t *life, uint64_t generation, uint64_t now_ns,
                           uint64_t deadline_ns);
bool driver_lifecycle_expire(driver_lifecycle_t *life, uint64_t generation, uint64_t now_ns);
bool driver_lifecycle_drained(const driver_lifecycle_t *life, uint64_t generation);
bool driver_lifecycle_finish(driver_lifecycle_t *life, uint64_t generation, uint64_t now_ns,
                             const driver_stop_proof_t *proof);
bool driver_lifecycle_remove(driver_lifecycle_t *life, uint64_t generation, uint64_t now_ns);
bool driver_lifecycle_snapshot(driver_lifecycle_t *life, driver_snapshot_t *out);
const char *driver_state_name(driver_state_t state);
const char *driver_failure_name(driver_failure_t failure);

/* Bind the generation at installation or submission, never on delivery.
 * IRQ enters only in READY. Work may also enter while STARTING. */
uint64_t driver_lifecycle_generation(const driver_lifecycle_t *life);
bool driver_activity_enter(driver_lifecycle_t *life, uint64_t generation,
                           driver_activity_kind_t kind, driver_activity_t *token);
bool driver_activity_leave(driver_activity_t *token);

#endif
