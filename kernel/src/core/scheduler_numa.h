#ifndef HOBBYOS_SCHEDULER_NUMA_H
#define HOBBYOS_SCHEDULER_NUMA_H

#include "../acpi/numa_plan.h"

/* Immutable boot view only. No ACPI, allocation, callback or lock on a
 * scheduling path. The compatibility/single-node cases retain the old order. */
static inline bool placement_numa_active(const numa_plan_t *p)
{
    return p && p->source == NUMA_SRAT && p->node_count > 1 && p->cpu_nodes;
}

/* Called on a private stack before task publication, outside scheduler locks.
 * The entire useful physical span must be covered by one confirmed node. */
static inline uint32_t placement_stack_node(const numa_plan_t *p,
                                            uint64_t first, uint64_t bytes)
{
    if (!placement_numa_active(p) || !bytes || bytes > UINT64_MAX-first)
        return NUMA_NODE_NONE;
    uint64_t end=first+bytes, cursor=first;
    uint32_t node=NUMA_NODE_NONE;
    for (uint32_t i=0;i<p->range_count && cursor<end;++i) {
        const numa_range_t *r=&p->ranges[i];
        if (r->end<=cursor) continue;
        if (r->first>cursor || r->node>=p->node_count ||
            (node!=NUMA_NODE_NONE && node!=r->node)) return NUMA_NODE_NONE;
        node=r->node;
        cursor=r->end<end ? r->end : end;
    }
    return cursor==end ? node : NUMA_NODE_NONE;
}

/* Strict improvement only; 255 never excludes an otherwise eligible CPU.
 * Direction is candidate CPU -> task memory, not its transpose. */
static inline bool placement_numa_better(const numa_plan_t *p, uint32_t memory,
                                         uint32_t candidate, uint32_t previous)
{
    if (!placement_numa_active(p) || memory>=p->node_count ||
        candidate>=p->inputs.cpus || previous>=p->inputs.cpus) return false;
    uint32_t a=p->cpu_nodes[candidate], b=p->cpu_nodes[previous];
    if (a>=p->node_count || b>=p->node_count) return false;
    uint8_t ad=p->distances ? p->distances[(size_t)a*p->node_count+memory] : a==memory?10:20;
    uint8_t bd=p->distances ? p->distances[(size_t)b*p->node_count+memory] : b==memory?10:20;
    return ad<bd;
}
#endif
