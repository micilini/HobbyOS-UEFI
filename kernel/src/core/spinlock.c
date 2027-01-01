#include "spinlock.h"
#include "irq_latency_interior.h"
#include "../smp/cpu_local.h"
#include "concurrency_measurement.h"
#include "preempt.h"
#ifdef HOBBYOS_INPUT_TIMING
#include "input_intervals.h"
#endif

/* P orders node publication. A orders admission. D counts every admission
 * until release, including a pending, direct or still unpublished position. */
#define QUEUE_NODES       4u
/* O/Pending [0..1], tail [8..23], publication [24..35],
 * depth [40..51] and arrival [52..63]. Native wrap of A is intentional. */
#define QUEUE_RING        4096u
#define QUEUE_MASK        (QUEUE_RING - 1u)
#define QUEUE_TAIL_SHIFT  8u
#define QUEUE_TAIL_MASK   (UINT64_C(65535) << QUEUE_TAIL_SHIFT)
#define QUEUE_P_SHIFT     24u
#define QUEUE_P_MASK      (UINT64_C(4095) << QUEUE_P_SHIFT)
#define QUEUE_A_SHIFT     52u
#define QUEUE_ARRIVAL     ((UINT64_C(1) << QUEUE_A_SHIFT) + SPINLOCK_DEPTH_ONE)

_Static_assert(HOBBYOS_MAX_CPUS <= QUEUE_RING && CPU_SLOT_INVALID >= HOBBYOS_MAX_CPUS,
               "one live rank per CPU per lock");
_Static_assert(HOBBYOS_MAX_CPUS * QUEUE_NODES <= UINT16_MAX, "tail encoding");
_Static_assert(__atomic_always_lock_free(sizeof(uint64_t), 0), "native word required");

typedef struct {
    uint32_t active;
    uint32_t next;
    uint32_t promoted;
} __attribute__((aligned(CPU_LOCAL_ALIGNMENT))) queue_node_t;

_Static_assert(sizeof(queue_node_t) == CPU_LOCAL_ALIGNMENT, "private polling line");
static queue_node_t queue_nodes[HOBBYOS_MAX_CPUS][QUEUE_NODES];

#if defined(HOBBYOS_QUEUED_LOCK_HOST_TEST)
#define QUEUE_EVENT(event, word, code) queue_probe(#event, lock, word, code)
#elif defined(HOBBYOS_SELFTEST)
typedef enum {
    event_pending, event_published, event_linked, event_local_wait,
    event_promoted, event_signalled, event_returned, event_direct,
    event_acquired, event_release_attempt, event_reserved, event_claim,
    event_link_wait, event_pending_attempt, event_admitted,
    event_try_attempt, event_try_success
} queue_event_t;
static void queue_observe(spinlock_t *lock, queue_event_t event,
                          uint64_t state, uint32_t rank);
#define QUEUE_EVENT(event, word, code) queue_observe(lock, event_##event, word, code)
#else
#define QUEUE_EVENT(event, word, code) ((void)0)
#endif

static inline uint32_t queue_tail(uint64_t state)
{
    return (state & QUEUE_TAIL_MASK) >> QUEUE_TAIL_SHIFT;
}

static inline uint32_t queue_head(uint64_t state)
{
    return ((state >> QUEUE_A_SHIFT) - spinlock_depth(state)) & QUEUE_MASK;
}

static inline uint64_t queue_advance(uint64_t state)
{
    return (state & ~QUEUE_P_MASK) | ((state + (UINT64_C(1) << QUEUE_P_SHIFT)) & QUEUE_P_MASK);
}

static inline queue_node_t *queue_node(uint32_t code)
{
    uint32_t id = code - 1u;
    return &queue_nodes[id / QUEUE_NODES][id % QUEUE_NODES];
}

static uint32_t queue_reserve(spinlock_t *lock)
{
    (void)lock;
    cpu_slot_t slot;
    if (!cpu_local_current_slot(&slot) || slot >= HOBBYOS_MAX_CPUS)
        return 0;

    for (uint32_t index = 0; index < QUEUE_NODES; ++index) {
        queue_node_t *node = &queue_nodes[slot][index];
        uint32_t unused = 0;
        if (!__atomic_compare_exchange_n(&node->active, &unused, 1, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            continue;
        /* An interrupt at this point must skip this node. */
        uint32_t code = 1u + slot * QUEUE_NODES + index;
        QUEUE_EVENT(reserved, 0, code);
        __atomic_store_n(&node->promoted, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&node->next, 0, __ATOMIC_RELAXED);
        return code;
    }
    return 0;
}

static inline bool queue_replace(spinlock_t *lock, uint64_t *state, uint64_t desired)
{
    return __atomic_compare_exchange_n(&lock->word, state, desired, false,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

/* No other rank can consume this pending bit. Direct waiters and promoted
 * nodes also require their turn, including across holes in the node list. */
static void queue_take(spinlock_t *lock, uint32_t rank, uint64_t pending, uint32_t code)
{
    uint64_t state;
    for (;;) {
        state = spinlock_state(lock);
        if ((state & (SPINLOCK_OWNED | SPINLOCK_PENDING)) != pending ||
            queue_head(state) != rank) {
#if defined(HOBBYOS_QUEUED_LOCK_HOST_TEST)
            if (!(state & (SPINLOCK_PENDING | SPINLOCK_OWNED)))
                QUEUE_EVENT(earlier_rank, state, code);
#endif
            spin_cpu_relax();
            continue;
        }
        uint64_t desired = (state & ~pending) | SPINLOCK_OWNED;
        if (code && queue_tail(state) == code)
            desired &= ~QUEUE_TAIL_MASK;
        QUEUE_EVENT(claim, state, code);
        if (queue_replace(lock, &state, desired))
            break;
    }
    if (!code) return;

    queue_node_t *node = queue_node(code);
    if (queue_tail(state) != code) {
        /* A successor has replaced the tail. It may still be between its
         * publication and its last access to us. Finish here, before the
         * critical section, so the release path has no remote dependency. */
        uint32_t next;
        QUEUE_EVENT(link_wait, state, code);
        while (!(next = __atomic_load_n(&node->next, __ATOMIC_ACQUIRE)))
            spin_cpu_relax();
        __atomic_store_n(&queue_node(next)->promoted, 1, __ATOMIC_RELEASE);
        QUEUE_EVENT(signalled, state, next);
    }
    __atomic_store_n(&node->active, 0, __ATOMIC_RELEASE);
    QUEUE_EVENT(returned, state, code);
}

static void queue_publish(spinlock_t *lock, uint32_t rank)
{
    uint64_t state;
    while (((state = spinlock_state(lock)) & QUEUE_P_MASK) != ((uint64_t)rank << QUEUE_P_SHIFT))
        spin_cpu_relax();

    /* Until P advances no later position can change the queue. A release
     * can race this choice. A failed CAS gives no permission to proceed. */
    if (queue_head(state) == rank &&
        queue_replace(lock, &state, queue_advance(state) | SPINLOCK_OWNED))
        return;

    if ((state & SPINLOCK_OWNED) && ((rank - queue_head(state)) & QUEUE_MASK) == 1u &&
        !(state & (SPINLOCK_PENDING | QUEUE_TAIL_MASK))) {
        QUEUE_EVENT(pending_attempt, state, rank);
        if (queue_replace(lock, &state, queue_advance(state) | SPINLOCK_PENDING)) {
            QUEUE_EVENT(pending, state, rank);
            queue_take(lock, rank, SPINLOCK_PENDING, 0);
            return;
        }
    }

    uint32_t code = queue_reserve(lock);
    for (;;) {
        uint64_t desired = queue_advance(state);
        if (code)
            desired = (desired & ~QUEUE_TAIL_MASK) | (code << QUEUE_TAIL_SHIFT);
        if (queue_replace(lock, &state, desired))
            break;
    }

    if (!code) {
        QUEUE_EVENT(direct, state, rank);
    } else {
        uint32_t previous = queue_tail(state);
        QUEUE_EVENT(published, state, code);
        if (previous) {
            /* Only the successful publication identifies a live predecessor. */
            __atomic_store_n(&queue_node(previous)->next, code, __ATOMIC_RELEASE);
            queue_node_t *node = queue_node(code);
            QUEUE_EVENT(linked, state, code);
            if (!__atomic_load_n(&node->promoted, __ATOMIC_ACQUIRE)) {
                QUEUE_EVENT(local_wait, state, code);
                do {
                    spin_cpu_relax();
                } while (!__atomic_load_n(&node->promoted, __ATOMIC_ACQUIRE));
            }
            QUEUE_EVENT(promoted, state, code);
        }
    }
    queue_take(lock, rank, 0, code);
}


#ifdef HOBBYOS_SELFTEST
typedef struct
{
    spinlock_t *target;
    spinlock_test_paths_t paths;
    volatile uint64_t observations;
    volatile uint64_t contended;
    volatile uint64_t violations;
    volatile uint64_t unmasked, preempt_violations;
    volatile uint32_t max_distance;
    uint32_t limit;
    volatile uint8_t active;
} spinlock_test_observer_state_t;

static spinlock_test_observer_state_t g_spinlock_test_observer;

static bool queue_target(spinlock_t *lock)
{
    return __atomic_load_n(&g_spinlock_test_observer.active, __ATOMIC_ACQUIRE) == 2 &&
           __atomic_load_n(&g_spinlock_test_observer.target, __ATOMIC_RELAXED) == lock;
}

/* Only the private fixture instance participates. Observation never grants
 * ownership or imposes an order on a pair of competing admissions. */
static void queue_observe(spinlock_t *lock, queue_event_t event,
                          uint64_t state, uint32_t rank)
{
    if (!queue_target(lock)) return;

    spinlock_test_paths_t *paths = &g_spinlock_test_observer.paths;
    uint64_t *counter;
    switch (event) {
    case event_pending: counter = &paths->pending; break;
    case event_published: counter = &paths->published; break;
    case event_linked: counter = &paths->linked; break;
    case event_local_wait: counter = &paths->waited; break;
    case event_promoted: counter = &paths->promoted; break;
    case event_signalled: counter = &paths->signalled; break;
    case event_returned: counter = &paths->returned; break;
    case event_direct: counter = &paths->direct; break;
    case event_acquired: {
        uint64_t held = spinlock_state(lock);
        if (!(held & SPINLOCK_OWNED) || queue_head(held) != rank)
            __atomic_add_fetch(&paths->invalid, 1, __ATOMIC_RELAXED);
        counter = &paths->acquired;
        break;
    }
    case event_release_attempt:
        if (!(state & SPINLOCK_OWNED))
            __atomic_add_fetch(&paths->invalid, 1, __ATOMIC_RELAXED);
        counter = &paths->releasing;
        break;
    default: return;
    }
    __atomic_add_fetch(counter, 1, __ATOMIC_RELAXED);
}

bool spinlock_test_queue_ready(spinlock_t *lock, uint32_t workers)
{
    if (!queue_target(lock)) return false;
    spinlock_test_paths_t *paths = &g_spinlock_test_observer.paths;
    return workers <= 1 ||
        (__atomic_load_n(&paths->pending, __ATOMIC_ACQUIRE) &&
         (workers <= 3 || __atomic_load_n(&paths->waited, __ATOMIC_ACQUIRE) >= workers - 3));
}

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
    if (!lock || limit > UINT16_MAX ||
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
    g_spinlock_test_observer.paths = (spinlock_test_paths_t){0};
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
    /* The fixture joins all target users before ending the observation. */
    out->paths = g_spinlock_test_observer.paths;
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
    /* Fresh storage is zero. Even an invalid reuse must never erase a user. */
    if (!spinlock_quiescent(lock)) return;
    __atomic_store_n(&lock->word, 0, __ATOMIC_RELAXED);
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
#ifdef HOBBYOS_INPUT_TIMING
    uint64_t wait_start = input_intervals_before();
#endif
#if HOBBYOS_LOCK_VALIDATOR
    lock_validation_token_t validation=lock_validator_begin(lock,true,(uintptr_t)__builtin_return_address(0));
    validation.before=lock_validator_attempt_stamp(validation.attempt.token);
#endif
    uint64_t expected = __atomic_load_n(&lock->word, __ATOMIC_RELAXED);
    if (expected != 0)
    {
#if HOBBYOS_LOCK_VALIDATOR
        lock_validator_acquired(validation,false,false,(lock_stamp_t){0});
#endif
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
        concurrency_measurement_lock_end(observation, true, false);
#endif
#ifdef HOBBYOS_INPUT_TIMING
        input_intervals_acquire(wait_start, (uintptr_t)lock, false);
#endif
        preempt_enable();
        return 0;
    }

    QUEUE_EVENT(try_attempt, expected, 0);
    uint64_t desired = SPINLOCK_HELD;
    if (!__atomic_compare_exchange_n(&lock->word, &expected, desired,
                                     false, __ATOMIC_ACQUIRE,
                                     __ATOMIC_RELAXED))
    {
#if HOBBYOS_LOCK_VALIDATOR
        lock_validator_acquired(validation,false,false,(lock_stamp_t){0});
#endif
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
        concurrency_measurement_lock_end(observation, true, false);
#endif
#ifdef HOBBYOS_INPUT_TIMING
        input_intervals_acquire(wait_start, (uintptr_t)lock, false);
#endif
        preempt_enable();
        return 0;
    }
    QUEUE_EVENT(try_success, SPINLOCK_HELD, 0);
#ifdef HOBBYOS_INPUT_TIMING
    input_intervals_acquire(wait_start, (uintptr_t)lock, true);
#endif
#if HOBBYOS_LOCK_VALIDATOR
    lock_validator_acquired(validation,true,false,lock_validator_attempt_stamp(validation.attempt.token));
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
#ifdef HOBBYOS_INPUT_TIMING
    uint64_t wait_start = input_intervals_before();
#endif
#if HOBBYOS_LOCK_VALIDATOR
    lock_validation_token_t validation=lock_validator_begin(lock,false,(uintptr_t)__builtin_return_address(0));
    validation.before=lock_validator_attempt_stamp(validation.attempt.token);
#endif
    uint64_t state = 0;
    bool fast = __atomic_compare_exchange_n(&lock->word, &state, SPINLOCK_HELD,
                                             false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
    if (!fast)
        state = __atomic_fetch_add(&lock->word, QUEUE_ARRIVAL, __ATOMIC_ACQ_REL);

    uint16_t distance = (uint16_t)spinlock_depth(state);
    (void)distance;
    QUEUE_EVENT(admitted, state, fast ? QUEUE_MASK : state >> QUEUE_A_SHIFT);
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
    concurrency_measurement_lock_ticket(observation, distance);
#endif
#if defined(HOBBYOS_IRQ_LATENCY) && HOBBYOS_IRQ_LATENCY
    irq_latency_lock_ticket((uintptr_t)lock, distance);
#endif
#ifdef HOBBYOS_SELFTEST
    spinlock_test_observe(lock, distance);
#endif
    if (!fast)
        queue_publish(lock, state >> QUEUE_A_SHIFT);
    QUEUE_EVENT(acquired, state, fast ? QUEUE_MASK : state >> QUEUE_A_SHIFT);
#ifdef HOBBYOS_INPUT_TIMING
    input_intervals_acquire(wait_start, (uintptr_t)lock, true);
#endif
#if HOBBYOS_LOCK_VALIDATOR
    lock_validator_acquired(validation,true,distance!=0,lock_validator_attempt_stamp(validation.attempt.token));
#endif
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
    concurrency_measurement_lock_end(observation, false, true);
#endif
}

static void spin_release(spinlock_t *lock)
{
#ifdef HOBBYOS_INPUT_TIMING
    input_intervals_release((uintptr_t)lock);
#endif
#if defined(HOBBYOS_IRQ_ENTRY_DIAGNOSTIC) && HOBBYOS_IRQ_ENTRY_DIAGNOSTIC
    irq_latency_interior_before_unlock((uintptr_t)lock);
#endif
#if HOBBYOS_LOCK_VALIDATOR
    lock_release_token_t release=lock_validator_release_prepare(lock);
#endif
    uint64_t state = __atomic_load_n(&lock->word, __ATOMIC_RELAXED);
    QUEUE_EVENT(release_attempt, state, 0);
    /* A failed final drain implies an arrival that cannot leave before us.
     * Removing exactly O and one admission never borrows into another field. */
    if (spinlock_depth(state) != 1u ||
        !__atomic_compare_exchange_n(&lock->word, &state, 0, false,
                                     __ATOMIC_RELEASE, __ATOMIC_RELAXED))
        __atomic_fetch_sub(&lock->word, SPINLOCK_HELD, __ATOMIC_RELEASE);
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
