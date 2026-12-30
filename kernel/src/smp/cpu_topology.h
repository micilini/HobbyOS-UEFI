#ifndef HOBBYOS_CPU_TOPOLOGY_H
#define HOBBYOS_CPU_TOPOLOGY_H

#include <stdbool.h>
#include <stdint.h>
#include "cpu_mask.h"

#define CPU_TOPOLOGY_SCHEMA 1u
#define CPU_TOPOLOGY_LEVELS 8u
#define CPU_TOPOLOGY_CACHES 16u
#define CPU_TOPOLOGY_MASK_WORDS SMP_MASK_WORDS
#define CPU_TOPOLOGY_NO_INDEX UINT32_MAX

typedef enum {
    CPU_TOPOLOGY_OK,
    CPU_TOPOLOGY_FALLBACK,
    CPU_TOPOLOGY_UNAVAILABLE,
    CPU_TOPOLOGY_INVALID,
    CPU_TOPOLOGY_IDENTITY,
    CPU_TOPOLOGY_CAPACITY,
    CPU_TOPOLOGY_NOT_READY,
    CPU_TOPOLOGY_SEALED
} cpu_topology_result_t;

typedef enum {
    CPU_TOPOLOGY_REASON_NONE,
    CPU_TOPOLOGY_REASON_VENDOR,
    CPU_TOPOLOGY_REASON_ABSENT,
    CPU_TOPOLOGY_REASON_QUERY,
    CPU_TOPOLOGY_REASON_TERMINATOR,
    CPU_TOPOLOGY_REASON_LEVEL_TYPE,
    CPU_TOPOLOGY_REASON_LEVEL_ORDER,
    CPU_TOPOLOGY_REASON_SHIFT,
    CPU_TOPOLOGY_REASON_RESERVED,
    CPU_TOPOLOGY_REASON_APIC,
    CPU_TOPOLOGY_REASON_CACHE_TYPE,
    CPU_TOPOLOGY_REASON_CACHE_OVERFLOW,
    CPU_TOPOLOGY_REASON_CACHE_DUPLICATE,
    CPU_TOPOLOGY_REASON_CACHE_PACKAGE,
    CPU_TOPOLOGY_REASON_CACHE_ASYMMETRY,
    CPU_TOPOLOGY_REASON_HIERARCHY,
    CPU_TOPOLOGY_REASON_CONTEXT,
    CPU_TOPOLOGY_REASON_GENERATION,
    CPU_TOPOLOGY_REASON_PARTICIPANT
} cpu_topology_reason_t;

typedef enum {
    CPU_TOPOLOGY_SOURCE_FALLBACK,
    CPU_TOPOLOGY_SOURCE_INTEL_B,
    CPU_TOPOLOGY_SOURCE_INTEL_1F,
    CPU_TOPOLOGY_SOURCE_INTEL_MIXED
} cpu_topology_source_t;

typedef enum {
    CPU_TOPOLOGY_SMT,
    CPU_TOPOLOGY_L2,
    CPU_TOPOLOGY_LLC,
    CPU_TOPOLOGY_PACKAGE,
    CPU_TOPOLOGY_DOMAIN_COUNT
} cpu_topology_domain_t;

typedef smp_mask_t cpu_topology_mask_t;
typedef struct { uint32_t eax, ebx, ecx, edx; } cpu_topology_registers_t;
typedef struct {
    uint32_t leaf, subleaf, queried;
    cpu_topology_registers_t regs;
} cpu_topology_query_t;

typedef struct {
    uint32_t type, shift, advertised, local_id;
} cpu_topology_level_t;

typedef struct {
    uint64_t bytes, sets;
    uint32_t type, level, capacity, shift, key;
    uint32_t line_bytes, partitions, ways, flags;
    cpu_topology_mask_t members;
} cpu_topology_cache_t;

typedef struct {
    uint32_t slot, apic_id, acpi_id, is_bsp, generation;
    uint32_t source, parser_leaf, reason, reason_leaf, reason_subleaf;
    uint32_t smt_shift, package_shift, thread_id, core_id, core_key, package_key;
    uint32_t level_count, cache_count, cache_status, cache_reason;
    uint32_t hybrid, core_type_raw, core_type_known, native_model_id;
    uint32_t l2_index, llc_index;
    cpu_topology_mask_t domains[CPU_TOPOLOGY_DOMAIN_COUNT];
} cpu_topology_cpu_t;

typedef struct {
    uint32_t schema, generation, cpus, cores, packages;
    uint32_t source, reason, reason_slot, cache_status, cache_reason;
    uint32_t l2_domains, llc_domains, hybrid_cpus, known_core_types;
    cpu_topology_mask_t online;
} cpu_topology_summary_t;

/* Published once after all discovered CPUs finish local collection. Copy-only
 * readers may migrate: the data and its storage have boot lifetime. Invalid,
 * unavailable and not-ready queries leave outputs unchanged. FALLBACK is an
 * explicit successful synthetic CPU/package description, never cache authority.
 * No hotplug, scheduler policy or runtime CPUID is provided by this interface. */
cpu_topology_result_t cpu_topology_summary(cpu_topology_summary_t *out);
cpu_topology_result_t cpu_topology_cpu(uint32_t slot, cpu_topology_cpu_t *out);
cpu_topology_result_t cpu_topology_domain(uint32_t slot, cpu_topology_domain_t domain,
                                        cpu_topology_mask_t *out);
cpu_topology_result_t cpu_topology_level(uint32_t slot, uint32_t index,
                                       cpu_topology_level_t *out);
cpu_topology_result_t cpu_topology_cache(uint32_t slot, uint32_t index,
                                       cpu_topology_cache_t *out);
cpu_topology_result_t cpu_topology_query(uint32_t slot, uint32_t index,
                                       cpu_topology_query_t *out);
bool cpu_topology_prepare_boot(void);
bool cpu_topology_collect_local(uint32_t slot);
bool cpu_topology_publish_boot(void);
bool cpu_topology_report(bool raw);

#endif
