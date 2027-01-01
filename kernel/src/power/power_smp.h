#ifndef HOBBYOS_POWER_SMP_H
#define HOBBYOS_POWER_SMP_H

#include <stdbool.h>
#include <stdint.h>

#define POWER_SMP_TIMEOUT_MS 250u
#define POWER_SMP_GATHER 1u

/* Thread context, IF set, no pins. Preflight does not reserve any CPU. */
bool power_smp_ready(uint32_t *online);

/* Call after driver shutdown. Success is terminal: IF clear, other CPUs
 * parked, no further scheduling, locks or interrupt-driven I/O permitted.
 * Failure releases all waiters and restores the caller's IF. In that case
 * parked reports the last observed confirmations, not a surviving hold. */
bool power_smp_park(uint32_t *online, uint32_t *parked);

/* Terminal operations which require the original firmware processor. */
bool power_smp_committed_on_bsp(void);

/* LAPIC tick only, after EOI and outermost journal exit, before preemption.
 * No CPU-local lookup or clock access on the ordinary tick path. */
extern uint64_t g_power_smp_request;
void power_smp_respond(uint64_t request, uint64_t interrupted_flags);

static inline void power_smp_tick(uint64_t interrupted_flags)
{
    uint64_t request = __atomic_load_n(&g_power_smp_request, __ATOMIC_ACQUIRE);
    if (__builtin_expect((request & 3u) == POWER_SMP_GATHER, 0))
        power_smp_respond(request, interrupted_flags);
}

#endif
