#ifndef PMEM_H
#define PMEM_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "../../../shared/mem_map.h"

#include "allocator_stats.h"

#define PAGE_SIZE 4096

typedef struct PmmHardeningStats
{
    uint64_t reject_null;
    uint64_t reject_unaligned;
    uint64_t reject_out_of_span;
    uint64_t reject_reserved;
    uint64_t reject_already_free;
    uint64_t word_search_calls;
    uint64_t word_iterations;
} PmmHardeningStats;

void init_pmm(MemoryMap *memory_map);
struct ram_map_plan;
/* Boot-only: validate storage coverage before CR3, then rebase both bitmap
 * owners and publish reachability in the interrupt-disabled BSP transition. */
bool pmm_direct_map_ready(const struct ram_map_plan *plan);
bool pmm_direct_map_activate(const struct ram_map_plan *plan);
bool pmm_reserve_boot_framebuffer(void);

/* Compatibility representation of numeric physical addresses, never CPU
 * pointers. Returned extents are wholly below the published reachability ceiling.
 * Free takes that same physical representation, not a translated alias. */
void *pmm_alloc_frame(void);

void *pmm_alloc_contiguous_frames(size_t count);
/* Physical run, bounded by an exclusive page-aligned limit and the immutable
 * reachability ceiling. Failure changes neither output nor allocation state. */
bool pmm_alloc_constrained_frames(size_t count, size_t alignment_frames,
                                  uint64_t exclusive_limit, uint64_t *physical);

/* Owned by a permanent DMA descriptor until its state machine releases it. */
typedef struct PmmDmaRun {
    struct PmmDmaRun *next;
    uint64_t physical;
    size_t pages;
} PmmDmaRun;
bool pmm_dma_acquire(PmmDmaRun *run, size_t pages, size_t alignment,
                     uint64_t exclusive_limit, uint64_t *physical);
void pmm_dma_release(PmmDmaRun *run);

void pmm_free_frame(void *paddr);

/* Logical availability includes retired order-zero reservations. */
bool pmm_is_frame_free(uint64_t physical_address);
void pmm_mark_frame_used(uint64_t physical_address);

uint64_t pmm_get_free_memory(void);
/* Emergency summary. Excludes per-CPU caches and never waits for them. */
bool pmm_try_global_free_bytes(uint64_t *out);

/* Live post-boot accounting, in bytes. Free includes reusable cached pages.
 * Used includes reserved RAM (outside PMM management) and active DMA runs.
 * These subcounts must never be added to the two totals. One try, no bitmap
 * walk. On contention or inconsistent counters leave the output untouched. */
typedef struct {
    uint64_t total_bytes, free_bytes, used_bytes;
    uint64_t reserved_bytes, cached_bytes, dma_bytes;
} PmmLiveStats;
bool pmm_try_live_stats(PmmLiveStats *out);

uint64_t pmm_get_total_memory(void);
/* Exclusive address bound, including holes. Do not use as installed RAM. */
uint64_t pmm_physical_span(void);

bool pmm_get_hardening_stats(PmmHardeningStats *out_stats);
bool pmm_validate_integrity(void);

typedef struct {
    uint64_t represented_frames, free_frames, eligible_free_frames;
    uint64_t above_ceiling_free_frames, ceiling, minimum;
    uint64_t bitmap_physical, bitmap_bytes;
    uint64_t cached_frames, eligible_frames, client_frames;
} PmmReachability;
#ifdef HOBBYOS_SELFTEST
uint64_t pmm_cache_local_operations(void);
#endif
void pmm_cache_events(AllocatorEvents *events);
void pmm_cache_drain(void);
/* Read-only coherent accounting. The original free count covers the entire
 * represented span; eligible excludes the existing low reservation and ceiling. */
bool pmm_get_reachability(PmmReachability *out);

/* Descriptive NUMA input. The reserved bitmap is immutable after direct-map
 * activation. Enumerate its eligible spans, including currently owned frames,
 * without changing ownership, counters, cache admission or allocation policy.
 * Cursor is a physical byte offset; 1 = extent, 0 = end, -1 = invalid input. */
int pmm_topology_next(uint64_t *cursor, uint64_t *first, uint64_t *end);
typedef struct {
    uint64_t minimum, ceiling, bitmap_first, bitmap_end;
    uint64_t image_first, image_end, framebuffer_first, framebuffer_end;
} PmmTopologyLimits;
bool pmm_topology_limits(PmmTopologyLimits *out);

struct numa_plan;
/* Called once in BSP boot, before runtime cache admission. Optional failure
 * preserves the global policy and records a reason without limiting RAM/CPUs. */
void pmm_numa_prepare_boot(const struct numa_plan *plan);
typedef struct { uint32_t nodes, cpus, reason; uint64_t metadata_bytes; } PmmNumaInfo;
PmmNumaInfo pmm_numa_info(void);
bool pmm_numa_origin(uint64_t physical, uint32_t *node);
typedef struct { uint64_t eligible, global_free, cached, clients; } PmmNumaNode;
/* Rows are defined only on success. Same bitmap/cache cut as global; caller
 * owns storage for at least info.nodes rows and must not alias global. */
bool pmm_numa_census(PmmNumaNode *rows, size_t capacity, PmmReachability *global);

#ifdef HOBBYOS_SELFTEST
typedef struct {
    uint64_t physical, bytes, bitmap_owner, reservation_owner, bitmap_member, reservation_member;
} PmmPointerSnapshot;
bool pmm_pointer_snapshot(PmmPointerSnapshot *out);
void *pmm_test_reserved_frame(void);
bool pmm_test_alloc_range(size_t count, size_t alignment_frames,
                          uint64_t minimum, uint64_t exclusive_limit, uint64_t *physical);
#endif

#endif
