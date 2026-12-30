#ifndef SPINLOCK_H
#define SPINLOCK_H

#include <stdint.h>
#include "idt.h"
#include "irq_latency.h"
#include "lock_validator.h"

typedef struct spinlock
{
    /* Compatibility/diagnostic state: zero while free, one while owned. */
    volatile uint32_t locked;
    /* Low 16 bits: owner ticket. High 16 bits: next ticket. */
    volatile uint32_t tickets;
#if HOBBYOS_LOCK_VALIDATOR
    uint32_t validator_class;
    uint64_t validator_generation;
#endif
} spinlock_t;

#if HOBBYOS_LOCK_VALIDATOR
#define SPINLOCK_INITIALIZER(cls) { .validator_class = (cls) }
#define spinlock_init_named(lock, cls) lock_validator_initialize((lock), (cls))
#else
#define SPINLOCK_INITIALIZER(cls) {0}
#define spinlock_init_named(lock, cls) spinlock_init(lock)
_Static_assert(sizeof(spinlock_t)==8, "Production ticket layout is preserved");
#endif

/*
 * FIFO ticket lock. Zero ticket words denote an initialized, unlocked lock.
 * Debug validation additionally requires a static class initializer or named
 * initialization before first use; production retains the zero-filled ABI.
 * Recursive acquisition is unsupported. In particular, callers must never
 * acquire the same lock recursively from NMI context.
 * Waiting and ownership both hold one local preemption reference. IRQ-shared
 * state still requires IRQ-save: disabling preemption does not mask interrupts.
 */

void spinlock_init(spinlock_t *lock);

int spin_trylock(spinlock_t *lock);
void spin_lock(spinlock_t *lock);
void spin_unlock(spinlock_t *lock);

irq_flags_t spin_lock_irqsave(spinlock_t *lock);
void spin_unlock_irqrestore(spinlock_t *lock, irq_flags_t flags);

#ifdef HOBBYOS_SELFTEST
typedef struct
{
    uint64_t observations;
    uint64_t contended;
    uint64_t violations;
    uint32_t max_distance;
    uint32_t limit;
    uint64_t unmasked, preempt_violations;
} spinlock_test_observation_t;

bool spinlock_test_observer_begin(spinlock_t *lock, uint32_t limit);
bool spinlock_test_observer_end(spinlock_t *lock,
                                spinlock_test_observation_t *out);
#endif

static inline void spin_cpu_relax(void)
{
    __asm__ volatile("pause" ::: "memory");
}

static inline int spin_trylock_irqsave(spinlock_t *lock, irq_flags_t *out_flags)
{
    irq_flags_t f = irq_save();
#if defined(HOBBYOS_IRQ_LATENCY) && HOBBYOS_IRQ_LATENCY
    irq_latency_lock_token_t token = irq_latency_lock_wait((uintptr_t)lock);
#endif
    if (spin_trylock(lock))
    {
#if defined(HOBBYOS_IRQ_LATENCY) && HOBBYOS_IRQ_LATENCY
        irq_latency_lock_acquired((uintptr_t)lock, token);
#endif
        *out_flags = f;
        return 1;
    }
#if defined(HOBBYOS_IRQ_LATENCY) && HOBBYOS_IRQ_LATENCY
    irq_latency_lock_released((uintptr_t)lock);
#endif
    irq_restore(f);
    return 0;
}

#endif
