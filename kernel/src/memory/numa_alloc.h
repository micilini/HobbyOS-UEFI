#ifndef HOBBYOS_NUMA_ALLOC_H
#define HOBBYOS_NUMA_ALLOC_H
#include "../acpi/numa_plan.h"

#define NUMA_ALLOC_BYTES (2u * 1024u * 1024u)
/* Permanent after boot. Physical order supports provenance; node_ranges is an
 * indirect index so search order never changes the address-to-node identity. */
typedef struct {
    void *storage;
    size_t bytes;
    uint32_t cpus, nodes, count;
    uint32_t *cpu_nodes, *offsets, *node_ranges, *order;
    uint64_t *managed;
    numa_range_t *ranges;
} numa_alloc_t;
numa_reason_t numa_alloc_build(numa_alloc_t *out, const numa_plan_t *plan, size_t budget);

static inline uint32_t numa_alloc_cpu(const numa_alloc_t *p, uint32_t slot)
{ return p->storage && slot < p->cpus ? p->cpu_nodes[slot] : NUMA_NODE_NONE; }

/* First range whose end exceeds the given physical byte address. */
static inline uint32_t numa_alloc_lower(const numa_alloc_t *p, uint64_t address)
{
    uint32_t low = 0, high = p->count;
    while (low < high) {
        uint32_t mid = low + (high - low) / 2u;
        if (p->ranges[mid].end <= address) low = mid + 1u;
        else high = mid;
    }
    return low;
}
static inline uint32_t numa_alloc_origin(const numa_alloc_t *p, uint64_t address)
{
    uint32_t i = numa_alloc_lower(p, address);
    return i < p->count && p->ranges[i].first <= address ? p->ranges[i].node : NUMA_NODE_NONE;
}
#endif
