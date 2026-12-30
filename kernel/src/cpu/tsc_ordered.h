#ifndef HOBBYOS_TSC_ORDERED_H
#define HOBBYOS_TSC_ORDERED_H

#include <stdint.h>

/* Intel TSC/MSR/SSE2 capability is established before this interface is used.
 * Stores/loads before and execution after the counter have explicit fences. */
static inline uint64_t tsc_ordered(void)
{
#ifdef HOBBYOS_TSC_HOSTED
    extern uint64_t tsc_hosted_counter(void);
    return tsc_hosted_counter();
#else
    uint32_t lo, hi;
    __asm__ volatile("mfence; lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
#endif
}

#endif
