/* Exercise the real allocator with the same CPU/IRQ/lock seams as its
 * lifetime tests. Slots are simulated in sequence on a single host CPU.
 * Count atomic reads in a separate build, never in the timed executable. */
#define _GNU_SOURCE
#include <stdint.h>
#include <time.h>
#ifdef STOCK_COUNT
static void observe(const void *address);
#define __atomic_load_n(p, order) (observe((p)), __atomic_load_n((p), (order)))
#endif
#define HEAP_OWNER_HOST 1
#define main allocator_tests_main
#include "per-cpu-allocator-host.c"
#undef main
#ifdef STOCK_COUNT
#undef __atomic_load_n
#endif
#include "smp/cpu_topology_internal.h"

_Static_assert(HOBBYOS_MAX_CPUS == 2048 && sizeof(uintptr_t) == 8, "full x86-64 capacity");
_Static_assert(CACHE_WIDTH == 8 && CACHE_BATCH == 4 && OBJECT_CLASSES == 4, "stock geometry");

physical_contract_t g_physical_contract;
static ram_map_plan_t direct = {.ready = true};

int spin_trylock(spinlock_t *lock)
{
    REQUIRE(lock == &g_pmm_lock && !held && !(emulated & 512), "trylock-context");
    if (pthread_mutex_trylock(&backend[1])) return 0;
    ++acquisitions;
    ++held;
    return 1;
}

uint16_t scheduler_heap_owner_pinned(uint32_t slot)
{
    REQUIRE(ready && !(emulated & 512) && slot == cpu, "owner-cpu");
    return 0;
}

enum { PAGES = 2048 };
static unsigned frame_reads, object_reads, owners, counters;
#ifdef STOCK_COUNT
static void observe(const void *address)
{
#define WITHIN(a) ((uintptr_t)address - (uintptr_t)&(a) < sizeof(a))
    if (WITHIN(g_frame_lanes)) ++frame_reads;
    if (WITHIN(g_object_lanes)) ++object_reads;
    if (WITHIN(g_frame_domain.owners) || WITHIN(g_object_domain.owners)) ++owners;
    if (WITHIN(g_heap_traffic)) ++counters;
#undef WITHIN
}
#endif

static void check_live(unsigned pages, unsigned cached, size_t bytes)
{
    PmmLiveStats p;
    HeapLiveStats h;
    REQUIRE(pmm_try_live_stats(&p) && p.free_bytes == (PAGES-pages)*PAGE_SIZE &&
            p.cached_bytes == cached*PAGE_SIZE && !p.dma_bytes &&
            p.total_bytes == g_ram_bytes && p.free_bytes+p.used_bytes == p.total_bytes &&
            p.reserved_bytes == p.total_bytes-PAGES*PAGE_SIZE, "frame-live");
    REQUIRE(heap_try_live_stats(&h) && h.live_bytes == bytes &&
            h.reserved_bytes == sizeof(region), "object-live");
}

/* Visit every owner using real allocation and retirement, without writing the
 * reader bounds. Periodically drain to keep the backing size independent of N. */
static void populate(unsigned n)
{
    scenario = "stock";
    prepare(PAGES, sizeof(region));
    g_ram_bytes = g_total_frames * PAGE_SIZE;
    g_managed_frames = PAGES;
    direct.ceiling = ceiling;
    g_physical_contract.direct_map = &direct;
    for (cpu=0; cpu<n; ++cpu) {
        void *page = pmm_alloc_frame(), *block = kmalloc(32);
        REQUIRE(page && block && entry_count(&g_frame_lanes[cpu]) == CACHE_BATCH-1 &&
                entry_count(&g_object_lanes[cpu][0]) == CACHE_BATCH-1, "populate");
        pmm_free_frame(page);
        REQUIRE(heap_test_free(block), "retire");
        if ((cpu+1)%128 == 0 || cpu+1 == n) {
            pmm_cache_drain();
            heap_cache_drain();
        }
    }
    cpu = n-1;
    REQUIRE(g_frame_lane_limit == n && g_heap_traffic_limit == n, "high-water");
    REQUIRE(!cache_enter(&g_frame_domain, HOBBYOS_MAX_CPUS) &&
            !cache_enter(&g_object_domain, CPU_SLOT_INVALID), "outside-capacity");
    check_live(0, 0, 0);

    /* Exercise the very last directory entry. At slot 2047 class 3 index 7
     * its packed object index is exactly UINT16_MAX. */
    void *pages[CACHE_WIDTH], *blocks[CACHE_WIDTH];
    unsigned cls = OBJECT_CLASSES-1;
    for (unsigned i=0; i<CACHE_WIDTH; ++i) {
        pages[i] = pmm_alloc_frame();
        blocks[i] = kmalloc(object_sizes[cls]);
        REQUIRE(pages[i] && blocks[i], "last-allocation");
        check_live(i+1, CACHE_BATCH-1-(i%CACHE_BATCH), (i+1)*object_sizes[cls]);
    }
    CacheEntry *last = &g_object_lanes[cpu][cls].entries[CACHE_WIDTH-1];
    uintptr_t key = entry_load(last);
    REQUIRE(key == ((uintptr_t)blocks[CACHE_WIDTH-1] | CACHE_LIVE) &&
            object_block(key)->extent_info == n*OBJECTS_PER_CPU-1 &&
            entry_load(&g_frame_lanes[cpu].entries[CACHE_WIDTH-1]) ==
            ((uintptr_t)pages[CACHE_WIDTH-1] | CACHE_LIVE), "last-entry");
    unsigned index = object_block(key)->extent_info;
    for (unsigned i=0; i<CACHE_WIDTH; ++i) {
        pmm_free_frame(pages[i]);
        REQUIRE(heap_test_free(blocks[i]), "last-retire");
    }
    check_live(0, CACHE_WIDTH-CACHE_BATCH, 0);
    closed();
    check_live(0, 0, 0);
    printf("empty %u %u %u %u %llu %zu\n", n, g_frame_lane_limit, g_heap_traffic_limit,
           index, (unsigned long long)g_free_frames, sizeof(region));
}

static void local_frame(void) { REQUIRE(!cache_take(&g_frame_lanes[cpu]), "frame-hit"); }
static void local_object(void) { REQUIRE(!cache_take(&g_object_lanes[cpu][0]), "object-hit"); }
static void global_miss(void)
{
    unsigned owner;
    irq_flags_t f = spin_lock_irqsave(&g_pmm_lock);
    REQUIRE(!frame_entry(256 * PAGE_SIZE, &owner), "unexpected-owner");
    spin_unlock_irqrestore(&g_pmm_lock, f);
}
static void live_frames(void)
{
    PmmLiveStats p;
    REQUIRE(pmm_try_live_stats(&p) && !p.cached_bytes &&
            p.free_bytes == PAGES*PAGE_SIZE, "pmm-sample");
}
static void live_objects(void)
{
    HeapLiveStats h;
    REQUIRE(heap_try_live_stats(&h) && !h.live_bytes &&
            h.reserved_bytes == sizeof(region), "heap-sample");
}
static void all_frames(void)
{
    REQUIRE(pmm_get_free_memory() == PAGES*PAGE_SIZE, "pmm-census");
}
static void all_objects(void)
{
    HeapCensus h;
    REQUIRE(heap_cache_census(&h) && !h.cached_blocks && !h.registered_blocks &&
            !h.logical.used_bytes && h.logical.blocks_total == 1, "heap-census");
}
static const struct {
    const char *name;
    void (*run)(void);
    unsigned repetitions;
} ops[] = {
    {"frame-local", local_frame, 1024}, {"object-local", local_object, 1024},
    {"frame-live", live_frames, 64}, {"heap-live", live_objects, 128},
    {"frame-miss", global_miss, 16}, {"frame-census", all_frames, 16},
    {"heap-census", all_objects, 4}, {"frame-drain", pmm_cache_drain, 2},
    {"heap-drain", heap_cache_drain, 1}
};
#define OPS (sizeof(ops)/sizeof(ops[0]))

#ifndef STOCK_COUNT
static uint64_t now(clockid_t clock)
{
    struct timespec t;
    REQUIRE(!clock_gettime(clock, &t), "clock");
    return (uint64_t)t.tv_sec*1000000000 + t.tv_nsec;
}
#endif

static void sample(unsigned n, unsigned i, unsigned host, int batch)
{
    unsigned before = acquisitions;
    frame_reads = object_reads = owners = counters = 0;
#ifdef STOCK_COUNT
    (void)host;
    (void)batch;
    ops[i].run();
    printf("count %u %s %u %u %u %u %u\n", n, ops[i].name, frame_reads, object_reads,
           owners, counters, acquisitions-before);
#else
    REQUIRE(sched_getcpu() == (int)host, "host-cpu");
    uint64_t wall = now(CLOCK_MONOTONIC_RAW), t = now(CLOCK_THREAD_CPUTIME_ID);
    for (unsigned j=0; j<ops[i].repetitions; ++j) ops[i].run();
    uint64_t end = now(CLOCK_THREAD_CPUTIME_ID), done = now(CLOCK_MONOTONIC_RAW);
    REQUIRE(sched_getcpu() == (int)host && end > t && done > wall, "batch");
    printf("time %u %s %d %u %u %u %llu %llu %llu %llu\n", n, ops[i].name,
           batch, ops[i].repetitions, acquisitions-before, host, (unsigned long long)wall,
           (unsigned long long)t, (unsigned long long)end, (unsigned long long)done);
#endif
    REQUIRE(!held && emulated == 0x246 && !cache_paused(&g_frame_domain) &&
            !cache_paused(&g_object_domain) && cpu == n-1, "leaked-state");
}

int main(int argc, char **argv)
{
    REQUIRE(argc == 3, "arguments");
    unsigned n = strtoul(argv[1], NULL, 10), host = strtoul(argv[2], NULL, 10);
    REQUIRE(n >= 1 && n <= HOBBYOS_MAX_CPUS && host < CPU_SETSIZE, "capacity");
    cpu_set_t only;
    CPU_ZERO(&only);
    CPU_SET(host, &only);
    REQUIRE(!sched_setaffinity(0, sizeof(only), &only) && sched_getcpu() == (int)host, "pin");
    printf("layout %u %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu %u %zu %zu\n", HOBBYOS_MAX_CPUS,
           sizeof(CacheLane), sizeof(CacheOwner), sizeof(CacheDomain),
           sizeof(HeapTraffic), sizeof(pmm_observation_t), sizeof(cpu_topology_store_t),
           sizeof(cpu_topology_identity_t), sizeof(cpu_topology_raw_t),
           sizeof(cpu_topology_decoded_t), sizeof(stack_owner_record_t), STACK_OWNER_COUNT,
           sizeof(graph), sizeof(graph.held[0])+sizeof(graph.count[0])+sizeof(graph.task_try[0])+
           4*sizeof(graph.instances[0])+2*sizeof(graph.marker[0]));
    populate(n);
#ifdef STOCK_COUNT
    for (unsigned i=0; i<OPS; ++i) sample(n, i, host, 0);
#else
    /* Two warm-up batches, then rotate the first operation in every round. */
    for (int batch=-2; batch<11; ++batch)
        for (unsigned i=0; i<OPS; ++i) sample(n, (i+batch+2)%OPS, host, batch);
#endif
    closed();
    printf("done %u %u\n", n, host);
    return 0;
}
