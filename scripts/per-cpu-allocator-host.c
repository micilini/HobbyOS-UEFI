/* Architectural seams only. The bitmap, heap, directory and validator graph
 * execute from the same sources used for the freestanding kernel. */
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sched.h>
#include <stdarg.h>
#include <stdatomic.h>
#define ALLOCATOR_CACHE_HOST 1
#include "memory/pmem.c"
#include "memory/heap.c"

static _Thread_local unsigned cpu, held, acquisitions, restores;
static _Thread_local irq_flags_t emulated = 0x246;
static _Thread_local int migrate, interrupt;
static pthread_mutex_t backend[] = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER};
static unsigned char allocated[4096], reserved[4096];
static _Alignas(4096) unsigned char region[65536];
static uint64_t ceiling;
static bool ready;
static lock_graph_t graph;
static atomic_uint retired, stage;
static atomic_uint collectors, proceed;
static _Thread_local unsigned first_lock;
static atomic_uint handoff, finished;
static _Thread_local unsigned interrupt_scan;
static _Thread_local bool pause_prefix;
static uintptr_t watch;
static const char *scenario;
#define REQUIRE(condition,reason) do { if (!(condition)) { \
    fprintf(stderr,"REFUSED %s\n", reason); exit(41); } } while (0)

int ksnprintf(char *out,size_t size,const char *fmt,...)
{
    va_list args;
    va_start(args,fmt);
    int n=vsnprintf(out,size,fmt,args);
    va_end(args);
    return n;
}
void serial_write_all(const char *line) { assert(line); }
void console_write_debug(const char *line) { assert(line && !held); }
void kpanic(const char *reason) { fprintf(stderr, "panic %s\n", reason); abort(); }
void assertion_warn_report(const assertion_context_t *ctx) { assert(ctx && !held); }
bool cpu_local_runtime_ready(void) { return ready; }
bool cpu_local_current_slot(cpu_slot_t *slot)
{
    REQUIRE(ready && !(emulated & 512), "unprotected-identity");
    *slot = cpu;
    return cpu < HOBBYOS_MAX_CPUS;
}
irq_flags_t irq_save(void)
{
    irq_flags_t saved = emulated;
    emulated &= ~UINT64_C(512);
    return saved;
}
void irq_restore(irq_flags_t saved)
{
    emulated = saved;
    ++restores;
    if (migrate && (saved & 512)) { cpu = 1; migrate = 0; }
    if (interrupt && (saved & 512)) {
        interrupt = 0;
        irq_flags_t f = irq_save();
        void *page = pmm_alloc_frame();
        assert(page && !(emulated & 512));
        pmm_free_frame(page);
        irq_restore(f);
    }
}
irq_flags_t spin_lock_irqsave(spinlock_t *lock)
{
    assert(!held && (lock == &g_pmm_lock || lock == &g_heap_lock));
    irq_flags_t f = irq_save();
    if (first_lock) {
        first_lock = 0;
        assert(lock == &g_pmm_lock && cache_paused(&g_frame_domain));
        atomic_fetch_or(&collectors, 1u << cpu);
        while (!(atomic_load(&proceed) & (1u << cpu))) sched_yield();
    }
    assert(!pthread_mutex_lock(&backend[lock == &g_pmm_lock]));
    ++acquisitions;
    ++held;
    return f;
}
void spin_unlock_irqrestore(spinlock_t *lock, irq_flags_t saved)
{
    assert(held == 1 && !(emulated & 512));
    --held;
    assert(!pthread_mutex_unlock(&backend[lock == &g_pmm_lock]));
    irq_restore(saved);
    if (pause_prefix && lock == &g_pmm_lock) {
        pause_prefix = false;
        assert(g_pmm_observations[0].active &&
               g_pmm_observations[0].cursor == PMM_OBSERVATION_FRAMES);
        atomic_store(&stage, 1);
        while (atomic_load(&stage) != 2) sched_yield();
    }
    if (interrupt_scan && lock == &g_heap_lock && !cache_paused(&g_object_domain)) {
        unsigned ticket = atomic_fetch_add(&handoff, 1) + 1;
        while (atomic_load(&finished) < ticket) sched_yield();
    }
}
void lock_validator_initialize(spinlock_t *lock, lock_class_t cls)
{
    assert(lock && cls);
}
void lock_validator_retire_range(uintptr_t address, size_t bytes)
{
    assert(!(emulated & 512));
    if (address == watch && !strcmp(scenario, "overlap")) {
        atomic_store(&stage, 1);
        while (atomic_load(&stage) < 2) sched_yield();
    }
    lock_error_t result = lock_graph_retire_range(&graph, address, bytes);
    if (result == LOCK_LIVE_INSTANCE) {
        REQUIRE(entry_load(&g_object_lanes[0][0].entries[0]) == (address | CACHE_RETURNING),
                "retire-before-publish");
        puts("DETECTED live-embedded-lock");
        exit(17);
    }
    assert(result == LOCK_OK);
    ++retired;
}
uint64_t physical_allocation_ceiling(void) { return ceiling; }
bool physical_pointer_range(uint64_t base, size_t count, physical_kind_t kind, void **out)
{
    (void)base; (void)count; (void)out;
    assert(kind == PHYSICAL_RAM && !held);
    return false;
}

static void prepare(unsigned pages, unsigned bytes)
{
    g_total_frames = sizeof(allocated) * 8;
    g_bitmap_size = sizeof(allocated);
    g_min_alloc_frame = 256;
    g_alloc_limit_frames = 256 + pages;
    ceiling = g_alloc_limit_frames * PAGE_SIZE;
    assert(bitmap_init_checked(&g_bitmap, allocated, g_total_frames));
    assert(bitmap_init_checked(&g_reserved_bitmap, reserved, g_total_frames));
    memset(allocated, 255, sizeof(allocated));
    memset(reserved, 255, sizeof(reserved));
    assert(bitmap_clear_range(&g_bitmap, 256, pages));
    assert(bitmap_clear_range(&g_reserved_bitmap, 256, pages));
    g_free_frames = pages;
    g_heap_lock_ready = 1;
    heap_blocks_init_once();
    block_initialize((HeapBlock *)region, bytes - sizeof(HeapBlock), HEAP_BLOCK_FREE);
    HeapPreparedRegion backing = {(void *)1, region, bytes, 1};
    assert(heap_publish_prepared_locked(&backing));
    ready = true;
}
static void closed(void)
{
    heap_cache_drain();
    pmm_cache_drain();
    HeapCensus h;
    PmmReachability f;
    REQUIRE(pmm_get_reachability(&f) && !f.cached_frames && !f.client_frames &&
            f.eligible_free_frames == g_alloc_limit_frames - 256, "frame-conservation");
    REQUIRE(heap_cache_census(&h) && !h.cached_bytes && !h.registered_blocks &&
            !h.logical.used_bytes && h.logical.blocks_total == 1 &&
            h.global_payload_bytes + sizeof(HeapBlock) == g_heap_total_bytes, "object-conservation");
    for (size_t i = 0; i < sizeof(reserved); ++i) assert(reserved[i] == allocated[i]);
    assert(!held && !cache_paused(&g_object_domain) && !cache_paused(&g_frame_domain));
}

static void bootstrap(void)
{
    ready = false;
    void *a = kmalloc(32), *b = pmm_alloc_frame();
    assert(a && b && !entry_load(&g_object_lanes[0][0].entries[0]));
    ready = true;
    cpu = CPU_SLOT_INVALID;
    void *c = kmalloc(32);
    cpu = 7;
    assert(c && heap_test_free(a) && heap_test_free(c));
    pmm_free_frame(b);
    migrate = 1;
    void *d = kmalloc(32);
    REQUIRE(cpu == 1 && (entry_load(&g_object_lanes[1][0].entries[0]) & ~15ul) ==
            (uintptr_t)d, "repin-refill");
    kfree(d);
    interrupt = 1;
    void *e = pmm_alloc_frame();
    assert(e && !interrupt);
    pmm_free_frame(e);
    REQUIRE(emulated == 0x246 && restores, "restore-if");
}

static void frames(void)
{
    void *p[8];
    for (unsigned i = 0; i < 8; ++i) {
        unsigned before = acquisitions;
        p[i] = pmm_alloc_frame();
        REQUIRE(p[i] && (i % 4 == 0 || acquisitions == before), "frame-fast");
        for (unsigned j = 0; j < i; ++j) REQUIRE(p[i] != p[j], "unique-frame");
    }
    unsigned before = acquisitions;
    pmm_free_frame(p[0]);
    REQUIRE(acquisitions == before && bitmap_get(&g_bitmap,(uintptr_t)p[0]/PAGE_SIZE),
            "cached-bitmap");
    REQUIRE(pmm_is_frame_free((uintptr_t)p[0]), "logical-frame");
    pmm_free_frame(p[0]);
    REQUIRE(g_pmm_hardening.reject_already_free == 1, "duplicate-frame");
    void *q = pmm_alloc_frame();
    REQUIRE(q == p[0], "frame-reuse");
    for (unsigned i = 0; i < 8; ++i) pmm_free_frame(p[i]);
    REQUIRE(entry_count(&g_frame_lanes[0]) == 4, "high-watermark");
    PmmReachability cut;
    REQUIRE(pmm_get_reachability(&cut) && cut.cached_frames == 4 &&
            cut.free_frames + 4 == cut.eligible_frames && !cut.client_frames,
            "frame-census");
    pmm_free_frame(NULL);
    pmm_free_frame((void *)33);
    pmm_free_frame((void *)4096);
    pmm_free_frame((void *)(g_total_frames * PAGE_SIZE));
    assert(g_pmm_hardening.reject_null && g_pmm_hardening.reject_unaligned &&
           g_pmm_hardening.reject_reserved && g_pmm_hardening.reject_out_of_span);
}

static void objects(void)
{
    REQUIRE(!kmalloc(0) && !kmalloc(SIZE_MAX) && !kmalloc_aligned(32, 8) &&
            !kmalloc_aligned(SIZE_MAX-8, 64) && heap_test_free(NULL), "size-bound");
    REQUIRE(!heap_test_free((void *)(uintptr_t)0xdead000) &&
            !heap_test_free((void *)UINTPTR_MAX), "outside");
    for (unsigned c = 0; c < OBJECT_CLASSES; ++c) {
        void *p = kmalloc(object_sizes[c]-15);
        REQUIRE(p && !((uintptr_t)p & 15), "class-alignment");
        memset(p, 0xa5, object_sizes[c]-15);
        REQUIRE(!heap_test_free((char *)p+1) && !heap_test_free((char *)p+16) &&
                *(unsigned char *)p == 0xa5, "exact-pointer");
        unsigned before = acquisitions;
        assert(heap_test_free(p));
        REQUIRE(acquisitions == before, "object-fast-free");
        REQUIRE(entry_count(&g_object_lanes[0][c])==4, "object-batch");
        REQUIRE(!heap_test_free(p), "duplicate-object");
        before = acquisitions;
        emulated = 0x46;
        void *q = kmalloc(object_sizes[c]);
        REQUIRE(q == p && before == acquisitions, "object-fast-hit");
        REQUIRE(emulated == 0x46, "restore-if");
        emulated = 0x246;
        cpu = 1;
        REQUIRE(heap_test_free(q) && !heap_test_free(q), "remote-reject");
        cpu = 0;
        REQUIRE(entry_count(&g_object_lanes[0][c]) == 3, "remote-global");
        void *large = kmalloc(object_sizes[c]+1);
        REQUIRE(large && object_block((uintptr_t)large)->state == HEAP_BLOCK_ALLOCATED, "ordinary-bound");
        kfree(large);
    }
    void *u = kmalloc_aligned(33, 256);
    assert(u && !((uintptr_t)u & 255));
    AlignedAllocHeader *h = (AlignedAllocHeader *)u-1;
    assert(!heap_test_free(h->raw_ptr));
    h->canary ^= 1;
    REQUIRE(!heap_test_free(u), "canary");
    h->canary ^= 1;
    assert(heap_test_free(u));
    HeapCensus cut;
    REQUIRE(heap_cache_census(&cut) && !cut.logical.used_bytes &&
            cut.cached_blocks == 12 && cut.cached_bytes == 3*(32+112+272+688),
            "object-census");
}

static void capacity(void)
{
    /* Keep a short tail before a splittable free range. The same request
     * on two slots must not inherit two different cached capacities. */
    void *hole = kmalloc(160), *guard = kmalloc(64);
    assert(hole && guard && heap_test_free(hole));
    HeapCensus cut;
    for (cpu = 1; cpu <= 2; ++cpu) {
        void *p = kmalloc(104);
        REQUIRE(p && p != hole && heap_cache_census(&cut) &&
                cut.logical.used_bytes == 64 + 112 &&
                cut.cached_bytes == (4 * cpu - 1) * 112, "exact-class");
        assert(heap_test_free(p));
    }
    heap_cache_drain();
    assert(heap_test_free(guard));

    /* Force one exact client and one unsplittable 160-byte remainder
     * with no other free block. The remaining fit is still usable. */
    cpu = 0;
    hole = kmalloc(304);
    guard = kmalloc(sizeof(region) - 304 - 2 * sizeof(HeapBlock));
    assert(hole && guard && heap_test_free(hole));
    void *first = kmalloc(104);
    REQUIRE(first == hole && !entry_count(&g_object_lanes[0][1]) &&
            heap_cache_census(&cut) && cut.registered_blocks == 1 &&
            cut.global_payload_bytes == 160, "spare-fit");
    void *last = kmalloc(104);
    REQUIRE(last && object_block((uintptr_t)last)->state == HEAP_BLOCK_ALLOCATED &&
            object_block((uintptr_t)last)->size == 160 && heap_cache_census(&cut) &&
            cut.registered_blocks == 1 && !cut.cached_bytes &&
            cut.logical.used_bytes + cut.metadata_bytes == sizeof(region), "tail-fallback");
    assert(heap_test_free(first) && heap_test_free(last) && heap_test_free(guard));
}

static void pressure(void)
{
    cpu = 7;
    void *page = pmm_alloc_frame(), *p = kmalloc(32);
    assert(p && page);
    pmm_free_frame(page);
    kfree(p);
    REQUIRE(!g_free_frames && !heap_find_first_fit(16) &&
            entry_count(&g_frame_lanes[7]) == 3 && entry_count(&g_object_lanes[7][0]) == 4,
            "peer-only");
    cpu = 2;
    void *all = pmm_alloc_contiguous_frames(3);
    REQUIRE(all == (void *)0x100000 && !entry_count(&g_frame_lanes[7]), "peer-drain");
    uint64_t out = 123;
    REQUIRE(!pmm_alloc_constrained_frames(1,1,ceiling,&out) && out==123, "real-oom");
    void *big = kmalloc(208);
    REQUIRE(big && object_block((uintptr_t)big)->size == 224 && !kmalloc(32),
            "pressure-coalesce");
    assert(!entry_count(&g_object_lanes[7][0]));
    kfree(big);
    for (unsigned i=0;i<3;++i) pmm_free_frame((char *)all+i*PAGE_SIZE);
    assert(pmm_alloc_constrained_frames(1, 2, ceiling, &out));
    REQUIRE(out==0x100000 && !pmm_is_frame_free(out), "constrained");
    pmm_free_frame((void *)out);
}

static void physical(void)
{
    void *f = pmm_alloc_frame();
    pmm_free_frame(f);
    REQUIRE(entry_count(&g_frame_lanes[0])==4, "frame-batch");
    uint64_t before = g_free_frames;
    pmm_mark_frame_used((uintptr_t)f);
    REQUIRE(g_free_frames==before && pmm_is_frame_free((uintptr_t)f), "mark-reservation");
    uint64_t address = 42;
    REQUIRE(pmm_alloc_constrained_frames(1, 1, ceiling, &address) &&
            address == (uintptr_t)f + 4*PAGE_SIZE, "constrained-bypass");
    pmm_free_frame((void *)address);
    PmmDmaRun dma = {0};
    assert(pmm_dma_acquire(&dma, 2, 8, ceiling, &address));
    REQUIRE(!(address % (8*PAGE_SIZE)) && address+2*PAGE_SIZE <= ceiling, "alignment");
    pmm_free_frame((void *)address);
    REQUIRE(!pmm_is_frame_free(address) && g_pmm_hardening.reject_reserved, "dma-owner");
    pmm_dma_release(&dma);
    assert(pmm_is_frame_free(address));
    address = 123;
    assert(!pmm_alloc_constrained_frames(1,3,ceiling,&address) && address==123);
    assert(!pmm_alloc_constrained_frames(1,1,0x100000,&address) && address==123);
    uint64_t saved = ceiling; ceiling -= PAGE_SIZE;
    REQUIRE(!pmm_alloc_frame(), "ceiling");
    ceiling = saved;
}

static void bypass(void)
{
    void *p = kmalloc(32), *f = pmm_alloc_frame();
    assert(p && f);
    cache_close(&g_object_domain);
    cache_close(&g_frame_domain);
    cache_close(&g_frame_domain);
    cache_open(&g_frame_domain);
    kfree(p); pmm_free_frame(f);
    REQUIRE(!entry_load(&g_object_lanes[0][0].entries[0]) &&
            !entry_load(&g_frame_lanes[0].entries[0]) &&
            bitmap_get(&g_bitmap,(uintptr_t)f/PAGE_SIZE)==0, "pressure-bypass");
    unsigned prior = acquisitions;
    void *a = kmalloc(32), *b = pmm_alloc_frame();
    REQUIRE(a && b && acquisitions==prior+2, "pressure-hit");
    kfree(a); pmm_free_frame(b);
    cache_open(&g_frame_domain);
    cache_open(&g_object_domain);
}

static void lifetime(void)
{
    void *p = kmalloc(32);
    uint64_t generation, next;
    assert(p && lock_graph_class(&graph, 1) == LOCK_OK);
    assert(lock_graph_register(&graph,(uintptr_t)p,1,&generation) == LOCK_OK);
    if (strcmp(scenario,"lifetime")) {
        lock_context_t ctx = {.cpu=1, .task=9, .lifecycle=1};
        lock_attempt_t attempt;
        assert(lock_graph_begin(&graph,(uintptr_t)p,generation,1,&ctx,0,false,&attempt)==LOCK_OK);
        if (!strcmp(scenario,"owned"))
            assert(lock_graph_acquired(&graph,attempt,&ctx,true,false,
                                       (lock_stamp_t){0},(lock_stamp_t){0})==LOCK_OK);
        kfree(p);
        REQUIRE(false, "missed-retirement");
    }
    kfree(p);
    REQUIRE(retired == 1, "logical-retirement");
    void *q = kmalloc(32);
    assert(p==q && lock_graph_register(&graph,(uintptr_t)p,1,&next)==LOCK_OK && generation!=next);
    kfree(q);
    heap_cache_drain();
    REQUIRE(retired == 2, "drain-retired-twice");
}

static pthread_barrier_t barrier;
static void *shared;
static atomic_uint winners;
static void *race(void *arg)
{
    cpu = (uintptr_t)arg;
    pthread_barrier_wait(&barrier);
    if (heap_test_free(shared)) ++winners;
    return NULL;
}
static void *collect(void *arg)
{
    cpu = (uintptr_t)arg;
    if (!strcmp(scenario,"overlap")) {
        while (!atomic_load(&stage)) sched_yield();
        assert(!heap_test_free(shared));
        atomic_store(&stage,2);
    }
    heap_cache_drain(); pmm_cache_drain();
    return NULL;
}
static void *traffic(void *arg)
{
    cpu = (uintptr_t)arg;
    pthread_barrier_wait(&barrier);
    for (unsigned i=0;i<512;++i) {
        void *p = kmalloc(104), *page = pmm_alloc_frame();
        assert(p && page);
        *(unsigned *)p = cpu;
        sched_yield();
        REQUIRE(*(unsigned *)p == cpu, "exclusive-client");
        kfree(p); pmm_free_frame(page);
        if (!(i%32)) { heap_cache_drain(); pmm_cache_drain(); }
    }
    return NULL;
}
static void *collector(void *arg)
{
    cpu = (uintptr_t)arg;
    first_lock = 1;
    pmm_cache_drain();
    assert(!first_lock && !held && emulated == 0x246);
    return NULL;
}
static void parallel_pressure(void)
{
    pthread_t a, b;
    void *page = pmm_alloc_frame();
    assert(page && entry_count(&g_frame_lanes[0]) == 3);
    assert(!pthread_create(&a,NULL,collector,(void *)1));
    assert(!pthread_create(&b,NULL,collector,(void *)2));
    while (atomic_load(&collectors) != 6) sched_yield();
    pmm_free_frame(page);
    REQUIRE(entry_count(&g_frame_lanes[0]) == 3, "overlapping-bypass");
    atomic_store(&proceed,2);
    assert(!pthread_join(a,NULL));
    REQUIRE(cache_paused(&g_frame_domain) && !entry_count(&g_frame_lanes[0]),
            "early-reopen");
    unsigned before = acquisitions;
    page = pmm_alloc_frame();
    REQUIRE(page && acquisitions == before+1 && !entry_count(&g_frame_lanes[0]),
            "last-collector");
    pmm_free_frame(page);
    atomic_store(&proceed,6);
    assert(!pthread_join(b,NULL));
    page = pmm_alloc_frame();
    REQUIRE(page && entry_count(&g_frame_lanes[0]) == 3, "resume-refill");
    pmm_free_frame(page);
}
/* Force a real backend mutation on every optimistic yield. All 160
 * clients must remain visible at the final cut. No sleeps or timing guesses. */
static void *churn_writer(void *unused)
{
    (void)unused;
    cpu = 1;
    for (;;) {
        unsigned ticket = atomic_load(&handoff);
        if (ticket == 1000) return NULL;
        if (ticket == atomic_load(&finished)) { sched_yield(); continue; }
        void *p = kmalloc(48);
        assert(p && heap_test_free(p));
        atomic_store(&finished,ticket);
    }
}
static void churn(void)
{
    pthread_t writer;
    void *live[160];
    for (unsigned i=0; i<160; ++i) {
        live[i]=kmalloc(48);
        assert(live[i]);
    }
    assert(!pthread_create(&writer,NULL,churn_writer,NULL));
    HeapCensus cut;
    interrupt_scan = 1;
    bool ok = heap_cache_census(&cut);
    interrupt_scan = 0;
    unsigned passes=atomic_exchange(&handoff,1000);
    assert(!pthread_join(writer,NULL));
    REQUIRE(passes && passes == finished && ok && cut.logical.used_bytes == 160*48 &&
            cut.logical.blocks_total == 161, "snapshot-progress");
    for (unsigned i=0; i<160; ++i) assert(heap_test_free(live[i]));
}
static void spill(void)
{
    void *frames[8], *objects[8];
    for (unsigned i = 0; i < 8; ++i) {
        frames[i] = pmm_alloc_frame();
        objects[i] = kmalloc(32);
        assert(frames[i] && objects[i]);
    }
    AllocatorEvents h, f;
    unsigned locks = acquisitions;
    for (unsigned i = 0; i < 8; ++i) {
        pmm_free_frame(frames[i]);
        assert(heap_test_free(objects[i]));
    }
    heap_cache_events(&h);
    pmm_cache_events(&f);
    REQUIRE(h.releases == 8 && h.local == 7 && h.drained == 4 &&
            h.hits == 6 && h.backend == 3, "object-spill");
    REQUIRE(f.releases == 8 && f.local == 7 && f.drained == 4 &&
            f.hits == 6 && f.backend == 3, "frame-spill");
    REQUIRE(locks == 4 && acquisitions == h.backend + f.backend, "backend-count");
}
static void *observe_prefix(void *arg)
{
    cpu = 0;
    pause_prefix = true;
    assert(pmm_get_reachability(arg) && !pause_prefix && !held && emulated == 0x246);
    return NULL;
}

static void prefix(void)
{
    cpu = 1;
    void *page = pmm_alloc_frame();
    assert(page);
    pmm_free_frame(page);
    PmmReachability cut;
    pthread_t reader;
    assert(!pthread_create(&reader, NULL, observe_prefix, &cut));
    while (atomic_load(&stage) != 1) sched_yield();
    unsigned before = acquisitions;
    void *taken = pmm_alloc_frame();
    bool hit = taken == page && acquisitions == before;
    atomic_store(&stage, 2);
    assert(!pthread_join(reader,NULL));
    REQUIRE(hit, "prefix-blocked");
    REQUIRE(cut.cached_frames == 3 && cut.client_frames == 1 &&
            cut.eligible_free_frames == 508 && cut.eligible_frames == 512, "prefix-accounting");
    pmm_free_frame(taken);
}
static void concurrent(void)
{
    pthread_t t[4];
    if (!strcmp(scenario,"overlap")) {
        shared = kmalloc(32); watch = (uintptr_t)shared;
        assert(!pthread_create(t,NULL,collect,(void *)1));
        assert(heap_test_free(shared));
        assert(!pthread_join(t[0],NULL));
        REQUIRE(retired == 1 && stage == 2, "overlap");
    } else if (!strcmp(scenario,"race")) {
        shared=kmalloc(112);
        pthread_barrier_init(&barrier,NULL,2);
        for (uintptr_t i=0;i<2;++i) assert(!pthread_create(t+i,NULL,race,(void *)i));
        for (unsigned i=0;i<2;++i) assert(!pthread_join(t[i],NULL));
        REQUIRE(winners==1 && retired==1, "single-winner");
    } else {
        pthread_barrier_init(&barrier,NULL,5);
        for(uintptr_t i=0;i<4;++i) assert(!pthread_create(t+i,NULL,traffic,(void *)(i+1)));
        pthread_barrier_wait(&barrier);
        for(unsigned i=0;i<32;++i) {
            HeapCensus h; PmmReachability f;
            assert(heap_cache_census(&h) && pmm_get_reachability(&f));
            REQUIRE(f.cached_frames+f.eligible_free_frames+f.client_frames==f.eligible_frames &&
                    f.client_frames<=4 && h.logical.used_bytes<=4*112, "parallel-cut");
        }
        for(unsigned i=0;i<4;++i) assert(!pthread_join(t[i],NULL));
    }
}
int main(int argc, char **argv)
{
    assert(argc==2);
    scenario=argv[1];
    bool tiny=!strcmp(scenario,"pressure");
    prepare(tiny ? 3 : 512, tiny ? 256 : sizeof(region));
    if (!strcmp(scenario,"bootstrap")) bootstrap();
    else if (!strcmp(scenario,"frames")) frames();
    else if (!strcmp(scenario,"objects")) objects();
    else if (!strcmp(scenario,"capacity")) capacity();
    else if (tiny) pressure();
    else if (!strcmp(scenario,"physical")) physical();
    else if (!strcmp(scenario,"bypass")) bypass();
    else if (!strcmp(scenario,"collectors")) parallel_pressure();
    else if (!strcmp(scenario,"lifetime") || !strcmp(scenario,"owned") ||
             !strcmp(scenario,"pending")) lifetime();
    else if (!strcmp(scenario,"churn")) churn();
    else if (!strcmp(scenario,"prefix")) prefix();
    else if (!strcmp(scenario,"spill")) spill();
    else concurrent();
    closed();
    printf("PASS %s\n",scenario);
    return 0;
}
