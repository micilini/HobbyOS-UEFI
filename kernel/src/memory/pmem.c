#include "../core/irq_latency.h"
#include "pmem.h"
#include "allocator_cache.h"
#include "numa_alloc.h"
#include "ram_map_plan.h"
#include "boot_address.h"
#include "bootstrap_claim.h"
#include "../utils/bitmap.h"
#include "../libc/memory.h"
#include "../libc/string.h"
#include "../core/panic.h"
#include "../core/spinlock.h"
#include "../drivers/serial.h"
#include "../utils/bits.h"
#include "physical_translation.h"
#include "../smp/cpu_limits.h"

extern uint64_t _kernel_start;
extern uint64_t _kernel_end;

static uint64_t g_min_alloc_frame = 0;
static uint64_t g_alloc_limit_frames;
static uint64_t g_bitmap_physical;

static Bitmap g_bitmap;
static Bitmap g_reserved_bitmap;
/* Bitmap span includes holes. RAM accounting contains only EFI RAM. */
static uint64_t g_total_frames = 0;
static uint64_t g_ram_bytes;
static uint64_t g_free_frames = 0;
/* Count each initially conventional frame once. Boot reservations remove
 * frames from this population even if already allocated. Runtime clients
 * (including DMA) change ownership, never the population. */
static uint64_t g_managed_frames;
static uint64_t g_dma_frames;
static size_t g_bitmap_size = 0;
static size_t g_bitmap_storage_size = 0;
static void *g_bitmap_buffer = NULL;
static void *g_reserved_bitmap_buffer = NULL;
static PmmHardeningStats g_pmm_hardening;

static spinlock_t g_pmm_lock = SPINLOCK_INITIALIZER(LOCK_CLASS_PMM);
static CacheDomain g_frame_domain;
static bootstrap_claim_t g_bootstrap_claim;
static numa_alloc_t g_numa_index;
static numa_reason_t g_numa_reason = NUMA_REASON_ABSENT;
static unsigned g_numa_prepared;

#define PMM_OBSERVATION_SLOTS (2u * HOBBYOS_MAX_CPUS + 1u)
#define PMM_OBSERVATION_FRAMES 4096u
typedef struct {
    Bitmap allocated, reserved;
    size_t cursor, free, invalid, below, low, eligible;
    uint64_t minimum, limit;
    bool active, valid, reachability;
    PmmNumaNode *nodes;
} pmm_observation_t;
static pmm_observation_t g_pmm_observations[PMM_OBSERVATION_SLOTS];
static unsigned g_pmm_observation_count;

static bool observation_dimensions(const pmm_observation_t *o)
{
    return g_total_frames == o->allocated.total_bits && g_bitmap_size == o->allocated.size &&
        g_bitmap.buffer == o->allocated.buffer && g_bitmap.size == o->allocated.size &&
        g_bitmap.total_bits == o->allocated.total_bits &&
        g_reserved_bitmap.buffer == o->reserved.buffer && g_reserved_bitmap.size == o->reserved.size &&
        g_reserved_bitmap.total_bits == o->reserved.total_bits &&
        g_min_alloc_frame == o->minimum && g_alloc_limit_frames == o->limit;
}

static bool observation_adjust(size_t *value, size_t before, size_t after, size_t total)
{
    if (*value > total || *value < before || after > total - (*value - before)) return false;
    *value = *value - before + after; return true;
}

/* Optional per-node part of the same writer-maintained observation. All spans
 * are immutable eligible pages, including live clients, never reservations. */
static bool observation_nodes(PmmNumaNode *nodes, size_t first, size_t count,
                              bool change, bool allocated)
{
    uint64_t start = (uint64_t)first * PAGE_SIZE, end = start + (uint64_t)count * PAGE_SIZE;
    for (uint32_t i = numa_alloc_lower(&g_numa_index,start); i < g_numa_index.count; ++i) {
        const numa_range_t *r = &g_numa_index.ranges[i];
        if (r->first >= end) break;
        uint64_t a = r->first > start ? r->first : start;
        uint64_t b = r->end < end ? r->end : end;
        size_t free, bad, pages = (b-a)/PAGE_SIZE;
        if (!bitmap_observe_allocation(&g_bitmap,&g_reserved_bitmap,a/PAGE_SIZE,pages,&free,&bad) || bad)
            return false;
        uint64_t *value = &nodes[r->node].global_free;
        if (!change) *value += free;
        else {
            uint64_t after = allocated ? 0 : pages;
            if (*value < free || after > g_numa_index.managed[r->node] ||
                *value-free > g_numa_index.managed[r->node] - after) return false;
            *value = *value-free+after;
        }
    }
    return true;
}

/* Every bitmap writer calls this under g_pmm_lock before its atomic logical update.
 * An observed prefix therefore remains an exact count of its current contents. */
static void observation_change(size_t start, size_t count, bool allocated)
{
    if (!g_pmm_observation_count) return;
    for (unsigned i = 0; i < PMM_OBSERVATION_SLOTS; ++i) {
        pmm_observation_t *o = &g_pmm_observations[i];
        if (!o->active || !o->valid) continue;
        if (!observation_dimensions(o)) { o->valid = false; continue; }
        if (start >= o->cursor) continue;
        size_t width = o->cursor - start;
        if (width > count) width = count;
        if (o->nodes && !observation_nodes(o->nodes,start,width,true,allocated)) {
            o->valid = false; continue;
        }
        size_t free, bad;
        if (!bitmap_observe_allocation(&g_bitmap,&g_reserved_bitmap,start,width,&free,&bad) ||
            !observation_adjust(&o->free,free,allocated ? 0 : width,g_total_frames) ||
            !observation_adjust(&o->invalid,bad,0,g_total_frames)) { o->valid = false; continue; }
        if (!o->reachability) continue;
        uint64_t minimum = o->minimum ? o->minimum : 256;
        uint64_t limits[2] = {o->limit, minimum < o->limit ? minimum : o->limit};
        size_t *counts[2] = {&o->below,&o->low};
        for (unsigned n = 0; n < 2; ++n) {
            if (start >= limits[n]) continue;
            size_t part = width;
            if (part > limits[n] - start) part = limits[n] - start;
            size_t old = free;
            if (part != width && !bitmap_observe_allocation(&g_bitmap,&g_reserved_bitmap,start,part,&old,&bad))
                o->valid = false;
            if (!observation_adjust(counts[n],old,allocated ? 0 : part,g_total_frames)) o->valid = false;
        }
    }
}

/* Each chunk and every writer share the same lock. At the final lock acquisition,
 * the maintained complete prefix and free counter describe that exact state. */
static bool observation_run(bool reachability, PmmReachability *out, irq_flags_t *restore,
                             PmmNumaNode *nodes)
{
    irq_flags_t flags = *restore;
    unsigned slot = 0;
    while (slot < PMM_OBSERVATION_SLOTS && g_pmm_observations[slot].active) ++slot;
    if (slot == PMM_OBSERVATION_SLOTS) return false;
    pmm_observation_t *o = &g_pmm_observations[slot];
    *o = (pmm_observation_t){.allocated=g_bitmap,.reserved=g_reserved_bitmap,
        .minimum=g_min_alloc_frame,.limit=g_alloc_limit_frames,.active=true,.valid=true,.reachability=reachability,
        .nodes=nodes};
    if (nodes) for (uint32_t n=0;n<g_numa_index.nodes;++n)
        nodes[n] = (PmmNumaNode){.eligible=g_numa_index.managed[n]};
    ++g_pmm_observation_count;
    /* The incremental prefix tracks global bits only. A local hit
     * changes no bitmap bit. Let it proceed between and during chunks. */
    cache_open(&g_frame_domain);
    for (;;) {
        if (!observation_dimensions(o)) o->valid = false;
        size_t remaining = o->allocated.total_bits - o->cursor;
        size_t width = remaining < PMM_OBSERVATION_FRAMES ? remaining : PMM_OBSERVATION_FRAMES;
        size_t free, bad;
        if (o->valid && bitmap_observe_allocation(&g_bitmap,&g_reserved_bitmap,o->cursor,width,&free,&bad)) {
            o->free += free; o->invalid += bad;
            if (nodes && !observation_nodes(nodes,o->cursor,width,false,false)) o->valid = false;
            if (reachability) {
                uint64_t minimum = o->minimum ? o->minimum : 256;
                uint64_t limits[2] = {o->limit, minimum < o->limit ? minimum : o->limit};
                size_t first = o->cursor > minimum ? o->cursor : minimum;
                size_t last = o->cursor + width < o->limit ? o->cursor + width : o->limit;
                if (last > first) {
                    size_t managed, invalid;
                    if (!bitmap_observe_allocation(&g_reserved_bitmap, &g_reserved_bitmap,
                            first, last - first, &managed, &invalid)) o->valid = false;
                    else o->eligible += managed;
                }
                size_t *counts[2] = {&o->below,&o->low};
                for (unsigned n=0;n<2;++n) if (o->cursor < limits[n]) {
                    size_t part = width;
                    if (part > limits[n] - o->cursor) part = limits[n] - o->cursor;
                    size_t value = free;
                    if (part != width && !bitmap_observe_allocation(&g_bitmap,&g_reserved_bitmap,o->cursor,part,&value,&bad))
                        o->valid = false;
                    *counts[n] += value;
                }
            }
            o->cursor += width;
        } else o->valid = false;
        if (!o->valid || o->cursor == o->allocated.total_bits) break;
        spin_unlock_irqrestore(&g_pmm_lock,flags);
        flags = spin_lock_irqsave(&g_pmm_lock);
    }
    /* Keep the full prefix registered while waiting outside the lock.
     * A concurrent slow writer still adjusts it in observation_change.
     * Close admission before joining the directory to the bitmap cut. */
    spin_unlock_irqrestore(&g_pmm_lock,flags);
    cache_close(&g_frame_domain);
    *restore = spin_lock_irqsave(&g_pmm_lock);
    bool valid = o->valid && observation_dimensions(o) &&
                 o->cursor == o->allocated.total_bits && !o->invalid && o->free == g_free_frames;
    if (reachability) {
        uint64_t minimum = o->minimum ? o->minimum : 256;
        valid = valid && o->limit <= g_total_frames && o->limit <= UINT64_MAX / PAGE_SIZE &&
            physical_allocation_ceiling() == o->limit * PAGE_SIZE && o->low <= o->below && o->below <= o->free;
        if (valid) *out = (PmmReachability){g_total_frames,g_free_frames,o->below-o->low,
            o->free-o->below,o->limit*PAGE_SIZE,minimum*PAGE_SIZE,g_bitmap_physical,g_bitmap_storage_size,0,o->eligible,0};
    }
    o->active = false; --g_pmm_observation_count;
    return valid;
}

#ifndef PMM_BITMAP_MAX_PHYS
#define PMM_BITMAP_MAX_PHYS 0x100000000ULL
#endif

static void pmem_write_formatted(const char *line, int required, size_t size)
{
    if (required < 0 || (size_t)required >= size)
        serial_write_all("[PMM] FORMAT_ERROR\n");
    else
        serial_write_all(line);
}

static void pmm_reject(uint64_t *counter)
{
    __atomic_add_fetch(counter, 1u, __ATOMIC_RELAXED);
    KWARN_ON(true);
}

static void pmm_record_search(const BitmapSearchStats *stats)
{
#if HOBBYOS_DEBUG_ASSERT
    __atomic_add_fetch(&g_pmm_hardening.word_search_calls, 1u,
                       __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_pmm_hardening.word_iterations,
                       stats ? stats->words_examined : 0u,
                       __ATOMIC_RELAXED);
#else
    (void)stats;
#endif
}

static uint64_t get_highest_ram_end(MemoryMap *map, uint64_t *total)
{
    uint64_t highest_addr = 0;
    *total = 0;
    uint64_t entries = mmap_get_entry_count(map);

    for (uint64_t i = 0; i < entries; i++)
    {
        EfiMemoryDescriptor *desc = mmap_get_descriptor(map, i);

        if (!mmap_is_ram(desc->Type))
            continue;

        if (desc->NumberOfPages > UINT64_MAX / PAGE_SIZE)
            return 0;
        uint64_t bytes = desc->NumberOfPages * PAGE_SIZE;
        if (desc->PhysicalStart > UINT64_MAX - bytes)
            return 0;
        if (bytes > UINT64_MAX - *total) return 0;
        *total += bytes;
        uint64_t end_addr = desc->PhysicalStart + bytes;
        if (end_addr > highest_addr)
            highest_addr = end_addr;
    }

    return highest_addr;
}

static void *find_free_segment_for_bitmap(MemoryMap *map, size_t size_needed)
{
    uint64_t entries = mmap_get_entry_count(map);
    void *best_addr = NULL;
    uint64_t best_size = 0;
    uint64_t max_phys = PMM_BITMAP_MAX_PHYS;
    if (physical_allocation_ceiling() < max_phys)
        max_phys = physical_allocation_ceiling();

    for (uint64_t i = 0; i < entries; i++)
    {
        EfiMemoryDescriptor *desc = mmap_get_descriptor(map, i);

        if (desc->Type != EFI_CONVENTIONAL_MEMORY)
            continue;

        uint64_t seg_start = desc->PhysicalStart;
        if (desc->NumberOfPages > UINT64_MAX / PAGE_SIZE)
            continue;
        uint64_t seg_size = desc->NumberOfPages * PAGE_SIZE;

        if (seg_start < 0x100000ULL) {
            uint64_t skip = 0x100000ULL - seg_start;
            if (skip >= seg_size) continue;
            seg_start += skip;
            seg_size -= skip;
        }
        if (seg_size < size_needed)
            continue;
        if (seg_start >= max_phys)
            continue;
        if (seg_start > UINT64_MAX - size_needed ||
            seg_start + size_needed > max_phys)
            continue;

        if (seg_size > best_size)
        {
            best_size = seg_size;
            best_addr = (void *)seg_start;
        }
    }

    return best_addr;
}

static void pmm_reserve_range(uint64_t start_frame, uint64_t count)
{
    if (start_frame >= g_total_frames)
        return;
    if (count > g_total_frames - start_frame)
        count = g_total_frames - start_frame;

    observation_change((size_t)start_frame,(size_t)count,true);

    for (uint64_t frame = start_frame; frame < start_frame + count; frame++)
    {
        if (!bitmap_get(&g_bitmap, (size_t)frame))
            g_free_frames--;
        if (!bitmap_get(&g_reserved_bitmap, (size_t)frame))
            g_managed_frames--;
    }
    (void)bitmap_set_range(&g_bitmap, (size_t)start_frame, (size_t)count);
    (void)bitmap_set_range(&g_reserved_bitmap, (size_t)start_frame,
                           (size_t)count);
}

void init_pmm(MemoryMap *map)
{
    serial_write_all("[PMM] Initializing...\n");
    spinlock_init_named(&g_pmm_lock, LOCK_CLASS_PMM);

    uint64_t highest_ram_end = get_highest_ram_end(map,&g_ram_bytes);
    g_total_frames = highest_ram_end / PAGE_SIZE;
    uint64_t ceiling = physical_allocation_ceiling();
    if (!ceiling || (ceiling & (PAGE_SIZE - 1)) || ceiling > highest_ram_end)
        kpanic("PMM reachability contract is unavailable");
    g_alloc_limit_frames = ceiling / PAGE_SIZE;
    if (g_total_frames > SIZE_MAX ||
        !bitmap_required_bytes((size_t)g_total_frames, &g_bitmap_size) ||
        g_bitmap_size > SIZE_MAX / 2u ||
        !align_up_size_checked(g_bitmap_size * 2u, PAGE_SIZE,
                               &g_bitmap_storage_size))
    {
        serial_write_all("[PMM] CRITICAL: Bitmap size overflow!\n");
        while (1)
            ;
    }

    char diagnostic[192];
    int required = ksnprintf(diagnostic, sizeof(diagnostic),
                             "[PMM] Highest RAM: 0x%016llX | "
                             "Total Frames: 0x%016llX\n",
                             (unsigned long long)highest_ram_end,
                             (unsigned long long)g_total_frames);
    pmem_write_formatted(diagnostic, required, sizeof(diagnostic));

    required = ksnprintf(diagnostic,sizeof(diagnostic),
        "[PMM][CAPACITY] ram_bytes=%llu span_bytes=%llu bitmap_bytes=%llu\n",
        (unsigned long long)g_ram_bytes, (unsigned long long)highest_ram_end,
        (unsigned long long)g_bitmap_storage_size);
    pmem_write_formatted(diagnostic,required,sizeof(diagnostic));
    g_bitmap_physical = (uintptr_t)find_free_segment_for_bitmap(map, g_bitmap_storage_size);
    const boot_physical_objects_t *boot_objects = physical_boot_objects();
    uint64_t framebuffer_end;
    if (!boot_objects || !physical_range_valid(boot_objects->framebuffer,
        boot_objects->framebuffer_bytes, &framebuffer_end) ||
        (g_bitmap_physical < framebuffer_end && boot_objects->framebuffer <
         g_bitmap_physical + g_bitmap_storage_size))
        kpanic("PMM bitmap placement conflicts with the boot framebuffer");
    if (!g_bitmap_physical || !physical_pointer_range(g_bitmap_physical,
            g_bitmap_storage_size, PHYSICAL_RAM, &g_bitmap_buffer))
    {
        serial_write_all("[PMM] CRITICAL: Failed to allocate bitmap buffer!\n");
        while (1)
            ;
    }

    g_reserved_bitmap_buffer = (uint8_t *)g_bitmap_buffer + g_bitmap_size;
    if (!bitmap_init_checked(&g_bitmap, g_bitmap_buffer,
                             (size_t)g_total_frames) ||
        !bitmap_init_checked(&g_reserved_bitmap, g_reserved_bitmap_buffer,
                             (size_t)g_total_frames))
    {
        serial_write_all("[PMM] CRITICAL: Bitmap initialization failed!\n");
        while (1)
            ;
    }
    memset(g_bitmap.buffer, 0xFF, g_bitmap.size);
    memset(g_reserved_bitmap.buffer, 0xFF, g_reserved_bitmap.size);
    g_free_frames = 0;

    uint64_t entries = mmap_get_entry_count(map);
    for (uint64_t i = 0; i < entries; i++)
    {
        EfiMemoryDescriptor *desc = mmap_get_descriptor(map, i);
        if (desc->Type == EFI_CONVENTIONAL_MEMORY)
        {
            uint64_t start_frame = desc->PhysicalStart / PAGE_SIZE;
            uint64_t num_frames = desc->NumberOfPages;
            if (start_frame >= g_total_frames)
                continue;
            if (num_frames > g_total_frames - start_frame)
                num_frames = g_total_frames - start_frame;
            (void)bitmap_clear_range(&g_bitmap, (size_t)start_frame,
                                     (size_t)num_frames);
            (void)bitmap_clear_range(&g_reserved_bitmap,
                                     (size_t)start_frame,
                                     (size_t)num_frames);
            g_free_frames += num_frames;
        }
    }

    g_managed_frames = g_free_frames;
    uint64_t bitmap_start_frame = g_bitmap_physical / PAGE_SIZE;
    uint64_t bitmap_pages = g_bitmap_storage_size / PAGE_SIZE;
    pmm_reserve_range(bitmap_start_frame, bitmap_pages);

    const uint64_t low_limit = 0x100000ULL;
    const uint64_t low_frames = low_limit / PAGE_SIZE;

    pmm_reserve_range(0, low_frames);

    g_min_alloc_frame = low_frames;
    required = ksnprintf(diagnostic, sizeof(diagnostic),
                         "[PMM] min_alloc_frame set to 1MB "
                         "(frame=0x%016llX)\n",
                         (unsigned long long)g_min_alloc_frame);
    pmem_write_formatted(diagnostic, required, sizeof(diagnostic));

    uint64_t kstart_phys;
    size_t image_bytes;
    if (!physical_image_extent(&kstart_phys, &image_bytes))
        kpanic("PMM image physical extent is unavailable");
    uint64_t kend_phys = kstart_phys + image_bytes;

    kstart_phys &= ~(PAGE_SIZE - 1);
    if (!align_up_u64_checked(kend_phys, PAGE_SIZE, &kend_phys))
    {
        serial_write_all("[PMM] CRITICAL: Kernel range overflow!\n");
        while (1)
            ;
    }

    uint64_t kstart_frame = kstart_phys / PAGE_SIZE;
    uint64_t kend_frame = kend_phys / PAGE_SIZE;

    pmm_reserve_range(kstart_frame, kend_frame - kstart_frame);

    required = ksnprintf(diagnostic, sizeof(diagnostic),
                         "[PMM] Reserved LOW<1MB and KERNEL frames. "
                         "Kernel phys=[0x0x%016llX..0x0x%016llX)\n",
                         (unsigned long long)kstart_phys,
                         (unsigned long long)kend_phys);
    pmem_write_formatted(diagnostic, required, sizeof(diagnostic));

    required = ksnprintf(diagnostic, sizeof(diagnostic),
                         "[PMM] Init Done. Free Frames: 0x%016llX\n",
                         (unsigned long long)g_free_frames);
    pmem_write_formatted(diagnostic, required, sizeof(diagnostic));
}

static PmmDmaRun *g_dma_runs;
static CacheLane g_frame_lanes[HOBBYOS_MAX_CPUS];
/* Exclusive high-water mark under g_pmm_lock. A local cache can change a
 * registered key but cannot populate an untouched lane. */
static unsigned g_frame_lane_limit;

void pmm_numa_prepare_boot(const numa_plan_t *plan)
{
    if (__atomic_load_n(&g_numa_prepared,__ATOMIC_ACQUIRE)) return;
    g_numa_reason = NUMA_REASON_INPUT;
    if (cpu_cache_runtime()) return;
    for (unsigned s=0;s<HOBBYOS_MAX_CPUS;++s)
        for (unsigned i=0;i<CACHE_WIDTH;++i)
            if (entry_load(&g_frame_lanes[s].entries[i])) return;
    g_numa_reason = numa_alloc_build(&g_numa_index,plan,NUMA_ALLOC_BYTES);
    __atomic_store_n(&g_numa_prepared,1u,__ATOMIC_RELEASE);
}

PmmNumaInfo pmm_numa_info(void)
{
    if (!__atomic_load_n(&g_numa_prepared,__ATOMIC_ACQUIRE))
        return (PmmNumaInfo){.reason=NUMA_REASON_ABSENT};
    return (PmmNumaInfo){g_numa_index.nodes,g_numa_index.cpus,g_numa_reason,g_numa_index.bytes};
}

bool pmm_numa_origin(uint64_t physical, uint32_t *node)
{
    if (!node || (physical & (PAGE_SIZE-1u)) ||
        !__atomic_load_n(&g_numa_prepared,__ATOMIC_ACQUIRE)) return false;
    uint32_t found = numa_alloc_origin(&g_numa_index,physical);
    if (found == NUMA_NODE_NONE) return false;
    *node = found; return true;
}

static bool frame_in_range(uint64_t frame)
{
    return frame >= (g_min_alloc_frame ? g_min_alloc_frame : 256) &&
           frame < g_alloc_limit_frames && g_alloc_limit_frames <= g_total_frames &&
           g_alloc_limit_frames <= UINT64_MAX / PAGE_SIZE &&
           physical_allocation_ceiling() == g_alloc_limit_frames * PAGE_SIZE;
}

/* Locked search shared by order zero, refill, contiguous and constrained
 * allocation. Only order zero is allowed to register the result locally. */
static bool frame_reserve_locked(uint64_t start, uint64_t end, size_t pages,
                                 size_t alignment, uint64_t *physical)
{
    size_t first = 0;
    BitmapSearchStats search = {0};
    bool ok = frame_in_range(start) && end <= g_alloc_limit_frames && start < end &&
              pages <= end - start && pages <= g_free_frames &&
              (alignment == 1 ?
               bitmap_find_zero_run_below(&g_bitmap, start, end, pages, &first, &search) :
               bitmap_find_aligned_run_below(&g_bitmap, start, end, pages,
                                             alignment, &first, &search));
    pmm_record_search(&search);
    if (!ok) return false;
    observation_change(first, pages, true);
    (void)bitmap_set_range(&g_bitmap, first, pages);
    g_free_frames -= pages;
    *physical = (uint64_t)first * PAGE_SIZE;
    return true;
}

static bool frame_node_locked(uint32_t node, uint64_t *physical)
{
    for (uint32_t i=g_numa_index.offsets[node];i<g_numa_index.offsets[node+1u];++i) {
        const numa_range_t *r=&g_numa_index.ranges[g_numa_index.node_ranges[i]];
        if (frame_reserve_locked(r->first/PAGE_SIZE,r->end/PAGE_SIZE,1,1,physical)) return true;
    }
    return false;
}

static bool frame_preferred_locked(uint32_t local, bool remote, uint64_t *physical)
{
    if (!remote) return frame_node_locked(local,physical);
    for (uint32_t i=0;i<g_numa_index.nodes;++i) {
        uint32_t node = g_numa_index.order[(size_t)local*g_numa_index.nodes+i];
        if (node == NUMA_NODE_NONE) break;
        if (frame_node_locked(node,physical)) return true;
    }
    return false;
}

static void frame_return_locked(size_t frame)
{
    observation_change(frame, 1, false);
    bitmap_set(&g_bitmap, frame, false);
    ++g_free_frames;
}

/* The backend owns the transfer until both bitmap and key are committed.
 * Other CPUs cannot take or free the detached entry. */
static unsigned frame_drain(unsigned slot, unsigned limit)
{
    unsigned n = 0;
    irq_flags_t flags = spin_lock_irqsave(&g_pmm_lock);
    CACHE_EVENT(g_frame_domain, cache_slot(), backend);
    for (unsigned i = 0; i < CACHE_WIDTH && n < limit; ++i) {
        CacheEntry *entry = &g_frame_lanes[slot].entries[i];
        uintptr_t key = entry_load(entry);
        if ((key & CACHE_TAG) != CACHE_RETIRED) continue;
        uintptr_t address = key & ~(uintptr_t)CACHE_TAG;
        if (!entry_claim(entry, key, address | CACHE_RETURNING)) continue;
        frame_return_locked(address / PAGE_SIZE);
        entry_publish(entry, 0);
        CACHE_EVENT(g_frame_domain, slot, drained);
        ++n;
    }
    spin_unlock_irqrestore(&g_pmm_lock, flags);
    return n;
}

static void frame_collect(void)
{
    cache_close(&g_frame_domain);
    for (unsigned s = 0; s < HOBBYOS_MAX_CPUS; ++s)
        for (unsigned i = 0; i < CACHE_WIDTH; i += CACHE_BATCH)
            if (frame_drain(s, CACHE_BATCH) < CACHE_BATCH) break;
}

void pmm_cache_drain(void)
{
    frame_collect();
    cache_open(&g_frame_domain);
}

static bool frame_backend(size_t pages, size_t alignment, uint64_t minimum,
                           uint64_t limit, uint64_t *physical, bool single, PmmDmaRun *run)
{
    for (unsigned pass = 0; pass < 2; ++pass) {
        if (pass) frame_collect();
        irq_flags_t flags = spin_lock_irqsave(&g_pmm_lock);
        CACHE_EVENT(g_frame_domain, cache_slot(), backend);
        unsigned slot = cache_slot();
        uint32_t local = single ? numa_alloc_cpu(&g_numa_index,slot) : NUMA_NODE_NONE;
        uint64_t start = g_min_alloc_frame ? g_min_alloc_frame : 256;
        if (minimum / PAGE_SIZE > start) start = minimum / PAGE_SIZE;
        uint64_t end = limit / PAGE_SIZE;
        if (end > g_alloc_limit_frames) end = g_alloc_limit_frames;
        bool ok = local == NUMA_NODE_NONE ? frame_reserve_locked(start,end,pages,alignment,physical) :
                  frame_preferred_locked(local,pass != 0,physical);
        if (ok && run) {
            *run = (PmmDmaRun){g_dma_runs, *physical, pages};
            g_dma_runs = run;
            g_dma_frames += pages;
        }
        if (!pass) {
            if (!single) CACHE_EVENT(g_frame_domain, slot, allocations);
            if (!ok) CACHE_EVENT(g_frame_domain, slot, pressure);
        }
        bool local_page = ok && (!g_numa_index.storage ||
            (local != NUMA_NODE_NONE && numa_alloc_origin(&g_numa_index,*physical) == local));
        if (ok && single && local_page && slot < HOBBYOS_MAX_CPUS && !cache_paused(&g_frame_domain)) {
            if (slot >= g_frame_lane_limit) g_frame_lane_limit = slot + 1;
            unsigned n = 0;
            for (unsigned i = 0; i < CACHE_WIDTH && n < CACHE_BATCH; ++i) {
                CacheEntry *entry = &g_frame_lanes[slot].entries[i];
                if (entry_load(entry)) continue;
                uint64_t frame = *physical;
                if (n && !(local == NUMA_NODE_NONE ? frame_reserve_locked(start,end,1,1,&frame) :
                           frame_node_locked(local,&frame))) break;
                cache_register(entry, frame, PAGE_SIZE, !n);
                if (n) CACHE_EVENT(g_frame_domain, slot, refilled);
                ++n;
            }
            if (n) CACHE_EVENT(g_frame_domain, slot, refills);
        }
        if (pass && !ok) CACHE_EVENT(g_frame_domain, slot, failures);
        spin_unlock_irqrestore(&g_pmm_lock, flags);
        if (pass) cache_open(&g_frame_domain);
        if (ok) return true;
        if (slot >= HOBBYOS_MAX_CPUS && !cpu_cache_runtime()) break;
    }
    return false;
}

void *pmm_alloc_frame(void)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_PMM);
    irq_flags_t flags = cache_save();
    unsigned slot = cache_slot();
    uintptr_t hit = 0;
    CACHE_EVENT(g_frame_domain, slot, allocations);
    CACHE_EVENT(g_frame_domain, slot, eligible);
    if (slot < HOBBYOS_MAX_CPUS && cache_enter(&g_frame_domain, slot)) {
        if (frame_in_range(g_min_alloc_frame ? g_min_alloc_frame : 256))
            hit = cache_take(&g_frame_lanes[slot]);
        if (hit) CACHE_EVENT(g_frame_domain, slot, hits);
        cache_leave(&g_frame_domain, slot);
    }
    cache_restore(flags);
    if (hit) return (void *)hit;
    uint64_t address;
    if (frame_backend(1, 1, 0, UINT64_MAX, &address, true, NULL))
        return (void *)(uintptr_t)address;
    serial_write_all("[PMM] ERROR: Out of Memory (alloc_frame)!\n");
    return NULL;
}

void *pmm_alloc_contiguous_frames(size_t count)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_PMM);
    if (!count) return NULL;
    uint64_t address;
    if (frame_backend(count, 1, 0, UINT64_MAX, &address, false, NULL))
        return (void *)(uintptr_t)address;
    serial_write_all("[PMM] ERROR: Out of Contiguous Memory!\n");
    return NULL;
}

static CacheEntry *frame_entry(uintptr_t address, unsigned *owner)
{
    for (unsigned s = 0; s < HOBBYOS_MAX_CPUS; ++s) {
        for (unsigned i = 0; i < CACHE_WIDTH; ++i) {
            CacheEntry *entry = &g_frame_lanes[s].entries[i];
            uintptr_t key = entry_load(entry);
            if (key && (key & ~(uintptr_t)CACHE_TAG) == address) {
                *owner = s;
                return entry;
            }
        }
    }
    return NULL;
}

bool pmm_dma_acquire(PmmDmaRun *run, size_t pages, size_t alignment,
                     uint64_t limit, uint64_t *physical)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_PMM);
    /* The descriptor is private in PREPARING. The backing becomes guarded
     * in the same transaction that first makes the run unavailable. */
    if (!run || run->pages || !physical || !pages || !alignment ||
        (alignment & (alignment - 1)) || !limit || (limit & (PAGE_SIZE - 1)))
        return false;
    return frame_backend(pages, alignment, 0, limit, physical, false, run);
}

static bool dma_protected(uintptr_t address)
{
    for (PmmDmaRun *r = g_dma_runs; r; r = r->next)
        if (address >= r->physical && (address - r->physical) / PAGE_SIZE < r->pages)
            return true;
    return false;
}

void pmm_dma_release(PmmDmaRun *run)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_PMM);
    irq_flags_t flags = spin_lock_irqsave(&g_pmm_lock);
    CACHE_EVENT(g_frame_domain, cache_slot(), backend);
    PmmDmaRun **link = &g_dma_runs;
    while (*link && *link != run) link = &(*link)->next;
    if (!run || !*link) {
        spin_unlock_irqrestore(&g_pmm_lock, flags);
        pmm_reject(&g_pmm_hardening.reject_already_free);
        return;
    }
    CACHE_EVENT(g_frame_domain, cache_slot(), releases);
    *link = run->next;
    size_t first = run->physical / PAGE_SIZE;
    observation_change(first, run->pages, false);
    (void)bitmap_clear_range(&g_bitmap, first, run->pages);
    g_free_frames += run->pages;
    g_dma_frames -= run->pages;
    *run = (PmmDmaRun){0};
    spin_unlock_irqrestore(&g_pmm_lock, flags);
}

void pmm_free_frame(void *paddr)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_PMM);
    uintptr_t address = (uintptr_t)paddr;
    if (!address) { pmm_reject(&g_pmm_hardening.reject_null); return; }
    if (address & (PAGE_SIZE - 1u)) { pmm_reject(&g_pmm_hardening.reject_unaligned); return; }

    irq_flags_t flags = cache_save();
    unsigned slot = cache_slot();
    bool released = false, excess = false;
    CACHE_EVENT(g_frame_domain, slot, releases);
    if (slot < HOBBYOS_MAX_CPUS && cache_enter(&g_frame_domain, slot)) {
        CacheLane *lane = &g_frame_lanes[slot];
        for (unsigned i = 0; i < CACHE_WIDTH; ++i) {
            CacheEntry *entry = &lane->entries[i];
            if (entry_load(entry) != (address | CACHE_LIVE)) continue;
            released = entry_claim(entry, address | CACHE_LIVE, address | CACHE_RETIRED);
            if (released) {
                excess = entry_count(lane) > CACHE_HIGH;
                if (!excess) CACHE_EVENT(g_frame_domain, slot, local);
            }
            break;
        }
        cache_leave(&g_frame_domain, slot);
    }
    cache_restore(flags);
    if (released) {
        if (excess) (void)frame_drain(slot, CACHE_BATCH);
        return;
    }

    uint64_t *reject_counter = NULL;
    flags = spin_lock_irqsave(&g_pmm_lock);
    CACHE_EVENT(g_frame_domain, cache_slot(), backend);
    size_t frame = address / PAGE_SIZE;
    if (frame >= g_total_frames)
        reject_counter = &g_pmm_hardening.reject_out_of_span;
    else if (bitmap_get(&g_reserved_bitmap, frame) || dma_protected(address))
        reject_counter = &g_pmm_hardening.reject_reserved;
    else if (!bitmap_get(&g_bitmap, frame))
        reject_counter = &g_pmm_hardening.reject_already_free;
    else {
        unsigned owner = CPU_SLOT_INVALID;
        CacheEntry *entry = frame_entry(address, &owner);
        if (entry && !entry_claim(entry, address | CACHE_LIVE, address | CACHE_RETURNING))
            reject_counter = &g_pmm_hardening.reject_already_free;
        else {
            if (entry) {
                if (owner != cache_slot()) CACHE_EVENT(g_frame_domain, owner, remote);
                entry_publish(entry, 0);
            }
            frame_return_locked(frame);
        }
    }
    spin_unlock_irqrestore(&g_pmm_lock, flags);
    if (reject_counter) pmm_reject(reject_counter);
}

static uint64_t frame_cached_locked(void)
{
    uint64_t n = 0;
    for (unsigned s = 0; s < HOBBYOS_MAX_CPUS; ++s)
        n += entry_count(&g_frame_lanes[s]);
    return n;
}

#ifdef HOBBYOS_SELFTEST
/* Sampled in the same IF-clear scope as the measured operation. */
uint64_t pmm_cache_local_operations(void)
{
    unsigned slot = cache_slot();
    if (slot >= HOBBYOS_MAX_CPUS) return 0;
    AllocatorEvents *e = &g_frame_domain.owners[slot].events;
    return __atomic_load_n(&e->hits, __ATOMIC_RELAXED) +
           __atomic_load_n(&e->local, __ATOMIC_RELAXED);
}
#endif

void pmm_cache_events(AllocatorEvents *events)
{
    cache_events(&g_frame_domain, events);
}

static bool frame_validate_locked(void)
{
    for (unsigned s = 0; s < HOBBYOS_MAX_CPUS; ++s) {
        for (unsigned i = 0; i < CACHE_WIDTH; ++i) {
            CacheEntry *entry = &g_frame_lanes[s].entries[i];
            uintptr_t key = entry_load(entry);
            if (!key) continue;
            uintptr_t address = key & ~(uintptr_t)CACHE_TAG;
            size_t frame = address / PAGE_SIZE;
            unsigned owner;
            if ((address & (PAGE_SIZE - 1)) || !frame_in_range(frame) ||
                (g_numa_index.storage && numa_alloc_origin(&g_numa_index,address) != numa_alloc_cpu(&g_numa_index,s)) ||
                !bitmap_get(&g_bitmap, frame) || bitmap_get(&g_reserved_bitmap, frame) ||
                entry->capacity != PAGE_SIZE || frame_entry(address, &owner) != entry ||
                ((key & CACHE_TAG) != CACHE_RETIRED && (key & CACHE_TAG) != CACHE_LIVE))
                return false;
        }
    }
    return true;
}

bool pmm_is_frame_free(uint64_t physical_address)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_PMM);
    irq_flags_t flags = spin_lock_irqsave(&g_pmm_lock);

    uint64_t frame = physical_address / PAGE_SIZE;

    if (frame >= g_total_frames)
    {
        spin_unlock_irqrestore(&g_pmm_lock, flags);
        return false;
    }

    unsigned owner;
    CacheEntry *entry = frame_entry((uintptr_t)(frame * PAGE_SIZE), &owner);
    bool is_free = !bitmap_get(&g_bitmap, (size_t)frame) ||
                   (entry && (entry_load(entry) & CACHE_TAG) == CACHE_RETIRED);

    spin_unlock_irqrestore(&g_pmm_lock, flags);
    return is_free;
}

void pmm_mark_frame_used(uint64_t physical_address)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_PMM);
    irq_flags_t flags = spin_lock_irqsave(&g_pmm_lock);

    uint64_t frame = physical_address / PAGE_SIZE;

    if (frame < g_total_frames)
    {

        if (!bitmap_get(&g_bitmap, (size_t)frame))
        {
            observation_change((size_t)frame,1,true);
            bitmap_set(&g_bitmap, (size_t)frame, true);
            g_free_frames--;

            char diagnostic[96];
            int required = ksnprintf(
                diagnostic, sizeof(diagnostic),
                "[PMM] Explicitly marked frame used: 0x%016llX\n",
                (unsigned long long)physical_address);
            pmem_write_formatted(diagnostic, required, sizeof(diagnostic));
        }
        else
        {
            char diagnostic[96];
            int required = ksnprintf(
                diagnostic, sizeof(diagnostic),
                "[PMM] Warning: Frame already used: 0x%016llX\n",
                (unsigned long long)physical_address);
            pmem_write_formatted(diagnostic, required, sizeof(diagnostic));
        }
    }

    spin_unlock_irqrestore(&g_pmm_lock, flags);
}

bool pmm_try_global_free_bytes(uint64_t *out)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_PMM);
    irq_flags_t flags;
    if (!out || !spin_trylock_irqsave(&g_pmm_lock, &flags)) return false;
    *out = g_free_frames * PAGE_SIZE;
    spin_unlock_irqrestore(&g_pmm_lock, flags);
    return true;
}

bool pmm_try_live_stats(PmmLiveStats *out)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_PMM);
    irq_flags_t flags;
    if (!out || !spin_trylock_irqsave(&g_pmm_lock, &flags)) return false;

    /* The backend is stable. Pair with the two SC checks in cache_enter.
     * Never wait for an admitted writer under the lock. Reject that sample
     * instead. Only registered lanes can hold spare pages, eight per slot. */
    __atomic_add_fetch(&g_frame_domain.paused, 1, __ATOMIC_SEQ_CST);
    uint64_t cached = 0;
    bool valid = g_frame_lane_limit <= HOBBYOS_MAX_CPUS;
    for (unsigned slot = 0; valid && slot < g_frame_lane_limit; ++slot) {
        if (__atomic_load_n(&g_frame_domain.owners[slot].active, __ATOMIC_SEQ_CST))
            valid = false;
        else
            cached += entry_count(&g_frame_lanes[slot]);
    }
    cache_open(&g_frame_domain);
    uint64_t total = g_ram_bytes, managed = g_managed_frames;
    uint64_t global = g_free_frames, dma = g_dma_frames;
    valid = valid && g_physical_contract.direct_map && total && !(total % PAGE_SIZE) &&
            managed <= total / PAGE_SIZE && global <= managed &&
            cached <= managed - global && dma <= managed - global - cached;
    spin_unlock_irqrestore(&g_pmm_lock, flags);
    if (!valid) return false;

    uint64_t available = (global + cached) * PAGE_SIZE;
    *out = (PmmLiveStats){
        .total_bytes = total, .free_bytes = available, .used_bytes = total - available,
        .reserved_bytes = total - managed * PAGE_SIZE, .cached_bytes = cached * PAGE_SIZE,
        .dma_bytes = dma * PAGE_SIZE
    };
    return true;
}

uint64_t pmm_get_free_memory(void)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_PMM);
    cache_close(&g_frame_domain);
    irq_flags_t flags = spin_lock_irqsave(&g_pmm_lock);
    uint64_t mem = (g_free_frames + frame_cached_locked()) * PAGE_SIZE;
    spin_unlock_irqrestore(&g_pmm_lock, flags);
    cache_open(&g_frame_domain);
    return mem;
}

uint64_t pmm_get_total_memory(void)
{
    return g_ram_bytes;
}

uint64_t pmm_physical_span(void)
{
    return g_total_frames * PAGE_SIZE;
}

bool pmm_get_hardening_stats(PmmHardeningStats *out_stats)
{
    if (!out_stats)
        return false;

    out_stats->reject_null = __atomic_load_n(
        &g_pmm_hardening.reject_null, __ATOMIC_RELAXED);
    out_stats->reject_unaligned = __atomic_load_n(
        &g_pmm_hardening.reject_unaligned, __ATOMIC_RELAXED);
    out_stats->reject_out_of_span = __atomic_load_n(
        &g_pmm_hardening.reject_out_of_span, __ATOMIC_RELAXED);
    out_stats->reject_reserved = __atomic_load_n(
        &g_pmm_hardening.reject_reserved, __ATOMIC_RELAXED);
    out_stats->reject_already_free = __atomic_load_n(
        &g_pmm_hardening.reject_already_free, __ATOMIC_RELAXED);
    out_stats->word_search_calls = __atomic_load_n(
        &g_pmm_hardening.word_search_calls, __ATOMIC_RELAXED);
    out_stats->word_iterations = __atomic_load_n(
        &g_pmm_hardening.word_iterations, __ATOMIC_RELAXED);
    return true;
}

static bool finish_reachability(PmmReachability *out)
{
    out->cached_frames = frame_cached_locked();
    uint64_t available = out->eligible_free_frames + out->cached_frames;
    if (available > out->eligible_frames || !frame_validate_locked()) return false;
    out->client_frames = out->eligible_frames - available;
    return true;
}

static bool reachability_cut(PmmReachability *out)
{
    IRQ_LATENCY_SCOPE_MASK((UINT64_C(1) << IRQ_PATH_PMM) | (UINT64_C(1) << IRQ_PATH_PMM_REACHABILITY));
    if (!out) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_pmm_lock);
    if ((flags & UINT64_C(512)) && g_total_frames > PMM_OBSERVATION_FRAMES &&
        g_pmm_observation_count < PMM_OBSERVATION_SLOTS) {
        bool valid = observation_run(true,out,&flags,NULL) && finish_reachability(out);
        spin_unlock_irqrestore(&g_pmm_lock,flags);
        return valid;
    }
    size_t below = 0, low = 0;
    bool valid = g_alloc_limit_frames <= g_total_frames &&
                 g_alloc_limit_frames <= UINT64_MAX / PAGE_SIZE &&
                 physical_allocation_ceiling() == g_alloc_limit_frames * PAGE_SIZE &&
        g_bitmap.total_bits == g_total_frames && g_reserved_bitmap.total_bits == g_total_frames &&
        g_bitmap.size == g_bitmap_size && g_reserved_bitmap.size == g_bitmap_size;
    uint64_t minimum = g_min_alloc_frame ? g_min_alloc_frame : 256;
    if (valid) {
        size_t limits[2] = {(size_t)g_alloc_limit_frames,
            (size_t)(minimum < g_alloc_limit_frames ? minimum : g_alloc_limit_frames)};
        size_t *counts[2] = {&below, &low};
        for (unsigned i = 0; i < 2; i++) {
            Bitmap a = g_bitmap, r = g_reserved_bitmap;
            a.total_bits = r.total_bits = limits[i];
            a.size = r.size = limits[i] / 8 + (limits[i] % 8 != 0);
            valid = valid && bitmap_validate_allocation(&a, &r, counts[i], NULL);
        }
    }
    valid = valid && low <= below && below <= g_free_frames;
    size_t managed = 0, bad = 0;
    if (valid && minimum < g_alloc_limit_frames)
        valid = bitmap_observe_allocation(&g_reserved_bitmap, &g_reserved_bitmap,
                minimum, g_alloc_limit_frames - minimum, &managed, &bad);
    if (valid) *out = (PmmReachability){g_total_frames, g_free_frames, below-low,
        g_free_frames-below, g_alloc_limit_frames*PAGE_SIZE, minimum*PAGE_SIZE,
        g_bitmap_physical, g_bitmap_storage_size, 0, managed, 0};
    if (valid) valid = finish_reachability(out);
    spin_unlock_irqrestore(&g_pmm_lock, flags);
    return valid;
}

bool pmm_get_reachability(PmmReachability *out)
{
    if (!out) return false;
    cache_close(&g_frame_domain);
    PmmReachability cut;
    bool valid = reachability_cut(&cut);
    cache_open(&g_frame_domain);
    if (valid) *out = cut;
    return valid;
}

bool pmm_numa_census(PmmNumaNode *rows, size_t capacity, PmmReachability *global)
{
    if (!rows || !global || !__atomic_load_n(&g_numa_prepared,__ATOMIC_ACQUIRE) ||
        !g_numa_index.storage || capacity < g_numa_index.nodes) return false;
    cache_close(&g_frame_domain);
    irq_flags_t flags = spin_lock_irqsave(&g_pmm_lock);
    PmmReachability cut;
    bool valid = observation_run(true,&cut,&flags,rows) && finish_reachability(&cut);
    uint64_t free=0,cached=0,clients=0,eligible=0;
    if (valid) {
        for (unsigned s=0;s<HOBBYOS_MAX_CPUS;++s) for (unsigned i=0;i<CACHE_WIDTH;++i) {
            uintptr_t key = entry_load(&g_frame_lanes[s].entries[i]);
            if ((key & CACHE_TAG) != CACHE_RETIRED) continue;
            uint32_t node = numa_alloc_origin(&g_numa_index,key & ~(uintptr_t)CACHE_TAG);
            if (node >= g_numa_index.nodes) { valid=false; continue; }
            ++rows[node].cached;
        }
        for (uint32_t n=0;n<g_numa_index.nodes;++n) {
            PmmNumaNode *row=&rows[n];
            if (row->global_free > row->eligible || row->cached > row->eligible-row->global_free) {
                valid=false; break;
            }
            row->clients = row->eligible-row->global_free-row->cached;
            eligible+=row->eligible;free+=row->global_free;cached+=row->cached;clients+=row->clients;
        }
        valid = valid && eligible==cut.eligible_frames && free==cut.eligible_free_frames &&
                cached==cut.cached_frames && clients==cut.client_frames;
    }
    spin_unlock_irqrestore(&g_pmm_lock,flags);
    cache_open(&g_frame_domain);
    if (valid) *global=cut;
    return valid;
}

static bool bitmap_integrity_cut(void)
{
    IRQ_LATENCY_SCOPE_MASK((UINT64_C(1) << IRQ_PATH_PMM) | (UINT64_C(1) << IRQ_PATH_PMM_INTEGRITY));
    irq_flags_t flags = spin_lock_irqsave(&g_pmm_lock);
    if ((flags & UINT64_C(512)) && g_total_frames > PMM_OBSERVATION_FRAMES &&
        g_pmm_observation_count < PMM_OBSERVATION_SLOTS) {
        bool valid = observation_run(false,NULL,&flags,NULL) && frame_validate_locked();
        spin_unlock_irqrestore(&g_pmm_lock,flags);
        return valid;
    }
    size_t free_frames = 0;
    bool valid = g_total_frames <= SIZE_MAX &&
                 g_bitmap.total_bits == (size_t)g_total_frames &&
                 g_reserved_bitmap.total_bits == (size_t)g_total_frames &&
                 g_bitmap.size == g_reserved_bitmap.size &&
                 g_bitmap.size == g_bitmap_size;

    if (valid)
        valid = bitmap_validate_allocation(&g_bitmap, &g_reserved_bitmap,
                                            &free_frames, NULL);
    valid = valid && free_frames == g_free_frames && frame_validate_locked();
    spin_unlock_irqrestore(&g_pmm_lock, flags);
    return valid;
}

bool pmm_validate_integrity(void)
{
    cache_close(&g_frame_domain);
    bool valid = bitmap_integrity_cut();
    cache_open(&g_frame_domain);
    return valid;
}

#ifdef HOBBYOS_SELFTEST
void *pmm_test_reserved_frame(void)
{
    return (void *)(uintptr_t)g_bitmap_physical;
}
#endif

static bool allocate_range(size_t count, size_t alignment_frames,
                            uint64_t minimum, uint64_t limit, uint64_t *physical)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_PMM);
    if (!physical || !count || !alignment_frames ||
        (alignment_frames & (alignment_frames - 1)) ||
        ((minimum | limit) & (PAGE_SIZE - 1)) || minimum >= limit) return false;
    return frame_backend(count, alignment_frames, minimum, limit, physical, false, NULL);
}

bool pmm_alloc_constrained_frames(size_t count, size_t alignment_frames,
                                  uint64_t limit, uint64_t *physical)
{ return allocate_range(count, alignment_frames, 0, limit, physical); }

#ifdef HOBBYOS_SELFTEST
bool pmm_test_alloc_range(size_t count, size_t alignment_frames,
                          uint64_t minimum, uint64_t limit, uint64_t *physical)
{ return allocate_range(count, alignment_frames, minimum, limit, physical); }
#endif

bool pmm_direct_map_ready(const ram_map_plan_t *plan)
{
    return plan && plan->ready && !g_physical_contract.direct_map &&
        plan->ceiling / PAGE_SIZE <= g_total_frames && !(plan->ceiling & (PAGE_SIZE-1)) &&
        g_bitmap.buffer == g_bitmap_buffer && g_reserved_bitmap.buffer == g_reserved_bitmap_buffer &&
        g_reserved_bitmap_buffer == (uint8_t *)g_bitmap_buffer + g_bitmap_size &&
        ram_map_contains(plan, g_bitmap_physical, g_bitmap_storage_size);
}

bool pmm_reserve_boot_framebuffer(void)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_PMM);
    const boot_physical_objects_t *boot = physical_boot_objects();
    uint64_t end;
    if (!boot || g_physical_contract.direct_map ||
        !physical_range_valid(boot->framebuffer, boot->framebuffer_bytes, &end) ||
        end > PHYSICAL_ADDRESS_LIMIT - 4095) return false;
    uint64_t first = boot->framebuffer & ~UINT64_C(4095);
    end = (end + 4095) & ~UINT64_C(4095);
    if (first < g_bitmap_physical + g_bitmap_storage_size && g_bitmap_physical < end) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_pmm_lock);
    pmm_reserve_range(first/PAGE_SIZE, (end-first)/PAGE_SIZE);
    spin_unlock_irqrestore(&g_pmm_lock, flags);
    return true;
}

bool pmm_claim_bootstrap(bootstrap_claim_t *out)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_PMM);
    if (!out) return false;
    const boot_physical_objects_t *boot=physical_boot_objects();
    irq_flags_t flags=spin_lock_irqsave(&g_pmm_lock);
    bool claimed=false;
    if (g_bootstrap_claim.owner) {
        bootstrap_claim_t candidate;
        size_t frame=g_bootstrap_claim.physical/PAGE_SIZE;
        if (frame<g_total_frames && bitmap_get(&g_bitmap,frame) && bitmap_get(&g_reserved_bitmap,frame) &&
            bootstrap_claim_candidate(&g_physical_contract,boot,g_bitmap_physical,g_bitmap_storage_size,
                g_bootstrap_claim.physical,&candidate) && bootstrap_claim_adopt(&g_bootstrap_claim,&candidate)) {
            *out=g_bootstrap_claim; claimed=true;
        }
    } else for (uint64_t physical=4096; physical<0xa0000; physical+=4096) {
        bootstrap_claim_t candidate;
        size_t frame=physical/PAGE_SIZE;
        if (frame>=g_total_frames || !bitmap_get(&g_bitmap,frame) || !bitmap_get(&g_reserved_bitmap,frame) ||
            !bootstrap_claim_candidate(&g_physical_contract,boot,g_bitmap_physical,g_bitmap_storage_size,physical,&candidate)) continue;
        if (!bootstrap_claim_adopt(&g_bootstrap_claim,&candidate)) break;
        *out=g_bootstrap_claim; claimed=true; break;
    }
    /* Adoption does not change either reservation bitmap or the free count. */
    spin_unlock_irqrestore(&g_pmm_lock,flags);
    return claimed;
}

bool pmm_direct_map_activate(const ram_map_plan_t *plan)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_PMM);
    if (!pmm_direct_map_ready(plan)) return false;
    uint64_t address;
    if (!ram_map_pointer(plan, g_bitmap_physical, g_bitmap_storage_size, &address)) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_pmm_lock);
    /* No allocation, validation walk, callback or interrupt can observe an
     * intermediate pointer/ceiling pair during this boot-only publication. */
    if (!physical_translation_activate_direct(plan)) {
        spin_unlock_irqrestore(&g_pmm_lock, flags); return false;
    }
    g_bitmap_buffer = (void *)(uintptr_t)address;
    g_reserved_bitmap_buffer = (uint8_t *)g_bitmap_buffer + g_bitmap_size;
    g_bitmap.buffer = g_bitmap_buffer;
    g_reserved_bitmap.buffer = g_reserved_bitmap_buffer;
    g_alloc_limit_frames = plan->ceiling / PAGE_SIZE;
    spin_unlock_irqrestore(&g_pmm_lock, flags);
    return true;
}

int pmm_topology_next(uint64_t *cursor, uint64_t *first, uint64_t *end)
{
    if (!cursor || !first || !end || (*cursor & (PAGE_SIZE - 1u)) ||
        !g_physical_contract.direct_map || !g_physical_contract.direct_map->ready ||
        g_alloc_limit_frames > g_total_frames || g_alloc_limit_frames > UINT64_MAX / PAGE_SIZE ||
        physical_allocation_ceiling() != g_alloc_limit_frames * PAGE_SIZE ||
        g_reserved_bitmap.total_bits != g_total_frames || !g_reserved_bitmap.buffer) return -1;
    uint64_t start = *cursor / PAGE_SIZE;
    uint64_t minimum = g_min_alloc_frame ? g_min_alloc_frame : 256;
    if (start < minimum) start = minimum;
    if (start >= g_alloc_limit_frames) return 0;
    size_t found = 0;
    if (!bitmap_find_zero_run_below(&g_reserved_bitmap, start, g_alloc_limit_frames, 1, &found, NULL)) return 0;
    uint64_t last = found;
    while (last < g_alloc_limit_frames) {
        if (!(last & 7u) && g_alloc_limit_frames - last >= 8u && !g_reserved_bitmap.buffer[last / 8u]) {
            last += 8u; continue;
        }
        if (bitmap_get(&g_reserved_bitmap, last)) break;
        ++last;
    }
    *first = (uint64_t)found * PAGE_SIZE; *end = last * PAGE_SIZE; *cursor = *end;
    return 1;
}

bool pmm_topology_limits(PmmTopologyLimits *out)
{
    const boot_physical_objects_t *boot = physical_boot_objects();
    uint64_t image, framebuffer_end;
    size_t image_bytes;
    if (!out || !boot || !g_physical_contract.direct_map ||
        !g_physical_contract.direct_map->ready || !physical_image_extent(&image, &image_bytes) ||
        image_bytes > UINT64_MAX - image || image + image_bytes > UINT64_MAX - 4095u ||
        !physical_range_valid(boot->framebuffer, boot->framebuffer_bytes, &framebuffer_end) ||
        framebuffer_end > UINT64_MAX - 4095u ||
        g_bitmap_storage_size > UINT64_MAX - g_bitmap_physical) return false;
    *out = (PmmTopologyLimits){
        (g_min_alloc_frame ? g_min_alloc_frame : 256) * PAGE_SIZE,
        physical_allocation_ceiling(), g_bitmap_physical, g_bitmap_physical + g_bitmap_storage_size,
        image & ~UINT64_C(4095), (image + image_bytes + 4095u) & ~UINT64_C(4095),
        boot->framebuffer & ~UINT64_C(4095), (framebuffer_end + 4095u) & ~UINT64_C(4095)};
    return true;
}

#ifdef HOBBYOS_SELFTEST
bool pmm_pointer_snapshot(PmmPointerSnapshot *out)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_PMM);
    if (!out || !g_physical_contract.direct_map) return false;
    irq_flags_t flags=spin_lock_irqsave(&g_pmm_lock);
    *out=(PmmPointerSnapshot){g_bitmap_physical,g_bitmap_storage_size,
        (uintptr_t)g_bitmap_buffer,(uintptr_t)g_reserved_bitmap_buffer,
        (uintptr_t)g_bitmap.buffer,(uintptr_t)g_reserved_bitmap.buffer};
    spin_unlock_irqrestore(&g_pmm_lock,flags);
    return true;
}
#endif
