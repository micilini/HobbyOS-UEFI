/* Exercise the kernel allocator itself. Reuse the IRQ, CPU, registry-free
 * allocator and physical-memory scaffolding, substituting task dispatch. */
#define HEAP_OWNER_HOST 1
#define main legacy_main
#include "per-cpu-allocator-host.c"
#undef main

typedef struct { uint64_t id, generation; } Actor;
static const Actor worker = {41, 11}, control = {42, 12};
static _Thread_local Actor current;
static size_t backing;

uint16_t scheduler_heap_owner_pinned(uint32_t slot)
{
    REQUIRE(ready && !(emulated & 512) && slot == cpu, "unpinned-owner");
    return heap_owner_token(current.id, current.generation);
}

static void expect_task(Actor a, uint64_t live, uint64_t peak)
{
    HeapTaskUsage u = {0};
    REQUIRE(heap_task_usage(a.id, a.generation, &u), "task-unavailable");
    REQUIRE(u.live_bytes == live, "task-live");
    REQUIRE(u.peak_bytes == peak, "task-peak");
}

static void unavailable(Actor a)
{
    HeapTaskUsage u = {987, 1234};
    REQUIRE(!heap_task_usage(a.id, a.generation, &u), "unavailable-task");
    REQUIRE(u.live_bytes == 987 && u.peak_bytes == 1234, "torn-task");
}

static void expect_total(uint64_t live)
{
    HeapLiveStats s;
    REQUIRE(heap_try_live_stats(&s), "totals-unavailable");
    REQUIRE(s.live_bytes == live && s.reserved_bytes == backing, "heap-total");
}

static void start(Actor a, unsigned slot)
{
    current = a;
    cpu = slot;
    heap_owner_begin(a.id, a.generation);
    expect_task(a, 0, 0);
}

static void end(Actor a)
{
    heap_owner_end(a.id, a.generation);
    unavailable(a);
}

static void cache_case(unsigned slot)
{
    start(worker, slot);
    start(control, slot);
    uint64_t peak = 0;
    for (unsigned c = 0; c < OBJECT_CLASSES; ++c) {
        size_t capacity = object_sizes[c];
        for (size_t pad = 0; pad < HEAP_ALIGN; ++pad) {
            size_t request = capacity - pad;
            current = worker;
            void *p = kmalloc(request);
            REQUIRE(p && object_block((uintptr_t)p)->size == capacity, "class-size");
            if (peak < request) peak = request;
            expect_task(worker, request, peak);
            expect_total(request);
            unsigned before = acquisitions;
            REQUIRE(heap_test_free(p) && before == acquisitions, "retired-local");
            expect_task(worker, 0, peak);
            expect_total(0);
            REQUIRE(!heap_test_free(p), "double-free");
            current = control;
            before = acquisitions;
            void *q = kmalloc_shared(capacity);
            REQUIRE(q == p && before == acquisitions, "reuse-shared");
            expect_task(control, 0, 0);
            expect_task(worker, 0, peak);
            expect_total(capacity);
            REQUIRE(heap_test_free(q), "release-shared");
        }
    }
    current = worker;
    void *pages[CACHE_WIDTH];
    size_t all = 0;
    for (unsigned i = 0; i < CACHE_WIDTH; ++i) {
        pages[i] = kmalloc(673 + i);
        REQUIRE(pages[i] && entry_load(&g_object_lanes[slot][3].entries[i]) ==
                ((uintptr_t)pages[i] | CACHE_LIVE), "cache-last-slot");
        all += 673 + i;
    }
    /* At the maximum population this is directory ordinal 65535. */
    peak = all;
    expect_task(worker, all, peak);
    expect_total(all);
    current = control;
    cpu = slot ? 0 : 1;
    for (unsigned i = 0; i < CACHE_WIDTH; ++i) {
        REQUIRE(heap_test_free(pages[i]), "release-remote");
        all -= 673 + i;
        expect_task(worker, all, peak);
    }
    expect_task(control, 0, 0);
    expect_total(0);
    end(control);
    end(worker);
}

/* This 160-byte payload fits a rounded request plus at most 48 spare
 * bytes. Any of the 64 header encodings can occur, including a class-sized
 * request in an oversized, non-cacheable block. */
static void padding_case(void)
{
    start(worker, 0);
    for (unsigned aligned = 0; aligned < 2; ++aligned)
        for (size_t slack = 0; slack < 64; ++slack) {
            size_t request = 160 - slack - (aligned ? 16 + sizeof(AlignedAllocHeader) : 0);
            void *p = aligned ? kmalloc_aligned(request, 16) : kmalloc(request);
            REQUIRE(p && ((HeapBlock *)region)->size == 160, "oversized-fallback");
            if (slack == 63) {
                const HeapBlock *block = (const HeapBlock *)region;
                REQUIRE(block->extent_info == 48 && (block->charge >> 12) == 15,
                        "maximum-padding");
            }
            memset(p, 0xa5, request);
            expect_task(worker, request, 160);
            expect_total(request);
            REQUIRE(heap_test_free(p), "padding-release");
            expect_task(worker, 0, 160);
            expect_total(0);
        }
    end(worker);
}

static void aligned_case(void)
{
    start(worker, 0);
    for (size_t alignment = 16; alignment <= 4096; alignment *= 2) {
        void *p = kmalloc_aligned(103, alignment);
        REQUIRE(p && !((uintptr_t)p % alignment), "aligned");
        AlignedAllocHeader *h = (AlignedAllocHeader *)p - 1;
        REQUIRE(!heap_test_free(h->raw_ptr), "raw-pointer");
        h->canary ^= 1;
        REQUIRE(!heap_test_free(p), "bad-aligned");
        h->canary ^= 1;
        expect_task(worker, 103, 103);
        expect_total(103);
        cpu ^= 1;
        REQUIRE(heap_test_free(p), "aligned-release");
        expect_task(worker, 0, 103);
        expect_total(0);
    }
    end(worker);
}

static void pressure_case(void)
{
    start(worker, 0);
    void *a = kmalloc(17);
    REQUIRE(a && heap_test_free(a) && entry_count(&g_object_lanes[0][0]) == 4, "pressure-setup");
    void *b = kmalloc(207);
    REQUIRE(b && !entry_count(&g_object_lanes[0][0]), "pressure-drain");
    REQUIRE(!kmalloc(17) && !kmalloc(0) && !kmalloc(SIZE_MAX) && !kmalloc_aligned(33, 8) &&
            !kmalloc_aligned(SIZE_MAX - 8, 64), "pressure-failures");
    expect_task(worker, 207, 207);
    expect_total(207);
    REQUIRE(heap_test_free(b), "pressure-release");
    expect_task(worker, 0, 207);
    end(worker);
}

static void levels_case(void)
{
    static _Alignas(PAGE_SIZE) uint8_t storage[256 * 1024];
    HeapPreparedRegion extra = {(void *)1, storage, sizeof(storage), sizeof(storage)/PAGE_SIZE};
    block_initialize((HeapBlock *)storage, sizeof(storage) - sizeof(HeapBlock), HEAP_BLOCK_FREE);
    REQUIRE(heap_publish_prepared_locked(&extra), "second-region");
    backing += sizeof(storage);
    start(control, 1);
    void *stable = kmalloc(79);
    REQUIRE(stable, "stable");
    start(worker, 0);
    void *a = NULL, *b = NULL;
    unsigned levels[] = {0, 64, 192, 128, 0}, peaks[] = {0, 64, 192, 192, 192};
    for (unsigned i = 0; i < 5; ++i) {
        if (i == 1) {
            migrate = 1;
            a = kmalloc(64 * 1024);
            REQUIRE(a && cpu == 1, "migration");
        } else if (i == 2) {
            b = kmalloc(128 * 1024);
            REQUIRE(b, "second");
        } else if (i == 3) {
            current = control;
            cpu = 7;
            REQUIRE(heap_test_free(a), "cross-task");
        } else if (i == 4) {
            REQUIRE(heap_test_free(b), "cross-task");
        }
        for (unsigned frame = 0; frame < 2; ++frame) {
            expect_task(worker, levels[i] * 1024, peaks[i] * 1024);
            expect_task(control, 79, 79);
            expect_total(levels[i] * 1024 + 79);
        }
    }
    kfree(stable);
    end(worker);
    end(control);
}

static void lifetime_case(void)
{
    Actor next = worker;
    do { ++next.generation; }
    while (heap_bucket(next.id, next.generation) != heap_bucket(worker.id, worker.generation));
    start(worker, 0);
    uint16_t old = heap_owner_token(worker.id, worker.generation);
    void *a = kmalloc(17), *b = kmalloc_aligned(33, 256);
    REQUIRE(a && b, "lifetime-setup");
    expect_task(worker, 50, 50);
    end(worker);
    start(next, 1);
    REQUIRE(heap_owner_token(next.id, next.generation) != old, "pinned-account");
    void *c = kmalloc(109);
    REQUIRE(c, "new-owner");
    expect_total(159);
    REQUIRE(heap_test_free(a) && heap_test_free(b), "late-return");
    expect_task(next, 109, 109);
    expect_total(109);
    unavailable(worker);
    end(next);
    kfree(c);
    Actor third = {worker.id - 3, worker.generation + 1};
    start(third, 2);
    REQUIRE(heap_owner_token(third.id, third.generation) == old, "recycled-account");
    end(third);
}

static Actor collision(unsigned n)
{
    return (Actor){100000 - 3 * n, n + 1};
}

static void saturation_case(void)
{
    Actor overflow = collision(USAGE_PROBES);
    for (unsigned i = 0; i < USAGE_PROBES; ++i) start(collision(i), 0);
    current = overflow;
    heap_owner_begin(overflow.id, overflow.generation);
    unavailable(overflow);
    void *p = kmalloc(29), *q = kmalloc_aligned(5, 64);
    REQUIRE(p && q, "saturated-allocation");
    expect_total(34);
    for (unsigned i = 0; i < USAGE_PROBES; ++i) {
        expect_task(collision(i), 0, 0);
        end(collision(i));
    }
    unavailable(overflow);
    start(control, 2);
    kfree(p);
    kfree(q);
    expect_task(control, 0, 0);
    end(control);
    end(overflow);
}

static void partial_case(void)
{
    REQUIRE(!heap_try_live_stats(NULL) && !heap_task_usage(1, 1, NULL), "null");
    unavailable((Actor){0, 0});
    start(worker, 1);
    HeapAccount *a = &g_heap_accounts[heap_owner_token(worker.id, worker.generation)];
    ++a->sequence;
    unavailable(worker);
    ++a->sequence;
    HeapLiveStats s = {17, 99};
    g_heap_traffic[0].acquired = backing + 1;
    REQUIRE(!heap_try_live_stats(&s) && s.live_bytes == 17 && s.reserved_bytes == 99, "torn-total");
    g_heap_traffic[0].acquired = g_heap_traffic[0].released = UINT64_MAX - 16;
    void *p = kmalloc(21);
    REQUIRE(p, "rollover");
    expect_total(21);
    cpu = 3;
    kfree(p);
    expect_total(0);
    end(worker);
}

enum { ROUNDS = 1024, WRITERS = 4 };
static void sync_workers(void)
{
    int rc = pthread_barrier_wait(&barrier);
    assert(!rc || rc == PTHREAD_BARRIER_SERIAL_THREAD);
}

static void *retire_peer(void *unused)
{
    (void)unused;
    cpu = 2;
    for (unsigned i = 0; i < ROUNDS; ++i) {
        sync_workers();
        REQUIRE(heap_test_free(shared), "racing-return");
        sync_workers();
    }
    return NULL;
}

static void retire_case(void)
{
    pthread_t peer;
    assert(!pthread_barrier_init(&barrier, NULL, 2));
    assert(!pthread_create(&peer, NULL, retire_peer, NULL));
    for (unsigned i = 0; i < ROUNDS; ++i) {
        Actor old = collision(2 * i), next = collision(2 * i + 1);
        start(old, 0);
        shared = kmalloc(23);
        REQUIRE(shared, "racing-setup");
        sync_workers();
        end(old);
        start(next, 0);
        void *p = kmalloc(67);
        REQUIRE(p, "racing-next");
        sync_workers();
        expect_task(next, 67, 67);
        expect_total(67);
        kfree(p);
        end(next);
    }
    assert(!pthread_join(peer, NULL));
    assert(!pthread_barrier_destroy(&barrier));
}

static void *account_writer(void *arg)
{
    unsigned slot = (uintptr_t)arg;
    Actor a = collision(slot);
    start(a, slot);
    sync_workers();
    for (unsigned n = 0; n < ROUNDS; ++n) {
        void *p = kmalloc(31);
        REQUIRE(p, "churn-allocation");
        expect_task(a, 31, 31);
        kfree(p);
        expect_task(a, 0, 31);
    }
    sync_workers();
    end(a);
    return NULL;
}

static void churn_case(void)
{
    pthread_t writers[WRITERS];
    assert(!pthread_barrier_init(&barrier, NULL, WRITERS + 1));
    for (uintptr_t i = 0; i < WRITERS; ++i)
        assert(!pthread_create(&writers[i], NULL, account_writer, (void *)i));
    sync_workers();
    for (unsigned i = 0; i < ROUNDS; ++i) {
        HeapLiveStats s = {13, 15};
        if (heap_try_live_stats(&s)) {
            REQUIRE(s.live_bytes <= 31 * WRITERS && !(s.live_bytes % 31) &&
                    s.reserved_bytes == backing, "churn-total");
        } else {
            REQUIRE(s.live_bytes == 13 && s.reserved_bytes == 15, "churn-torn");
        }
        Actor a = collision(i % WRITERS);
        HeapTaskUsage u;
        if (heap_task_usage(a.id, a.generation, &u))
            REQUIRE((!u.live_bytes || u.live_bytes == 31) &&
                    (!u.peak_bytes || u.peak_bytes == 31) &&
                    u.live_bytes <= u.peak_bytes, "churn-task");
    }
    sync_workers();
    for (unsigned i = 0; i < WRITERS; ++i) assert(!pthread_join(writers[i], NULL));
    assert(!pthread_barrier_destroy(&barrier));
    HeapTraffic totals = heap_totals(g_heap_traffic_limit);
    REQUIRE(totals.acquired == 31 * WRITERS * ROUNDS && totals.released == totals.acquired,
            "churn-conservation");
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    scenario = argv[1];
    backing = !strcmp(scenario, "padding") ? 192 : !strcmp(scenario, "pressure") ? 256 : sizeof(region);
    prepare(backing < sizeof(region) ? 3 : 512, backing);
    expect_total(0);
    if (!strcmp(scenario, "cache")) cache_case(0);
    else if (!strcmp(scenario, "last-slot")) cache_case(HOBBYOS_MAX_CPUS - 1);
    else if (!strcmp(scenario, "aligned")) aligned_case();
    else if (!strcmp(scenario, "padding")) padding_case();
    else if (!strcmp(scenario, "pressure")) pressure_case();
    else if (!strcmp(scenario, "levels")) levels_case();
    else if (!strcmp(scenario, "lifetime")) lifetime_case();
    else if (!strcmp(scenario, "saturation")) saturation_case();
    else if (!strcmp(scenario, "partial")) partial_case();
    else if (!strcmp(scenario, "retirement")) retire_case();
    else if (!strcmp(scenario, "churn")) churn_case();
    else return 2;
    expect_total(0);
    heap_cache_drain();
    expect_total(0);
    HeapCensus cut;
    REQUIRE(heap_cache_census(&cut) && !cut.logical.used_bytes && !cut.cached_bytes &&
            cut.logical.total_bytes == backing, "allocator-conservation");
    for (unsigned i = 0; i < USAGE_SLOTS; ++i)
        REQUIRE(!g_heap_accounts[i].references && !g_heap_accounts[i].live, "account-conservation");
    REQUIRE(!held && emulated == 0x246, "irq-restore");
    printf("PASS heap usage %s\n", scenario);
    return 0;
}
