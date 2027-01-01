#include "../core/irq_latency.h"
#include "../core/irq_latency_heap.h"
#include "heap.h"
#include "allocator_cache.h"
#include "paging_private.h"
#include "pmem.h"
#include "physical_translation.h"
#include "physical_layout.h"

#include "../core/list.h"
#include "../core/panic.h"
#include "../core/spinlock.h"
#include "../graphics/console.h"
#include "../drivers/serial.h"
#include "../libc/memory.h"
#include "../utils/bits.h"

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#if defined(HOBBYOS_IRQ_ENTRY_DIAGNOSTIC) && HOBBYOS_IRQ_ENTRY_DIAGNOSTIC
#define HEAP_BEGIN(op, pages) irq_latency_heap_begin((uintptr_t)&g_heap_lock, op, pages)
#define HEAP_MARK(site, work, bytes) irq_latency_heap_mark((uintptr_t)&g_heap_lock, site, work, bytes)
#define HEAP_END() irq_latency_heap_end((uintptr_t)&g_heap_lock)
#define HEAP_COUNT(name) uint64_t name=0
#define HEAP_VALUE(name, value) uint64_t name=(value)
#define HEAP_VISIT(name) (++name)
#include "../core/irq_latency_tsc.h"
#define HEAP_OPERATION_BEGIN() \
    irq_latency_heap_operation_token_t operation_token=irq_latency_heap_operation_prepare((uintptr_t)&g_heap_lock); \
    uint64_t operation_begin=irq_latency_read_tsc()
#define HEAP_OPERATION_END() \
    uint64_t operation_end=irq_latency_read_tsc(); \
    irq_latency_heap_operation_publish(&operation_token,operation_begin,operation_end, \
        previous_size!=b->size ? sizeof(HeapBlock) : 0)
#else
#define HEAP_BEGIN(op, pages) ((void)0)
#define HEAP_MARK(site, work, bytes) ((void)0)
#define HEAP_END() ((void)0)
#define HEAP_COUNT(name)
#define HEAP_VALUE(name, value)
#define HEAP_VISIT(name) ((void)0)
#define HEAP_OPERATION_BEGIN() ((void)0)
#define HEAP_OPERATION_END() ((void)0)
#endif


#define HEAP_DEFAULT_GROW_BYTES (32ull * 1024ull * 1024ull)
#define HEAP_ALIGN 16ull

#define HEAP_MIN_SPLIT_PAYLOAD 16ull
#define HEAP_MAX_REGIONS 1024u

#define ALIGNED_MAGIC 0xA11A6EAD5EEDC0DEULL
#define ALIGNED_CANARY 0xC4A4B1E5F00D1979ULL
#define HEAP_BLOCK_MAGIC 0x48454150u
#define HEAP_BLOCK_FREE 0x46u
#define HEAP_BLOCK_REGISTERED 0x52u
#define HEAP_BLOCK_ALLOCATED 0x41u
#define HEAP_BLOCK_DEAD 0x44u

typedef struct AlignedAllocHeader
{
    uint64_t magic;
    uint64_t canary;
    void *raw_ptr;
    void *user_ptr;
    size_t alignment;
} AlignedAllocHeader;

typedef struct HeapBlock
{
    /* All heap regions are in the direct RAM window. The independent
     * charge field changes on a cache hit, while capacity stays immutable. */
    uint64_t size : 48;
    uint16_t charge;
    uint32_t magic;
    uint8_t state;
    uint8_t alignment_log2;
    /* Cache directory ordinal for registered blocks, otherwise the
     * unsplittable tail in excess of normal alignment rounding. */
    uint16_t extent_info;
    struct list_head link;
} HeapBlock;

typedef struct HeapRegion
{
    uintptr_t start;
    uintptr_t end;
} HeapRegion;

typedef struct HeapPreparedRegion
{
    void *physical;
    void *virtual_region;
    size_t bytes;
    size_t pages;
} HeapPreparedRegion;

_Static_assert(RAM_DIRECT_BYTES < (UINT64_C(1) << 48), "heap capacity field");
_Static_assert(offsetof(HeapBlock, charge) == 6, "independent cache charge");
_Static_assert(sizeof(HeapBlock) == 32u,
               "heap block layout must remain consumer-compatible");

static spinlock_t g_heap_lock = SPINLOCK_INITIALIZER(LOCK_CLASS_HEAP);
static int g_heap_lock_ready = 0;

static struct list_head g_heap_blocks;
static int g_heap_initialized = 0;

static uint64_t g_heap_changes;
static uint64_t g_heap_total_bytes = 0;
static uint64_t g_heap_used_bytes = 0;
static HeapRegion g_heap_regions[HEAP_MAX_REGIONS];
static uint32_t g_heap_region_count;
static HeapHardeningStats g_heap_hardening;

#include "heap_usage.h"

static inline int is_pow2_u64(uint64_t v)
{
    return v && ((v & (v - 1)) == 0);
}

static inline bool block_is_free(const HeapBlock *block)
{
    return block->state == HEAP_BLOCK_FREE;
}

static inline bool block_is_allocated(const HeapBlock *block)
{
    return block->state == HEAP_BLOCK_ALLOCATED || block->state == HEAP_BLOCK_REGISTERED;
}

static inline void block_initialize(HeapBlock *block, size_t size,
                                    uint8_t state)
{
    block->size = size;
    block->charge = 0;
    block->magic = HEAP_BLOCK_MAGIC;
    block->state = state;
    block->alignment_log2 = 0;
    block->extent_info = 0;
}

static void heap_reject(uint64_t *counter)
{
    __atomic_add_fetch(counter, 1u, __ATOMIC_RELAXED);
    KWARN_ON(true);
}

static inline void *payload_from_block(HeapBlock *b)
{
    return (void *)((uint8_t *)b + sizeof(HeapBlock));
}

static bool heap_region_contains(uintptr_t address)
{
    for (uint32_t i = 0; i < g_heap_region_count; i++)
    {
        if (address >= g_heap_regions[i].start &&
            address < g_heap_regions[i].end)
        {
            HEAP_MARK(IRQ_HEAP_REGION, i+1u, 0);
            return true;
        }
    }
    HEAP_MARK(IRQ_HEAP_REGION, g_heap_region_count, 0);
    return false;
}

static bool heap_register_region_locked(uintptr_t start, size_t size)
{
    if (size == 0 || start > UINTPTR_MAX - size)
        return false;
    uintptr_t end = start + size;

    for (uint32_t i = 0; i < g_heap_region_count; i++)
    {
        if (g_heap_regions[i].end == start)
        {
            g_heap_regions[i].end = end;
            for (uint32_t j = 0; j < g_heap_region_count; j++)
            {
                if (j != i && g_heap_regions[j].start == end)
                {
                    g_heap_regions[i].end = g_heap_regions[j].end;
                    g_heap_regions[j] =
                        g_heap_regions[g_heap_region_count - 1u];
                    g_heap_region_count--;
                    break;
                }
            }
            return true;
        }
        if (g_heap_regions[i].start == end)
        {
            g_heap_regions[i].start = start;
            return true;
        }
        if (start >= g_heap_regions[i].start &&
            end <= g_heap_regions[i].end)
            return true;
    }

    if (g_heap_region_count >= HEAP_MAX_REGIONS)
        return false;
    g_heap_regions[g_heap_region_count++] = (HeapRegion){start, end};
    return true;
}

static HeapBlock *heap_find_containing_block_locked(uintptr_t address)
{
    HEAP_COUNT(visited);
    struct list_head *it;
    list_for_each(it, &g_heap_blocks)
    {
        HEAP_VISIT(visited);
        HeapBlock *block = list_entry(it, HeapBlock, link);
        uintptr_t payload = (uintptr_t)payload_from_block(block);
        if (block->magic != HEAP_BLOCK_MAGIC ||
            payload > UINTPTR_MAX - block->size)
        {
            HEAP_MARK(IRQ_HEAP_CONTAINMENT, visited, 0);
            return NULL;
        }
        if (address >= payload && address < payload + block->size)
        {
            HEAP_MARK(IRQ_HEAP_CONTAINMENT, visited, 0);
            return block;
        }
    }
    HEAP_MARK(IRQ_HEAP_CONTAINMENT, visited, 0);
    return NULL;
}

static inline HeapBlock *next_block(HeapBlock *b)
{
    if (!b)
        return NULL;
    if (b->link.next == &g_heap_blocks)
        return NULL;
    return list_entry(b->link.next, HeapBlock, link);
}

static inline HeapBlock *prev_block(HeapBlock *b)
{
    if (!b)
        return NULL;
    if (b->link.prev == &g_heap_blocks)
        return NULL;
    return list_entry(b->link.prev, HeapBlock, link);
}

static inline int blocks_contiguous(HeapBlock *a, HeapBlock *b)
{
    if (!a || !b)
        return 0;

    uintptr_t start = (uintptr_t)a;
    if (start > UINTPTR_MAX - sizeof(HeapBlock) ||
        start + sizeof(HeapBlock) > UINTPTR_MAX - a->size)
        return 0;
    return start + sizeof(HeapBlock) + a->size == (uintptr_t)b;
}

static void heap_blocks_init_once(void)
{
    if (!g_heap_initialized)
    {
        list_init(&g_heap_blocks);
        g_heap_initialized = 1;
    }
}

static void heap_insert_after(HeapBlock *pos, HeapBlock *new_blk)
{

    list_init(&new_blk->link);
    list_add(&new_blk->link, &pos->link);
}

static void heap_append_tail(HeapBlock *new_blk)
{
    list_init(&new_blk->link);
    list_add_tail(&new_blk->link, &g_heap_blocks);
}

static bool heap_can_split(const HeapBlock *b, size_t size)
{
    return b->size >= size &&
           b->size - size > sizeof(HeapBlock) + HEAP_MIN_SPLIT_PAYLOAD;
}

/* A class maps to one live capacity. Keep an unsplittable fit available
 * for the caller if no exact or splittable block exists in this search. */
static HeapBlock *heap_scan_fit(size_t req_size, bool prefer_exact, uint64_t *visits)
{
    (void)visits;
    HeapBlock *fallback = NULL;
    struct list_head *it;
    list_for_each(it, &g_heap_blocks)
    {
        HEAP_VISIT(*visits);
        HeapBlock *b = list_entry(it, HeapBlock, link);
        if (b->magic == HEAP_BLOCK_MAGIC && block_is_free(b) &&
            b->size >= req_size)
        {
            if (prefer_exact && b->size != req_size && !heap_can_split(b, req_size)) {
                if (!fallback) fallback = b;
                continue;
            }
            return b;
        }
    }
    return fallback;
}

static HeapBlock *heap_find_fit(size_t req_size, bool prefer_exact)
{
    uint64_t visits = 0;
    HeapBlock *b = heap_scan_fit(req_size, prefer_exact, &visits);
    HEAP_MARK(IRQ_HEAP_FIRST_FIT, visits, 0);
    return b;
}

static HeapBlock *heap_find_first_fit(size_t req_size)
{
    return heap_find_fit(req_size, false);
}

static void heap_try_split_block(HeapBlock *b, size_t req_size)
{
#ifdef IRQ_LATENCY_HEAP_OPERATION_HOSTED
#if !__STDC_HOSTED__
#error IRQ_LATENCY_HEAP_OPERATION_HOSTED requires a hosted test
#endif
    extern void irq_latency_heap_metadata_hosted(void);
    irq_latency_heap_metadata_hosted();
#endif

    if (!b || !heap_can_split(b, req_size))
        return;

    size_t remaining = b->size - req_size;

    uint8_t *new_addr = (uint8_t *)payload_from_block(b) + req_size;
    HeapBlock *nb = (HeapBlock *)new_addr;

    block_initialize(nb, remaining - sizeof(HeapBlock), HEAP_BLOCK_FREE);

    b->size = req_size;

    heap_insert_after(b, nb);
}

static void heap_coalesce(HeapBlock *b)
{
    HEAP_COUNT(visited);
    if (!b || !block_is_free(b))
        return;

    while (1)
    {
        HEAP_VISIT(visited);
        HeapBlock *n = next_block(b);
        if (!n || !block_is_free(n))
            break;

        if (!blocks_contiguous(b, n))
            break;

        size_t merged_size = n->size;
        b->size += sizeof(HeapBlock) + merged_size;
        list_del(&n->link);
        n->magic = 0;
        n->state = HEAP_BLOCK_DEAD;
    }

    while (1)
    {
        HEAP_VISIT(visited);
        HeapBlock *p = prev_block(b);
        if (!p || !block_is_free(p))
            break;

        if (!blocks_contiguous(p, b))
            break;

        size_t merged_size = b->size;
        p->size += sizeof(HeapBlock) + merged_size;
        list_del(&b->link);
        b->magic = 0;
        b->state = HEAP_BLOCK_DEAD;
        b = p;

        while (1)
        {
            HEAP_VISIT(visited);
            HeapBlock *n = next_block(b);
            if (!n || !block_is_free(n))
                break;

            if (!blocks_contiguous(b, n))
                break;

            size_t next_size = n->size;
            b->size += sizeof(HeapBlock) + next_size;
            list_del(&n->link);
            n->magic = 0;
            n->state = HEAP_BLOCK_DEAD;
        }
    }
    HEAP_MARK(IRQ_HEAP_COALESCE, visited, 0);
}

static void heap_release_prepared(HeapPreparedRegion *region)
{
    if (!region->physical)
        return;
    for (size_t page = 0; page < region->pages; page++)
        pmm_free_frame((void *)((uintptr_t)region->physical + page * PAGE_SIZE));
    *region = (HeapPreparedRegion){0};
}

static bool heap_prepare_region(uint64_t grow_bytes, HeapPreparedRegion *region)
{
    *region = (HeapPreparedRegion){0};
    uint64_t bytes_needed = 0;
    if (!grow_bytes || !align_up_u64_checked(grow_bytes, PAGE_SIZE, &bytes_needed) ||
        bytes_needed < sizeof(HeapBlock) || bytes_needed > RAM_DIRECT_BYTES)
        return false;
    uint64_t pages_needed = bytes_needed / PAGE_SIZE;
    if (pages_needed == 0 || pages_needed > SIZE_MAX)
        return false;

    void *phys = pmm_alloc_contiguous_frames((size_t)pages_needed);
    if (!phys)
    {
        console_write_debug("[HEAP] expand failed: pmm_alloc_contiguous_frames returned 0\n");
        return false;
    }

    void *virtual_region = NULL;
    *region = (HeapPreparedRegion){phys, NULL, (size_t)bytes_needed, (size_t)pages_needed};
    if (!physical_pointer_range((uintptr_t)phys, (size_t)bytes_needed,
                                PHYSICAL_RAM, &virtual_region))
    {
        heap_release_prepared(region);
        return false;
    }
    region->virtual_region = virtual_region;
    HeapBlock *new_blk = (HeapBlock *)virtual_region;
    block_initialize(new_blk, (size_t)(bytes_needed - sizeof(HeapBlock)),
                     HEAP_BLOCK_FREE);
    return true;
}

static bool heap_publish_prepared_locked(HeapPreparedRegion *region)
{
    if (!region->physical || !region->virtual_region ||
        g_heap_total_bytes > UINT64_MAX - region->bytes ||
        g_heap_region_count >= HEAP_MAX_REGIONS ||
        !heap_register_region_locked((uintptr_t)region->virtual_region, region->bytes))
        return false;
    HeapBlock *new_blk = region->virtual_region;

    if (!list_empty(&g_heap_blocks))
    {
        HeapBlock *last = list_entry(g_heap_blocks.prev, HeapBlock, link);

        if (block_is_free(last) && blocks_contiguous(last, new_blk))
        {
            last->size += sizeof(HeapBlock) + new_blk->size;
        }
        else
        {
            heap_append_tail(new_blk);
        }
    }
    else
    {
        heap_append_tail(new_blk);
    }

    ++g_heap_changes;
    __atomic_fetch_add(&g_heap_total_bytes, region->bytes, __ATOMIC_RELEASE);
    region->physical = NULL;
    return true;
}

void init_heap(void)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_HEAP);
    if (g_heap_lock_ready == 0)
    {
        spinlock_init_named(&g_heap_lock, LOCK_CLASS_HEAP);
        g_heap_lock_ready = 1;
    }

    irq_flags_t flags = spin_lock_irqsave(&g_heap_lock);
    HEAP_BEGIN(IRQ_HEAP_INITIALIZE, 0);

    if (!g_heap_initialized)
        heap_blocks_init_once();

    bool need_region = g_heap_total_bytes == 0;
    HEAP_MARK(IRQ_HEAP_INIT, 1, 0);
    HEAP_END();
    spin_unlock_irqrestore(&g_heap_lock, flags);
    if (need_region)
    {
        HeapPreparedRegion region;
        (void)heap_prepare_region(HEAP_DEFAULT_GROW_BYTES, &region);
        flags = spin_lock_irqsave(&g_heap_lock);
        HEAP_BEGIN(IRQ_HEAP_INITIAL_PUBLISH, region.pages);
        if (g_heap_total_bytes == 0)
            (void)heap_publish_prepared_locked(&region);
        HEAP_MARK(IRQ_HEAP_PUBLISH, g_heap_region_count, 0);
        HEAP_END();
        spin_unlock_irqrestore(&g_heap_lock, flags);
        heap_release_prepared(&region);
    }
}

static const size_t object_sizes[] = {32, 112, 272, 688};
#define OBJECT_CLASSES (sizeof(object_sizes) / sizeof(object_sizes[0]))
static CacheDomain g_object_domain;
#define OBJECTS_PER_CPU (OBJECT_CLASSES * CACHE_WIDTH)
_Static_assert(HOBBYOS_MAX_CPUS * OBJECTS_PER_CPU <= UINT16_MAX + 1u,
               "cache registration must identify every CPU and entry");

static CacheLane g_object_lanes[HOBBYOS_MAX_CPUS][OBJECT_CLASSES];

static unsigned object_class(size_t size)
{
    for (unsigned i = 0; i < OBJECT_CLASSES; ++i)
        if (object_sizes[i] == size) return i;
    return OBJECT_CLASSES;
}

static bool object_matches(const HeapBlock *b, unsigned slot, unsigned cls,
                           unsigned i, const CacheEntry *entry)
{
    return b->magic == HEAP_BLOCK_MAGIC && b->state == HEAP_BLOCK_REGISTERED &&
           b->extent_info == slot * OBJECTS_PER_CPU + cls * CACHE_WIDTH + i &&
           !b->alignment_log2 && b->size == entry->capacity &&
           b->size == object_sizes[cls];
}

/* Only called with an exact address obtained from a claimed permanent
 * entry. Neither the probe address nor client bytes authorize a read. */
static HeapBlock *object_block(uintptr_t key)
{
    return (HeapBlock *)((key & ~(uintptr_t)CACHE_TAG) - sizeof(HeapBlock));
}

static void heap_release_block(HeapBlock *b)
{
    ++g_heap_changes;
    g_heap_used_bytes -= b->size;
    b->state = HEAP_BLOCK_FREE;
    b->extent_info = b->alignment_log2 = 0;
    heap_coalesce(b);
}

static unsigned object_drain(unsigned slot, unsigned cls, unsigned limit)
{
#if defined(HOBBYOS_IRQ_ENTRY_DIAGNOSTIC) && HOBBYOS_IRQ_ENTRY_DIAGNOSTIC
    _Static_assert(2 * CACHE_BATCH <= IRQ_HEAP_MARKS, "heap drain checkpoints");
#endif
    unsigned n = 0;
    irq_flags_t flags = spin_lock_irqsave(&g_heap_lock);
    CACHE_EVENT(g_object_domain, cache_slot(), backend);
    HEAP_BEGIN(IRQ_HEAP_FREE, 0);
    for (unsigned i = 0; i < CACHE_WIDTH && n < limit; ++i) {
        CacheEntry *entry = &g_object_lanes[slot][cls].entries[i];
        uintptr_t key = entry_load(entry);
        if ((key & CACHE_TAG) != CACHE_RETIRED) continue;
        uintptr_t address = key & ~(uintptr_t)CACHE_TAG;
        if (!entry_claim(entry, key, address | CACHE_RETURNING)) continue;
        HeapBlock *b = object_block(key);
        if (!object_matches(b, slot, cls, i, entry))
            kpanic("heap cache reservation mismatch");
        entry_publish(entry, 0);
        HEAP_MARK(IRQ_HEAP_POINTER, 1, 0);
        heap_release_block(b);
        CACHE_EVENT(g_object_domain, slot, drained);
        ++n;
    }
    if (!n) { HEAP_MARK(IRQ_HEAP_POINTER, 0, 0); }
    HEAP_END();
    spin_unlock_irqrestore(&g_heap_lock, flags);
    return n;
}

static void object_collect(void)
{
    cache_close(&g_object_domain);
    for (unsigned s = 0; s < HOBBYOS_MAX_CPUS; ++s)
        for (unsigned c = 0; c < OBJECT_CLASSES; ++c)
            for (unsigned i = 0; i < CACHE_WIDTH; i += CACHE_BATCH)
                if (object_drain(s, c, CACHE_BATCH) < CACHE_BATCH) break;
}

void heap_cache_drain(void)
{
    object_collect();
    cache_open(&g_object_domain);
}

#ifdef HOBBYOS_SELFTEST
/* Sampled in the same IF-clear scope as the measured operation. */
uint64_t heap_cache_local_operations(void)
{
    unsigned slot = cache_slot();
    if (slot >= HOBBYOS_MAX_CPUS) return 0;
    AllocatorEvents *e = &g_object_domain.owners[slot].events;
    return __atomic_load_n(&e->hits, __ATOMIC_RELAXED) +
           __atomic_load_n(&e->local, __ATOMIC_RELAXED);
}
#endif

void heap_cache_events(AllocatorEvents *out)
{
    cache_events(&g_object_domain, out);
}

static void *object_take(unsigned slot, unsigned cls, size_t requested, uint16_t token)
{
    CacheLane *lane = &g_object_lanes[slot][cls];
    for (unsigned i = 0; i < CACHE_WIDTH; ++i) {
        CacheEntry *entry = &lane->entries[i];
        uintptr_t key = entry_load(entry);
        if ((key & CACHE_TAG) != CACHE_RETIRED) continue;
        uintptr_t address = key & ~(uintptr_t)CACHE_TAG;
        if (!entry_claim(entry, key, address | CACHE_RETURNING)) continue;
        if (!object_matches(object_block(key), slot, cls, i, entry))
            kpanic("heap cache allocation mismatch");
        heap_charge(object_block(key), requested, requested, token, slot);
        entry_publish(entry, address | CACHE_LIVE);
        return (void *)address;
    }
    return NULL;
}

static void object_refill(HeapBlock *first, unsigned slot, unsigned cls)
{
    if (slot >= HOBBYOS_MAX_CPUS || cls >= OBJECT_CLASSES ||
        first->size != object_sizes[cls] ||
        cache_paused(&g_object_domain)) return;
    unsigned n = 0;
    uint64_t visits = 0;
    for (unsigned i = 0; i < CACHE_WIDTH && n < CACHE_BATCH; ++i) {
        CacheEntry *entry = &g_object_lanes[slot][cls].entries[i];
        if (entry_load(entry)) continue;
        HeapBlock *b = first;
        if (n) {
            b = heap_scan_fit(object_sizes[cls], true, &visits);
            if (!b || (b->size != object_sizes[cls] && !heap_can_split(b, object_sizes[cls])))
                break;
            heap_try_split_block(b, object_sizes[cls]);
            g_heap_used_bytes += b->size;
            CACHE_EVENT(g_object_domain, slot, refilled);
        }
        b->state = HEAP_BLOCK_REGISTERED;
        b->extent_info = (uint16_t)(slot * OBJECTS_PER_CPU + cls * CACHE_WIDTH + i);
        cache_register(entry, (uintptr_t)payload_from_block(b), b->size, !n);
        ++n;
    }
    if (n) CACHE_EVENT(g_object_domain, slot, refills);
    /* One checkpoint covers every extra search in this bounded batch,
     * including a final miss. The primary fit has its own earlier mark. */
    if (visits) HEAP_MARK(IRQ_HEAP_REFILL, visits, 0);
}

static bool object_release(uintptr_t ptr)
{
    irq_flags_t flags = cache_save();
    unsigned slot = cache_slot(), excess = OBJECT_CLASSES;
    bool released = false;
    CACHE_EVENT(g_object_domain, slot, releases);
    if (slot < HOBBYOS_MAX_CPUS && !(ptr & CACHE_TAG) &&
        cache_enter(&g_object_domain, slot)) {
        for (unsigned cls = 0; cls < OBJECT_CLASSES && !released; ++cls) {
            CacheLane *lane = &g_object_lanes[slot][cls];
            for (unsigned i = 0; i < CACHE_WIDTH; ++i) {
                CacheEntry *entry = &lane->entries[i];
                uintptr_t key = entry_load(entry);
                if (key != (ptr | CACHE_LIVE) ||
                    !entry_claim(entry, key, ptr | CACHE_RETURNING)) continue;
                HeapBlock *b = object_block(key);
                if (!object_matches(b, slot, cls, i, entry)) {
                    entry_publish(entry, key);
                    break;
                }
                heap_uncharge(b, slot);
                lock_validator_retire_range(ptr, b->size);
                entry_publish(entry, ptr | CACHE_RETIRED);
                released = true;
                if (entry_count(lane) > CACHE_HIGH) excess = cls;
                else CACHE_EVENT(g_object_domain, slot, local);
                break;
            }
        }
        cache_leave(&g_object_domain, slot);
    }
    cache_restore(flags);
    if (excess < OBJECT_CLASSES) (void)object_drain(slot, excess, CACHE_BATCH);
    return released;
}

static CacheEntry *object_lookup_locked(HeapBlock *b)
{
    unsigned slot = b->extent_info / OBJECTS_PER_CPU;
    unsigned cls = (b->extent_info % OBJECTS_PER_CPU) / CACHE_WIDTH;
    unsigned i = b->extent_info % CACHE_WIDTH;
    if (slot >= HOBBYOS_MAX_CPUS || cls >= OBJECT_CLASSES) return NULL;
    CacheEntry *entry = &g_object_lanes[slot][cls].entries[i];
    if ((entry_load(entry) & ~(uintptr_t)CACHE_TAG) != (uintptr_t)payload_from_block(b) ||
        !object_matches(b, slot, cls, i, entry)) return NULL;
    return entry;
}

static void *heap_allocate(size_t size, size_t alignment, size_t requested, bool shared)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_HEAP);
    if (size == 0)
        return NULL;

    if (!g_heap_lock_ready)
        init_heap();

    size_t raw = size;
    if (!align_up_size_checked(size, (size_t)HEAP_ALIGN, &size))
    {
        heap_reject(&g_heap_hardening.allocation_overflow);
        return NULL;
    }

    unsigned cls = alignment ? OBJECT_CLASSES : object_class(size);
    irq_flags_t saved = cache_save();
    unsigned slot = cache_slot();
    uint16_t token = 0;
#if !__STDC_HOSTED__ || defined(HEAP_OWNER_HOST)
    if (!shared && slot < HOBBYOS_MAX_CPUS)
        token = scheduler_heap_owner_pinned(slot);
#else
    (void)shared;
#endif
    void *hit = NULL;
    CACHE_EVENT(g_object_domain, slot, allocations);
    if (cls < OBJECT_CLASSES) {
        CACHE_EVENT(g_object_domain, slot, eligible);
        if (slot < HOBBYOS_MAX_CPUS && cache_enter(&g_object_domain, slot)) {
            hit = object_take(slot, cls, requested, token);
            if (hit) CACHE_EVENT(g_object_domain, slot, hits);
            cache_leave(&g_object_domain, slot);
        }
    }
    cache_restore(saved);
    if (hit) return hit;

    HeapPreparedRegion region = {0};
    irq_flags_t flags = spin_lock_irqsave(&g_heap_lock);
    CACHE_EVENT(g_object_domain, cache_slot(), backend);
    HEAP_BEGIN(IRQ_HEAP_ALLOCATE, 0);

    heap_blocks_init_once();

    bool exact = cls < OBJECT_CLASSES && cache_slot() < HOBBYOS_MAX_CPUS;
    HeapBlock *b = exact ? heap_find_fit(size, true) : heap_find_first_fit(size);
    bool pressure = !b && cpu_cache_runtime();
    if (pressure) {
        CACHE_EVENT(g_object_domain, cache_slot(), pressure);
        HEAP_END();
        spin_unlock_irqrestore(&g_heap_lock, flags);
        object_collect();
        flags = spin_lock_irqsave(&g_heap_lock);
        CACHE_EVENT(g_object_domain, cache_slot(), backend);
        HEAP_BEGIN(IRQ_HEAP_RECHECK, 0);
        b = heap_find_fit(size, exact);
    }
    if (!b)
    {

        const size_t grow_overhead = sizeof(HeapBlock) + (64u * 1024u);
        if (size > SIZE_MAX - grow_overhead)
        {
            HEAP_END();
            spin_unlock_irqrestore(&g_heap_lock, flags);
            if (pressure) cache_open(&g_object_domain);
            heap_reject(&g_heap_hardening.allocation_overflow);
            return NULL;
        }
        uint64_t grow = (uint64_t)(size + grow_overhead);
        HEAP_END();
        spin_unlock_irqrestore(&g_heap_lock, flags);
        (void)heap_prepare_region(grow, &region);
        flags = spin_lock_irqsave(&g_heap_lock);
        CACHE_EVENT(g_object_domain, cache_slot(), backend);
        HEAP_BEGIN(IRQ_HEAP_RECHECK, grow/PAGE_SIZE+(grow%PAGE_SIZE!=0));
        /* A concurrent free or growth wins in the original first-fit order. */
        b = heap_find_fit(size, exact);
        if (!b)
        {
            bool published = heap_publish_prepared_locked(&region);
            HEAP_MARK(IRQ_HEAP_PUBLISH, g_heap_region_count, 0);
            if (published) b = heap_find_fit(size, exact);
        }
        if (!b)
        {
            HEAP_END();
            spin_unlock_irqrestore(&g_heap_lock, flags);
            if (pressure) cache_open(&g_object_domain);
            CACHE_EVENT(g_object_domain, slot, failures);
            heap_release_prepared(&region);
            return NULL;
        }
    }

    HEAP_VALUE(previous_size, b->size);
    HEAP_OPERATION_BEGIN();
    heap_try_split_block(b, size);

    ++g_heap_changes;
    b->state = HEAP_BLOCK_ALLOCATED;
    b->alignment_log2 = alignment ? (uint8_t)__builtin_ctzll(alignment) : 0;
    g_heap_used_bytes += (uint64_t)b->size;

    void *ret = payload_from_block(b);
    HEAP_OPERATION_END();
    if (alignment) {
        uintptr_t payload = (uintptr_t)ret;
        uint64_t user;
        if (!align_up_u64_checked(payload + sizeof(AlignedAllocHeader), alignment, &user)) {
            heap_release_block(b);
            HEAP_END();
            spin_unlock_irqrestore(&g_heap_lock, flags);
            if (pressure) cache_open(&g_object_domain);
            heap_release_prepared(&region);
            heap_reject(&g_heap_hardening.allocation_overflow);
            return NULL;
        }
        AlignedAllocHeader *header = (AlignedAllocHeader *)(uintptr_t)(user - sizeof(*header));
        *header = (AlignedAllocHeader){ALIGNED_MAGIC,
            ALIGNED_CANARY ^ payload ^ user ^ alignment, ret, (void *)(uintptr_t)user, alignment};
        ret = (void *)(uintptr_t)user;
    } else {
        object_refill(b, cache_slot(), cls);
    }
    heap_charge(b, requested, raw, token, cache_slot());
    HEAP_MARK(IRQ_HEAP_METADATA, 1, previous_size!=b->size ? sizeof(HeapBlock) : 0);

    HEAP_END();
    spin_unlock_irqrestore(&g_heap_lock, flags);
    if (pressure) cache_open(&g_object_domain);
    heap_release_prepared(&region);
    return ret;
}

void *kmalloc(size_t size)
{
    return heap_allocate(size, 0, size, false);
}

#if !__STDC_HOSTED__ || defined(HEAP_OWNER_HOST)
void *kmalloc_shared(size_t size)
{
    return heap_allocate(size, 0, size, true);
}
#endif

void *kmalloc_aligned(size_t size, size_t alignment)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_HEAP);
    if (size == 0)
        return NULL;

    if (!is_pow2_u64((uint64_t)alignment) || alignment < HEAP_ALIGN)
    {
        heap_reject(&g_heap_hardening.invalid_alignment);
        return NULL;
    }

    if (size > SIZE_MAX - alignment ||
        size + alignment > SIZE_MAX - sizeof(AlignedAllocHeader))
    {
        heap_reject(&g_heap_hardening.allocation_overflow);
        return NULL;
    }
    size_t raw_size = size + alignment + sizeof(AlignedAllocHeader);

    return heap_allocate(raw_size, alignment, size, false);
}

static bool heap_free_checked(void *ptr)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_HEAP);
    if (!ptr)
        return true;

    if (!g_heap_lock_ready)
    {
        heap_reject(&g_heap_hardening.free_outside_heap);
        return false;
    }

    if (object_release((uintptr_t)ptr)) return true;
    irq_flags_t flags = spin_lock_irqsave(&g_heap_lock);
    CACHE_EVENT(g_object_domain, cache_slot(), backend);
    HEAP_BEGIN(IRQ_HEAP_FREE, 0);
    uintptr_t address = (uintptr_t)ptr;
    uint64_t *reject_counter = NULL;
    if (!heap_region_contains(address))
    {
        reject_counter = &g_heap_hardening.free_outside_heap;
        goto reject;
    }

    HeapBlock *b = heap_find_containing_block_locked(address);
    if (!b)
    {
        reject_counter = &g_heap_hardening.free_interior;
        goto reject;
    }
    if (block_is_free(b))
    {
        reject_counter = &g_heap_hardening.double_free;
        goto reject;
    }
    if (!block_is_allocated(b))
    {
        reject_counter = &g_heap_hardening.free_interior;
        goto reject;
    }

    uintptr_t payload = (uintptr_t)payload_from_block(b);
    CacheEntry *entry = NULL;
    if (b->state == HEAP_BLOCK_REGISTERED) {
        entry = object_lookup_locked(b);
        if (!entry || address != payload) {
            reject_counter = &g_heap_hardening.free_interior;
            goto reject;
        }
        if (!entry_claim(entry, payload | CACHE_LIVE, payload | CACHE_RETURNING)) {
            reject_counter = &g_heap_hardening.double_free;
            goto reject;
        }
    }
    bool valid_pointer = address == payload && !b->alignment_log2;
    AlignedAllocHeader aligned_header;
    uintptr_t header_address = 0;
    if (!valid_pointer)
    {
        uintptr_t payload_end = payload + b->size;
        if (!b->alignment_log2 || b->alignment_log2 >= 64 ||
            address < payload + sizeof(AlignedAllocHeader))
        {
            reject_counter = &g_heap_hardening.free_interior;
            goto reject;
        }
        header_address = address - sizeof(AlignedAllocHeader);
        if (header_address < payload ||
            header_address > payload_end - sizeof(AlignedAllocHeader))
        {
            reject_counter = &g_heap_hardening.free_interior;
            goto reject;
        }
        memcpy(&aligned_header, (const void *)header_address,
               sizeof(aligned_header));
        uint64_t expected_canary =
            ALIGNED_CANARY ^ (uint64_t)payload ^ (uint64_t)address ^
            (uint64_t)aligned_header.alignment;
        valid_pointer = aligned_header.magic == ALIGNED_MAGIC &&
                        aligned_header.canary == expected_canary &&
                        aligned_header.raw_ptr == (void *)payload &&
                        aligned_header.user_ptr == ptr &&
                        is_pow2_u64((uint64_t)aligned_header.alignment) &&
                        aligned_header.alignment >= HEAP_ALIGN &&
                        aligned_header.alignment == (UINT64_C(1) << b->alignment_log2) &&
                        address - payload - sizeof(AlignedAllocHeader) < aligned_header.alignment &&
                        address % aligned_header.alignment == 0;
        if (!valid_pointer)
        {
            reject_counter = &g_heap_hardening.free_interior;
            goto reject;
        }
        memset((void *)header_address, 0, sizeof(AlignedAllocHeader));
    }

    heap_uncharge(b, cache_slot());
    lock_validator_retire_range(payload,b->size);
    if (entry) {
        unsigned source = b->extent_info / OBJECTS_PER_CPU;
        if (source != cache_slot()) CACHE_EVENT(g_object_domain, source, remote);
        entry_publish(entry, 0);
    }
    HEAP_MARK(IRQ_HEAP_POINTER, 1, header_address ? sizeof(AlignedAllocHeader) : 0);
    heap_release_block(b);
    HEAP_END();
    spin_unlock_irqrestore(&g_heap_lock, flags);
    return true;

reject:
    HEAP_END();
    spin_unlock_irqrestore(&g_heap_lock, flags);
    if (reject_counter)
    {
        heap_reject(reject_counter);
    }
    return false;
}

void kfree(void *ptr)
{
    (void)heap_free_checked(ptr);
}

#ifdef HOBBYOS_SELFTEST
bool heap_test_free(void *ptr)
{
    return heap_free_checked(ptr);
}
#endif

bool heap_get_hardening_stats(HeapHardeningStats *out_stats)
{
    if (!out_stats)
        return false;

    out_stats->allocation_overflow = __atomic_load_n(
        &g_heap_hardening.allocation_overflow, __ATOMIC_RELAXED);
    out_stats->invalid_alignment = __atomic_load_n(
        &g_heap_hardening.invalid_alignment, __ATOMIC_RELAXED);
    out_stats->free_outside_heap = __atomic_load_n(
        &g_heap_hardening.free_outside_heap, __ATOMIC_RELAXED);
    out_stats->free_interior = __atomic_load_n(
        &g_heap_hardening.free_interior, __ATOMIC_RELAXED);
    out_stats->double_free = __atomic_load_n(
        &g_heap_hardening.double_free, __ATOMIC_RELAXED);
    return true;
}

static bool heap_span_in_region(uintptr_t start, uintptr_t end)
{
    for (uint32_t i = 0; i < g_heap_region_count; i++)
    {
        if (start >= g_heap_regions[i].start && end <= g_heap_regions[i].end)
            return true;
    }
    return false;
}

/* The list contains reservations. A local transition leaves its topology
 * and capacities alone. Optimistic readers close admission only for the
 * final directory cut. Otherwise a long scan forces every hit to invalidate the walk. */
static bool heap_walk(HeapCensus *out, bool *changed, bool exclusive)
{
    irq_flags_t flags = spin_lock_irqsave(&g_heap_lock);
    HEAP_BEGIN(IRQ_HEAP_INTEGRITY, 0);
    uint64_t version = g_heap_changes;
    HeapCensus cut = {0};
    HeapStats *st = &cut.logical;
    st->total_bytes = g_heap_total_bytes;
    uint64_t region_bytes = 0, reserved = 0;
    bool valid = g_heap_initialized && g_heap_blocks.next && g_heap_blocks.prev;
    for (unsigned i = 0; valid && i < g_heap_region_count; ++i) {
        HeapRegion r = g_heap_regions[i];
        valid = r.end > r.start && region_bytes <= UINT64_MAX - (r.end - r.start);
        if (valid) region_bytes += r.end - r.start;
    }
    HeapBlock *previous = NULL;
    struct list_head *it = g_heap_blocks.next;
    while (valid && it != &g_heap_blocks) {
        if (!exclusive && st->blocks_total && !(st->blocks_total % 128u) && (flags & 512u)) {
            HEAP_MARK(IRQ_HEAP_VALIDATE, 128, 0);
            HEAP_END();
            spin_unlock_irqrestore(&g_heap_lock, flags);
            flags = spin_lock_irqsave(&g_heap_lock);
            HEAP_BEGIN(IRQ_HEAP_INTEGRITY, 0);
            if (version != g_heap_changes) {
                *changed = true;
                valid = false;
                break;
            }
        }
        HeapBlock *b = list_entry(it, HeapBlock, link);
        uintptr_t start = (uintptr_t)b;
        if (!it->next || !it->prev || it->next->prev != it || it->prev->next != it ||
            b->magic != HEAP_BLOCK_MAGIC || start > UINTPTR_MAX - sizeof(*b) ||
            start + sizeof(*b) > UINTPTR_MAX - b->size ||
            !heap_span_in_region(start, start + sizeof(*b) + b->size) ||
            ++st->blocks_total > st->total_bytes / sizeof(*b)) {
            valid = false;
            break;
        }
        if (block_is_free(b)) {
            valid = !(previous && block_is_free(previous) && blocks_contiguous(previous, b)) &&
                    cut.global_payload_bytes <= UINT64_MAX - b->size;
            cut.global_payload_bytes += b->size;
            ++st->blocks_free;
            if (st->largest_free_bytes < b->size) st->largest_free_bytes = b->size;
        } else if (block_is_allocated(b)) {
            valid = reserved <= UINT64_MAX - b->size;
            reserved += b->size;
            if (b->state == HEAP_BLOCK_REGISTERED) {
                CacheEntry *entry = object_lookup_locked(b);
                valid = valid && entry != NULL;
                ++cut.registered_blocks;
            }
        } else valid = false;
        it = it->next;
        previous = b;
    }
    if (!exclusive) {
        HEAP_MARK(IRQ_HEAP_VALIDATE, st->blocks_total, 0);
        HEAP_END();
        spin_unlock_irqrestore(&g_heap_lock, flags);
        if (!valid) return false;
        cache_close(&g_object_domain);
        flags = spin_lock_irqsave(&g_heap_lock);
        HEAP_BEGIN(IRQ_HEAP_STATS, 0);
        if (g_heap_changes != version) {
            valid = false;
            *changed = true;
        }
    }
    unsigned registered = 0;
    for (unsigned s = 0; valid && s < HOBBYOS_MAX_CPUS; ++s)
        for (unsigned c = 0; c < OBJECT_CLASSES; ++c)
            for (unsigned i = 0; i < CACHE_WIDTH; ++i) {
                CacheEntry *entry = &g_object_lanes[s][c].entries[i];
                uintptr_t key = entry_load(entry);
                if (!key) continue;
                ++registered;
                if ((key & CACHE_TAG) == CACHE_RETIRED) {
                    cut.cached_bytes += entry->capacity;
                    ++cut.cached_blocks;
                    ++st->blocks_free;
                } else if ((key & CACHE_TAG) != CACHE_LIVE) valid = false;
            }
    cut.metadata_bytes = (uint64_t)st->blocks_total * sizeof(HeapBlock);
    valid = valid && registered == cut.registered_blocks &&
            region_bytes == st->total_bytes && reserved == g_heap_used_bytes &&
            cut.cached_bytes <= reserved && reserved <= region_bytes &&
            cut.metadata_bytes <= region_bytes - reserved &&
            cut.global_payload_bytes == region_bytes - reserved - cut.metadata_bytes;
    st->used_bytes = reserved - cut.cached_bytes;
    st->free_bytes = region_bytes - st->used_bytes;
    HEAP_MARK(exclusive ? IRQ_HEAP_VALIDATE : IRQ_HEAP_STATISTICS, st->blocks_total, 0);
    HEAP_END();
    spin_unlock_irqrestore(&g_heap_lock, flags);
    cache_open(&g_object_domain);
    if (valid) *out = cut;
    return valid;
}

bool heap_cache_census(HeapCensus *out)
{
    if (!out || !g_heap_lock_ready) return false;
    bool changed = false;
    for (unsigned pass = 0; pass < 2; ++pass) {
        changed = false;
        bool ok = heap_walk(out, &changed, false);
        if (!changed) return ok;
    }
    /* Continuous list churn cannot be reported as corruption. Retain
     * the original locked walk as a progress guarantee. Close before
     * taking the lock. The common walk epilogue reopens admission. */
    cache_close(&g_object_domain);
    return heap_walk(out, &changed, true);
}

bool heap_get_stats(HeapStats *out_stats)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_HEAP);
    if (!out_stats) return false;
    if (!g_heap_lock_ready) init_heap();
    HeapCensus cut;
    if (!heap_cache_census(&cut)) return false;
    *out_stats = cut.logical;
    return true;
}

bool heap_validate_integrity(void)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_HEAP);
    HeapCensus cut;
    return heap_cache_census(&cut);
}
