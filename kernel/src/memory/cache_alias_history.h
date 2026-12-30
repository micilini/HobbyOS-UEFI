#ifndef CACHE_ALIAS_HISTORY_H
#define CACHE_ALIAS_HISTORY_H
#include <stdbool.h>
#include <stdint.h>
#include "../cpu/cache_maintenance.h"

#define CACHE_ALIAS_CAPACITY 512u
typedef struct { uint64_t first, end; } cache_alias_extent_t;
typedef struct {
    cache_alias_extent_t extents[CACHE_ALIAS_CAPACITY];
    uint64_t revision, clean_generation;
    cache_alias_extent_t last_clean;
    uint32_t count;
    bool sealed;
} cache_alias_history_t;
typedef enum {
    CACHE_PLAN_NONE, CACHE_PLAN_RANGE, CACHE_PLAN_GLOBAL_BOOTSTRAP,
    CACHE_PLAN_GLOBAL_CAPABILITY, CACHE_PLAN_GLOBAL_SIZE
} cache_plan_method_t;
typedef struct {
    uint64_t history_revision, bytes, lines;
    cache_plan_method_t method;
    cpu_cache_capability_t capability;
} cache_alias_plan_t;

/* All access is serialized by the existing mapping admission owner. Extents
 * are page-aligned, sorted, disjoint and coalesced. Mark before a WB pointer
 * can escape, including read-only firmware. Release never erases history.
 * Exhausted insertion is atomic and fails before any translation mutation. */
bool cache_alias_mark(cache_alias_history_t *history, uint64_t first, uint64_t bytes);
bool cache_alias_seal(cache_alias_history_t *history, bool identity_retired,
    bool direct_map_verified, bool bootstrap_flushed, bool all_cpus_ready);
bool cache_alias_plan(const cache_alias_history_t *history, uint64_t first,
    uint64_t bytes, const cpu_cache_capability_t *capability, cache_alias_plan_t *out);
bool cache_alias_next(const cache_alias_history_t *history, uint64_t first,
    uint64_t bytes, uint32_t *cursor, cache_alias_extent_t *out);
/* Only after completed maintenance and with no live WB overlap. If splitting
 * would exhaust metadata, retain the original history conservatively. */
bool cache_alias_clean(cache_alias_history_t *history, uint64_t first,
    uint64_t bytes, uint64_t generation, bool *conservative);
#endif
