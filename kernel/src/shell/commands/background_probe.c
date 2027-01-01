#ifdef HOBBYOS_BACKGROUND_PROBE
#ifndef HOBBYOS_SELFTEST
#error Background observation requires SELFTEST
#endif
#include "background_probe.h"
#include "../../core/clock.h"
#include "../../core/scheduler.h"
#include "../../core/timers.h"
#include "../../drivers/serial.h"
#include "../../drivers/timer.h"
#include "../../libc/string.h"
#include "../../memory/heap.h"
#include "../../memory/kernel_stack.h"
#include "../../memory/pmem.h"
#include "../../smp/cpu_local.h"

/* One bounded run per boot. Even a late callback after an aborted run owns
 * permanent storage. The shell does not hold open the workload or its RAM. */
enum {
    WAVES = 12, SHORT_TASKS = 4, CALLBACKS = 24, PERIOD_MS = 750,
    DELAY_MS = 120, SAMPLE_MS = 20, SAMPLE_LIMIT = 2048,
    PARTS = 16, WINDOW_PAGES = 256, SERVICE_COUNT = 3,
    FOREGROUND = 0, BACKGROUND = 1
};
#define NS_PER_MS UINT64_C(1000000)
#define RUN_LIMIT_NS (UINT64_C(36000) * NS_PER_MS)
enum { NEW, ACTIVE, STOPPED, REFUSED, REPORTED };
enum { BASE, COORDINATOR, FILLED, SPLIT, RETURNED, RESTORED, CUTS };

typedef struct {
    uint64_t id, generation, slot, allowed, first, runs;
} Service;

typedef struct {
    uint64_t at, ram_free, requested, backing, heap_free, largest;
    uint64_t allocated, retired, live, owned, free_slots, quarantined, changing, heap_used;
} Memory;

typedef struct {
    uint64_t at, scans, claimed, reaped, zombies, inflight, deferred, running;
} Progress;

typedef struct {
    uint64_t before, ready, entry, finished;
    task_handle_t expected, actual;
    uint64_t cpu, completed;
} Job;

typedef struct {
    uint64_t before, armed, fired, owner, cpu, completed;
    timer_handle_t handle;
} Alarm;

typedef struct {
    uint64_t schema, fragmented, waves, jobs, alarms, piece, physical;
    uint64_t begin, end, short_clear, all_clear, samples, task_bytes, failed, complete, window_time;
    uint64_t free_map[3][WINDOW_PAGES/64];
    uint64_t peak_zombies_before, peak_zombies_after;
    Service services[2][SERVICE_COUNT];
    Memory memory[CUTS];
    uint64_t intervals[WAVES][2];
    Job job[1 + WAVES * SHORT_TASKS];
    Alarm alarm[WAVES * CALLBACKS];
    Progress progress[SAMPLE_LIMIT];
} Observation;

_Static_assert(sizeof(Job) == 10 * 8 && sizeof(Alarm) == 8 * 8 &&
               sizeof(Memory) == 14 * 8 && sizeof(Progress) == 8 * 8 &&
               sizeof(Service) == 6 * 8, "Background readback ABI");
static Observation g_background_probe;
static unsigned state;
static task_snapshot_t snapshots[64];
static void *pieces[PARTS];
static bool held[WINDOW_PAGES];

static unsigned cpu_here(void)
{
    cpu_slot_t slot;
    irq_flags_t flags = irq_save();
    bool ok = cpu_local_current_slot(&slot);
    irq_restore(flags);
    return ok ? slot : CPU_SLOT_INVALID;
}

static bool services(Service *out)
{
    static const char *const name[] = {"input-thread", "shell-thread", "reaper"};
    task_snapshot_result_t cut = scheduler_snapshot_tasks(snapshots, 64, 0);
    if (cut.status != TASK_OBSERVE_OK || cut.truncated || cut.written != cut.total) return false;
    for (unsigned i = 0; i < SERVICE_COUNT; ++i) {
        const task_snapshot_t *found = NULL;
        for (unsigned n = 0; n < cut.written; ++n) {
            if (strcmp(name[i], snapshots[n].name)) continue;
            if (found) return false;
            found = &snapshots[n];
        }
        unsigned expected = i == 2 ? BACKGROUND : FOREGROUND;
        if (!found || !found->affinity_restricted || found->allowed_count != 1 ||
            found->first_allowed_cpu != expected || !found->schedule_count) return false;
        unsigned actual = found->on_cpu ? found->current_cpu_slot : found->last_run_slot;
        if (actual != expected) return false;
        out[i] = (Service){found->id, found->lifecycle_generation, actual, found->allowed_count,
                           found->first_allowed_cpu, found->schedule_count};
    }
    return true;
}

static bool memory_cut(Memory *m)
{
    kernel_stack_stats_t stack;
    HeapLiveStats live;
    HeapCensus heap;
    if (!kernel_stack_stats(&stack) || !heap_cache_census(&heap) || !heap_try_live_stats(&live) ||
        heap.logical.total_bytes != live.reserved_bytes) return false;
    /* Separate short observations, never a simultaneous transaction across
     * PMM, stack ownership and heap. Spare cache pages already count as free. */
    uint64_t free = pmm_get_free_memory();
    *m = (Memory){clock_monotonic_ns(), free, live.live_bytes, live.reserved_bytes,
                  heap.logical.free_bytes, heap.logical.largest_free_bytes, stack.allocated,
                  stack.retired, stack.live, stack.owned_bytes, stack.free_slots, stack.quarantined,
                  stack.prepared + stack.reserved + stack.retiring, heap.logical.used_bytes};
    return true;
}

static bool sample(void)
{
    Observation *p = &g_background_probe;
    task_reaper_stats_t r;
    if (p->samples >= SAMPLE_LIMIT) return false;
    scheduler_reaper_stats_snapshot(&r);
    uint64_t at = clock_monotonic_ns();
    if (!at || at < p->begin || at - p->begin >= RUN_LIMIT_NS ||
        r.structural_faults || r.invariant_failures || r.timer_ref_underflows ||
        r.notification_failures || r.retired_pending + r.free_running != r.free_inflight ||
        r.reaped + r.free_inflight != r.claimed || r.max_zombie_backlog < p->peak_zombies_after)
        return false;
    if (!p->samples) p->peak_zombies_before = r.max_zombie_backlog;
    p->peak_zombies_after = r.max_zombie_backlog;
    p->progress[p->samples++] = (Progress){at, r.scans, r.claimed, r.reaped,
        r.current_zombies, r.free_inflight, r.retired_pending, r.free_running};
    return true;
}

static bool settled(unsigned count)
{
    Observation *p = &g_background_probe;
    const Progress *last = &p->progress[p->samples - 1];
    return !last->zombies && !last->inflight &&
           last->reaped == p->progress[0].reaped + count &&
           last->claimed == p->progress[0].claimed + count;
}

static bool make_hole(unsigned i, unsigned count)
{
    return g_background_probe.fragmented ? !(i & 1) : i < count/2;
}

static bool release_parts(bool split)
{
    bool ok = true;
    for (unsigned i = 0; i < PARTS; ++i)
        if (pieces[i] && (!split || make_hole(i, PARTS))) {
            if (heap_test_free(pieces[i])) pieces[i] = NULL;
            else ok = false;
        }
    for (unsigned i = 0; i < WINDOW_PAGES; ++i)
        if (held[i] && (!split || make_hole(i, WINDOW_PAGES))) {
            pmm_free_frame((void *)(uintptr_t)(g_background_probe.physical + i * PAGE_SIZE));
            held[i] = false;
        }
    return ok;
}

/* Each map samples the same locally owned test window one frame at a time.
 * Outside owners may reuse holes once the short tasks start. Never infer a
 * machine-wide contiguous maximum from this window or from free bytes. */
static bool measure_window(unsigned cut)
{
    Observation *p = &g_background_probe;
    bool matches = true;
    for (unsigned i = 0; i < WINDOW_PAGES; ++i) {
        bool free = pmm_is_frame_free(p->physical + i * PAGE_SIZE);
        bool expected = cut == RETURNED || (cut == SPLIT && make_hole(i, WINDOW_PAGES));
        if (free != expected) matches = false;
        if (free) p->free_map[cut - FILLED][i / 64] |= UINT64_C(1) << (i % 64);
    }
    return matches;
}

static bool pressure(void)
{
    Observation *p = &g_background_probe;
    if (!memory_cut(&p->memory[COORDINATOR])) return false;
    const Memory *m = &p->memory[COORDINATOR];
    /* Leave at least one fifth of a large block and 32 MiB of physical
     * headroom. The real diag command also has its own static reservation. */
    if (m->largest < 4 * 1024 * 1024 || m->ram_free < 33 * 1024 * 1024) return false;
    p->piece = m->largest / 20 / PAGE_SIZE * PAGE_SIZE;
    for (unsigned i = 0; i < PARTS; ++i) {
        pieces[i] = kmalloc_shared(p->piece);
        if (!pieces[i]) return false;
    }
    p->physical = (uintptr_t)pmm_alloc_contiguous_frames(WINDOW_PAGES);
    if (!p->physical) return false;
    for (unsigned i = 0; i < WINDOW_PAGES; ++i) held[i] = true;
    if (!memory_cut(&p->memory[FILLED]) || !measure_window(FILLED) ||
        !release_parts(true) || !measure_window(SPLIT)) return false;
    p->window_time = clock_monotonic_ns();
    if (!memory_cut(&p->memory[SPLIT])) return false;
    const Memory *f = &p->memory[FILLED], *s = &p->memory[SPLIT];
    return f->backing == m->backing && s->backing == m->backing &&
           f->ram_free + WINDOW_PAGES * PAGE_SIZE == m->ram_free &&
           s->ram_free + WINDOW_PAGES / 2 * PAGE_SIZE == m->ram_free;
}

static void enter_job(Job *job)
{
    job->entry = clock_monotonic_ns();
    job->cpu = cpu_here();
    if (!scheduler_current_task_handle(&job->actual)) job->cpu = CPU_SLOT_INVALID;
}

static void leave_job(Job *job)
{
    job->finished = clock_monotonic_ns();
    __atomic_fetch_add(&job->completed, 1, __ATOMIC_RELEASE);
}

static bool valid_job(const Job *j)
{
    return __atomic_load_n(&j->completed, __ATOMIC_ACQUIRE) == 1 &&
           j->expected.id && j->actual.id == j->expected.id &&
           j->actual.lifecycle_generation == j->expected.lifecycle_generation &&
           j->cpu == BACKGROUND && j->before <= j->ready &&
           j->ready <= j->entry && j->entry <= j->finished;
}

static void short_work(void *arg)
{
    Job *job = arg;
    enter_job(job);
    void *bytes = kmalloc(103);
    if (!bytes || !heap_test_free(bytes)) job->cpu = CPU_SLOT_INVALID;
    leave_job(job);
}

static bool create_job(Job *job, void (*fn)(void *), const char *name)
{
    cpu_topology_mask_t mask = {.words = {UINT64_C(1) << BACKGROUND}};
    task_create_options_t options = {.name = name, .task_class = TASK_CLASS_NORMAL,
        .flags = TASK_FLAG_SYSTEM | TASK_FLAG_KILL_PROTECTED, .affinity = &mask,
        .test_ready_ns = &job->ready};
    job->before = clock_monotonic_ns();
    return thread_create_ex_handle(fn, job, &options, &job->expected);
}

static void fire(void *arg)
{
    Alarm *a = arg;
    a->fired = clock_monotonic_ns();
    a->cpu = cpu_here();
    __atomic_fetch_add(&a->completed, 1, __ATOMIC_RELEASE);
}

static bool wave(unsigned i)
{
    Observation *p = &g_background_probe;
    char line[64];
    int n = ksnprintf(line, sizeof(line), "[BACKGROUND][WAVE] index=%u\n", i);
    if (n <= 0 || (size_t)n >= sizeof(line)) return false;
    serial_write_all(line);
    uint64_t start = clock_monotonic_ns();
    p->intervals[i][0] = start;
    for (unsigned k = 0; k < CALLBACKS; ++k) {
        Alarm *a = &p->alarm[i * CALLBACKS + k];
        a->before = clock_monotonic_ns();
        if (!timers_add_callback(DELAY_MS, fire, a, &a->handle)) return false;
        a->armed = clock_monotonic_ns();
        a->owner = timers_handle_owner(a->handle);
    }
    for (unsigned k = 0; k < SHORT_TASKS; ++k)
        if (!create_job(&p->job[1 + i * SHORT_TASKS + k], short_work, "bg-short")) return false;
    do {
        if (!sample()) return false;
        timer_sleep(SAMPLE_MS);
    } while (clock_monotonic_ns() - start < PERIOD_MS * NS_PER_MS);
    for (unsigned k = 0; k < CALLBACKS; ++k) {
        const Alarm *a = &p->alarm[i * CALLBACKS + k];
        if (__atomic_load_n(&a->completed, __ATOMIC_ACQUIRE) != 1 ||
            a->owner != BACKGROUND || a->cpu != a->owner || a->fired < a->before ||
            timers_test_handle_present(a->handle, NULL) ||
            timers_test_dispatch_active(a->handle)) return false;
    }
    for (unsigned k = 0; k < SHORT_TASKS; ++k)
        if (!valid_job(&p->job[1 + i * SHORT_TASKS + k])) return false;
    p->intervals[i][1] = clock_monotonic_ns();
    return true;
}

static void refuse(unsigned code)
{
    char line[96];
    g_background_probe.failed = code;
    int n = ksnprintf(line, sizeof(line), "[BACKGROUND] FAIL reason=%u\n", code);
    serial_write_all(n > 0 && (size_t)n < sizeof(line) ? line : "[BACKGROUND] FAIL\n");
    __atomic_store_n(&state, REFUSED, __ATOMIC_RELEASE);
}

static void maintenance(void *arg)
{
    Job *job = arg;
    enter_job(job);
    Observation *p = &g_background_probe;
    unsigned error = pressure() ? 0 : 2;
    for (unsigned i = 0; !error && i < WAVES; ++i)
        if (!wave(i)) error = 10 + i;
    p->end = clock_monotonic_ns();
    if (!release_parts(false) && !error) error = 30;
    if (!error) {
        serial_write_all("[BACKGROUND][DRAIN]\n");
        /* The production reaper keeps its own grace, period and batch size.
         * Never force a scan or a cache drain to satisfy the observation. */
        while (!settled(WAVES * SHORT_TASKS)) {
            timer_sleep(SAMPLE_MS);
            if (!sample()) { error = 31; break; }
        }
    }
    if (!error && (!measure_window(RETURNED) || !memory_cut(&p->memory[RETURNED]))) error = 32;
    p->short_clear = clock_monotonic_ns();
    leave_job(job);
    if (error) refuse(error);
    else __atomic_store_n(&state, STOPPED, __ATOMIC_RELEASE);
}

static bool restored(void)
{
    Observation *p = &g_background_probe;
    const Memory *b = &p->memory[BASE];
    Memory *f = &p->memory[RESTORED];
    return memory_cut(f) && !f->changing && f->live == b->live &&
           f->free_slots == b->free_slots && f->owned == b->owned &&
           f->quarantined == b->quarantined &&
           f->allocated == b->allocated + p->jobs && f->retired == b->retired + p->jobs &&
           f->ram_free == b->ram_free && f->requested == b->requested &&
           f->backing == b->backing;
}

static int report(void)
{
    Observation *p = &g_background_probe;
    while (__atomic_load_n(&state, __ATOMIC_ACQUIRE) == ACTIVE) {
        if (clock_monotonic_ns() - p->begin >= RUN_LIMIT_NS) return 1;
        timer_sleep(SAMPLE_MS);
    }
    if (__atomic_load_n(&state, __ATOMIC_ACQUIRE) != STOPPED) return 1;
    do {
        if (!sample()) { refuse(33); return 1; }
        if (settled(p->jobs) && restored()) break;
        timer_sleep(SAMPLE_MS);
    } while (true);
    p->all_clear = clock_monotonic_ns();
    if (!valid_job(&p->job[0]) || !services(p->services[1]) ||
        !heap_validate_integrity() || !pmm_validate_integrity() || !timers_validate()) {
        refuse(34);
        return 1;
    }
    p->complete = 1;
    __atomic_store_n(&state, REPORTED, __ATOMIC_RELEASE);
    serial_write_all("[BACKGROUND] PASS\n");
    return 0;
}

int background_probe_command(int argc, char **argv)
{
    if (argc != 3 || !argv || !argv[2] || cpu_here() != FOREGROUND) return 64;
    if (!strcmp(argv[2], "report")) return report();
    bool fragmented = !strcmp(argv[2], "fragmented");
    if (!fragmented && strcmp(argv[2], "linear")) return 64;
    unsigned expected = NEW;
    if (!__atomic_compare_exchange_n(&state, &expected, ACTIVE, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return 1;
    Observation *p = &g_background_probe;
    p->schema = 2;
    p->fragmented = fragmented;
    p->waves = WAVES;
    p->jobs = 1 + WAVES * SHORT_TASKS;
    p->alarms = WAVES * CALLBACKS;
    p->task_bytes = sizeof(task_t) + HOBBYOS_KERNEL_STACK_SIZE;
    p->begin = clock_monotonic_ns();
    if (!services(p->services[0]) || !sample() || !settled(0) ||
        !memory_cut(&p->memory[BASE]) || p->memory[BASE].changing ||
        !create_job(&p->job[0], maintenance, "bg-maint")) {
        refuse(1);
        return 1;
    }
    return 0;
}
#endif
