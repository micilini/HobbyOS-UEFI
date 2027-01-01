/* Exercise the actual DMA and xHCI boundaries. The PMM substitute reuses the
 * lowest free page and never unmaps it. Its checkpoints are outside DMA locks. */
#include "../kernel/src/drivers/usb/xhci/xhci_dma.h"
#include "../kernel/src/memory/pmem.h"
#include "../kernel/src/memory/physical_translation.h"
#include "../kernel/src/memory/mapping_probe.h"
#include "../kernel/src/core/spinlock.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "failed: %s\n", #expr); exit(97); \
} } while (0)
enum { PAGES = 2064, DEV = 0x20007, GEN = 5 };
static const dma_owner_t owner = {DEV, GEN};
static _Alignas(8192) uint8_t memory[PAGES * PAGE_SIZE];
static PmmDmaRun *frames[PAGES];
static unsigned acquisitions, releases;
static bool fail_alloc, fail_pointer;
static _Thread_local bool in_dma;
static pthread_mutex_t dma = PTHREAD_MUTEX_INITIALIZER;

irq_flags_t spin_lock_irqsave(spinlock_t *lock)
{
    CHECK(lock && !in_dma && !pthread_mutex_lock(&dma));
    in_dma = true;
    return 512;
}

void spin_unlock_irqrestore(spinlock_t *lock, irq_flags_t flags)
{
    CHECK(lock && in_dma && flags == 512);
    in_dma = false;
    CHECK(!pthread_mutex_unlock(&dma));
}

void kpanic(const char *message)
{
    fprintf(stderr, "unexpected panic: %s\n", message);
    abort();
}

enum { ACQUIRING = 1, RELEASING };
static unsigned pause_at;
static pthread_barrier_t rendezvous;

static void meet(void)
{
    int r = pthread_barrier_wait(&rendezvous);
    CHECK(!r || r == PTHREAD_BARRIER_SERIAL_THREAD);
}

static void checkpoint(unsigned operation)
{
    CHECK(!in_dma);
    if (operation == pause_at) {
        pause_at = 0;
        meet();
        meet();
    }
}

uint64_t physical_allocation_ceiling(void) { return sizeof(memory); }

bool physical_pointer_range(uint64_t pa, size_t bytes, physical_kind_t kind, void **out)
{
    CHECK(!in_dma && kind == PHYSICAL_RAM && pa < sizeof(memory) && bytes <= sizeof(memory)-pa);
    if (fail_pointer) return false;
    *out = memory + pa;
    return true;
}

bool pmm_dma_acquire(PmmDmaRun *run, size_t pages, size_t align, uint64_t ceiling, uint64_t *out)
{
    CHECK(!in_dma && run && !run->pages && pages && align);
    if (fail_alloc) return false;
    for (size_t i = align; i+pages <= PAGES && (i+pages)*PAGE_SIZE <= ceiling; i += align) {
        size_t n = 0;
        while (n < pages && !frames[i+n]) ++n;
        if (n < pages) continue;
        *run = (PmmDmaRun){NULL, i*PAGE_SIZE, pages};
        for (n = 0; n < pages; ++n) frames[i+n] = run;
        *out = run->physical;
        ++acquisitions;
        checkpoint(ACQUIRING);
        return true;
    }
    return false;
}

void pmm_dma_release(PmmDmaRun *run)
{
    CHECK(!in_dma && run && run->pages);
    checkpoint(RELEASING);
    for (size_t i = 0; i < run->pages; ++i) {
        size_t slot = run->physical/PAGE_SIZE+i;
        CHECK(slot < PAGES && frames[slot] == run);
        frames[slot] = NULL;
    }
    ++releases;
    *run = (PmmDmaRun){0};
}

static xhci_dma_snapshot_t snapshot(void)
{
    xhci_dma_snapshot_t result;
    CHECK(xhci_dma_session_snapshot(0, DEV, GEN, &result));
    CHECK(result.owner.id == DEV && result.owner.generation == GEN);
    return result;
}

static void close_and_free(void)
{
    CHECK(xhci_dma_session_close(0, DEV, GEN));
    CHECK(xhci_dma_session_retire(0, DEV, GEN, true, true));
    CHECK(xhci_dma_session_retire(0, DEV, GEN, true, true));
    xhci_dma_snapshot_t result = snapshot();
    CHECK(result.retired && !result.isolated && !result.buffers && !result.bytes && !result.users);
}

static void rejected_status(void)
{
    CHECK(xhci_dma_session_open(0, DEV, GEN, 1));
    CHECK(xhci_dma_session_open(1, DEV+1, GEN, 1));
    void *data = xhci_transfer_allocate(0, 4);
    dma_buffer_t valid, bad;
    uint64_t address;
    CHECK(data && xhci_transfer_begin(0, data, 4, &valid, &address));
    CHECK(!xhci_isolate_retained_status(0, &valid));
    CHECK(!xhci_retain_port_status(1, &valid));
    bad = valid;
    ++bad.handle.generation;
    CHECK(!xhci_retain_port_status(0, &bad));
    bad = valid;
    bad.cpu = (uint8_t *)data + 1;
    CHECK(!xhci_retain_port_status(0, &bad));
    bad = valid;
    ++bad.backing_bytes;
    CHECK(!xhci_retain_port_status(0, &bad));
    bad = valid;
    ++bad.device_address;
    CHECK(!xhci_retain_port_status(0, &bad));
    CHECK(xhci_retain_port_status(0, &valid));
    CHECK(!xhci_retain_port_status(0, &valid));
    CHECK(!xhci_transfer_release(0, data));
    CHECK(!xhci_transfer_begin(0, data, 4, &bad, &address));
    xhci_transfer_finish(0, &valid, true);
    xhci_dma_snapshot_t state = snapshot();
    CHECK(state.accepting && !state.isolated && state.uncertain == 1 && !state.in_flight);
    void *sibling = xhci_transfer_allocate(0, 4);
    CHECK(sibling && sibling != data && xhci_transfer_begin(0, sibling, 4, &bad, &address));
    xhci_transfer_finish(0, &bad, true);
    CHECK(xhci_transfer_release(0, sibling));
    CHECK(!xhci_isolate_retained_status(1, &valid));
    CHECK(!xhci_isolate_retained_status(0, &bad));
    CHECK(xhci_isolate_retained_status(0, &valid));
    state = snapshot();
    CHECK(!state.accepting && state.isolated && state.uncertain == 1);
    CHECK(!xhci_transfer_allocate(0, 4));
    CHECK(!xhci_dma_session_retire(0, DEV, GEN, true, false) && releases == 1);
    CHECK(!xhci_dma_session_retire(0, DEV, GEN, false, true) && releases == 1);
    close_and_free();
    CHECK(xhci_dma_session_open(0, DEV, GEN+1, 1));
    void *fresh = xhci_transfer_allocate(0, 4);
    CHECK(fresh == data && xhci_transfer_begin(0, fresh, 4, &bad, &address));
    CHECK(!xhci_retain_port_status(0, &valid));
    CHECK(!xhci_isolate_retained_status(0, &valid));
    xhci_transfer_finish(0, &bad, true);
    CHECK(xhci_transfer_release(0, fresh));
    CHECK(xhci_dma_session_close(0, DEV, GEN+1));
    CHECK(xhci_dma_session_retire(0, DEV, GEN+1, true, true));
    CHECK(xhci_dma_session_close(1, DEV+1, GEN));
    CHECK(xhci_dma_session_retire(1, DEV+1, GEN, true, true));
}

static void lifecycle(void)
{
    CHECK(!xhci_dma_session_open(0, 0, GEN, 1) && !xhci_dma_session_open(0, DEV, 0, 1));
    CHECK(xhci_dma_session_open(0, DEV, GEN, 1));
    CHECK(!xhci_dma_session_open(0, DEV, GEN+1, 1));
    void *ring = xhci_dma_allocate(0, 4097, 8192);
    void *data = xhci_transfer_allocate(0, 65);
    void *next = xhci_transfer_allocate(0, 100);
    CHECK(ring && data && next);
    dma_buffer_t buf;
    dma_owner_t actual;
    dma_lifetime_t state;
    CHECK(dma_buffer_sample(0, &buf, &state) && buf.cpu == ring && state == DMA_PERSISTENT);
    CHECK(dma_buffer_owner(buf.handle, &actual, &state));
    CHECK(actual.id == DEV && actual.generation == GEN && state == DMA_PERSISTENT);
    CHECK(!xhci_transfer_release(0, ring));
    uint64_t address = xhci_dma_address(0, ring, 4097);
    CHECK(xhci_dma_cpu(0, address+4096, 1) == (uint8_t *)ring+4096);
    CHECK(!xhci_transfer_begin(0, ring, 1, &buf, &address));
    CHECK(xhci_transfer_begin(0, data, 65, &buf, &address));
    CHECK(dma_buffer_owner(buf.handle, &actual, &state) && state == DMA_IN_FLIGHT);
    CHECK(actual.id == DEV && actual.generation == GEN);
    xhci_dma_snapshot_t before = snapshot();
    CHECK(before.buffers == 3 && before.bytes == 4*PAGE_SIZE && before.persistent == 1);
    CHECK(before.accepting && before.in_flight == 1 && !before.uncertain);
    CHECK(!xhci_dma_session_close(0, DEV+1, GEN) && !xhci_dma_session_close(0, DEV, GEN+1));
    CHECK(!xhci_dma_session_retire(0, DEV, GEN, true, true));
    CHECK(xhci_dma_session_close(0, DEV, GEN) && xhci_dma_session_close(0, DEV, GEN));
    CHECK(!xhci_transfer_allocate(0, 1) && !xhci_dma_allocate(0, 1, 64));
    CHECK(!xhci_transfer_release(0, next) && !xhci_transfer_begin(0, next, 1, &buf, &address));
    CHECK(!xhci_dma_session_retire(0, DEV, GEN, true, true) && !releases);
    CHECK(snapshot().isolated);
    CHECK(xhci_dma_cpu(0, xhci_dma_address(0, ring, 64), 64) == ring);
    xhci_transfer_finish(0, &buf, true);
    CHECK(!snapshot().in_flight);
    CHECK(!xhci_dma_session_retire(0, DEV, GEN, true, false) && !releases);
    CHECK(!xhci_dma_session_retire(0, DEV, GEN, false, true) && !releases);
    CHECK(!xhci_dma_session_retire(0, DEV+1, GEN, true, true) && !releases);
    CHECK(snapshot().buffers == 3 && !snapshot().accepting);
    close_and_free();
    CHECK(releases == 3 && !dma_buffer_owner(buf.handle, &actual, &state));
}

static void timeout_case(void)
{
    CHECK(xhci_dma_session_open(0, DEV, GEN, 0));
    void *ring = xhci_dma_allocate(0, 8192, PAGE_SIZE);
    void *data = xhci_transfer_allocate(0, 10);
    dma_buffer_t buf;
    uint64_t address;
    CHECK(ring && data && xhci_transfer_begin(0, data, 10, &buf, &address));
    xhci_transfer_finish(0, &buf, false);
    xhci_transfer_finish(0, &buf, true);
    xhci_dma_snapshot_t result = snapshot();
    CHECK(result.isolated && !result.accepting && result.uncertain == 1 && result.persistent == 1);
    CHECK(!xhci_transfer_allocate(0, 1) && !xhci_transfer_release(0, data));
    CHECK(!dma_buffer_state(buf.handle, DMA_COMPLETED));
    CHECK(dma_buffer_release(buf.handle) == MAPPING_QUARANTINED);
    CHECK(!xhci_dma_session_retire(0, DEV, GEN, false, false));
    CHECK(!xhci_dma_session_open(0, DEV, GEN+1, 1) && !releases);
    CHECK(xhci_dma_cpu(0, xhci_dma_address(0, ring, 64), 64) == ring);
    close_and_free();
    CHECK(releases == 2);
}

static void reuse(void)
{
    dma_buffer_t old, current;
    uint64_t address;
    CHECK(xhci_dma_session_open(0, DEV, GEN, 1));
    uint8_t *data = xhci_transfer_allocate(0, 4);
    CHECK(data && xhci_transfer_begin(0, data, 4, &old, &address));
    data[0] = 0xcc;
    xhci_transfer_finish(0, &old, true);
    close_and_free();
    CHECK(!xhci_dma_session_open(0, DEV, GEN, 1) && !xhci_dma_session_open(0, DEV, GEN-1, 1));
    CHECK(xhci_dma_session_open(0, DEV, GEN+1, 0));
    uint8_t *again = xhci_transfer_allocate(0, 4);
    CHECK(data == again && !again[0] && xhci_transfer_begin(0, again, 4, &current, &address));
    CHECK(old.handle.slot == current.handle.slot && old.handle.generation != current.handle.generation);
    xhci_transfer_finish(0, &old, false);
    xhci_dma_snapshot_t result;
    CHECK(!xhci_dma_session_snapshot(0, DEV, GEN, &result));
    CHECK(!xhci_dma_session_close(0, DEV, GEN) && !xhci_dma_session_retire(0, DEV, GEN, true, true));
    CHECK(xhci_dma_session_snapshot(0, DEV, GEN+1, &result));
    CHECK(result.accepting && !result.isolated && result.in_flight == 1 && releases == 1);
    xhci_transfer_finish(0, &current, true);
    CHECK(xhci_transfer_release(0, again) && !xhci_transfer_release(0, again));
    CHECK(xhci_dma_session_close(0, DEV, GEN+1));
    CHECK(xhci_dma_session_retire(0, DEV, GEN+1, true, true) && releases == 2);
}

static void cross(void)
{
    dma_session_t a = {0}, b = {0};
    dma_owner_t other = {DEV+1, GEN};
    CHECK(dma_session_open(&a, owner, UINT32_MAX) && dma_session_open(&b, other, UINT32_MAX));
    dma_buffer_t owned, copy, plain;
    CHECK(dma_session_allocate(&a, 64, 64, false, &owned) == MAPPING_OK);
    CHECK(dma_buffer_allocate(64, 64, UINT32_MAX, &plain) == MAPPING_OK);
    uint64_t address;
    void *cpu = NULL;
    CHECK(!dma_buffer_lookup(owned.cpu, 64, &copy, &address));
    CHECK(!dma_buffer_device_view(owned.device_address, 64, UINT32_MAX, &cpu));
    CHECK(!dma_buffer_address(&owned, 0, 1, &address));
    CHECK(!dma_buffer_state(owned.handle, DMA_IN_FLIGHT));
    CHECK(dma_buffer_release(owned.handle) == MAPPING_QUARANTINED);
    CHECK(!dma_session_lookup(&b, owned.cpu, 1, &copy, &address));
    CHECK(!dma_session_begin(&a, plain.cpu, 1, &copy, &address));
    CHECK(!dma_session_begin(&b, owned.cpu, 1, &copy, &address));
    CHECK(!dma_session_device_view(&b, owned.device_address, 1, &cpu));
    CHECK(!dma_session_release(&b, owned.handle) && !dma_session_release(&a, plain.handle));
    CHECK(dma_session_begin(&a, owned.cpu, 2, &copy, &address));
    CHECK(!dma_session_finish(&b, &copy, true));
    CHECK(dma_session_finish(&a, &copy, true) && !dma_session_finish(&a, &copy, true));
    CHECK(dma_session_close(&b, other) && dma_session_retire(&b, other, true, true) && !releases);
    CHECK(dma_session_close(&a, owner) && dma_session_retire(&a, owner, true, true));
    CHECK(releases == 1 && dma_buffer_release(plain.handle) == MAPPING_OK);
}

static void independent(void)
{
    dma_buffer_t transfer[XHCI_CONTROLLER_LIMIT];
    void *cpu[XHCI_CONTROLLER_LIMIT];
    uint64_t address[XHCI_CONTROLLER_LIMIT];
    CHECK(!xhci_dma_session_open(XHCI_CONTROLLER_LIMIT, DEV, GEN, 1));
    for (unsigned i=0; i<XHCI_CONTROLLER_LIMIT; ++i) {
        CHECK(xhci_dma_session_open(i, DEV+i, GEN, i&1));
        cpu[i] = xhci_transfer_allocate(i, 4096);
        CHECK(cpu[i] && xhci_transfer_begin(i, cpu[i], 4096, &transfer[i], &address[i]));
    }
    for (unsigned i=0; i<XHCI_CONTROLLER_LIMIT; ++i) {
        unsigned next = (i+1) % XHCI_CONTROLLER_LIMIT;
        CHECK(address[i] != address[next] && cpu[i] != cpu[next]);
        CHECK(!xhci_dma_session_close(i, DEV+next, GEN));
        xhci_transfer_finish(i, &transfer[next], true);
        CHECK(!xhci_transfer_release(i, cpu[next]));
        CHECK(!xhci_transfer_release(next, cpu[next]));
    }
    /* A quarantined primary cannot consume the other sessions' DMA. */
    CHECK(xhci_dma_session_close(0, DEV, GEN));
    CHECK(!xhci_dma_session_retire(0, DEV, GEN, false, true));
    CHECK(!releases && snapshot().isolated);
    for (unsigned i=1; i<XHCI_CONTROLLER_LIMIT; ++i) {
        xhci_dma_snapshot_t other;
        CHECK(xhci_dma_session_snapshot(i, DEV+i, GEN, &other));
        CHECK(other.accepting && !other.isolated && other.in_flight == 1 && other.buffers == 1);
        xhci_transfer_finish(i, &transfer[i], true);
        CHECK(xhci_transfer_release(i, cpu[i]));
        CHECK(xhci_dma_session_close(i, DEV+i, GEN));
        CHECK(xhci_dma_session_retire(i, DEV+i, GEN, true, true) && releases == i);
    }
    xhci_transfer_finish(0, &transfer[0], false);
    close_and_free();
}

static void unknown_owner(void)
{
    dma_session_t s = {0};
    dma_buffer_t buf;
    CHECK(dma_session_open(&s, owner, UINT32_MAX));
    CHECK(dma_session_allocate(&s, 64, 64, true, &buf) == MAPPING_OK);
    CHECK(dma_session_close(&s, owner));
    /* Fault injection. The session identity no longer matches the allocation. */
    dma_owner_t displaced = {DEV, GEN+1};
    s.owner = displaced;
    CHECK(!dma_session_retire(&s, displaced, true, true) && !releases);
    s.owner = owner;
    CHECK(dma_session_retire(&s, owner, true, true));
}

static void failures(void)
{
    dma_session_t s = {0};
    dma_buffer_t out, sentinel;
    memset(&out, 0xa5, sizeof(out));
    sentinel = out;
    CHECK(dma_session_open(&s, owner, UINT32_MAX));
    CHECK(dma_session_allocate(&s, 4, 3, false, &out) == MAPPING_INVALID);
    fail_alloc = true;
    CHECK(dma_session_allocate(&s, 1, 64, true, &out) == MAPPING_NO_MEMORY);
    CHECK(!acquisitions && !releases);
    fail_alloc = false;
    fail_pointer = true;
    CHECK(dma_session_allocate(&s, 1, 64, true, &out) == MAPPING_NO_MEMORY);
    CHECK(acquisitions == 1 && releases == 1 && !memcmp(&out, &sentinel, sizeof(out)));
    fail_pointer = false;
    CHECK(dma_session_allocate(&s, 1, 64, true, &out) == MAPPING_OK);
    CHECK(dma_session_close(&s, owner) && dma_session_retire(&s, owner, true, true));
}

static void capacity(void)
{
    CHECK(xhci_dma_session_open(0, DEV, GEN, 1));
    for (unsigned n = 0; n < 2048; ++n) CHECK(xhci_dma_allocate(0, 1, 1));
    CHECK(!xhci_dma_allocate(0, 1, 1) && acquisitions == 2048);
    CHECK(snapshot().buffers == 2048 && snapshot().persistent == 2048);
    close_and_free();
    CHECK(releases == 2048);
}

static void *allocate_worker(void *unused)
{
    (void)unused;
    CHECK(!xhci_transfer_allocate(0, 64));
    return NULL;
}

static void *release_worker(void *cpu)
{
    CHECK(xhci_transfer_release(0, cpu));
    return NULL;
}

static void *retire_worker(void *unused)
{
    (void)unused;
    CHECK(xhci_dma_session_retire(0, DEV, GEN, true, true));
    return NULL;
}

static void overlap(void *(*worker)(void *))
{
    CHECK(xhci_dma_session_open(0, DEV, GEN, 1));
    CHECK(xhci_dma_allocate(0, PAGE_SIZE, PAGE_SIZE));
    void *data = worker == release_worker ? xhci_transfer_allocate(0, 64) : NULL;
    if (worker == retire_worker) CHECK(xhci_dma_session_close(0, DEV, GEN));
    pause_at = worker == allocate_worker ? ACQUIRING : RELEASING;
    CHECK(!pthread_barrier_init(&rendezvous, NULL, 2));
    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, worker, data));
    meet();
    CHECK(xhci_dma_session_close(0, DEV, GEN));
    if (worker != retire_worker) CHECK(snapshot().users == 1);
    CHECK(!xhci_dma_session_retire(0, DEV, GEN, true, true));
    CHECK(!xhci_dma_session_open(0, DEV, GEN+1, 1) && !releases);
    meet();
    CHECK(!pthread_join(thread, NULL));
    CHECK(!pthread_barrier_destroy(&rendezvous));
    close_and_free();
    CHECK(releases == (worker == retire_worker ? 1u : 2u));
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    const char *role = argv[1];
    if (!strcmp(role, "lifecycle")) lifecycle();
    else if (!strcmp(role, "rejected-status")) rejected_status();
    else if (!strcmp(role, "timeout")) timeout_case();
    else if (!strcmp(role, "reuse")) reuse();
    else if (!strcmp(role, "cross")) cross();
    else if (!strcmp(role, "independent")) independent();
    else if (!strcmp(role, "unknown")) unknown_owner();
    else if (!strcmp(role, "failures")) failures();
    else if (!strcmp(role, "capacity")) capacity();
    else if (!strcmp(role, "acquiring")) overlap(allocate_worker);
    else if (!strcmp(role, "releasing")) overlap(release_worker);
    else if (!strcmp(role, "exclusive")) overlap(retire_worker);
    else return 2;
    CHECK(acquisitions == releases && !in_dma);
    for (unsigned i = 0; i < PAGES; ++i) CHECK(!frames[i]);
    printf("PASS %s runs=%u\n", role, releases);
    return 0;
}
