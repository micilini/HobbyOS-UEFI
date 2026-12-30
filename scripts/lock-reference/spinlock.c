#include "spinlock.h"
#include "irq_latency_interior.h"
#include "../smp/cpu_limits.h"
#include "concurrency_measurement.h"
#include "preempt.h"

#define SPINLOCK_OWNER_MASK 0x0000FFFFu
#define SPINLOCK_NEXT_ONE   0x00010000u
#define SPINLOCK_TICKET_MAX 0xFFFFu

_Static_assert(HOBBYOS_MAX_CPUS * (IDT_ENTRIES + 1u) <= SPINLOCK_TICKET_MAX,
               "ticket width cannot represent maximum nested contenders");

static inline uint16_t spinlock_owner(uint32_t state)
{
    return (uint16_t)(state & SPINLOCK_OWNER_MASK);
}

static inline uint16_t spinlock_next(uint32_t state)
{
    return (uint16_t)(state >> 16);
}

#ifdef HOBBYOS_SELFTEST
typedef struct
{
    spinlock_t *target;
    volatile uint64_t observations;
    volatile uint64_t contended;
    volatile uint64_t violations;
    volatile uint64_t unmasked, preempt_violations;
    volatile uint32_t max_distance;
    uint32_t limit;
    volatile uint8_t active;
} spinlock_test_observer_state_t;

static spinlock_test_observer_state_t g_spinlock_test_observer;

static void spinlock_test_observe(spinlock_t *lock, uint16_t distance)
{
    if (__atomic_load_n(&g_spinlock_test_observer.active,
                        __ATOMIC_ACQUIRE) != 2 ||
        __atomic_load_n(&g_spinlock_test_observer.target,
                        __ATOMIC_RELAXED) != lock)
    {
        return;
    }

    __atomic_add_fetch(&g_spinlock_test_observer.observations, 1,
                       __ATOMIC_RELAXED);
    if (irq_is_enabled())
        __atomic_add_fetch(&g_spinlock_test_observer.unmasked,1,__ATOMIC_RELAXED);
    if (!preempt_count())
        __atomic_add_fetch(&g_spinlock_test_observer.preempt_violations,1,__ATOMIC_RELAXED);
    if (distance != 0)
    {
        __atomic_add_fetch(&g_spinlock_test_observer.contended, 1,
                           __ATOMIC_RELAXED);
    }
    if ((uint32_t)distance > g_spinlock_test_observer.limit)
    {
        __atomic_add_fetch(&g_spinlock_test_observer.violations, 1,
                           __ATOMIC_RELAXED);
    }

    uint32_t current = __atomic_load_n(
        &g_spinlock_test_observer.max_distance, __ATOMIC_RELAXED);
    while ((uint32_t)distance > current &&
           !__atomic_compare_exchange_n(
               &g_spinlock_test_observer.max_distance, &current,
               (uint32_t)distance, false, __ATOMIC_RELAXED,
               __ATOMIC_RELAXED))
    {
    }
}

bool spinlock_test_observer_begin(spinlock_t *lock, uint32_t limit)
{
    uint8_t expected = 0;
    if (!lock || limit > SPINLOCK_TICKET_MAX ||
        !__atomic_compare_exchange_n(&g_spinlock_test_observer.active,
                                     &expected, 1, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
    {
        return false;
    }

    __atomic_store_n(&g_spinlock_test_observer.target, lock,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&g_spinlock_test_observer.observations, 0,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&g_spinlock_test_observer.contended, 0,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&g_spinlock_test_observer.violations, 0,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&g_spinlock_test_observer.unmasked,0,__ATOMIC_RELAXED);
    __atomic_store_n(&g_spinlock_test_observer.preempt_violations,0,__ATOMIC_RELAXED);
    __atomic_store_n(&g_spinlock_test_observer.max_distance, 0,
                     __ATOMIC_RELAXED);
    g_spinlock_test_observer.limit = limit;
    __atomic_store_n(&g_spinlock_test_observer.active, 2,
                     __ATOMIC_RELEASE);
    return true;
}

bool spinlock_test_observer_end(spinlock_t *lock,
                                spinlock_test_observation_t *out)
{
    if (!lock || !out ||
        __atomic_load_n(&g_spinlock_test_observer.active,
                        __ATOMIC_ACQUIRE) != 2 ||
        __atomic_load_n(&g_spinlock_test_observer.target,
                        __ATOMIC_RELAXED) != lock)
    {
        return false;
    }

    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    out->observations = __atomic_load_n(
        &g_spinlock_test_observer.observations, __ATOMIC_RELAXED);
    out->contended = __atomic_load_n(
        &g_spinlock_test_observer.contended, __ATOMIC_RELAXED);
    out->violations = __atomic_load_n(
        &g_spinlock_test_observer.violations, __ATOMIC_RELAXED);
    out->max_distance = __atomic_load_n(
        &g_spinlock_test_observer.max_distance, __ATOMIC_RELAXED);
    out->limit = g_spinlock_test_observer.limit;
    out->unmasked = __atomic_load_n(&g_spinlock_test_observer.unmasked,__ATOMIC_RELAXED);
    out->preempt_violations = __atomic_load_n(&g_spinlock_test_observer.preempt_violations,__ATOMIC_RELAXED);
    __atomic_store_n(&g_spinlock_test_observer.target, (spinlock_t *)0,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&g_spinlock_test_observer.active, 0,
                     __ATOMIC_RELEASE);
    return true;
}
#endif

void spinlock_init(spinlock_t *lock)
{
#if HOBBYOS_LOCK_VALIDATOR
    lock_validator_initialize(lock, lock->validator_class);
#else
    lock->locked = 0;
    lock->tickets = 0;
#endif
}

int spin_trylock(spinlock_t *lock)
{
#if HOBBYOS_LOCK_VALIDATOR
    lock_validator_context_guard();
#endif
    preempt_disable();
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
    uint64_t observation = concurrency_measurement_lock_begin(lock, true);
#endif
#if HOBBYOS_LOCK_VALIDATOR
    lock_validation_token_t validation=lock_validator_begin(lock,true,(uintptr_t)__builtin_return_address(0));
    validation.before=lock_validator_stamp();
#endif
    uint32_t expected = __atomic_load_n(&lock->tickets, __ATOMIC_RELAXED);
    if (spinlock_owner(expected) != spinlock_next(expected))
    {
#if HOBBYOS_LOCK_VALIDATOR
        lock_validator_acquired(validation,false,false,(lock_stamp_t){0});
#endif
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
        concurrency_measurement_lock_end(observation, true, false);
#endif
        preempt_enable();
        return 0;
    }

    uint32_t desired = expected + SPINLOCK_NEXT_ONE;
    if (!__atomic_compare_exchange_n(&lock->tickets, &expected, desired,
                                     false, __ATOMIC_ACQUIRE,
                                     __ATOMIC_RELAXED))
    {
#if HOBBYOS_LOCK_VALIDATOR
        lock_validator_acquired(validation,false,false,(lock_stamp_t){0});
#endif
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
        concurrency_measurement_lock_end(observation, true, false);
#endif
        preempt_enable();
        return 0;
    }
    __atomic_store_n(&lock->locked, 1, __ATOMIC_RELAXED);
#if HOBBYOS_LOCK_VALIDATOR
    lock_validator_acquired(validation,true,false,lock_validator_stamp());
#endif
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
    concurrency_measurement_lock_end(observation, true, true);
#endif
    return 1;
}

void spin_lock(spinlock_t *lock)
{
#if HOBBYOS_LOCK_VALIDATOR
    lock_validator_context_guard();
#endif
    preempt_disable();
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
    uint64_t observation = concurrency_measurement_lock_begin(lock, false);
#endif
#if HOBBYOS_LOCK_VALIDATOR
    lock_validation_token_t validation=lock_validator_begin(lock,false,(uintptr_t)__builtin_return_address(0));
    validation.before=lock_validator_stamp();
#endif
    uint32_t state = __atomic_fetch_add(&lock->tickets, SPINLOCK_NEXT_ONE,
                                        __ATOMIC_RELAXED);
    uint16_t ticket = spinlock_next(state);
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
    concurrency_measurement_lock_ticket(observation, (uint16_t)(ticket - spinlock_owner(state)));
#endif
#if defined(HOBBYOS_IRQ_LATENCY) && HOBBYOS_IRQ_LATENCY
    irq_latency_lock_ticket((uintptr_t)lock, (uint16_t)(ticket - spinlock_owner(state)));
#endif
#ifdef HOBBYOS_SELFTEST
    uint16_t distance = (uint16_t)(ticket - spinlock_owner(state));
    spinlock_test_observe(lock, distance);
#endif
    while (spinlock_owner(__atomic_load_n(&lock->tickets,
                                          __ATOMIC_ACQUIRE)) != ticket)
    {
        spin_cpu_relax();
    }
    __atomic_store_n(&lock->locked, 1, __ATOMIC_RELAXED);
#if HOBBYOS_LOCK_VALIDATOR
    lock_validator_acquired(validation,true,ticket!=spinlock_owner(state),lock_validator_stamp());
#endif
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
    concurrency_measurement_lock_end(observation, false, true);
#endif
}

static void spin_release(spinlock_t *lock)
{
#if defined(HOBBYOS_IRQ_ENTRY_DIAGNOSTIC) && HOBBYOS_IRQ_ENTRY_DIAGNOSTIC
    irq_latency_interior_before_unlock((uintptr_t)lock);
#endif
#if HOBBYOS_LOCK_VALIDATOR
    lock_release_token_t release=lock_validator_release_prepare(lock);
#endif
    __atomic_store_n(&lock->locked, 0, __ATOMIC_RELAXED);

    /* x86 little-endian owner halfword: do not retry against new tickets.
     * The locked RMW publishes prior stores and cannot carry into next. */
    _Static_assert(__alignof__(spinlock_t) >= sizeof(uint32_t),
                   "ticket word must be naturally aligned");
    __asm__ volatile("lock addw $1, %0" : "+m"(lock->tickets) :: "memory", "cc");
#if HOBBYOS_LOCK_VALIDATOR
    lock_validator_release_finish(release);
#endif
}

void spin_unlock(spinlock_t *lock)
{
    spin_release(lock);
    preempt_enable();
}

irq_flags_t spin_lock_irqsave(spinlock_t *lock)
{
    irq_flags_t flags = irq_save();
#if defined(HOBBYOS_IRQ_LATENCY) && HOBBYOS_IRQ_LATENCY
    irq_latency_lock_token_t token = irq_latency_lock_wait((uintptr_t)lock);
#endif
    spin_lock(lock);
#if defined(HOBBYOS_IRQ_LATENCY) && HOBBYOS_IRQ_LATENCY
    irq_latency_lock_acquired((uintptr_t)lock, token);
#endif
    return flags;
}

void spin_unlock_irqrestore(spinlock_t *lock, irq_flags_t flags)
{
    spin_release(lock);
#if defined(HOBBYOS_IRQ_LATENCY) && HOBBYOS_IRQ_LATENCY
    irq_latency_lock_released((uintptr_t)lock);
#endif
    preempt_enable_no_resched();
    irq_restore(flags);
}
