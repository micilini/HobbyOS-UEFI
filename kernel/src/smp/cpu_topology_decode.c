#include "cpu_topology_internal.h"

/* Validate the identity into a small private record before populating
 * the caller-owned cache array. A rejected input leaves out untouched. */
typedef struct {
    cpu_topology_cpu_t cpu;
    cpu_topology_level_t levels[CPU_TOPOLOGY_LEVELS];
} level_decode_t;

static uint32_t low_bits(uint32_t width)
{
    return width ? (UINT32_C(1) << width) - 1u : 0u;
}

static uint32_t address_width(uint32_t capacity)
{
    uint32_t width = 0;
    for (uint32_t remaining = capacity - 1u; remaining; remaining >>= 1)
        ++width;
    return width;
}

static bool intel_vendor(const cpu_topology_registers_t *r)
{
    return r->ebx == UINT32_C(0x756e6547) &&
           r->edx == UINT32_C(0x49656e69) && r->ecx == UINT32_C(0x6c65746e);
}

static void reject_level(level_decode_t *d, cpu_topology_reason_t reason,
                         uint32_t leaf, uint32_t subleaf)
{
    if (d->cpu.reason == CPU_TOPOLOGY_REASON_NONE) {
        d->cpu.reason = reason;
        d->cpu.reason_leaf = leaf;
        d->cpu.reason_subleaf = subleaf;
    }
    d->cpu.source = CPU_TOPOLOGY_SOURCE_FALLBACK;
}

static uint32_t domain_order(uint32_t type)
{
    /* Explicit semantic order; numeric type values are not an ordering rule. */
    switch (type) {
    case 1: return 1; /* Logical processor. */
    case 2: return 2; /* Core. */
    case 3: return 3; /* Module. */
    case 4: return 4; /* Tile. */
    case 5: return 5; /* Die. */
    case 6: return 6; /* Die group. */
    default: return 0;
    }
}

static cpu_topology_result_t decode_levels(const cpu_topology_raw_t *raw,
    uint32_t first, uint32_t leaf, level_decode_t *d)
{
    uint32_t previous_shift = 0, previous_order = 0, seen = 0;
    for (uint32_t index = 0; index < CPU_TOPOLOGY_LEVELS; ++index) {
        const cpu_topology_query_t *q = &raw->queries[first + index];
        const cpu_topology_registers_t *r = &q->regs;
        uint32_t count = r->ebx & 65535u;
        uint32_t type = (r->ecx >> 8) & 255u;
        uint32_t shift = r->eax & 31u;
        if (!index && ((!q->queried && raw->queries[0].regs.eax < leaf) ||
            (q->queried == 1 && !r->eax && !r->ebx && !type &&
             !(r->ecx & UINT32_C(0xffff0000)))))
            return CPU_TOPOLOGY_UNAVAILABLE;
        if (q->queried != 1) {
            reject_level(d, CPU_TOPOLOGY_REASON_QUERY, leaf, index);
            return CPU_TOPOLOGY_FALLBACK;
        }
        if (!count || !type) {
            if (r->eax || r->ebx || type || (r->ecx & UINT32_C(0xffff0000)) ||
                ((r->ecx & 255u) != index && (r->ecx & 255u) != 0) ||
                (seen & 6u) != 6u) {
                reject_level(d, CPU_TOPOLOGY_REASON_TERMINATOR, leaf, index);
                return CPU_TOPOLOGY_FALLBACK;
            }
            d->cpu.package_shift = previous_shift;
            d->cpu.package_key = d->cpu.apic_id >> previous_shift;
            d->cpu.core_key = d->cpu.apic_id >> d->cpu.smt_shift;
            d->cpu.core_id = (d->cpu.apic_id & low_bits(previous_shift)) >> d->cpu.smt_shift;
            d->cpu.thread_id = d->cpu.apic_id & low_bits(d->cpu.smt_shift);
            d->cpu.source = leaf == 0x1fu ? CPU_TOPOLOGY_SOURCE_INTEL_1F :
                                          CPU_TOPOLOGY_SOURCE_INTEL_B;
            d->cpu.parser_leaf = leaf;
            return CPU_TOPOLOGY_OK;
        }
        if (r->edx != d->cpu.apic_id)
            return CPU_TOPOLOGY_IDENTITY;
        if ((r->eax & ~31u) || (r->ebx & UINT32_C(0xffff0000)) ||
            (r->ecx & UINT32_C(0xffff0000))) {
            reject_level(d, CPU_TOPOLOGY_REASON_RESERVED, leaf, index);
            return CPU_TOPOLOGY_FALLBACK;
        }
        uint32_t order = domain_order(type);
        if (!order || (leaf == 0xbu && type != 1u && type != 2u)) {
            reject_level(d, CPU_TOPOLOGY_REASON_LEVEL_TYPE, leaf, index);
            return CPU_TOPOLOGY_FALLBACK;
        }
        if ((r->ecx & 255u) != index || order <= previous_order ||
            (seen & (1u << type)) || (!index && type != 1u) ||
            (type != 1u && type != 2u && !(seen & (1u << 2)))) {
            reject_level(d, CPU_TOPOLOGY_REASON_LEVEL_ORDER, leaf, index);
            return CPU_TOPOLOGY_FALLBACK;
        }
        if (shift < previous_shift || (uint64_t)count > (UINT64_C(1) << shift)) {
            reject_level(d, CPU_TOPOLOGY_REASON_SHIFT, leaf, index);
            return CPU_TOPOLOGY_FALLBACK;
        }
        d->levels[index] = (cpu_topology_level_t){.type = type, .shift = shift,
            .advertised = count, .local_id = (d->cpu.apic_id >> previous_shift) &
                                            low_bits(shift - previous_shift)};
        d->cpu.level_count = index + 1;
        if (type == 1u) d->cpu.smt_shift = shift;
        seen |= 1u << type;
        previous_shift = shift;
        previous_order = order;
    }
    reject_level(d, CPU_TOPOLOGY_REASON_TERMINATOR, leaf, CPU_TOPOLOGY_LEVELS);
    return CPU_TOPOLOGY_FALLBACK;
}

static void reject_cache(cpu_topology_decoded_t *d, cpu_topology_reason_t reason)
{
    d->cpu.cache_status = CPU_TOPOLOGY_UNAVAILABLE;
    if (d->cpu.cache_reason == CPU_TOPOLOGY_REASON_NONE)
        d->cpu.cache_reason = reason;
}

static void decode_caches(const cpu_topology_raw_t *raw, cpu_topology_decoded_t *d)
{
    uint32_t highest = 0;
    for (uint32_t index = 0; index <= CPU_TOPOLOGY_CACHES; ++index) {
        const cpu_topology_query_t *q = &raw->queries[CPU_TOPOLOGY_CACHE_FIRST + index];
        const cpu_topology_registers_t *r = &q->regs;
        uint32_t type = r->eax & 31u;
        if (q->queried != 1) {
            reject_cache(d, q->queried ? CPU_TOPOLOGY_REASON_QUERY : CPU_TOPOLOGY_REASON_ABSENT);
            return;
        }
        if (!type) {
            if (r->eax || r->ebx || r->ecx || r->edx)
                reject_cache(d, CPU_TOPOLOGY_REASON_TERMINATOR);
            else if (!index)
                reject_cache(d, CPU_TOPOLOGY_REASON_ABSENT);
            else if (!highest)
                reject_cache(d, CPU_TOPOLOGY_REASON_CACHE_TYPE);
            return;
        }
        if (index == CPU_TOPOLOGY_CACHES) {
            reject_cache(d, CPU_TOPOLOGY_REASON_TERMINATOR);
            return;
        }
        uint32_t level = (r->eax >> 5) & 7u;
        if (type > 3 || !level) {
            reject_cache(d, CPU_TOPOLOGY_REASON_CACHE_TYPE);
            return;
        }
        if ((r->eax & UINT32_C(0x3c00)) || (r->edx & ~7u)) {
            reject_cache(d, CPU_TOPOLOGY_REASON_RESERVED);
            return;
        }
        for (uint32_t prior = 0; prior < index; ++prior) {
            if (d->caches[prior].level == level && d->caches[prior].type == type) {
                reject_cache(d, CPU_TOPOLOGY_REASON_CACHE_DUPLICATE);
                return;
            }
        }
        cpu_topology_cache_t *cache = &d->caches[index];
        cache->type = type;
        cache->level = level;
        cache->capacity = ((r->eax >> 14) & 4095u) + 1u;
        cache->shift = address_width(cache->capacity);
        cache->key = d->cpu.apic_id >> cache->shift;
        cache->line_bytes = (r->ebx & 4095u) + 1u;
        cache->partitions = ((r->ebx >> 12) & 1023u) + 1u;
        cache->ways = ((r->ebx >> 22) & 1023u) + 1u;
        cache->sets = (uint64_t)r->ecx + 1u;
        cache->flags = ((r->eax >> 8) & 3u) | (r->edx << 2);
        uint64_t product = (uint64_t)cache->line_bytes * cache->partitions * cache->ways;
        if (product > UINT64_MAX / cache->sets) {
            reject_cache(d, CPU_TOPOLOGY_REASON_CACHE_OVERFLOW);
            return;
        }
        cache->bytes = product * cache->sets;
        d->cpu.cache_count = index + 1;
        if (d->cpu.source && cache->shift > d->cpu.package_shift)
            reject_cache(d, CPU_TOPOLOGY_REASON_CACHE_PACKAGE);
        if (type == 2u) continue;
        if (level == 2u) {
            if (d->cpu.l2_index != CPU_TOPOLOGY_NO_INDEX)
                reject_cache(d, CPU_TOPOLOGY_REASON_CACHE_DUPLICATE);
            d->cpu.l2_index = index;
        }
        if (level > highest) {
            highest = level;
            d->cpu.llc_index = index;
        } else if (level == highest) {
            reject_cache(d, CPU_TOPOLOGY_REASON_CACHE_DUPLICATE);
        }
    }
}

cpu_topology_result_t cpu_topology_decode(const cpu_topology_raw_t *raw,
                                        cpu_topology_decoded_t *out)
{
    if (!raw || !out || raw->identity.slot >= HOBBYOS_MAX_CPUS ||
        raw->generation != 1 || raw->count != CPU_TOPOLOGY_QUERIES)
        return CPU_TOPOLOGY_INVALID;
    for (uint32_t index = 0; index < CPU_TOPOLOGY_QUERIES; ++index) {
        uint32_t leaf, subleaf = 0;
        if (index < 4) {
            const uint32_t base[4] = {0, 1, 7, 0x1a};
            leaf = base[index];
        } else if (index < CPU_TOPOLOGY_LEAF_B_FIRST) {
            leaf = 0x1f; subleaf = index - CPU_TOPOLOGY_LEAF_1F_FIRST;
        } else if (index < CPU_TOPOLOGY_CACHE_FIRST) {
            leaf = 0xb; subleaf = index - CPU_TOPOLOGY_LEAF_B_FIRST;
        } else {
            leaf = 4; subleaf = index - CPU_TOPOLOGY_CACHE_FIRST;
        }
        if (raw->queries[index].leaf != leaf || raw->queries[index].subleaf != subleaf ||
            raw->queries[index].queried > 2)
            return CPU_TOPOLOGY_INVALID;
    }
    level_decode_t d = {0};
    d.cpu.slot = raw->identity.slot;
    d.cpu.apic_id = raw->identity.apic_id;
    d.cpu.acpi_id = raw->identity.acpi_id;
    d.cpu.is_bsp = raw->identity.is_bsp;
    d.cpu.generation = raw->generation;
    d.cpu.l2_index = CPU_TOPOLOGY_NO_INDEX;
    d.cpu.llc_index = CPU_TOPOLOGY_NO_INDEX;
    d.cpu.cache_status = CPU_TOPOLOGY_OK;
    cpu_topology_result_t result = CPU_TOPOLOGY_FALLBACK;
    if (raw->queries[0].queried != 1) {
        reject_level(&d, CPU_TOPOLOGY_REASON_QUERY, 0, 0);
    } else if (!intel_vendor(&raw->queries[0].regs)) {
        reject_level(&d, CPU_TOPOLOGY_REASON_VENDOR, 0, 0);
    } else {
        const cpu_topology_query_t *features = &raw->queries[2];
        const cpu_topology_query_t *hybrid = &raw->queries[3];
        d.cpu.hybrid = features->queried == 1 && (features->regs.edx & (1u << 15));
        if (hybrid->queried == 1) {
            d.cpu.core_type_raw = hybrid->regs.eax >> 24;
            d.cpu.native_model_id = hybrid->regs.eax & UINT32_C(0xffffff);
            d.cpu.core_type_known = !hybrid->regs.ebx && !hybrid->regs.ecx &&
                !hybrid->regs.edx && (d.cpu.core_type_raw == 0x20 || d.cpu.core_type_raw == 0x40);
        }
        result = decode_levels(raw, CPU_TOPOLOGY_LEAF_1F_FIRST, 0x1f, &d);
        if (result == CPU_TOPOLOGY_UNAVAILABLE)
            result = decode_levels(raw, CPU_TOPOLOGY_LEAF_B_FIRST, 0xb, &d);
        if (result == CPU_TOPOLOGY_IDENTITY) return result;
        if (result == CPU_TOPOLOGY_UNAVAILABLE) {
            reject_level(&d, CPU_TOPOLOGY_REASON_ABSENT, 0xb, 0);
            result = CPU_TOPOLOGY_FALLBACK;
        }
        /* Install cache details only once identity checks have finished. */
    }
    if (result != CPU_TOPOLOGY_OK) {
        d.cpu.source = CPU_TOPOLOGY_SOURCE_FALLBACK;
        d.cpu.smt_shift = d.cpu.package_shift = d.cpu.thread_id = 0;
        d.cpu.core_id = d.cpu.core_key = d.cpu.slot;
        d.cpu.package_key = 0;

    }
    *out = (cpu_topology_decoded_t){0};
    out->cpu = d.cpu;
    for (unsigned i = 0; i < CPU_TOPOLOGY_LEVELS; ++i) out->levels[i]=d.levels[i];
    if (raw->queries[0].queried == 1 && intel_vendor(&raw->queries[0].regs))
        decode_caches(raw, out);
    if (result != CPU_TOPOLOGY_OK) reject_cache(out, CPU_TOPOLOGY_REASON_HIERARCHY);
    return result;
}
