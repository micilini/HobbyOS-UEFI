#include "cpu_topology_internal.h"

static bool identity_equal(const cpu_topology_identity_t *a,
                           const cpu_topology_identity_t *b)
{
    return a->slot == b->slot && a->apic_id == b->apic_id &&
           a->acpi_id == b->acpi_id && a->is_bsp == b->is_bsp;
}

bool cpu_topology_mask_contains(const cpu_topology_mask_t *mask, uint32_t slot)
{
    return mask && slot < HOBBYOS_MAX_CPUS &&
           (mask->words[slot / 64u] & (UINT64_C(1) << (slot % 64u)));
}

static void mask_add(cpu_topology_mask_t *mask, uint32_t slot)
{
    mask->words[slot / 64u] |= UINT64_C(1) << (slot % 64u);
}

static bool mask_equal(const cpu_topology_mask_t *a, const cpu_topology_mask_t *b)
{
    for (uint32_t word = 0; word < CPU_TOPOLOGY_MASK_WORDS; ++word)
        if (a->words[word] != b->words[word]) return false;
    return true;
}

static bool mask_subset(const cpu_topology_mask_t *a, const cpu_topology_mask_t *b)
{
    for (uint32_t word = 0; word < CPU_TOPOLOGY_MASK_WORDS; ++word)
        if (a->words[word] & ~b->words[word]) return false;
    return true;
}

static bool first_member(const cpu_topology_mask_t *mask, uint32_t slot)
{
    if (!cpu_topology_mask_contains(mask, slot)) return false;
    for (uint32_t prior = 0; prior < slot; ++prior)
        if (cpu_topology_mask_contains(mask, prior)) return false;
    return true;
}

cpu_topology_result_t cpu_topology_store_prepare(cpu_topology_store_t *s,
    const cpu_topology_identity_t *identities, uint32_t count)
{
    if (!s || !identities || !count) return CPU_TOPOLOGY_INVALID;
    if (count > HOBBYOS_MAX_CPUS) return CPU_TOPOLOGY_CAPACITY;
    if (__atomic_load_n(&s->prepared, __ATOMIC_ACQUIRE)) return CPU_TOPOLOGY_SEALED;
    uint32_t bsps = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (identities[i].slot != i || identities[i].is_bsp > 1)
            return CPU_TOPOLOGY_IDENTITY;
        bsps += identities[i].is_bsp;
        for (uint32_t j = 0; j < i; ++j)
            if (identities[i].apic_id == identities[j].apic_id)
                return CPU_TOPOLOGY_IDENTITY;
    }
    if (bsps != 1) return CPU_TOPOLOGY_IDENTITY;
    s->count = count;
    s->generation = 1;
    for (uint32_t i = 0; i < count; ++i) s->identities[i] = identities[i];
    __atomic_store_n(&s->prepared, 1, __ATOMIC_RELEASE);
    return CPU_TOPOLOGY_OK;
}

static void query_one(cpu_topology_raw_t *raw, uint32_t index,
                      cpu_topology_cpuid_fn query, void *context)
{
    cpu_topology_query_t *q = &raw->queries[index];
    q->queried = query(context, q->leaf, q->subleaf, &q->regs) ? 1u : 2u;
}

static void query_levels(cpu_topology_raw_t *raw, uint32_t first,
                         cpu_topology_cpuid_fn query, void *context)
{
    for (uint32_t i = 0; i < CPU_TOPOLOGY_LEVELS; ++i) {
        query_one(raw, first + i, query, context);
        const cpu_topology_query_t *q = &raw->queries[first + i];
        if (q->queried != 1 || !(q->regs.ebx & 65535u)) break;
    }
}

cpu_topology_result_t cpu_topology_store_collect(cpu_topology_store_t *s,
    uint32_t slot, cpu_topology_cpuid_fn query, void *context)
{
    if (!s || !query) return CPU_TOPOLOGY_INVALID;
    if (!__atomic_load_n(&s->prepared, __ATOMIC_ACQUIRE)) return CPU_TOPOLOGY_NOT_READY;
    if (__atomic_load_n(&s->published, __ATOMIC_ACQUIRE)) return CPU_TOPOLOGY_SEALED;
    if (slot >= s->count) return CPU_TOPOLOGY_INVALID;
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&s->local_state[slot], &expected, 1, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return CPU_TOPOLOGY_SEALED;
    cpu_topology_raw_t *raw = &s->raw[slot];
    raw->identity = s->identities[slot];
    raw->generation = s->generation;
    raw->count = CPU_TOPOLOGY_QUERIES;
    const uint32_t base[4] = {0, 1, 7, 0x1a};
    for (uint32_t i = 0; i < 4; ++i) raw->queries[i].leaf = base[i];
    for (uint32_t i = 0; i < CPU_TOPOLOGY_LEVELS; ++i) {
        raw->queries[CPU_TOPOLOGY_LEAF_1F_FIRST + i].leaf = 0x1f;
        raw->queries[CPU_TOPOLOGY_LEAF_1F_FIRST + i].subleaf = i;
        raw->queries[CPU_TOPOLOGY_LEAF_B_FIRST + i].leaf = 0xb;
        raw->queries[CPU_TOPOLOGY_LEAF_B_FIRST + i].subleaf = i;
    }
    for (uint32_t i = 0; i <= CPU_TOPOLOGY_CACHES; ++i) {
        raw->queries[CPU_TOPOLOGY_CACHE_FIRST + i].leaf = 4;
        raw->queries[CPU_TOPOLOGY_CACHE_FIRST + i].subleaf = i;
    }
    query_one(raw, 0, query, context);
    if (raw->queries[0].queried == 1) {
        uint32_t maximum = raw->queries[0].regs.eax;
        for (uint32_t i = 1; i < 4; ++i)
            if (maximum >= base[i]) query_one(raw, i, query, context);
        const cpu_topology_registers_t *vendor = &raw->queries[0].regs;
        if (vendor->ebx == UINT32_C(0x756e6547) && vendor->edx == UINT32_C(0x49656e69) &&
            vendor->ecx == UINT32_C(0x6c65746e)) {
            if (maximum >= 0x1fu)
                query_levels(raw, CPU_TOPOLOGY_LEAF_1F_FIRST, query, context);
            const cpu_topology_query_t *first = &raw->queries[CPU_TOPOLOGY_LEAF_1F_FIRST];
            if (maximum >= 0xbu && (!first->queried || (first->queried == 1 &&
                !first->regs.eax && !first->regs.ebx && !(first->regs.ecx & UINT32_C(0xffffff00)))))
                query_levels(raw, CPU_TOPOLOGY_LEAF_B_FIRST, query, context);
            if (maximum >= 4u) {
                for (uint32_t i = 0; i <= CPU_TOPOLOGY_CACHES; ++i) {
                    query_one(raw, CPU_TOPOLOGY_CACHE_FIRST + i, query, context);
                    const cpu_topology_query_t *q = &raw->queries[CPU_TOPOLOGY_CACHE_FIRST + i];
                    if (q->queried != 1 || !(q->regs.eax & 31u)) break;
                }
            }
        }
    }
    __atomic_store_n(&s->local_state[slot], 2, __ATOMIC_RELEASE);
    return CPU_TOPOLOGY_OK;
}

static bool same_prefix(uint32_t a, uint32_t b, uint32_t shift)
{
    return (a >> shift) == (b >> shift);
}

static bool build_cpu_domains(cpu_topology_store_t *s)
{
    for (uint32_t i = 0; i < s->count; ++i) {
        cpu_topology_cpu_t *a = &s->decoded[i].cpu;
        for (uint32_t j = 0; j < s->count; ++j) {
            const cpu_topology_cpu_t *b = &s->decoded[j].cpu;
            bool package = same_prefix(a->apic_id, b->apic_id, a->package_shift);
            bool smt = same_prefix(a->apic_id, b->apic_id, a->smt_shift);
            if (package != same_prefix(a->apic_id, b->apic_id, b->package_shift) ||
                smt != same_prefix(a->apic_id, b->apic_id, b->smt_shift) || (smt && !package))
                return false;
            if (package && a->package_shift != b->package_shift) return false;
            if (package) {
                if (a->level_count != b->level_count) return false;
                for (uint32_t n = 0; n < a->level_count; ++n) {
                    const cpu_topology_level_t *left = &s->decoded[i].levels[n];
                    const cpu_topology_level_t *right = &s->decoded[j].levels[n];
                    if (left->type != right->type ||
                        (left->type != 1 && left->shift != right->shift)) return false;
                }
            }
            if (smt && (a->smt_shift != b->smt_shift || a->hybrid != b->hybrid ||
                a->core_type_raw != b->core_type_raw || a->native_model_id != b->native_model_id))
                return false;
            if (package) mask_add(&a->domains[CPU_TOPOLOGY_PACKAGE], j);
            if (smt) mask_add(&a->domains[CPU_TOPOLOGY_SMT], j);
        }
    }
    return true;
}

static void fallback_domains(cpu_topology_store_t *s)
{
    for (uint32_t i = 0; i < s->count; ++i) {
        cpu_topology_cpu_t *cpu = &s->decoded[i].cpu;
        cpu->source = CPU_TOPOLOGY_SOURCE_FALLBACK;
        cpu->smt_shift = cpu->package_shift = cpu->thread_id = cpu->package_key = 0;
        cpu->core_id = cpu->core_key = i;
        if (!cpu->reason) cpu->reason = CPU_TOPOLOGY_REASON_HIERARCHY;
        cpu->domains[CPU_TOPOLOGY_SMT] = (cpu_topology_mask_t){0};
        cpu->domains[CPU_TOPOLOGY_PACKAGE] = s->summary.online;
        mask_add(&cpu->domains[CPU_TOPOLOGY_SMT], i);
    }
}

static bool same_cache(const cpu_topology_cache_t *a, const cpu_topology_cache_t *b)
{
    return a->type == b->type && a->level == b->level && a->capacity == b->capacity &&
           a->shift == b->shift && a->key == b->key && a->line_bytes == b->line_bytes &&
           a->partitions == b->partitions && a->ways == b->ways &&
           a->sets == b->sets && a->bytes == b->bytes && a->flags == b->flags;
}

static bool build_cache_domains(cpu_topology_store_t *s)
{
    for (uint32_t i = 0; i < s->count; ++i) {
        cpu_topology_decoded_t *a = &s->decoded[i];
        for (uint32_t n = 0; n < a->cpu.cache_count; ++n) {
            cpu_topology_cache_t *cache = &a->caches[n];
            uint32_t members = 0;
            for (uint32_t j = 0; j < s->count; ++j) {
                const cpu_topology_decoded_t *b = &s->decoded[j];
                if (!cpu_topology_mask_contains(&a->cpu.domains[CPU_TOPOLOGY_PACKAGE], j) ||
                    (b->cpu.apic_id >> cache->shift) != cache->key) continue;
                bool found = false;
                for (uint32_t m = 0; m < b->cpu.cache_count; ++m)
                    if (same_cache(cache, &b->caches[m])) found = true;
                if (!found) return false;
                mask_add(&cache->members, j);
                ++members;
            }
            if (!members || members > cache->capacity) return false;
        }
        if (a->cpu.l2_index != CPU_TOPOLOGY_NO_INDEX)
            a->cpu.domains[CPU_TOPOLOGY_L2] = a->caches[a->cpu.l2_index].members;
        if (a->cpu.llc_index != CPU_TOPOLOGY_NO_INDEX)
            a->cpu.domains[CPU_TOPOLOGY_LLC] = a->caches[a->cpu.llc_index].members;
        if (!mask_subset(&a->cpu.domains[CPU_TOPOLOGY_L2], &a->cpu.domains[CPU_TOPOLOGY_LLC]))
            return false;
    }
    for (uint32_t i = 0; i < s->count; ++i) {
        const cpu_topology_cpu_t *a = &s->decoded[i].cpu;
        for (uint32_t domain = CPU_TOPOLOGY_L2; domain <= CPU_TOPOLOGY_LLC; ++domain)
            for (uint32_t j = 0; j < s->count; ++j)
                if (cpu_topology_mask_contains(&a->domains[domain], j) &&
                    !mask_equal(&a->domains[domain], &s->decoded[j].cpu.domains[domain]))
                    return false;
    }
    return true;
}

cpu_topology_result_t cpu_topology_store_publish(cpu_topology_store_t *s)
{
    if (!s) return CPU_TOPOLOGY_INVALID;
    if (!__atomic_load_n(&s->prepared, __ATOMIC_ACQUIRE)) return CPU_TOPOLOGY_NOT_READY;
    if (__atomic_load_n(&s->published, __ATOMIC_ACQUIRE)) return CPU_TOPOLOGY_SEALED;
    if (!s->count || s->count > HOBBYOS_MAX_CPUS || s->generation != 1)
        return CPU_TOPOLOGY_INVALID;
    for (uint32_t i = 0; i < s->count; ++i) {
        if (__atomic_load_n(&s->local_state[i], __ATOMIC_ACQUIRE) != 2)
            return CPU_TOPOLOGY_NOT_READY;
        if (!identity_equal(&s->identities[i], &s->raw[i].identity) ||
            s->raw[i].generation != s->generation)
            return CPU_TOPOLOGY_IDENTITY;
    }
    s->summary = (cpu_topology_summary_t){.schema = CPU_TOPOLOGY_SCHEMA,
        .generation = s->generation, .cpus = s->count,
        .reason_slot = CPU_TOPOLOGY_NO_INDEX, .cache_status = CPU_TOPOLOGY_OK};
    bool fallback = false;
    for (uint32_t i = 0; i < s->count; ++i) {
        cpu_topology_result_t result = cpu_topology_decode(&s->raw[i], &s->decoded[i]);
        if (result != CPU_TOPOLOGY_OK && result != CPU_TOPOLOGY_FALLBACK) return result;
        const cpu_topology_cpu_t *cpu = &s->decoded[i].cpu;
        if (result == CPU_TOPOLOGY_FALLBACK && !fallback) {
            fallback = true;
            s->summary.reason = cpu->reason;
            s->summary.reason_slot = i;
        }
        if (cpu->cache_status != CPU_TOPOLOGY_OK && !s->summary.cache_reason)
            s->summary.cache_reason = cpu->cache_reason;
        mask_add(&s->summary.online, i);
        s->summary.hybrid_cpus += cpu->hybrid != 0;
        s->summary.known_core_types += cpu->core_type_known != 0;
    }
    if (!fallback && !build_cpu_domains(s)) {
        fallback = true;
        s->summary.reason = CPU_TOPOLOGY_REASON_HIERARCHY;
    }
    if (fallback) {
        fallback_domains(s);
        if (!s->summary.cache_reason) s->summary.cache_reason = CPU_TOPOLOGY_REASON_HIERARCHY;
    } else if (!s->summary.cache_reason && !build_cache_domains(s)) {
        s->summary.cache_reason = CPU_TOPOLOGY_REASON_CACHE_ASYMMETRY;
    }
    if (s->summary.cache_reason) {
        s->summary.cache_status = CPU_TOPOLOGY_UNAVAILABLE;
        for (uint32_t i = 0; i < s->count; ++i) {
            cpu_topology_decoded_t *d = &s->decoded[i];
            d->cpu.cache_status = CPU_TOPOLOGY_UNAVAILABLE;
            if (!d->cpu.cache_reason) d->cpu.cache_reason = s->summary.cache_reason;
            d->cpu.domains[CPU_TOPOLOGY_L2] = (cpu_topology_mask_t){0};
            d->cpu.domains[CPU_TOPOLOGY_LLC] = (cpu_topology_mask_t){0};
            for (uint32_t n = 0; n < d->cpu.cache_count; ++n)
                d->caches[n].members = (cpu_topology_mask_t){0};
        }
    }
    s->summary.source = s->decoded[0].cpu.source;
    for (uint32_t i = 0; i < s->count; ++i) {
        const cpu_topology_cpu_t *cpu = &s->decoded[i].cpu;
        if (s->summary.source != cpu->source) s->summary.source = CPU_TOPOLOGY_SOURCE_INTEL_MIXED;
        s->summary.cores += first_member(&cpu->domains[CPU_TOPOLOGY_SMT], i);
        s->summary.packages += first_member(&cpu->domains[CPU_TOPOLOGY_PACKAGE], i);
        s->summary.l2_domains += first_member(&cpu->domains[CPU_TOPOLOGY_L2], i);
        s->summary.llc_domains += first_member(&cpu->domains[CPU_TOPOLOGY_LLC], i);
    }
    __atomic_store_n(&s->published, s->generation, __ATOMIC_RELEASE);
    return fallback ? CPU_TOPOLOGY_FALLBACK : CPU_TOPOLOGY_OK;
}

cpu_topology_result_t cpu_topology_store_summary(const cpu_topology_store_t *s,
    cpu_topology_summary_t *out)
{
    if (!s || !out) return CPU_TOPOLOGY_INVALID;
    if (__atomic_load_n(&s->published, __ATOMIC_ACQUIRE) != 1) return CPU_TOPOLOGY_NOT_READY;
    *out = s->summary;
    return out->source ? CPU_TOPOLOGY_OK : CPU_TOPOLOGY_FALLBACK;
}

cpu_topology_result_t cpu_topology_store_cpu(const cpu_topology_store_t *s,
    uint32_t slot, cpu_topology_cpu_t *out)
{
    if (!s || !out) return CPU_TOPOLOGY_INVALID;
    if (__atomic_load_n(&s->published, __ATOMIC_ACQUIRE) != 1) return CPU_TOPOLOGY_NOT_READY;
    if (slot >= s->count) return CPU_TOPOLOGY_INVALID;
    *out = s->decoded[slot].cpu;
    return out->source ? CPU_TOPOLOGY_OK : CPU_TOPOLOGY_FALLBACK;
}

cpu_topology_result_t cpu_topology_store_domain(const cpu_topology_store_t *s,
    uint32_t slot, cpu_topology_domain_t domain, cpu_topology_mask_t *out)
{
    if (!out || (uint32_t)domain >= CPU_TOPOLOGY_DOMAIN_COUNT) return CPU_TOPOLOGY_INVALID;
    cpu_topology_cpu_t cpu;
    cpu_topology_result_t result = cpu_topology_store_cpu(s, slot, &cpu);
    if (result != CPU_TOPOLOGY_OK && result != CPU_TOPOLOGY_FALLBACK) return result;
    if ((domain == CPU_TOPOLOGY_L2 || domain == CPU_TOPOLOGY_LLC) &&
        (cpu.cache_status != CPU_TOPOLOGY_OK || !cpu_topology_mask_contains(&cpu.domains[domain], slot)))
        return CPU_TOPOLOGY_UNAVAILABLE;
    *out = cpu.domains[domain];
    return result;
}
