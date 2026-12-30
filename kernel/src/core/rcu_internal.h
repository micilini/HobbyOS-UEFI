#ifndef HOBBYOS_RCU_INTERNAL_H
#define HOBBYOS_RCU_INTERNAL_H

#include "rcu.h"

/* Bootstrap and non-switching IF-clear scheduler/tick boundaries. */
bool rcu_boot(void);
void rcu_quiescent(void);

/* R may precede this leaf. A successful reservation must be consumed
 * exactly once. Cancel while reversible, publish outside all locks after
 * ownership conversion. Reserved capacity includes GP and serial credit. */
typedef struct {
    rcu_head_t *head;
    uint64_t lease;
    uint32_t slot;
} rcu_reservation_t;
rcu_result_t rcu_reserve(rcu_head_t *, rcu_callback_t, rcu_reservation_t *);
rcu_result_t rcu_cancel(rcu_reservation_t *);
rcu_result_t rcu_publish(rcu_reservation_t *);

/* Platform boundary. The sole dispatcher calls one bounded pass at a time. */
typedef enum { RCU_PARK, RCU_DELAY, RCU_MORE } rcu_work_t;
bool rcu_start(const uint32_t *apics, uint32_t count);
rcu_work_t rcu_dispatch(void);
bool rcu_local_identity(uint32_t *slot, uint32_t *apic, bool *in_irq);
bool rcu_task_context(bool allow_dispatcher);
uint64_t rcu_time(void);
void rcu_delay(void);
void rcu_notify(void);
void rcu_warn(uint64_t generation, uint64_t age, const smp_mask_t *pending);

#endif
