/* Real PMM, cache directory, reservation and DMA paths. Replace only the
 * machine interface (boot backing, CPU identity, IRQs, locks and console). */
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define ALLOCATOR_CACHE_HOST 1
#ifndef PMEM_SOURCE
#define PMEM_SOURCE "memory/pmem.c"
#endif
#include PMEM_SOURCE

static _Thread_local irq_flags_t flags = 0x246;
static _Thread_local unsigned cpu, attempts;
static _Thread_local bool sampling;
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_barrier_t barrier;
static atomic_uint phase;
static _Alignas(PAGE_SIZE) unsigned char backing[PAGE_SIZE];
static const boot_physical_objects_t boot = {
    .framebuffer = 605 * PAGE_SIZE + 1, .framebuffer_bytes = PAGE_SIZE
};
static ram_map_plan_t plan = {.ready = true, .ceiling = 648 * PAGE_SIZE};
physical_contract_t g_physical_contract;

const boot_physical_objects_t *physical_boot_objects(void) { return &boot; }
uint64_t physical_allocation_ceiling(void) { return plan.ceiling; }
bool physical_image_extent(uint64_t *address, size_t *bytes)
{
    *address = 300 * PAGE_SIZE;
    *bytes = 3 * PAGE_SIZE;
    return true;
}
bool physical_pointer_range(uint64_t address, size_t bytes, physical_kind_t kind, void **out)
{
    assert(address == 256 * PAGE_SIZE && bytes == sizeof(backing) && kind == PHYSICAL_RAM);
    *out = backing;
    return true;
}
void kpanic(const char *reason) { fprintf(stderr, "panic %s\n", reason); abort(); }
int ksnprintf(char *out, size_t size, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int length = vsnprintf(out, size, format, args);
    va_end(args);
    return length;
}
void serial_write_all(const char *line) { assert(line && !sampling); }
bool cpu_local_runtime_ready(void) { return g_physical_contract.direct_map != NULL; }
bool cpu_local_current_slot(cpu_slot_t *slot)
{
    assert(!(flags & 512) && cpu < HOBBYOS_MAX_CPUS);
    *slot = cpu;
    return true;
}
irq_flags_t irq_save(void)
{
    irq_flags_t saved = flags;
    flags &= ~UINT64_C(512);
    return saved;
}
void irq_restore(irq_flags_t saved) { flags = saved; }
void spinlock_init(spinlock_t *lock) { assert(lock == &g_pmm_lock); }
int spin_trylock(spinlock_t *lock)
{
    assert(!(flags & 512) && lock == &g_pmm_lock);
    ++attempts;
    int status = pthread_mutex_trylock(&mutex);
    assert(!status || status == EBUSY);
    return !status;
}
irq_flags_t spin_lock_irqsave(spinlock_t *lock)
{
    assert(!sampling && lock == &g_pmm_lock);
    irq_flags_t saved = irq_save();
    assert(!pthread_mutex_lock(&mutex));
    return saved;
}
void spin_unlock_irqrestore(spinlock_t *lock, irq_flags_t saved)
{
    assert(!(flags & 512) && lock == &g_pmm_lock);
    assert(!pthread_mutex_unlock(&mutex));
    irq_restore(saved);
}

/* Neither the 24-page hole nor high MMIO contributes to installed RAM.
 * One bitmap, three image and two unaligned framebuffer pages are reserved
 * in addition to the low area, Boot Services and ACPI. */
enum { RAM = 512 + 8 + 96 + 8, MANAGED = 512 - 256 + 96 - 1 - 3 - 2 };
static bool sample(PmmLiveStats *value)
{
    irq_flags_t saved = flags;
    unsigned before = attempts;
    PmmLiveStats previous = *value;
    sampling = true;
    bool ok = pmm_try_live_stats(value);
    sampling = false;
    assert(flags == saved && attempts == before + 1);
    if (ok) {
        assert(value->total_bytes == RAM * PAGE_SIZE);
        assert(value->reserved_bytes == (RAM - MANAGED) * PAGE_SIZE);
        assert(value->free_bytes <= MANAGED * PAGE_SIZE);
        assert(value->free_bytes + value->used_bytes == value->total_bytes);
        assert(value->cached_bytes <= value->free_bytes);
        assert(value->dma_bytes <= value->used_bytes - value->reserved_bytes);
    } else {
        assert(!memcmp(value, &previous, sizeof(previous)));
    }
    return ok;
}

static void check(unsigned clients, unsigned cached, unsigned dma)
{
    AllocatorEvents before, after;
    PmmLiveStats v = {0};
    PmmReachability r;
    pmm_cache_events(&before);
    assert(sample(&v));
    pmm_cache_events(&after);
    assert(!memcmp(&before, &after, sizeof(before)) && !cache_paused(&g_frame_domain));
    assert(v.free_bytes == (MANAGED - clients) * PAGE_SIZE);
    assert(v.cached_bytes == cached * PAGE_SIZE && v.dma_bytes == dma * PAGE_SIZE);
    assert(pmm_get_reachability(&r));
    assert(v.free_bytes == (r.eligible_free_frames + r.cached_frames) * PAGE_SIZE);
    assert(v.cached_bytes == r.cached_frames * PAGE_SIZE);
    assert(r.client_frames == clients && r.eligible_frames == MANAGED);
}

static void setup(void)
{
    EfiMemoryDescriptor entries[] = {
        {.Type = EFI_CONVENTIONAL_MEMORY, .NumberOfPages = 512},
        {.Type = EFI_BOOT_SERVICES_DATA, .PhysicalStart = 512 * PAGE_SIZE, .NumberOfPages = 8},
        {.Type = EFI_RESERVED_MEMORY_TYPE, .PhysicalStart = 520 * PAGE_SIZE, .NumberOfPages = 24},
        {.Type = EFI_CONVENTIONAL_MEMORY, .PhysicalStart = 544 * PAGE_SIZE, .NumberOfPages = 96},
        {.Type = EFI_ACPI_MEMORY_NVS, .PhysicalStart = 640 * PAGE_SIZE, .NumberOfPages = 8},
        {.Type = EFI_MEMORY_MAPPED_IO, .PhysicalStart = 0xe0000000u, .NumberOfPages = 128}
    };
    MemoryMap map = {entries, sizeof(entries), sizeof(entries[0]), 0};
    init_pmm(&map);
    assert(pmm_reserve_boot_framebuffer() && pmm_reserve_boot_framebuffer());
    PmmLiveStats v = {.free_bytes = 9};
    assert(!pmm_try_live_stats(NULL) && !sample(&v));
    g_physical_contract.direct_map = &plan;
    check(0, 0, 0);
    /* An unavailable bitmap must not affect this counters-only read. */
    uint8_t *saved = g_bitmap.buffer;
    g_bitmap.buffer = NULL;
    assert(sample(&v));
    g_bitmap.buffer = saved;
    ++g_free_frames;
    assert(!sample(&v));
    --g_free_frames;
    cache_close(&g_frame_domain);
    assert(sample(&v) && cache_paused(&g_frame_domain));
    cache_open(&g_frame_domain);
}

static void transitions(void)
{
    irq_flags_t saved = irq_save();
    void *a = pmm_alloc_frame(), *b = pmm_alloc_frame();
    assert(a && b && a != b);
    check(2, 2, 0);
    pmm_free_frame(a);
    check(1, 3, 0);
    cpu = 1;
    pmm_free_frame(b);
    check(0, 3, 0);
    irq_restore(saved);
    PmmDmaRun run = {0};
    uint64_t base;
    assert(pmm_dma_acquire(&run, 7, 2, plan.ceiling, &base));
    pmm_free_frame((void *)base);
    assert(!pmm_dma_acquire(&run, 1, 1, plan.ceiling, &base));
    check(7, 3, 7);
    pmm_dma_release(&run);
    pmm_dma_release(&run);
    check(0, 3, 0);
    pmm_cache_drain();
    check(0, 0, 0);
    void *pages[MANAGED];
    for (unsigned i = 0; i < MANAGED; ++i) {
        pages[i] = pmm_alloc_frame();
        assert(pages[i]);
    }
    assert(!pmm_alloc_frame());
    check(MANAGED, 0, 0);
    for (unsigned i = 0; i < MANAGED; ++i) pmm_free_frame(pages[i]);
    pmm_cache_drain();
    check(0, 0, 0);
}

/* A successful try must never wait for a cache owner, including the last
 * slot. A failed try must not fall back to the blocking lock or publish. */
static void *hold(void *unused)
{
    (void)unused;
    cpu = HOBBYOS_MAX_CPUS - 1;
    void *p = pmm_alloc_frame();
    assert(p);
    irq_flags_t saved = spin_lock_irqsave(&g_pmm_lock);
    atomic_store(&phase, 1);
    while (atomic_load(&phase) != 2) sched_yield();
    spin_unlock_irqrestore(&g_pmm_lock, saved);
    saved = irq_save();
    assert(cache_enter(&g_frame_domain, cpu));
    atomic_store(&phase, 3);
    while (atomic_load(&phase) != 4) sched_yield();
    cache_leave(&g_frame_domain, cpu);
    irq_restore(saved);
    pmm_free_frame(p);
    return NULL;
}

static void contention(void)
{
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, hold, NULL));
    PmmLiveStats v = {.total_bytes = 123, .cached_bytes = 456};
    while (atomic_load(&phase) != 1) sched_yield();
    assert(!sample(&v) && !cache_paused(&g_frame_domain));
    atomic_store(&phase, 2);
    while (atomic_load(&phase) != 3) sched_yield();
    irq_flags_t saved = irq_save();
    assert(!sample(&v) && !cache_paused(&g_frame_domain));
    irq_restore(saved);
    atomic_store(&phase, 4);
    assert(!pthread_join(thread, NULL));
    check(0, 4, 0);
    pmm_cache_drain();
    check(0, 0, 0);
}

enum { OWNERS = 3, ROUNDS = 1024 };
static void *churn(void *argument)
{
    cpu = (uintptr_t)argument;
    int result = pthread_barrier_wait(&barrier);
    assert(!result || result == PTHREAD_BARRIER_SERIAL_THREAD);
    for (unsigned i = 0; i < ROUNDS; ++i) {
        if (cpu == OWNERS) {
            PmmDmaRun run = {0};
            uint64_t address;
            assert(pmm_dma_acquire(&run, 11, 1, plan.ceiling, &address));
            pmm_dma_release(&run);
        } else {
            void *p = pmm_alloc_frame();
            assert(p);
            pmm_free_frame(p);
        }
    }
    assert(flags == 0x246);
    return NULL;
}

static void concurrent(void)
{
    pthread_t threads[OWNERS + 1];
    assert(!pthread_barrier_init(&barrier, NULL, OWNERS + 2));
    for (uintptr_t i = 0; i <= OWNERS; ++i)
        assert(!pthread_create(&threads[i], NULL, churn, (void *)i));
    int result = pthread_barrier_wait(&barrier);
    assert(!result || result == PTHREAD_BARRIER_SERIAL_THREAD);
    PmmLiveStats v = {0};
    for (unsigned i = 0; i < ROUNDS; ++i) {
        if (sample(&v)) {
            assert(!v.dma_bytes || v.dma_bytes == 11 * PAGE_SIZE);
            assert(v.used_bytes - v.reserved_bytes - v.dma_bytes <= OWNERS * PAGE_SIZE);
        }
    }
    for (unsigned i = 0; i <= OWNERS; ++i) assert(!pthread_join(threads[i], NULL));
    assert(!pthread_barrier_destroy(&barrier));
    pmm_cache_drain();
    check(0, 0, 0);
}

int main(void)
{
    setup();
    transitions();
    concurrent();
    contention();
    puts("PASS live PMM reservations cache DMA pressure concurrent refusal");
    return 0;
}
