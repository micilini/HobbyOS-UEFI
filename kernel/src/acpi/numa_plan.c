#include "numa_plan.h"
#include "../libc/memory.h"
#include "../smp/cpu_limits.h"

typedef struct { uint32_t apic, domain; } cpu_affinity_t;
typedef struct { uint64_t first, end; uint32_t domain; } memory_affinity_t;
typedef struct {
    cpu_affinity_t *cpus;
    memory_affinity_t *memory;
    uint32_t *domains;
    uint32_t cpu_count, memory_count, domain_count;
} affinity_workspace_t;

static uint32_t u32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint64_t u64(const uint8_t *p) { return u32(p) | (uint64_t)u32(p + 4) << 32; }
static bool dimensions(size_t *total, size_t count, size_t width, size_t budget)
{
    if (*total > budget || count > (budget - *total) / width) return false;
    *total += count * width;
    if (*total > SIZE_MAX - 7u) return false;
    *total = (*total + 7u) & ~(size_t)7u;
    return *total <= budget;
}
static void *take(uint8_t *storage, size_t *offset, size_t count, size_t width)
{
    void *result = storage + *offset;
    *offset = (*offset + count * width + 7u) & ~(size_t)7u;
    return result;
}
static numa_reason_t table_header(const void *table, size_t available, const char *signature,
                                  size_t minimum, uint32_t *length)
{
    if (!table) return NUMA_REASON_ABSENT;
    if (available < 36 || available > NUMA_TABLE_BYTES) return NUMA_REASON_HEADER;
    const uint8_t *p = table;
    uint32_t bytes = u32(p + 4);
    if (memcmp(p, signature, 4) || bytes < minimum || bytes > available || bytes > NUMA_TABLE_BYTES)
        return NUMA_REASON_HEADER;
    uint8_t sum = 0;
    for (uint32_t i = 0; i < bytes; ++i) sum = (uint8_t)(sum + p[i]);
    if (sum) return NUMA_REASON_CHECKSUM;
    *length = bytes;
    return NUMA_REASON_OK;
}
static bool baseline(numa_plan_t *p, const numa_inputs_t *in)
{
    if (!in || !in->cpus || in->cpus > HOBBYOS_MAX_CPUS || !in->ceiling ||
        (in->ceiling & 4095u) || !in->cpu_apic || !in->extent_next ||
        !in->allocate || !in->release || in->budget > NUMA_METADATA_BYTES) return false;
    for (uint32_t slot = 0; slot < in->cpus; ++slot) {
        uint32_t apic;
        if (!in->cpu_apic(in->context, slot, &apic) || apic == UINT32_MAX) return false;
        for (uint32_t j = 0; j < slot; ++j) {
            uint32_t prior;
            if (!in->cpu_apic(in->context, j, &prior) || prior == apic) return false;
        }
    }
    uint64_t cursor = 0, previous_end = 0, total = 0;
    uint32_t count = 0;
    for (;;) {
        numa_extent_t e;
        uint64_t before = cursor;
        int result = in->extent_next(in->context, &cursor, &e);
        if (!result) break;
        if (result != 1 || cursor <= before || e.first < previous_end || e.first >= e.end ||
            ((e.first | e.end) & 4095u) || e.end > in->ceiling ||
            count == NUMA_MEMORY_EXTENTS || e.end - e.first > UINT64_MAX - total) return false;
        total += e.end - e.first; previous_end = e.end; ++count;
    }
    p->inputs = *in; p->managed_bytes = total; p->base_ranges = count;
    p->range_count = count; p->node_count = 1; p->source = NUMA_COMPATIBILITY;
    return true;
}
static void fallback(numa_plan_t *p, numa_reason_t reason)
{
    if (p->storage) p->inputs.release(p->inputs.context, p->storage);
    p->storage = NULL; p->cpu_nodes = NULL; p->nodes = NULL;
    p->ranges = NULL; p->distances = NULL; p->metadata_bytes = 0;
    p->node_count = 1; p->range_count = p->base_ranges;
    p->source = NUMA_COMPATIBILITY; p->reason = reason;
    p->distance_source = NUMA_DISTANCE_DEFAULT; p->distance_reason = reason;
}
static numa_reason_t count_affinities(const uint8_t *srat, uint32_t bytes,
                                     uint32_t *cpus, uint32_t *memory)
{
    if (srat[8] < 1 || srat[8] > 3) return NUMA_REASON_REVISION;
    if (u32(srat + 36) != 1 || u64(srat + 40)) return NUMA_REASON_HEADER;
    uint32_t entries = 0;
    for (uint32_t at = 48; at < bytes;) {
        if (bytes - at < 2) return NUMA_REASON_ENTRY;
        const uint8_t *e = srat + at;
        uint32_t size = e[1];
        if (size < 2 || size > bytes - at) return NUMA_REASON_ENTRY;
        if (++entries > NUMA_AFFINITIES) return NUMA_REASON_BUDGET;
        unsigned minimum = e[0] == 0 ? 16 : e[0] == 1 ? 40 : e[0] == 2 ? 24 : 2;
        if (size < minimum) return NUMA_REASON_ENTRY;
        if (e[0] == 0 && (u32(e + 4) & 1u)) ++*cpus;
        if (e[0] == 2 && (u32(e + 12) & 1u)) ++*cpus;
        if (e[0] == 1 && (u32(e + 28) & 1u)) ++*memory;
        at += size;
    }
    return NUMA_REASON_OK;
}
static uint32_t domain_insert(affinity_workspace_t *w, uint32_t domain)
{
    uint32_t at = 0;
    while (at < w->domain_count && w->domains[at] < domain) ++at;
    if (at < w->domain_count && w->domains[at] == domain) return at;
    for (uint32_t i = w->domain_count; i > at; --i) w->domains[i] = w->domains[i - 1];
    w->domains[at] = domain; ++w->domain_count;
    return at;
}
static numa_reason_t parse_affinities(const uint8_t *srat, uint32_t bytes, affinity_workspace_t *w)
{
    for (uint32_t at = 48; at < bytes; at += srat[at + 1]) {
        const uint8_t *e = srat + at;
        if ((e[0] == 0 && (u32(e + 4) & 1u)) || (e[0] == 2 && (u32(e + 12) & 1u))) {
            uint32_t apic = e[0] == 0 ? e[3] : u32(e + 8);
            uint32_t domain = e[0] == 0 ? e[2] : u32(e + 4);
            if (e[0] == 0 && srat[8] >= 2)
                domain |= (uint32_t)e[9] << 8 | (uint32_t)e[10] << 16 | (uint32_t)e[11] << 24;
            /* SAPIC extended identities are not x86 APIC IDs. */
            if (apic == UINT32_MAX || (e[0] == 0 && e[8])) return NUMA_REASON_ENTRY;
            for (uint32_t i = 0; i < w->cpu_count; ++i)
                if (w->cpus[i].apic == apic) return NUMA_REASON_CPU_CONFLICT;
            w->cpus[w->cpu_count++] = (cpu_affinity_t){apic, domain};
            (void)domain_insert(w, domain);
        } else if (e[0] == 1 && (u32(e + 28) & 1u)) {
            uint64_t first = u64(e + 8), size = u64(e + 16);
            uint32_t domain = u32(e + 2);
            if (srat[8] == 1) domain &= 255u;
            if (!size || size > UINT64_MAX - first || first > UINT64_MAX - 4095u)
                return NUMA_REASON_RANGE;
            uint64_t end = first + size;
            /* Check raw byte envelopes before rounding to complete pages. */
            for (uint32_t i = 0; i < w->memory_count; ++i)
                if (first < w->memory[i].end && w->memory[i].first < end)
                    return NUMA_REASON_MEMORY_CONFLICT;
            uint32_t pos = w->memory_count;
            while (pos && w->memory[pos - 1].first > first) {
                w->memory[pos] = w->memory[pos - 1]; --pos;
            }
            w->memory[pos] = (memory_affinity_t){first, end, domain}; ++w->memory_count;
            (void)domain_insert(w, domain);
        }
    }
    return NUMA_REASON_OK;
}
static uint32_t node_index(const numa_plan_t *p, uint32_t domain)
{
    uint32_t lo = 0, hi = p->node_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (p->nodes[mid].domain < domain) lo = mid + 1; else hi = mid;
    }
    return lo < p->node_count && p->nodes[lo].domain == domain ? lo : NUMA_NODE_NONE;
}
static numa_reason_t slit_validate(const uint8_t *slit, size_t available, unsigned tables,
                                  const affinity_workspace_t *w, uint64_t *count)
{
    if (tables != 1) return tables ? NUMA_REASON_TABLE_COUNT : NUMA_REASON_ABSENT;
    uint32_t bytes = 0;
    numa_reason_t reason = table_header(slit, available, "SLIT", 44, &bytes);
    if (reason != NUMA_REASON_OK) return reason;
    if (slit[8] != 1) return NUMA_REASON_REVISION;
    uint64_t n = u64(slit + 36);
    if (!n || n > (bytes - 44u) / n || n * n != bytes - 44u) return NUMA_REASON_RANGE;
    for (uint64_t i = 0; i < n; ++i)
        for (uint64_t j = 0; j < n; ++j) {
            uint8_t d = slit[44u + i * n + j];
            if ((i == j && d != 10u) || (i != j && d <= 10u)) return NUMA_REASON_DISTANCE;
        }
    for (uint32_t i = 0; i < w->domain_count; ++i)
        if (w->domains[i] >= n) return NUMA_REASON_DOMAIN;
    *count = n;
    return NUMA_REASON_OK;
}
static numa_reason_t assign(numa_plan_t *p, const affinity_workspace_t *w, uint32_t range_capacity)
{
    for (uint32_t slot = 0; slot < p->inputs.cpus; ++slot) {
        uint32_t apic, node = NUMA_NODE_NONE;
        if (!p->inputs.cpu_apic(p->inputs.context, slot, &apic)) return NUMA_REASON_INPUT;
        for (uint32_t i = 0; i < w->cpu_count; ++i)
            if (w->cpus[i].apic == apic) { node = node_index(p, w->cpus[i].domain); break; }
        if (node == NUMA_NODE_NONE) return NUMA_REASON_CPU_COVERAGE;
        p->cpu_nodes[slot] = node; ++p->nodes[node].cpus;
    }
    uint64_t cursor = 0, total = 0;
    uint32_t mem = 0, bases = 0;
    p->range_count = 0;
    for (;;) {
        numa_extent_t e;
        uint64_t before = cursor;
        int result = p->inputs.extent_next(p->inputs.context, &cursor, &e);
        if (!result) break;
        if (result != 1 || cursor <= before || ++bases > p->base_ranges || e.first >= e.end ||
            ((e.first | e.end) & 4095u) || e.end > p->inputs.ceiling) return NUMA_REASON_INPUT;
        uint64_t first = e.first;
        while (first < e.end) {
            while (mem < w->memory_count && (w->memory[mem].end & ~UINT64_C(4095)) <= first) ++mem;
            if (mem == w->memory_count ||
                ((w->memory[mem].first + 4095u) & ~UINT64_C(4095)) > first)
                return NUMA_REASON_MEMORY_COVERAGE;
            uint64_t end = w->memory[mem].end & ~UINT64_C(4095);
            if (end > e.end) end = e.end;
            uint32_t node = node_index(p, w->memory[mem].domain);
            if (node == NUMA_NODE_NONE || end <= first) return NUMA_REASON_MEMORY_COVERAGE;
            if (p->range_count && p->ranges[p->range_count - 1].end == first &&
                p->ranges[p->range_count - 1].node == node) p->ranges[p->range_count - 1].end = end;
            else {
                if (p->range_count >= range_capacity) return NUMA_REASON_BUDGET;
                p->ranges[p->range_count++] = (numa_range_t){first, end, node};
            }
            p->nodes[node].managed_bytes += end - first; total += end - first; first = end;
        }
    }
    return total == p->managed_bytes && bases == p->base_ranges ? NUMA_REASON_OK : NUMA_REASON_INPUT;
}
bool numa_plan_build(numa_plan_t *p, const numa_inputs_t *in,
                     const void *srat_data, size_t srat_bytes, unsigned srat_tables,
                     const void *slit_data, size_t slit_bytes, unsigned slit_tables)
{
    if (!p || p->source != NUMA_UNREADY || p->storage || !baseline(p, in)) return false;
    uint32_t bytes = 0, cpu_count = 0, memory_count = 0;
    numa_reason_t reason = srat_tables != 1 ?
        (srat_tables ? NUMA_REASON_TABLE_COUNT : NUMA_REASON_ABSENT) :
        table_header(srat_data, srat_bytes, "SRAT", 48, &bytes);
    if (reason == NUMA_REASON_OK) reason = count_affinities(srat_data, bytes, &cpu_count, &memory_count);
    p->cpu_affinities = cpu_count; p->memory_affinities = memory_count;
    size_t scratch_bytes = 0;
    if (reason == NUMA_REASON_OK &&
        (!dimensions(&scratch_bytes, cpu_count, sizeof(cpu_affinity_t), in->budget) ||
         !dimensions(&scratch_bytes, memory_count, sizeof(memory_affinity_t), in->budget) ||
         !dimensions(&scratch_bytes, cpu_count + memory_count, sizeof(uint32_t), in->budget)))
        reason = NUMA_REASON_BUDGET;
    if (reason != NUMA_REASON_OK) { fallback(p, reason); return true; }
    if (!scratch_bytes) { fallback(p, NUMA_REASON_CPU_COVERAGE); return true; }
    uint8_t *scratch = in->allocate(in->context, scratch_bytes);
    if (!scratch) { fallback(p, NUMA_REASON_ALLOCATION); return true; }
    size_t offset = 0;
    affinity_workspace_t w = {0};
    w.cpus = take(scratch, &offset, cpu_count, sizeof(cpu_affinity_t));
    w.memory = take(scratch, &offset, memory_count, sizeof(memory_affinity_t));
    w.domains = take(scratch, &offset, cpu_count + memory_count, sizeof(uint32_t));
    p->peak_metadata_bytes = scratch_bytes;
    reason = parse_affinities(srat_data, bytes, &w);
    uint64_t localities = 0;
    if (reason == NUMA_REASON_OK) {
        p->distance_reason = slit_validate(slit_data, slit_bytes, slit_tables, &w, &localities);
        uint32_t capacity = p->base_ranges + memory_count;
        size_t required = 0, total_budget = in->budget - scratch_bytes;
        bool fit = dimensions(&required, in->cpus, sizeof(uint32_t), total_budget) &&
                   dimensions(&required, w.domain_count, sizeof(numa_node_t), total_budget) &&
                   dimensions(&required, capacity, sizeof(numa_range_t), total_budget);
        size_t with_distances = required;
        if (fit && p->distance_reason == NUMA_REASON_OK) {
            if (dimensions(&with_distances, w.domain_count, w.domain_count, total_budget)) required = with_distances;
            else p->distance_reason = NUMA_REASON_BUDGET;
        }
        if (!fit) reason = NUMA_REASON_BUDGET;
        else {
            p->storage = in->allocate(in->context, required);
            if (!p->storage) reason = NUMA_REASON_ALLOCATION;
            else {
                memset(p->storage, 0, required); offset = 0;
                p->cpu_nodes = take(p->storage, &offset, in->cpus, sizeof(uint32_t));
                p->nodes = take(p->storage, &offset, w.domain_count, sizeof(numa_node_t));
                p->ranges = take(p->storage, &offset, capacity, sizeof(numa_range_t));
                p->node_count = w.domain_count; p->metadata_bytes = required;
                p->peak_metadata_bytes = required + scratch_bytes;
                for (uint32_t i = 0; i < w.domain_count; ++i) p->nodes[i].domain = w.domains[i];
                if (p->distance_reason == NUMA_REASON_OK) {
                    p->distances = take(p->storage, &offset, w.domain_count, w.domain_count);
                    const uint8_t *slit = slit_data;
                    for (uint32_t i = 0; i < w.domain_count; ++i)
                        for (uint32_t j = 0; j < w.domain_count; ++j)
                            p->distances[(size_t)i * w.domain_count + j] =
                                slit[44u + (uint64_t)w.domains[i] * localities + w.domains[j]];
                    p->distance_source = NUMA_DISTANCE_SLIT;
                }
                reason = assign(p, &w, capacity);
            }
        }
    }
    in->release(in->context, scratch);
    /* A changing or failed mandatory PMM/MADT input cannot be excused as
     * optional firmware damage. Discard ownership and preserve that refusal. */
    if (reason == NUMA_REASON_INPUT) { numa_plan_destroy(p); return false; }
    if (reason != NUMA_REASON_OK) fallback(p, reason);
    else { p->source = NUMA_SRAT; p->reason = NUMA_REASON_OK; }
    return true;
}
void numa_plan_destroy(numa_plan_t *p)
{
    if (!p) return;
    if (p->storage) p->inputs.release(p->inputs.context, p->storage);
    memset(p, 0, sizeof(*p));
}
bool numa_plan_cpu(const numa_plan_t *p, uint32_t slot, uint32_t *apic, uint32_t *node)
{
    if (!p || !p->source || !apic || !node || slot >= p->inputs.cpus) return false;
    uint32_t id;
    if (!p->inputs.cpu_apic(p->inputs.context, slot, &id)) return false;
    *apic = id; *node = p->source == NUMA_SRAT ? p->cpu_nodes[slot] : 0;
    return true;
}
bool numa_plan_node(const numa_plan_t *p, uint32_t node, numa_node_t *out)
{
    if (!p || !p->source || !out || node >= p->node_count) return false;
    *out = p->source == NUMA_SRAT ? p->nodes[node] :
        (numa_node_t){NUMA_NODE_NONE, p->inputs.cpus, p->managed_bytes};
    return true;
}
bool numa_plan_range(const numa_plan_t *p, uint32_t index, numa_range_t *out)
{
    if (!p || !p->source || !out || index >= p->range_count) return false;
    if (p->source == NUMA_SRAT) { *out = p->ranges[index]; return true; }
    uint64_t cursor = 0;
    numa_extent_t e;
    for (uint32_t i = 0; i <= index; ++i)
        if (p->inputs.extent_next(p->inputs.context, &cursor, &e) != 1) return false;
    *out = (numa_range_t){e.first, e.end, 0}; return true;
}
bool numa_plan_distance(const numa_plan_t *p, uint32_t from, uint32_t to, uint8_t *out)
{
    if (!p || !p->source || !out || from >= p->node_count || to >= p->node_count) return false;
    *out = p->distances ? p->distances[(size_t)from * p->node_count + to] : from == to ? 10u : 20u;
    return true;
}
bool numa_plan_address(const numa_plan_t *p, uint64_t first, uint64_t bytes, uint32_t *node)
{
    if (!p || !node || !bytes || bytes > UINT64_MAX - first) return false;
    uint64_t end = first + bytes, cursor = first;
    uint32_t candidate = NUMA_NODE_NONE;
    for (uint32_t i = 0; i < p->range_count && cursor < end; ++i) {
        numa_range_t range;
        if (!numa_plan_range(p, i, &range)) return false;
        if (range.end <= cursor) continue;
        if (range.first > cursor || (candidate != NUMA_NODE_NONE && candidate != range.node)) return false;
        candidate = range.node; cursor = range.end < end ? range.end : end;
    }
    if (cursor != end || candidate == NUMA_NODE_NONE) return false;
    *node = candidate; return true;
}
