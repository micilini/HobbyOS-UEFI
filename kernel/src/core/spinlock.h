#ifndef SPINLOCK_H
#define SPINLOCK_H

#include <stdint.h>
#include "idt.h"
#include "irq_latency.h"
#include "lock_validator.h"

typedef struct spinlock
{
    uint64_t word;
#if HOBBYOS_LOCK_VALIDATOR
    uint32_t validator_class;
    uint64_t validator_generation;
#endif
} spinlock_t;

#if HOBBYOS_LOCK_VALIDATOR
_Static_assert(sizeof(spinlock_t) == 24 && offsetof(spinlock_t, validator_class) == 8 &&
               offsetof(spinlock_t, validator_generation) == 16, "validated lock layout");
#define SPINLOCK_INITIALIZER(cls) { .validator_class = (cls) }
#define spinlock_init_named(lock, cls) lock_validator_initialize((lock), (cls))
#else
#define SPINLOCK_INITIALIZER(cls) {0}
#define spinlock_init_named(lock, cls) spinlock_init(lock)
_Static_assert(sizeof(spinlock_t) == 8 && _Alignof(spinlock_t) == 8, "queued lock layout");
#endif

_Static_assert(offsetof(spinlock_t, word) == 0 && _Alignof(spinlock_t) >= 8,
               "aligned synchronization word");

#define SPINLOCK_OWNED     UINT32_C(1)
#define SPINLOCK_PENDING   UINT32_C(2)
#define SPINLOCK_DEPTH_ONE (UINT64_C(1) << 40)
#define SPINLOCK_HELD      (SPINLOCK_DEPTH_ONE | SPINLOCK_OWNED)

static inline uint64_t spinlock_state(const spinlock_t *lock)
{
    return __atomic_load_n(&lock->word, __ATOMIC_ACQUIRE);
}

static inline uint32_t spinlock_depth(uint64_t state)
{
    return (state / SPINLOCK_DEPTH_ONE) & 4095u;
}

static inline bool spinlock_quiescent(const spinlock_t *lock)
{
    return spinlock_state(lock) == 0;
}

static inline bool spinlock_occupied(const spinlock_t *lock)
{
    return spinlock_state(lock) != 0;
}

/* Identity, lease and lifetime checks are still required of the caller. */
static inline bool spinlock_owned(const spinlock_t *lock)
{
    return (spinlock_state(lock) & SPINLOCK_OWNED) != 0;
}

static inline bool spinlock_waiter_present(const spinlock_t *lock)
{
    uint64_t state = spinlock_state(lock);
    return (state & SPINLOCK_OWNED) && spinlock_depth(state) >= 2;
}

/* Zero-initialize fresh storage. Reuse requires an unpublished instance.
 * One preemption pin spans waiting and ownership. IRQ-shared users must
 * additionally exclude local interrupts. No recursion or NMI acquisition. */
void spinlock_init(spinlock_t *lock);

int spin_trylock(spinlock_t *lock);
void spin_lock(spinlock_t *lock);
void spin_unlock(spinlock_t *lock);

irq_flags_t spin_lock_irqsave(spinlock_t *lock);
void spin_unlock_irqrestore(spinlock_t *lock, irq_flags_t flags);

#ifdef HOBBYOS_SELFTEST
typedef struct {
    uint64_t pending, published, linked, waited, promoted, signalled;
    uint64_t returned, direct, acquired, releasing, invalid;
} spinlock_test_paths_t;

bool spinlock_test_queue_ready(spinlock_t *lock, uint32_t workers);

typedef struct
{
    spinlock_test_paths_t paths;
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
