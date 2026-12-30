#ifndef HOBBYOS_PREEMPT_H
#define HOBBYOS_PREEMPT_H

#include <stdbool.h>
#include <stdint.h>

/* Local protection only. IRQs retain their incoming state. No blocking, remote
 * exclusion or NMI safety is implied. Acquire protection before a CPU pointer;
 * the final enable can switch and migrate, invalidating that pointer. */
void preempt_disable(void);
void preempt_enable(void);
uint32_t preempt_count(void);

/* Internal balancing for lock wrappers: finish all local hooks before checking
 * reschedule. IF=0 callers defer to the next IF-restoring boundary or IRQ exit. */
void preempt_enable_no_resched(void);
void preempt_check_resched(void);
/* Uninstrumented restoration: all caller-local hooks are finished. Check the
 * task boundary before IF is restored; no local reference survives return. */
void preempt_irq_restore_before(uint64_t restored_flags);
/* Observer-only post-restore check, after its protected completion hooks. */
void preempt_irq_restore_boundary(uint64_t restored_flags);
/* IF=0 restoration bridge: hold identity while observer restoration finishes.
 * A true result owns one reference, released by the caller's final enable. */
bool preempt_irq_restore_prepare(uint64_t restored_flags);
bool preempt_activate_local(void);

#endif
