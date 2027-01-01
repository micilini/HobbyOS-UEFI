#ifndef HEAP_H
#define HEAP_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

typedef struct HeapStats
{
    uint64_t total_bytes;
    uint64_t used_bytes;
    uint64_t free_bytes;

    uint32_t blocks_total;
    uint32_t blocks_free;

    uint64_t largest_free_bytes;
} HeapStats;

typedef struct HeapHardeningStats
{
    uint64_t allocation_overflow;
    uint64_t invalid_alignment;
    uint64_t free_outside_heap;
    uint64_t free_interior;
    uint64_t double_free;
} HeapHardeningStats;

#include "allocator_stats.h"

typedef struct {
    HeapStats logical;
    uint64_t cached_bytes, global_payload_bytes, metadata_bytes;
    uint32_t cached_blocks, registered_blocks;
} HeapCensus;

bool heap_cache_census(HeapCensus *out);
void heap_cache_drain(void);
#ifdef HOBBYOS_SELFTEST
uint64_t heap_cache_local_operations(void);
#endif
void heap_cache_events(AllocatorEvents *events);

void init_heap(void);

void *kmalloc(size_t size);

/* Exact requested payload. Cached storage and the backing RAM are distinct. */
typedef struct {
    uint64_t live_bytes, peak_bytes;
} HeapTaskUsage;
typedef struct {
    uint64_t live_bytes, reserved_bytes;
} HeapLiveStats;

bool heap_task_usage(uint64_t id, uint64_t generation, HeapTaskUsage *out);
bool heap_try_live_stats(HeapLiveStats *out);
#if __STDC_HOSTED__ && !defined(HEAP_OWNER_HOST)
/* Backend fixtures without task publication have no current owner. */
#define kmalloc_shared kmalloc
static inline void heap_owner_begin(uint64_t id, uint64_t gen) {(void)id; (void)gen;}
static inline void heap_owner_end(uint64_t id, uint64_t gen) {(void)id; (void)gen;}
static inline uint16_t heap_owner_token(uint64_t id, uint64_t gen)
{ (void)id; (void)gen; return 0; }
#else
void *kmalloc_shared(size_t size);
void heap_owner_begin(uint64_t id, uint64_t generation);
void heap_owner_end(uint64_t id, uint64_t generation);
uint16_t heap_owner_token(uint64_t id, uint64_t generation);
uint16_t scheduler_heap_owner_pinned(uint32_t cpu_slot);
#endif

void *kmalloc_aligned(size_t size, size_t alignment);

void kfree(void *ptr);

bool heap_get_stats(HeapStats *out_stats);

bool heap_get_hardening_stats(HeapHardeningStats *out_stats);
bool heap_validate_integrity(void);

#ifdef HOBBYOS_SELFTEST
bool heap_test_free(void *ptr);
uint64_t heap_test_charge_sequence(uint64_t id, uint64_t generation);
#endif

#endif
