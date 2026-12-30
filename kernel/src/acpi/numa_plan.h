#ifndef NUMA_PLAN_H
#define NUMA_PLAN_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Optional topology limits, never limits on CPU admission or usable RAM. */
#define NUMA_TABLE_BYTES (1024u * 1024u)
#define NUMA_METADATA_BYTES (2u * 1024u * 1024u)
#define NUMA_AFFINITIES 4096u
#define NUMA_MEMORY_EXTENTS 4096u
#define NUMA_NODE_NONE UINT32_MAX

typedef enum {
    NUMA_REASON_OK, NUMA_REASON_ABSENT, NUMA_REASON_HEADER,
    NUMA_REASON_REVISION, NUMA_REASON_CHECKSUM, NUMA_REASON_ENTRY,
    NUMA_REASON_CPU_CONFLICT, NUMA_REASON_MEMORY_CONFLICT, NUMA_REASON_RANGE,
    NUMA_REASON_CPU_COVERAGE, NUMA_REASON_MEMORY_COVERAGE, NUMA_REASON_BUDGET,
    NUMA_REASON_ALLOCATION, NUMA_REASON_INPUT, NUMA_REASON_TABLE_COUNT,
    NUMA_REASON_DISTANCE, NUMA_REASON_DOMAIN
} numa_reason_t;
typedef enum { NUMA_UNREADY, NUMA_COMPATIBILITY, NUMA_SRAT } numa_source_t;
typedef enum { NUMA_DISTANCE_DEFAULT, NUMA_DISTANCE_SLIT } numa_distance_source_t;
typedef struct { uint64_t first, end; } numa_extent_t;
typedef struct { uint64_t first, end; uint32_t node; } numa_range_t;
typedef struct { uint32_t domain, cpus; uint64_t managed_bytes; } numa_node_t;

typedef struct {
    void *context;
    uint32_t cpus;
    uint64_t ceiling;
    /* Stable boot inputs. extent_next returns 1, 0 (end), or -1 (invalid).
     * Cursor starts at zero; successful calls must advance it. RAM is the
     * existing PMM's eligible pool, including client-owned pages, not a new
     * free list. It excludes holes, reserved frames and unreachable pages. */
    bool (*cpu_apic)(void *, uint32_t slot, uint32_t *apic);
    int (*extent_next)(void *, uint64_t *cursor, numa_extent_t *extent);
    void *(*allocate)(void *, size_t bytes);
    void (*release)(void *, void *allocation);
    size_t budget;
} numa_inputs_t;

typedef struct numa_plan {
    numa_inputs_t inputs;
    numa_source_t source;
    numa_reason_t reason, distance_reason;
    numa_distance_source_t distance_source;
    uint32_t node_count, range_count, base_ranges, cpu_affinities, memory_affinities;
    uint64_t managed_bytes;
    size_t metadata_bytes, peak_metadata_bytes;
    void *storage;
    uint32_t *cpu_nodes;
    numa_node_t *nodes;
    numa_range_t *ranges;
    uint8_t *distances;
} numa_plan_t;

/* Pure bounded construction using caller-owned, lifetime-stable inputs.
 * A bad optional table returns a complete, allocation-free one-node view.
 * False denotes invalid mandatory inputs, not a reason to ignore PMM/MADT.
 * The caller owns publication; no allocator, scheduler or bitmap is changed. */
bool numa_plan_build(numa_plan_t *plan, const numa_inputs_t *inputs,
                     const void *srat, size_t srat_bytes, unsigned srat_tables,
                     const void *slit, size_t slit_bytes, unsigned slit_tables);
void numa_plan_destroy(numa_plan_t *plan);
bool numa_plan_cpu(const numa_plan_t *plan, uint32_t slot, uint32_t *apic, uint32_t *node);
bool numa_plan_node(const numa_plan_t *plan, uint32_t node, numa_node_t *out);
bool numa_plan_range(const numa_plan_t *plan, uint32_t index, numa_range_t *out);
bool numa_plan_distance(const numa_plan_t *plan, uint32_t from, uint32_t to, uint8_t *out);
bool numa_plan_address(const numa_plan_t *plan, uint64_t first, uint64_t bytes, uint32_t *node);
#endif
