#include "numa_alloc.h"

/* All dimensions originate in the bounded NUMA topology map. Still check every product
 * before allocating; failure leaves the caller's index unchanged. */
numa_reason_t numa_alloc_build(numa_alloc_t *out, const numa_plan_t *plan, size_t budget)
{
    if (!out || out->storage || !plan || !plan->source || !plan->node_count ||
        !plan->range_count || !plan->inputs.cpus || !plan->inputs.allocate ||
        !plan->inputs.release) return NUMA_REASON_INPUT;
    uint64_t c = plan->inputs.cpus, n = plan->node_count, r = plan->range_count;
    if (n > UINT32_MAX / n || c > UINT32_MAX || r > UINT32_MAX) return NUMA_REASON_BUDGET;
    uint64_t words = c + n + 1u + r + n * n;
    uint64_t bytes = ((words * sizeof(uint32_t) + 7u) & ~UINT64_C(7)) +
                     n * sizeof(uint64_t) + r * sizeof(numa_range_t);
    if (bytes > budget || bytes > NUMA_ALLOC_BYTES || bytes > SIZE_MAX) return NUMA_REASON_BUDGET;
    void *storage = plan->inputs.allocate(plan->inputs.context, (size_t)bytes);
    if (!storage) return NUMA_REASON_ALLOCATION;
    numa_alloc_t p = {.storage=storage,.bytes=bytes,.cpus=c,.nodes=n,.count=r};
    p.cpu_nodes = storage;
    p.offsets = p.cpu_nodes + c;
    p.node_ranges = p.offsets + n + 1u;
    p.order = p.node_ranges + r;
    p.managed = (uint64_t *)((uint8_t *)storage + ((words * 4u + 7u) & ~UINT64_C(7)));
    p.ranges = (numa_range_t *)(p.managed + n);
    uint64_t total = 0, end = 0;
    for (uint32_t i = 0; i < c; ++i) {
        uint32_t apic, node;
        if (!numa_plan_cpu(plan,i,&apic,&node) || node >= n) goto invalid;
        p.cpu_nodes[i] = node;
    }
    for (uint32_t i = 0; i < n; ++i) { p.managed[i] = 0; p.offsets[i] = 0; }
    for (uint32_t i = 0; i < r; ++i) {
        numa_range_t row;
        if (!numa_plan_range(plan,i,&row) || row.node >= n || row.first < end ||
            row.first >= row.end || ((row.first | row.end) & 4095u) ||
            row.end > plan->inputs.ceiling) goto invalid;
        p.ranges[i] = row; end = row.end;
        uint64_t frames = (row.end - row.first) / 4096u;
        p.managed[row.node] += frames; total += frames;
        ++p.offsets[row.node];
    }
    if (total > UINT64_MAX / 4096u || total * 4096u != plan->managed_bytes) goto invalid;
    uint32_t position = 0;
    for (uint32_t node = 0; node < n; ++node) {
        numa_node_t row;
        if (!numa_plan_node(plan,node,&row) || row.managed_bytes / 4096u != p.managed[node]) goto invalid;
        p.offsets[node] = position;
        for (uint32_t i = 0; i < r; ++i) if (p.ranges[i].node == node) p.node_ranges[position++] = i;
    }
    p.offsets[n] = position;
    if (position != r) goto invalid;
    /* Stable insertion, O(nodes^3) worst case but exclusively boot-time and
     * budget bounded. Typical small node sets require no auxiliary scratch. */
    for (uint32_t from = 0; from < n; ++from) {
        uint32_t used = 0;
        for (uint32_t to = 0; to < n; ++to) {
            uint8_t distance;
            if (!numa_plan_distance(plan,from,to,&distance)) goto invalid;
            if (!p.managed[to] || distance == 255u) continue;
            uint32_t at = used;
            while (at) {
                uint32_t previous = p.order[(size_t)from*n+at-1u];
                uint8_t before;
                if (!numa_plan_distance(plan,from,previous,&before)) goto invalid;
                if (before <= distance) break;
                p.order[(size_t)from*n+at] = previous; --at;
            }
            p.order[(size_t)from*n+at] = to; ++used;
        }
        while (used < n) p.order[(size_t)from*n+used++] = NUMA_NODE_NONE;
    }
    *out = p;
    return NUMA_REASON_OK;
invalid:
    plan->inputs.release(plan->inputs.context, storage);
    return NUMA_REASON_INPUT;
}
