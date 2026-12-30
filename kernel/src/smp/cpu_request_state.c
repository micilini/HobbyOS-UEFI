#include "cpu_request.h"


bool cpu_request_context_valid(bool interrupts_enabled, uint32_t irq_depth,
    bool thread_context, bool runtime_ready, bool panic, bool critical)
{
    return interrupts_enabled && !irq_depth && thread_context && runtime_ready &&
        !panic && !critical;
}

bool cpu_request_admit(cpu_request_storage_t *s)
{
    if (!s) return false;
    uint32_t free = 0;
    return __atomic_compare_exchange_n(&s->owner, &free, 1, false,
                                       __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

cpu_request_status_t cpu_request_publish(cpu_request_storage_t *s,
                                         const cpu_request_spec_t *spec)
{
    if (!s || !spec || !__atomic_load_n(&s->owner, __ATOMIC_RELAXED) ||
        __atomic_load_n(&s->active, __ATOMIC_ACQUIRE)) return CPU_REQUEST_INVALID;
    if (s->quarantined) return CPU_REQUEST_QUARANTINED;
    if (s->next_generation >= (UINT64_MAX >> 2)) return CPU_REQUEST_EXHAUSTED;
    if (!smp_within(&spec->target_set,HOBBYOS_MAX_CPUS) || smp_empty(&spec->target_set) || !spec->root || (spec->root & 4095) ||
        (spec->root & ~UINT64_C(0x000ffffffffff000)) ||
        !tlb_interval_valid(&spec->interval)) return CPU_REQUEST_INVALID;
    if (spec->operation != CPU_REQUEST_INVALIDATE
        && spec->operation != CPU_REQUEST_CACHE_WRITEBACK
        && spec->operation != CPU_REQUEST_CACHE_RANGE
#ifdef HOBBYOS_SELFTEST
        && spec->operation != CPU_REQUEST_SAMPLE
        && spec->operation != CPU_REQUEST_PROTECTION
#endif
       ) return CPU_REQUEST_INVALID;
    /* Fine geometry and present ownership are checked before submission. This
     * copied service operand is additionally bounded and cannot be a physical
     * address cast to a pointer. Runtime per-CPU capability checks precede use. */
    if (spec->operation == CPU_REQUEST_CACHE_RANGE &&
        (!spec->interval.pages || spec->interval.pages > 64 ||
         spec->interval.first < UINT64_C(0xffff800000000000))) return CPU_REQUEST_INVALID;
#ifdef HOBBYOS_SELFTEST
    if (spec->operation==CPU_REQUEST_PROTECTION && spec->interval.pages) return CPU_REQUEST_INVALID;
#endif
    /* One publisher owns this scratch area, including on a refused request.
     * Linear probing always has a free bucket at half occupancy or less. */
    const unsigned buckets = 2u * HOBBYOS_MAX_CPUS;
    for (unsigned i=0; i<buckets; ++i) s->identities[i]=0;
    for (unsigned slot=smp_first(&spec->target_set); slot!=UINT32_MAX;
         slot=smp_next(&spec->target_set,slot+1)) {
        uint32_t id=spec->apic[slot];
        if (id == UINT32_MAX) return CPU_REQUEST_INVALID;
        unsigned bucket=(id ^ (id >> 16)) % buckets;
        while (s->identities[bucket]) {
            if (spec->apic[s->identities[bucket]-1] == id) return CPU_REQUEST_INVALID;
            bucket=(bucket+1) % buckets;
        }
        s->identities[bucket]=slot+1;
    }
    smp_mask_t previous=s->spec.target_set;
    s->spec = *spec;
    s->spec.generation = ++s->next_generation;
    for (unsigned i=0; i<SMP_MASK_WORDS; ++i) previous.words[i]|=spec->target_set.words[i];
    for (unsigned slot=smp_first(&previous); slot!=UINT32_MAX;
         slot=smp_next(&previous,slot+1)) {
        s->samples[slot] = (cpu_request_sample_t){0};
        __atomic_store_n(&s->publication[slot],
            smp_has(&spec->target_set,slot) ?
            (s->spec.generation << 2) | 1 : 0, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&s->active, s->spec.generation, __ATOMIC_RELEASE);
    return CPU_REQUEST_OK;
}

bool cpu_request_handle(cpu_request_storage_t *s, uint32_t slot,
    uint32_t apic, cpu_request_execute_fn execute, void *context)
{
    if (!s || slot >= HOBBYOS_MAX_CPUS || !execute) return false;
    uint64_t generation = __atomic_load_n(&s->active, __ATOMIC_ACQUIRE);
    if (!generation) return false;
    uint64_t pending = (generation << 2) | 1;
    if (!__atomic_compare_exchange_n(&s->publication[slot], &pending,
            (generation << 2) | 2, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return false;
    cpu_request_sample_t sample = {.slot = slot, .apic = apic};
    sample.success = s->spec.apic[slot] == apic &&
        execute(context, &s->spec, &sample);
    s->samples[slot] = sample;
    /* No storage reads or writes are permitted after publishing completion. */
    __atomic_store_n(&s->publication[slot], (generation << 2) | 3, __ATOMIC_RELEASE);
    return true;
}

void cpu_request_collect(const cpu_request_storage_t *s, cpu_request_result_t *out)
{
    if (!s || !out) return;
    out->generation = s->spec.generation;
    out->requested = (uint32_t)s->spec.target_set.words[0];
    out->target_count = out->ack_count = out->missing_count = out->failed_count = 0;
    out->acknowledged = out->failed = 0;
    for (unsigned slot=smp_first(&s->spec.target_set); slot!=UINT32_MAX;
         slot=smp_next(&s->spec.target_set,slot+1)) {
        ++out->target_count;
        uint32_t bit = smp_low_bit(slot);
        if (__atomic_load_n(&s->publication[slot], __ATOMIC_ACQUIRE) ==
            ((out->generation << 2) | 3)) {
            if (s->samples[slot].success) {
                out->acknowledged |= bit;
                ++out->ack_count;
            } else {
                out->failed |= bit;
                ++out->failed_count;
            }
        } else ++out->missing_count;
    }
    out->missing = out->requested & ~(out->acknowledged | out->failed);
}

bool cpu_request_retire(cpu_request_storage_t *s, bool success)
{
    if (!s || !__atomic_load_n(&s->owner, __ATOMIC_RELAXED)) return false;
    cpu_request_result_t result = {0};
    cpu_request_collect(s, &result);
    bool safe = success && result.target_count && cpu_request_complete(&result);
    if (!safe) s->quarantined = true;
    /* Closing publication does not revoke a claimed handler. On failure the
     * storage remains immutable forever, including operands and late results. */
    __atomic_store_n(&s->active, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s->owner, 0, __ATOMIC_RELEASE);
    return safe;
}
