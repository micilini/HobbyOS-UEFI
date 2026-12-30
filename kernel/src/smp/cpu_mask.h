#ifndef HOBBYOS_CPU_MASK_H
#define HOBBYOS_CPU_MASK_H
#include <stdbool.h>
#include <stdint.h>
#include "cpu_limits.h"

#define SMP_MASK_WORDS ((HOBBYOS_MAX_CPUS + 63u) / 64u)
typedef struct { uint64_t words[SMP_MASK_WORDS]; } smp_mask_t;

static inline unsigned smp_words(unsigned count)
{ return (count + 63u) / 64u; }

static inline bool smp_has(const smp_mask_t *set, unsigned slot)
{
    return slot < HOBBYOS_MAX_CPUS &&
        (set->words[slot / 64] & (UINT64_C(1) << (slot % 64)));
}

static inline bool smp_add(smp_mask_t *set, unsigned slot)
{
    if (slot >= HOBBYOS_MAX_CPUS) return false;
    set->words[slot / 64] |= UINT64_C(1) << (slot % 64);
    return true;
}

static inline void smp_remove(smp_mask_t *set, unsigned slot)
{
    if (slot < HOBBYOS_MAX_CPUS)
        set->words[slot / 64] &= ~(UINT64_C(1) << (slot % 64));
}

static inline bool smp_within(const smp_mask_t *set, unsigned count)
{
    if (!set || !count || count > HOBBYOS_MAX_CPUS) return false;
    unsigned n = smp_words(count);
    if (count % 64 && set->words[n-1] >> (count % 64)) return false;
    for (unsigned i = n; i < SMP_MASK_WORDS; ++i)
        if (set->words[i]) return false;
    return true;
}

static inline unsigned smp_next(const smp_mask_t *set, unsigned start)
{
    if (start >= HOBBYOS_MAX_CPUS) return UINT32_MAX;
    unsigned i = start / 64;
    uint64_t bits = set->words[i] & (UINT64_MAX << (start % 64));
    while (!bits) {
        if (++i == SMP_MASK_WORDS) return UINT32_MAX;
        bits = set->words[i];
    }
    unsigned found=64u * i + (unsigned)__builtin_ctzll(bits);
    return found < HOBBYOS_MAX_CPUS ? found : UINT32_MAX;
}

static inline unsigned smp_first(const smp_mask_t *set)
{ return smp_next(set, 0); }

static inline bool smp_equal(const smp_mask_t *a, const smp_mask_t *b)
{
    for (unsigned i=0;i<SMP_MASK_WORDS;++i)
        if (a->words[i]!=b->words[i]) return false;
    return true;
}

static inline bool smp_empty(const smp_mask_t *set)
{ return smp_first(set) == UINT32_MAX; }

/* Legacy diagnostic field. Admission and reclamation always inspect all slots. */
static inline uint32_t smp_low_bit(unsigned slot)
{ return slot < 32 ? UINT32_C(1) << slot : 0; }

static inline uint32_t smp_low_mask(unsigned count)
{ return count >= 32 ? UINT32_MAX : (UINT32_C(1) << count) - 1; }

#endif
