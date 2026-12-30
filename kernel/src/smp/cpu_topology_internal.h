#ifndef HOBBYOS_CPU_TOPOLOGY_INTERNAL_H
#define HOBBYOS_CPU_TOPOLOGY_INTERNAL_H

#include "cpu_topology.h"

/* Private builder storage; no mutable pointer is returned to runtime clients.
 * The hosted gate instantiates this same bounded state and substitutes CPUID.
 * Four base records: vendor/max, features, structured features and core type. */
#define CPU_TOPOLOGY_QUERIES (4u + 2u * CPU_TOPOLOGY_LEVELS + CPU_TOPOLOGY_CACHES + 1u)
#define CPU_TOPOLOGY_LEAF_1F_FIRST 4u
#define CPU_TOPOLOGY_LEAF_B_FIRST (CPU_TOPOLOGY_LEAF_1F_FIRST + CPU_TOPOLOGY_LEVELS)
#define CPU_TOPOLOGY_CACHE_FIRST (CPU_TOPOLOGY_LEAF_B_FIRST + CPU_TOPOLOGY_LEVELS)

typedef struct { uint32_t slot, apic_id, acpi_id, is_bsp; } cpu_topology_identity_t;
typedef struct {
    cpu_topology_identity_t identity;
    uint32_t generation, count;
    cpu_topology_query_t queries[CPU_TOPOLOGY_QUERIES];
} cpu_topology_raw_t;
typedef struct {
    cpu_topology_cpu_t cpu;
    cpu_topology_level_t levels[CPU_TOPOLOGY_LEVELS];
    cpu_topology_cache_t caches[CPU_TOPOLOGY_CACHES];
} cpu_topology_decoded_t;

typedef struct {
    uint32_t prepared, published, count, generation;
    cpu_topology_identity_t identities[HOBBYOS_MAX_CPUS];
    uint32_t local_state[HOBBYOS_MAX_CPUS];
    cpu_topology_raw_t raw[HOBBYOS_MAX_CPUS];
    cpu_topology_decoded_t decoded[HOBBYOS_MAX_CPUS];
    cpu_topology_summary_t summary;
} cpu_topology_store_t;

typedef bool (*cpu_topology_cpuid_fn)(void *context, uint32_t leaf,
                                    uint32_t subleaf, cpu_topology_registers_t *out);

cpu_topology_result_t cpu_topology_decode(const cpu_topology_raw_t *raw,
                                        cpu_topology_decoded_t *out);
cpu_topology_result_t cpu_topology_store_prepare(cpu_topology_store_t *store,
    const cpu_topology_identity_t *identities, uint32_t count);
cpu_topology_result_t cpu_topology_store_collect(cpu_topology_store_t *store,
    uint32_t slot, cpu_topology_cpuid_fn query, void *context);
cpu_topology_result_t cpu_topology_store_publish(cpu_topology_store_t *store);
cpu_topology_result_t cpu_topology_store_summary(const cpu_topology_store_t *store,
    cpu_topology_summary_t *out);
cpu_topology_result_t cpu_topology_store_cpu(const cpu_topology_store_t *store,
    uint32_t slot, cpu_topology_cpu_t *out);
cpu_topology_result_t cpu_topology_store_domain(const cpu_topology_store_t *store,
    uint32_t slot, cpu_topology_domain_t domain, cpu_topology_mask_t *out);
bool cpu_topology_mask_contains(const cpu_topology_mask_t *mask, uint32_t slot);
bool cpu_topology_x86_query(void *context, uint32_t leaf, uint32_t subleaf,
                           cpu_topology_registers_t *out);

#endif
