#ifndef HOBBYOS_RCU_H
#define HOBBYOS_RCU_H

#include <stdbool.h>
#include <stdint.h>
#include "../smp/cpu_mask.h"

#define RCU_QUEUE_LIMIT 128u
#define RCU_DISPATCH_BUDGET 8u
#define RCU_STALL_NS UINT64_C(2000000000)

/* Acquire only inside a successful read section. A borrowed pointer ends
 * at last unlock unless separately pinned. Writers serialize themselves. */
#define rcu_dereference(link) __atomic_load_n(&(link), __ATOMIC_ACQUIRE)
#define rcu_assign_pointer(link, value) __atomic_store_n(&(link), (value), __ATOMIC_RELEASE)

/* Task and maskable IRQ after binding. Nested, preserves IF, never sleep.
 * False means no depth change. Final unlock may reschedule the caller. */
bool rcu_read_lock(void);
bool rcu_read_unlock(void);

typedef enum {
    RCU_OK, RCU_CONTEXT, RCU_INVALID, RCU_BUSY, RCU_FULL, RCU_OVERFLOW
} rcu_result_t;

typedef struct rcu_head rcu_head_t;
typedef void (*rcu_callback_t)(rcu_head_t *);
typedef enum { RCU_FREE, RCU_RESERVED, RCU_QUEUED, RCU_RUNNING } rcu_state_t;

struct rcu_head {
    rcu_head_t *next;
    rcu_callback_t run;
    uint64_t sequence, target, lease;
    uint32_t slot;
    rcu_state_t state;
};

/* Zero-initialize once. The caller keeps node storage through callback
 * RETURN and completion (barrier). An accepted submission transfers its
 * payload exactly once. A rejected one leaves it with the caller.
 * Submit from an IF-enabled task without pins. No inline invocation.
 * The dispatcher may submit other nodes. It must never wait for RCU.
 * Only the existing bounded stack invalidation may wait in a destructor. */
rcu_result_t call_rcu(rcu_head_t *head, rcu_callback_t run);

/* IF-enabled blockable non-dispatcher task only. Synchronize waits for
 * a new grace period. Barrier waits for all previously submitted callbacks
 * including those running, and requests no grace period of its own. */
rcu_result_t synchronize_rcu(void);
rcu_result_t rcu_barrier(void);

typedef struct {
    uint64_t announced, completed, requested, start_ns, age_ns, warnings;
    uint32_t participants, pending, reserved, queued, running;
    uint32_t participant_count;
    smp_mask_t pending_set;
} rcu_snapshot_t;

typedef struct {
    uint64_t ack, submitted, completed, refused, sections, interrupt_sections;
    uint32_t slot, apic, depth, reserved, queued, running;
} rcu_cpu_snapshot_t;

/* Coordination state is copied under its own guard. CPU rows, nesting,
 * ACKs and the clock are sampled separately. No simultaneous global cut. */
bool rcu_snapshot(rcu_snapshot_t *out);
bool rcu_cpu_snapshot(uint32_t slot, rcu_cpu_snapshot_t *out);

#endif
