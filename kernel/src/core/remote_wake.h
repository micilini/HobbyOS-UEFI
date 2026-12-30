#ifndef HOBBYOS_REMOTE_WAKE_H
#define HOBBYOS_REMOTE_WAKE_H

#include "task.h"
#include "panic.h"

/* Deterministic scheduling points in the actual hosted translation unit.
 * Every kernel role compiles these calls away. */
#ifdef HOBBYOS_REMOTE_WAKE_HOST_TEST
void remote_wake_host_boundary(unsigned point, uint32_t index);
#define REMOTE_WAKE_BOUNDARY(point,index) remote_wake_host_boundary(point,index)
#else
#define REMOTE_WAKE_BOUNDARY(point,index) ((void)0)
#endif

/* An inbox is a set of independent lanes, one per non-idle stack owner.
 * Only the task owning that stack can reserve its lane. The delivery pin
 * excludes stack retirement until the consumer has released the lane. */
#define REMOTE_WAKE_WORDS ((STACK_TASK_SLOTS + 63u) / 64u)
#define REMOTE_WAKE_BUDGET 8u

typedef struct {
    uint64_t generation;
    task_wake_intent_t value;
} remote_wake_cell_t;

typedef struct {
    _Alignas(64) uint64_t bits[REMOTE_WAKE_WORDS];
    uint64_t published;
    /* Single-consumer state accessed only by the owner with IF clear. */
    uint64_t consumed, busy, budget_exits;
    uint32_t cursor;
    uint8_t draining, due;
} remote_wake_queue_t;

_Static_assert(STACK_TASK_SLOTS % 64u == 0, "complete remote wake words");
_Static_assert(__atomic_always_lock_free(8, 0), "wake publication requires native atomics");

static inline bool remote_wake_reserve(remote_wake_cell_t *cell, uint64_t generation)
{
    uint64_t free = 0;
    return generation && __atomic_compare_exchange_n(&cell->generation, &free, generation,
        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static inline bool remote_wake_release(remote_wake_cell_t *cell, uint64_t generation)
{
    return generation && __atomic_compare_exchange_n(&cell->generation, &generation, 0,
        false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

static inline uint64_t remote_wake_bit(uint32_t cell)
{
    return UINT64_C(1) << (cell % 64u);
}

static inline bool remote_wake_pending(const remote_wake_queue_t *queue)
{
    for (uint32_t i = 0; i < REMOTE_WAKE_WORDS; ++i)
        if (__atomic_load_n(&queue->bits[i], __ATOMIC_ACQUIRE)) return true;
    return false;
}

static inline void remote_wake_publish(remote_wake_queue_t *queue, remote_wake_cell_t *cells,
                                       const task_wake_intent_t *intent)
{
    if (intent->cell >= STACK_TASK_SLOTS || !intent->cell_generation ||
        __atomic_load_n(&cells[intent->cell].generation, __ATOMIC_ACQUIRE) != intent->cell_generation)
        kpanic("SCHED: lost wake reservation");
    uint64_t mask = remote_wake_bit(intent->cell);
    REMOTE_WAKE_BOUNDARY(1,intent->cell);
    cells[intent->cell].value = *intent;
    REMOTE_WAKE_BOUNDARY(2,intent->cell);
    if (__atomic_fetch_or(&queue->bits[intent->cell / 64u], mask, __ATOMIC_RELEASE) & mask)
        kpanic("SCHED: duplicate wake publication");
    REMOTE_WAKE_BOUNDARY(3,intent->cell);
    /* From the bit release onward a consumer may already have reused the cell. */
    __atomic_add_fetch(&queue->published, 1, __ATOMIC_RELAXED);
}

/* A bounded circular traversal. An unsuccessful try advances the cursor
 * without releasing the published bit. New arrivals behind the cursor remain
 * visible to the final recheck. */
static inline bool remote_wake_next(remote_wake_queue_t *queue, uint32_t *remaining,
                                    uint32_t *out)
{
    while (*remaining) {
        uint32_t start = queue->cursor, offset = start % 64u;
        uint32_t span = 64u - offset;
        if (span > *remaining) span = *remaining;
        uint64_t word = __atomic_load_n(&queue->bits[start / 64u], __ATOMIC_ACQUIRE);
        word >>= offset;
        if (span < 64u) word &= (UINT64_C(1) << span) - 1;
        uint32_t step = word ? (uint32_t)__builtin_ctzll(word) + 1u : span;
        queue->cursor = (start + step) % STACK_TASK_SLOTS;
        *remaining -= step;
        if (word) {
            *out = start + step - 1u;
            return true;
        }
    }
    return false;
}

static inline bool remote_wake_claim(remote_wake_queue_t *queue, remote_wake_cell_t *cells,
                                     uint32_t index, uint64_t generation)
{
    if (index >= STACK_TASK_SLOTS || !generation ||
        __atomic_load_n(&cells[index].generation, __ATOMIC_ACQUIRE) != generation) return false;
    uint64_t mask = remote_wake_bit(index);
    return (__atomic_fetch_and(&queue->bits[index / 64u], ~mask, __ATOMIC_ACQ_REL) & mask) != 0;
}

#endif
