/* Execute the real observer with deterministic platform replies. The guest
 * run exercises asynchronous dispatch, hardware and the real allocators. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#ifdef NDEBUG
#error The hosted observer checks require assertions
#endif
#define HOBBYOS_BACKGROUND_PROBE 1
#define HOBBYOS_SELFTEST 1
#ifndef BACKGROUND_UNIT
#define BACKGROUND_UNIT "../kernel/src/shell/commands/background_probe.c"
#endif
#include BACKGROUND_UNIT

enum Fault {
    NORMAL, NO_CLOCK, WRONG_AFFINITY, BUSY_SNAPSHOT, ZOMBIE, REAPER_ERROR, INFLIGHT,
    NO_STACK, BAD_CENSUS, PARTIAL_HEAP, CREATE_FAIL, LOW_RAM, SMALL_HEAP, NO_PIECE,
    NO_WINDOW, DIRTY_FULL, WRONG_HOLE, LEAK_WINDOW, ARM_FAIL, DUPLICATE, MISSED, PENDING,
    DISPATCHING, MISROUTED, BAD_GENERATION, NO_READY, SHORT_FAIL, REAP_STALL,
    STACK_LEAK, HEAP_LEAK, RAM_LEAK, TIMER_INVALID, FAULT_COUNT
};
enum { PHYSICAL_BASE = 0x400000, MIB = 1024*1024, HEAP_BYTES = 32*MIB };
static struct {
    enum Fault fault;
    cpu_slot_t slot;
    uint64_t now;
    task_handle_t current;
    unsigned created, retired, parts, pages, callbacks, dispatched, waves, queries;
    unsigned char slab[PARTS], scratch;
    bool frame[WINDOW_PAGES], scratch_busy;
    timer_callback_t callback;
    void *contexts[WAVES*CALLBACKS];
    unsigned refused, passed, drained;
} host;

irq_flags_t irq_save(void) { return 1; }
void irq_restore(irq_flags_t f) { assert(f == 1); }
bool cpu_local_current_slot(cpu_slot_t *slot) { *slot = host.slot; return true; }
uint64_t clock_monotonic_ns(void) { return host.fault == NO_CLOCK ? 0 : ++host.now; }
int ksnprintf(char *d, size_t n, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int result = vsnprintf(d, n, fmt, ap);
    va_end(ap);
    return result;
}
void serial_write_all(const char *s)
{
    if (!strcmp(s, "[BACKGROUND] PASS\n")) ++host.passed;
    else if (!strcmp(s, "[BACKGROUND][DRAIN]\n")) ++host.drained;
    else if (strstr(s, "[BACKGROUND] FAIL reason=") == s) ++host.refused;
    else {
        char expected[64];
        snprintf(expected, sizeof(expected), "[BACKGROUND][WAVE] index=%u\n", host.waves++);
        assert(!strcmp(s, expected));
    }
}

bool kernel_stack_stats(kernel_stack_stats_t *s)
{
    *s = (kernel_stack_stats_t){.allocated=host.created, .retired=host.retired,
        .live=host.created-host.retired, .free_slots=512-host.created+host.retired,
        .owned_bytes=(host.created-host.retired)*HOBBYOS_KERNEL_STACK_SIZE};
    if (host.fault == STACK_LEAK && host.created && host.retired == host.created)
        ++s->quarantined;
    return host.fault != NO_STACK;
}
bool heap_cache_census(HeapCensus *h)
{
    uint64_t used = host.parts*g_background_probe.piece;
    *h = (HeapCensus){.logical={.total_bytes=HEAP_BYTES, .free_bytes=HEAP_BYTES-used,
        .largest_free_bytes=host.fault == SMALL_HEAP ? 4*MIB-1 : HEAP_BYTES-used, .used_bytes=used}};
    return host.fault != BAD_CENSUS;
}
bool heap_try_live_stats(HeapLiveStats *h)
{
    *h = (HeapLiveStats){.reserved_bytes=HEAP_BYTES, .live_bytes=host.parts*g_background_probe.piece};
    if (host.fault == HEAP_LEAK && host.created && host.retired == host.created) ++h->live_bytes;
    return host.fault != PARTIAL_HEAP;
}
void *kmalloc(size_t n)
{
    if (n == 103) {
        if (host.fault == SHORT_FAIL) return NULL;
        assert(!host.scratch_busy);
        host.scratch_busy = true;
        return &host.scratch;
    }
    assert(host.fault != LOW_RAM && host.fault != SMALL_HEAP);
    assert(n == HEAP_BYTES/20/PAGE_SIZE*PAGE_SIZE && host.parts < PARTS);
    if (host.fault == NO_PIECE && host.parts == 7) return NULL;
    host.slab[host.parts] = 1;
    return &host.slab[host.parts++];
}
bool heap_test_free(void *p)
{
    if (p == &host.scratch) {
        assert(host.scratch_busy);
        host.scratch_busy = false;
        return true;
    }
    for (unsigned i = 0; i < PARTS; ++i)
        if (p == &host.slab[i]) {
            assert(host.slab[i] && host.parts);
            host.slab[i] = 0;
            --host.parts;
            return true;
        }
    assert(false);
    return false;
}
bool heap_validate_integrity(void) { return !host.parts && !host.scratch_busy; }
void *pmm_alloc_contiguous_frames(size_t n)
{
    assert(n == WINDOW_PAGES && !host.pages);
    if (host.fault == NO_WINDOW) return NULL;
    for (unsigned i = 0; i < n; ++i) host.frame[i] = true;
    host.pages = n;
    return (void *)(uintptr_t)PHYSICAL_BASE;
}
static unsigned frame_index(uint64_t address)
{
    assert(!(address % PAGE_SIZE) && address >= PHYSICAL_BASE &&
           address < PHYSICAL_BASE+WINDOW_PAGES*PAGE_SIZE);
    return (address-PHYSICAL_BASE)/PAGE_SIZE;
}
void pmm_free_frame(void *p)
{
    unsigned i = frame_index((uintptr_t)p);
    assert(host.frame[i] && host.pages);
    host.frame[i] = false;
    --host.pages;
}
bool pmm_is_frame_free(uint64_t address)
{
    unsigned i = frame_index(address);
    ++host.queries;
    if (i == 74 && ((host.fault == DIRTY_FULL && host.pages == WINDOW_PAGES) ||
                    (host.fault == WRONG_HOLE && host.pages == WINDOW_PAGES/2) ||
                    (host.fault == LEAK_WINDOW && !host.pages))) return host.frame[i];
    return !host.frame[i];
}
uint64_t pmm_get_free_memory(void)
{
    uint64_t leak = host.fault == RAM_LEAK && host.created && host.created == host.retired;
    return 33*MIB-(host.fault == LOW_RAM)-(host.pages+leak)*PAGE_SIZE;
}
bool pmm_validate_integrity(void) { return !host.pages; }

task_snapshot_result_t scheduler_snapshot_tasks(task_snapshot_t *out, uint32_t cap, uint32_t offset)
{
    static const char *names[] = {"input-thread","shell-thread","reaper"};
    assert(cap >= 3 && !offset);
    for (unsigned i = 0; i < 3; ++i) {
        unsigned slot = i == 2;
        out[i] = (task_snapshot_t){.id=i+1, .lifecycle_generation=i+1, .affinity_restricted=1,
            .allowed_count=1, .first_allowed_cpu=slot, .last_run_slot=slot,
            .schedule_count=1+host.created};
        strcpy(out[i].name, names[i]);
    }
    if (host.fault == WRONG_AFFINITY) out[2].first_allowed_cpu = 0;
    return (task_snapshot_result_t){.written=3, .total=3,
        .status=host.fault == BUSY_SNAPSHOT ? TASK_OBSERVE_BUSY : TASK_OBSERVE_OK};
}
void scheduler_reaper_stats_snapshot(task_reaper_stats_t *r)
{
    *r = (task_reaper_stats_t){.claimed=host.retired, .reaped=host.retired,
        .current_zombies=host.fault == ZOMBIE, .structural_faults=host.fault == REAPER_ERROR,
        .free_inflight=host.fault == INFLIGHT};
}
bool scheduler_current_task_handle(task_handle_t *out)
{
    *out = host.current;
    if (host.fault == BAD_GENERATION && host.created > 1) ++out->lifecycle_generation;
    return true;
}
bool thread_create_ex_handle(void (*fn)(void *), void *arg, const task_create_options_t *opt,
                             task_handle_t *out)
{
    if (host.fault == CREATE_FAIL) return false;
    assert(opt->test_ready_ns && opt->affinity->words[0] == 2);
    task_handle_t previous = host.current;
    unsigned slot = host.slot;
    host.slot = 1;
    ++host.created;
    *out = host.current = (task_handle_t){host.created+20, host.created+200};
    if (host.fault != NO_READY) *opt->test_ready_ns = clock_monotonic_ns();
    fn(arg);
    if (host.fault != REAP_STALL) ++host.retired;
    host.slot = slot;
    host.current = previous;
    return true;
}

bool timers_add_callback(uint64_t ms, timer_callback_t cb, void *arg, timer_handle_t *out)
{
    if (host.fault == ARM_FAIL && host.callbacks == 5) return false;
    assert(ms == 120 && host.callbacks < WAVES*CALLBACKS && host.slot == 1);
    host.callback = cb;
    host.contexts[host.callbacks++] = arg;
    *out = (timer_handle_t){host.callbacks, 1};
    return true;
}
cpu_slot_t timers_handle_owner(timer_handle_t h) { assert(h.id); return 1; }
bool timers_validate(void) { return host.fault != TIMER_INVALID; }
bool timers_test_dispatch_active(timer_handle_t h)
{
    assert(h.id);
    return host.fault == DISPATCHING;
}
bool timers_test_handle_present(timer_handle_t h, timer_node_state_t *s)
{
    assert(h.id && !s);
    return host.fault == PENDING;
}
void timer_sleep(uint64_t ms)
{
    assert(ms == 20);
    host.now += ms*NS_PER_MS;
    while (host.dispatched < host.callbacks) {
        Alarm *alarm = host.contexts[host.dispatched];
        if (host.now-alarm->before < DELAY_MS*NS_PER_MS) break;
        ++host.dispatched;
        assert(host.slot == 1);
        if (host.fault == MISROUTED) host.slot = 0;
        if (host.fault != MISSED) host.callback(alarm);
        if (host.fault == DUPLICATE) host.callback(alarm);
        host.slot = 1;
    }
}

static void reset(enum Fault fault)
{
    memset(&host, 0, sizeof(host));
    host.fault = fault;
    memset(&g_background_probe, 0, sizeof(g_background_probe));
    for (unsigned i = 0; i < PARTS; ++i) assert(!pieces[i]);
    for (unsigned i = 0; i < WINDOW_PAGES; ++i) assert(!held[i]);
    state = NEW;
}

static void run(bool fragmented, enum Fault fault, unsigned error)
{
    reset(fault);
    char *start[] = {"taskmantest", "background", fragmented ? "fragmented" : "linear"};
    char *finish[] = {"taskmantest", "background", "report"};
    char *invalid[] = {"taskmantest", "background", "other"};
    assert(background_probe_command(3, finish) == 1);
    assert(background_probe_command(2, start) == 64 && background_probe_command(3, invalid) == 64);
    host.slot = 1;
    assert(background_probe_command(3, start) == 64);
    host.slot = 0;
    assert(background_probe_command(3, start) == (error == 1));
    assert(background_probe_command(3, start) == 1);
    int status = background_probe_command(3, finish);
    assert(background_probe_command(3, finish) == 1 && background_probe_command(3, start) == 1);
    assert(!host.parts && !host.pages && !host.scratch_busy);
    Observation *p = &g_background_probe;
    assert(p->failed == error && p->samples <= SAMPLE_LIMIT);
    if (error) {
        assert(status == 1 && state == REFUSED && !p->complete && !host.passed && host.refused == 1);
        if (fault == ARM_FAIL) {
            /* An already-armed callback owns permanent storage after refusal. */
            host.slot = 1;
            for (unsigned i = 1; i <= DELAY_MS/SAMPLE_MS; ++i) timer_sleep(SAMPLE_MS);
            assert(host.dispatched == 5 && state == REFUSED && !p->complete);
        }
        return;
    }
    assert(!status && state == REPORTED && p->complete && host.passed == 1 && !host.refused);
    assert(host.drained == 1 && host.waves == 12 && host.retired == 49 && host.dispatched == 288);
    assert(host.queries == 3*WINDOW_PAGES && p->piece == 1675264 && p->fragmented == fragmented);
    for (unsigned w = 0; w < WINDOW_PAGES/64; ++w) {
        assert(p->free_map[0][w] == 0 && p->free_map[2][w] == UINT64_MAX);
        assert(p->free_map[1][w] == (fragmented ? UINT64_C(0x5555555555555555) : w < 2 ? UINT64_MAX : 0));
    }
    assert(p->memory[FILLED].ram_free == 32*MIB && p->memory[SPLIT].ram_free == 32*MIB+128*PAGE_SIZE);
    assert(p->memory[RESTORED].ram_free == 33*MIB);
}

int main(void)
{
    for (unsigned mode = 0; mode < 2; ++mode) {
        for (enum Fault f = NORMAL; f < FAULT_COUNT; ++f) {
            unsigned error = !f ? 0 : f <= CREATE_FAIL ? 1 : f <= WRONG_HOLE ? 2 :
                f == LEAK_WINDOW ? 32 : f <= SHORT_FAIL ? 10 : f == REAP_STALL ? 31 :
                f <= RAM_LEAK ? 33 : 34;
            run(mode, f, error);
        }
    }
    printf("PASS_BACKGROUND_HOST normal=2 refused=%u\n", 2*(FAULT_COUNT-1));
    return 0;
}
