#ifndef CPU_CACHE_MAINTENANCE_H
#define CPU_CACHE_MAINTENANCE_H
#include <stdbool.h>
#include <stdint.h>

#define CPU_CACHE_RANGE_LINES 256u
typedef enum { CPU_CACHE_NO_LINES, CPU_CACHE_CLFLUSH, CPU_CACHE_CLFLUSHOPT } cpu_cache_method_t;
typedef struct {
    uint32_t line_bytes;
    cpu_cache_method_t method;
} cpu_cache_capability_t;

cpu_cache_capability_t cpu_cache_decode(bool leaf1, uint32_t ebx1,
    uint32_t edx1, bool leaf7, uint32_t ebx7);
bool cpu_cache_capability_valid(const cpu_cache_capability_t *capability);
bool cpu_cache_range_valid(uint64_t first, uint64_t bytes,
                           const cpu_cache_capability_t *capability);
/* No generic remote callback or compiler-wide instruction feature is used. */
bool cpu_cache_execute(uint64_t first, uint64_t bytes,
    const cpu_cache_capability_t *selected, const cpu_cache_capability_t *local);

/* Boot publication follows local control confirmation. A missing/invalid line
 * feature is an explicit global fallback, not a required boot capability. */
bool cpu_cache_prepare_local(void);
void cpu_cache_mark_bootstrap_flushed(void);
bool cpu_cache_bootstrap_seal(void);
cpu_cache_capability_t cpu_cache_common(void);
bool cpu_cache_execute_local(uint64_t first, uint64_t bytes, uint32_t slot, uint32_t apic);
#ifdef HOBBYOS_SELFTEST
typedef struct {
    cpu_cache_capability_t capability;
    uint32_t apic, ebx1, edx1, ebx7;
    bool leaf1, leaf7;
} cpu_cache_snapshot_t;
bool cpu_cache_snapshot(uint32_t slot, cpu_cache_snapshot_t *out);
#endif

#ifdef HOBBYOS_CACHE_HOST_TEST
void cpu_cache_test_fence(bool completion);
void cpu_cache_test_line(uint64_t address, cpu_cache_method_t method);
#endif
#endif
