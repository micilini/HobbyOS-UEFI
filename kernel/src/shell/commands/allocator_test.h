#ifndef HOBBYOS_ALLOCATOR_TEST_H
#define HOBBYOS_ALLOCATOR_TEST_H

#include "cmd_accounttest.h"
#include "../../apic/lapic.h"
#include "../../core/clock.h"
#include "../../core/preempt.h"
#include "../../core/scheduler.h"
#include "../../core/semaphore.h"
#include "../../drivers/timer.h"
#include "../../drivers/serial.h"
#include "../../memory/guard_probe.h"
#include "../../memory/dma_buffer.h"
#include "../../smp/cpu_local.h"

#define ALLOCATOR_ROUNDS 1024u
#define ALLOCATOR_PREPARE_NS UINT64_C(30000000000)
#define ALLOCATOR_BARRIER_NS UINT64_C(10000000000)
#define ALLOCATOR_REAP_NS UINT64_C(30000000000)
#define A64(n) ((unsigned long long)(n))

typedef struct {
    unsigned slot, apic, completed, local_objects, local_frames;
    unsigned warm_objects, warm_frames, crossed, error;
    void *object, *frame;
    uint64_t barrier_ns;
} AllocatorWorker;

static struct {
    AllocatorWorker workers[HOBBYOS_MAX_CPUS];
    task_handle_t handles[HOBBYOS_MAX_CPUS];
    semaphore_t start, done;
    unsigned ready, released, abort, published, exchanged, go, warmed, sampled;
    PmmReachability frames[2];
    HeapCensus objects[2];
    uint64_t deadline, recovered;
    uint64_t prepare_end, barrier_begin;
    bool poisoned;
} g_allocator_test;

static bool allocator_wait(unsigned *count, unsigned target)
{
    /* Startup has no work to poll. Sleep until the driver has finished
     * creating every participant and opened the measured window. The same
     * work deadline includes wakeup and every later barrier. Preparation has
     * its own bounded deadline, checked before opening the work window. */
    if (count == &g_allocator_test.released) {
        sem_wait(&g_allocator_test.start);
        if (clock_monotonic_ns() >= g_allocator_test.deadline) {
            __atomic_store_n(&g_allocator_test.abort, 1, __ATOMIC_RELEASE);
            return false;
        }
    }
    while (__atomic_load_n(count, __ATOMIC_ACQUIRE) < target) {
        if (__atomic_load_n(&g_allocator_test.abort, __ATOMIC_ACQUIRE)) return false;
        if (clock_monotonic_ns() >= g_allocator_test.deadline) {
            __atomic_store_n(&g_allocator_test.abort, 1, __ATOMIC_RELEASE);
            return false;
        }
        /* An INTERACTIVE command waiting for NORMAL workers can win
         * selection again on the only eligible CPU. Block the driver
         * before the observation window. The workers remain runnable. */
        if (count == &g_allocator_test.ready) timer_sleep(1);
        else schedule_voluntary();
    }
    return !__atomic_load_n(&g_allocator_test.abort, __ATOMIC_ACQUIRE);
}

/* Only the driver changes the deadline, before publishing any start permit.
 * A late or failed preparation cannot receive a fresh work allowance. */
static bool allocator_open_window(uint64_t run, bool ready)
{
    uint64_t now = clock_monotonic_ns();
    g_allocator_test.prepare_end = now;
    if (!ready || __atomic_load_n(&g_allocator_test.abort, __ATOMIC_ACQUIRE) ||
        now < run || now - run >= ALLOCATOR_PREPARE_NS ||
        now > UINT64_MAX - ALLOCATOR_BARRIER_NS) {
        __atomic_store_n(&g_allocator_test.abort, 1, __ATOMIC_RELEASE);
        return false;
    }
    g_allocator_test.barrier_begin = now;
    g_allocator_test.deadline = now + ALLOCATOR_BARRIER_NS;
    return true;
}

static bool allocator_round(AllocatorWorker *w, bool warm)
{
    static const size_t sizes[] = {32, 104, 264, 688};
    unsigned objects = 0;
    for (unsigned i = 0; i < 4; ++i) {
        irq_flags_t flags = irq_save();
        uint64_t before = heap_cache_local_operations();
        void *p = kmalloc(sizes[i]);
        bool ok = p && !((uintptr_t)p & 15) && heap_test_free(p);
        uint64_t delta = heap_cache_local_operations() - before;
        irq_restore(flags);
        if (!ok || delta > 2) return false;
        objects += (unsigned)delta;
    }
    irq_flags_t flags = irq_save();
    uint64_t before = pmm_cache_local_operations();
    void *page = pmm_alloc_frame();
    if (page) pmm_free_frame(page);
    uint64_t frames = pmm_cache_local_operations() - before;
    irq_restore(flags);
    if (!page || frames > 2) return false;
    if (warm) {
        w->warm_objects = objects;
        w->warm_frames = (unsigned)frames;
    } else {
        w->local_objects += objects;
        w->local_frames += (unsigned)frames;
        ++w->completed;
    }
    return true;
}

/* One-page constrained range. The initial bitmap search cannot use the
 * peer's cached page. The second request sees the sole live client. */
static bool allocator_pressure(uint64_t frame)
{
    PmmReachability before, after;
    uint64_t page = 0, unchanged = 17;
    if (!frame || !pmm_get_reachability(&before) || !before.cached_frames ||
        !pmm_is_frame_free(frame)) return false;
    AllocatorEvents first, last;
    pmm_cache_events(&first);
    if (!pmm_test_alloc_range(1, 1, frame, frame + PAGE_SIZE, &page)) return false;
    pmm_cache_events(&last);
    bool ok = page == frame && last.pressure > first.pressure &&
              last.drained >= first.drained + before.cached_frames &&
              !pmm_test_alloc_range(1, 1, frame, frame + PAGE_SIZE, &unchanged) &&
              unchanged == 17 && !pmm_is_frame_free(page) &&
              pmm_get_reachability(&after) && !after.cached_frames;
    pmm_free_frame((void *)(uintptr_t)page);
    if (ok) g_allocator_test.recovered = page;
    return ok;
}

/* These calls belong in the all-call denominator even when no cache
 * can satisfy them. Do not transfer this buffer to a device. */
static bool allocator_bypass(void)
{
    dma_buffer_t dma;
    if (dma_buffer_allocate(512, 64, UINT64_MAX, &dma) != MAPPING_OK) return false;
    bool ok = dma.cpu && !((uintptr_t)dma.cpu & 63) && !(dma.device_address & 63) &&
              dma.backing_bytes == PAGE_SIZE;
    if (dma_buffer_release(dma.handle) != MAPPING_OK || !ok) return false;
    void *run = pmm_alloc_contiguous_frames(2);
    if (!run) return false;
    pmm_free_frame(run);
    pmm_free_frame((void *)((uintptr_t)run + PAGE_SIZE));
    void *large = kmalloc(4096);
    void *aligned = kmalloc_aligned(32, 256);
    ok = large && aligned && !((uintptr_t)aligned & 255);
    if (!heap_test_free(large) || !heap_test_free(aligned)) return false;
    return ok;
}

static bool allocator_sample(AllocatorWorker *w, unsigned index)
{
    if (!heap_cache_census(&g_allocator_test.objects[index])) w->error = 2;
    if (!pmm_get_reachability(&g_allocator_test.frames[index])) w->error = 3;
    return !w->error;
}

static void allocator_worker(void *context)
{
    AllocatorWorker *w = context;
    unsigned n = g_cpu_count;
    irq_flags_t flags = irq_save();
    unsigned pins = preempt_count();
    cpu_slot_t slot;
    w->apic = lapic_get_id();
    bool ok = cpu_local_current_slot(&slot) && slot == w->slot &&
              w->apic == cpu_local_apic_raw() && w->apic == g_cpus[slot].apic_id;
    irq_restore(flags);
    __atomic_add_fetch(&g_allocator_test.ready, 1, __ATOMIC_RELEASE);
    if (!ok || !allocator_wait(&g_allocator_test.released, 1)) goto failed;

    w->object = kmalloc(264);
    w->frame = pmm_alloc_frame();
    if (!w->object || !w->frame) goto failed;
    *(uint32_t *)w->object = w->slot + 1;
    __atomic_add_fetch(&g_allocator_test.published, 1, __ATOMIC_ACQ_REL);
    if (!allocator_wait(&g_allocator_test.published, n)) goto failed;
    unsigned peer = (w->slot + 1) % n;
    AllocatorWorker *source = &g_allocator_test.workers[peer];
    if (*(uint32_t *)source->object != peer + 1 ||
        !heap_test_free(source->object)) goto failed;
    /* Keep slot one's page local for the pressure transaction. */
    if (peer != 1) pmm_free_frame(source->frame);
    if (w->slot == 1) pmm_free_frame(w->frame);
    w->crossed = n > 1;
    __atomic_add_fetch(&g_allocator_test.exchanged, 1, __ATOMIC_ACQ_REL);
    if (!allocator_wait(&g_allocator_test.exchanged, n)) goto failed;
    if (!w->slot) {
        if (n > 1 && !allocator_pressure((uintptr_t)source->frame)) goto failed;
        __atomic_store_n(&g_allocator_test.go, 1, __ATOMIC_RELEASE);
    }
    if (!allocator_wait(&g_allocator_test.go, 1) || !allocator_round(w, true)) goto failed;
    __atomic_add_fetch(&g_allocator_test.warmed, 1, __ATOMIC_ACQ_REL);
    if (!allocator_wait(&g_allocator_test.warmed, n)) goto failed;
    if (!w->slot) {
        if (!allocator_sample(w, 0)) goto failed;
        __atomic_store_n(&g_allocator_test.sampled, 1, __ATOMIC_RELEASE);
    }
    if (!allocator_wait(&g_allocator_test.sampled, 1)) goto failed;
    w->barrier_ns = clock_monotonic_ns();
    if (w->barrier_ns < g_allocator_test.barrier_begin ||
        w->barrier_ns >= g_allocator_test.deadline) goto failed;
    for (unsigned i = 0; i < ALLOCATOR_ROUNDS; ++i) {
        if (!allocator_round(w, false)) goto failed;
        if (i == 64 && !w->slot && !allocator_sample(w, 1)) goto failed;
    }
    if (preempt_count() != pins || !irq_is_enabled()) goto failed;
    (void)sem_signal(&g_allocator_test.done);
    return;
failed:
    if (!w->error) w->error = 1;
    __atomic_store_n(&g_allocator_test.abort, 1, __ATOMIC_RELEASE);
    (void)sem_signal(&g_allocator_test.done);
}

static int allocator_test_census(void)
{
    HeapCensus h;
    PmmReachability f;
    if (!pmm_get_reachability(&f) || !heap_cache_census(&h) ||
        !pmm_validate_integrity() || !heap_validate_integrity()) return 1;
    bool valid = f.eligible_free_frames + f.client_frames + f.cached_frames == f.eligible_frames &&
        h.logical.used_bytes + h.cached_bytes + h.metadata_bytes + h.global_payload_bytes ==
        h.logical.total_bytes;
    return !stack_test_emit("[ALLOCATOR][CENSUS] seq=1 run=%llu eligible=%llu global=%llu "
        "clients=%llu cached=%llu heap=%llu used=%llu available=%llu reserved=%llu "
        "headers=%llu blocks=%u transfers=0 valid=%u\n", A64(clock_monotonic_ns()),
        A64(f.eligible_frames), A64(f.eligible_free_frames), A64(f.client_frames),
        A64(f.cached_frames), A64(h.logical.total_bytes), A64(h.logical.used_bytes),
        A64(h.global_payload_bytes), A64(h.cached_bytes), A64(h.metadata_bytes),
        h.cached_blocks, valid) || !valid;
}

static int allocator_test_run(void)
{
    unsigned n = g_cpu_count, made = 0;
    if (!n || n > HOBBYOS_MAX_CPUS || g_allocator_test.poisoned) return 1;
    memset(&g_allocator_test, 0, sizeof(g_allocator_test));
    g_allocator_test.poisoned = true;
    sem_init(&g_allocator_test.start, 0);
    sem_init(&g_allocator_test.done, 0);
    uint64_t export_session;
    if (!serial_test_defer_begin(&export_session)) return 1;
    uint64_t run = clock_monotonic_ns();
    if (!run || run > UINT64_MAX - ALLOCATOR_PREPARE_NS) {
        (void)serial_test_defer_end(export_session);
        return 1;
    }
    g_allocator_test.deadline = run + ALLOCATOR_PREPARE_NS;
    for (; made < n; ++made) {
        if (clock_monotonic_ns() >= g_allocator_test.deadline) break;
        cpu_topology_mask_t mask = {0};
        mask.words[made/64] = UINT64_C(1) << (made%64);
        task_create_options_t options = {.name="allocator-cache", .task_class=TASK_CLASS_NORMAL,
            .flags=TASK_FLAG_SYSTEM, .affinity=&mask};
        AllocatorWorker *w = &g_allocator_test.workers[made];
        w->slot = made;
        if (!thread_create_ex_handle(allocator_worker, w, &options, &g_allocator_test.handles[made]))
            break;
    }
    bool ok = made == n && allocator_wait(&g_allocator_test.ready, n);
    unsigned ready = __atomic_load_n(&g_allocator_test.ready, __ATOMIC_ACQUIRE);
    if (!ok) __atomic_store_n(&g_allocator_test.abort, 1, __ATOMIC_RELEASE);
    heap_cache_drain();
    pmm_cache_drain();
    AllocatorEvents ho, fo, hn, fn;
    heap_cache_events(&ho);
    pmm_cache_events(&fo);
    ok = allocator_open_window(run, ok);
    if (ok && !allocator_bypass()) {
        ok = false;
        __atomic_store_n(&g_allocator_test.abort, 1, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_allocator_test.released, 1, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < made; ++i) (void)sem_signal(&g_allocator_test.start);
    for (unsigned i = 0; i < made; ++i) sem_wait(&g_allocator_test.done);
    uint64_t reap_begin = clock_monotonic_ns();
    accounttest_worker_quiescence_t q = {0};
    if (!made || !accounttest_wait_workers_reaped(g_allocator_test.handles, made, 30000, &q) ||
        q.handles_gone != made) {
        (void)serial_test_defer_end(export_session);
        return 1;
    }
    uint64_t reap_end = clock_monotonic_ns();
    if (reap_end < reap_begin || reap_end - reap_begin >= ALLOCATOR_REAP_NS) ok = false;
    heap_cache_drain();
    pmm_cache_drain();
    heap_cache_events(&hn);
    pmm_cache_events(&fn);
    if (!serial_test_defer_end(export_session)) return 1;
    uint64_t objects = 0, frames = 0, barriers_end = 0;
    for (unsigned i = 0; i < made; ++i) {
        AllocatorWorker *w = &g_allocator_test.workers[i];
        objects += w->local_objects;
        frames += w->local_frames;
        if (w->barrier_ns > barriers_end) barriers_end = w->barrier_ns;
        if (!stack_test_emit("[ALLOCATOR][WORKER] seq=%u run=%llu slot=%u apic=%u task=%llu "
                "life=%llu rounds=%u objects=%u frames=%u warm_objects=%u warm_frames=%u "
                "cross=%u error=%u barrier_ns=%llu\n", i+1, A64(run), i, w->apic, A64(g_allocator_test.handles[i].id),
                A64(g_allocator_test.handles[i].lifecycle_generation), w->completed,
                w->local_objects, w->local_frames, w->warm_objects, w->warm_frames, w->crossed, w->error,
                A64(w->barrier_ns)) ||
            w->error || w->completed != ALLOCATOR_ROUNDS) ok = false;
    }
    uint64_t rounds = n * ALLOCATOR_ROUNDS;
    ok = ok && objects > 4*rounds && frames > rounds &&
        hn.refilled > ho.refilled && fn.refilled > fo.refilled &&
        hn.drained > ho.drained && fn.drained > fo.drained &&
        (n == 1 || (g_allocator_test.recovered && hn.remote - ho.remote >= n));
#define DELTA(after,before,field) A64((after).field - (before).field)
#define REPORT(kind,now,old,seqno) \
    if (!stack_test_emit("[ALLOCATOR][" kind "] seq=%u run=%llu allocations=%llu eligible=%llu " \
        "hits=%llu releases=%llu local=%llu remote=%llu refills=%llu refilled=%llu " \
        "drained=%llu pressure=%llu failures=%llu backend=%llu\n", seqno, A64(run), \
        DELTA(now,old,allocations), DELTA(now,old,eligible), DELTA(now,old,hits), \
        DELTA(now,old,releases), DELTA(now,old,local), DELTA(now,old,remote), \
        DELTA(now,old,refills), DELTA(now,old,refilled), DELTA(now,old,drained), \
        DELTA(now,old,pressure), DELTA(now,old,failures), DELTA(now,old,backend))) ok = false
    REPORT("OBJECT", hn, ho, n+1);
    REPORT("FRAME", fn, fo, n+2);
#undef REPORT
#undef DELTA
    for (unsigned i = 0; i < 2; ++i) {
        const HeapCensus *h = &g_allocator_test.objects[i];
        const PmmReachability *f = &g_allocator_test.frames[i];
        if (!stack_test_emit("[ALLOCATOR][SAMPLE] seq=%u run=%llu index=%u eligible=%llu global=%llu "
            "clients=%llu cached=%llu heap=%llu used=%llu available=%llu reserved=%llu "
            "headers=%llu blocks=%u registered=%u transfers=0 valid=%u\n", n+3+i, A64(run), i,
            A64(f->eligible_frames), A64(f->eligible_free_frames), A64(f->client_frames),
            A64(f->cached_frames), A64(h->logical.total_bytes), A64(h->logical.used_bytes),
            A64(h->global_payload_bytes), A64(h->cached_bytes), A64(h->metadata_bytes),
            h->cached_blocks, h->registered_blocks, ok)) ok = false;
    }
    if (!stack_test_emit("[ALLOCATOR][RESULT] seq=%u run=%llu cpus=%u ready=%u gone=%u objects=%llu "
            "object_ops=%llu frames=%llu frame_ops=%llu recovered=%llu status=%u\n",
            n+5, A64(run), n, ready, q.handles_gone, A64(objects), A64(8*rounds), A64(frames),
            A64(2*rounds), A64(g_allocator_test.recovered), ok)) ok = false;
    if (!stack_test_emit("[ALLOCATOR][BUDGET] seq=%u run=%llu schema=1 prepare_begin=%llu "
            "prepare_end=%llu barrier_begin=%llu barriers_end=%llu reap_begin=%llu reap_end=%llu "
            "prepare_limit=%llu barrier_limit=%llu reap_limit=%llu status=%u\n", n+6, A64(run),
            A64(run), A64(g_allocator_test.prepare_end), A64(g_allocator_test.barrier_begin),
            A64(barriers_end), A64(reap_begin), A64(reap_end), A64(ALLOCATOR_PREPARE_NS),
            A64(ALLOCATOR_BARRIER_NS), A64(ALLOCATOR_REAP_NS), ok)) ok = false;
    g_allocator_test.poisoned = !ok;
    return ok ? 0 : 1;
}
#undef A64
#endif
