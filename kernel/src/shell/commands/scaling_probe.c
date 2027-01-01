#ifdef HOBBYOS_SCALING_PROBE
#if !defined(HOBBYOS_SELFTEST) || !HOBBYOS_LOCK_VALIDATOR
#error Scaling measurements require self-test diagnostics and lock accounting
#endif
#include "scaling_probe.h"
#include "../../core/clock.h"
#include "../../core/clocksource.h"
#include "../../core/scheduler.h"
#include "../../core/semaphore.h"
#include "../../drivers/serial.h"
#include "../../drivers/timer.h"
#include "../../timer/hpet.h"
#include "../../libc/string.h"

/* Fixed aggregate work, partitioned among pinned workers. All records and
 * semaphores survive a failed run. A second run requires a fresh boot. */
enum { WORKERS = 48, ITEMS = 768, WORDS = 512, GROUP = 8 };
enum { UNTOUCHED, PREPARING, COMPLETE, REFUSED };
#define LIMIT_NS UINT64_C(30000000000)
typedef struct {
    uint64_t slot, apic, generation, queued, dequeued, inbound, outbound;
    uint64_t reserved, committed, cancelled, switched, interactive, normal, open;
    scheduler_notice_counters_t notice;
} CpuRow;
typedef struct {
    task_handle_t task, observed;
    uint64_t target, first, last, posted, start, end, digest, items, sleeps, finished;
} Work;
typedef struct {
    uint64_t begin, end, sequence, pending, owned;
    lock_statistics_t locks[LOCK_GRAPH_CLASSES];
    CpuRow cpu[HOBBYOS_MAX_CPUS];
} Census;
typedef struct {
    uint64_t version, state, cpus, workers, items, words, group, epoch, source;
    uint64_t start, finish, digest, commits, generation, classes, error;
    uint64_t prepare, ready;
    Work jobs[WORKERS];
    Census before, after;
    struct { uint64_t begin, acquired, leaving, order; } locks[ITEMS];
} ScaleReport;
_Static_assert(sizeof(CpuRow) == 23*8 && sizeof(Work) == 14*8 &&
               sizeof(lock_statistics_t) == 16*8, "scaling record layout");
static ScaleReport g_scaling_probe;
static semaphore_t gates[WORKERS];
static spinlock_t result_lock = SPINLOCK_INITIALIZER(LOCK_CLASS_LOCK_TEST);
static volatile uint64_t data[ITEMS][WORDS] __attribute__((aligned(4096)));
static uint32_t abort_work;

static uint64_t mix(uint64_t seed, uint64_t value)
{
    return (seed ^ value) * UINT64_C(1099511628211);
}

static bool census(Census *cut)
{
    cut->begin = clock_monotonic_ns();
    for (uint32_t i = 0; i < g_cpu_count; ++i) {
        scheduler_queue_snapshot_t q;
        if (!scheduler_queue_snapshot(i, &q) || q.slot != i) return false;
        CpuRow *r = &cut->cpu[i];
        *r = (CpuRow){q.slot, q.apic, q.generation, q.enqueued, q.dequeued,
            q.moved_in, q.moved_out, q.reservations, q.committed, q.cancelled,
            q.handoffs, q.interactive, q.normal, q.reserved, {0}};
        if (!scheduler_notice_counters(i, &r->notice)) return false;
    }
    if (lock_validator_snapshot(cut->locks, &cut->sequence, &cut->pending,
                                &cut->owned) != LOCK_OK) return false;
    cut->end = clock_monotonic_ns();
    return cut->begin && cut->begin <= cut->end;
}

static bool sample_here(scheduler_local_accounting_sample_t *out)
{
    irq_flags_t flags = irq_save();
    bool ok = scheduler_local_accounting_sample(out);
    irq_restore(flags);
    return ok;
}

static unsigned target_for(unsigned i, unsigned workers, unsigned cpus)
{
    return workers > 1 && workers <= cpus ? i*(cpus-1)/(workers-1) : i%cpus;
}

static void worker(void *ptr)
{
    Work *job = ptr;
    ScaleReport *p = &g_scaling_probe;
    unsigned index = job - p->jobs;
    sem_wait(&gates[index]);
    if (__atomic_load_n(&abort_work, __ATOMIC_ACQUIRE)) return;
    job->start = clock_monotonic_ns();
    scheduler_local_accounting_sample_t sample;
    if (!sample_here(&sample)) goto fail;
    job->first = sample.slot;
    job->observed = sample.task;
    if (job->first != job->target) goto fail;
    for (unsigned i = index; i < ITEMS; i += p->workers) {
        uint64_t hash = UINT64_C(14695981039346656037) ^ i;
        for (unsigned k = 0; k < WORDS; ++k) hash = mix(hash, data[i][k]);
        job->digest += hash;
        /* No global timestamp hooks. Reading HPET inside every validator
         * transaction serializes unrelated CPUs behind the visitor itself.
         * Time each of our own acquisitions, keeping the global counts. */
        irq_flags_t flags = irq_save();
        p->locks[i].begin = clock_monotonic_ns();
        spin_lock(&result_lock);
        p->locks[i].acquired = clock_monotonic_ns();
        p->digest += hash;
        p->locks[i].order = ++p->commits;
        p->locks[i].leaving = clock_monotonic_ns();
        spin_unlock_irqrestore(&result_lock, flags);
        ++job->items;
        if (job->items % GROUP == 0) {
            timer_sleep(1);
            ++job->sleeps;
            if (__atomic_load_n(&abort_work, __ATOMIC_ACQUIRE)) return;
        }
    }
    if (!sample_here(&sample)) goto fail;
    if (sample.task.id != job->observed.id ||
        sample.task.lifecycle_generation != job->observed.lifecycle_generation) goto fail;
    job->last = sample.slot;
    job->end = clock_monotonic_ns();
    __atomic_store_n(&job->finished, 1, __ATOMIC_RELEASE);
    return;
fail:
    __atomic_store_n(&job->finished, 2, __ATOMIC_RELEASE);
}

static bool parked(Work *job, uint64_t began)
{
    task_snapshot_t r;
    do {
        if (!scheduler_snapshot_task_by_handle(job->task, &r)) return false;
        if (r.state == TASK_BLOCKED && !r.on_cpu && r.wait_kind == TASK_WAIT_SEMAPHORE &&
            r.allowed_count == 1 && r.first_allowed_cpu == job->target &&
            r.last_run_slot == job->target) return true;
        timer_sleep(1);
    } while (clock_monotonic_ns() - began < LIMIT_NS);
    return false;
}

static bool correct(const ScaleReport *p)
{
    if ((p->workers != 1 && p->workers != 4 && p->workers != 24 && p->workers != WORKERS) ||
        !p->cpus || p->cpus > HOBBYOS_MAX_CPUS || !p->prepare ||
        p->ready <= p->prepare || p->ready-p->prepare > LIMIT_NS ||
        p->before.begin < p->ready || p->before.end < p->before.begin ||
        p->after.end < p->after.begin || p->digest != UINT64_C(10700065557372269184) ||
        p->commits != ITEMS || p->finish <= p->start || p->finish-p->start > LIMIT_NS ||
        p->start < p->before.end || p->after.begin < p->finish) return false;
    uint64_t digest = 0;
    for (unsigned i = 0; i < p->workers; ++i) {
        const Work *j = &p->jobs[i];
        if (j->finished != 1 || j->items != ITEMS/p->workers || j->sleeps != j->items/GROUP ||
            j->target != target_for(i, p->workers, p->cpus) ||
            j->first != j->target || j->last != j->target ||
            !j->task.id || !j->task.lifecycle_generation ||
            j->observed.id != j->task.id ||
            j->observed.lifecycle_generation != j->task.lifecycle_generation ||
            j->posted < p->start || j->posted > j->start ||
            j->start >= j->end || j->end > p->finish) return false;
        digest += j->digest;
    }
    for (unsigned i = 0; i < p->cpus; ++i) {
        const CpuRow *a = &p->before.cpu[i], *b = &p->after.cpu[i];
        if (a->slot != i || b->slot != i || b->apic != a->apic ||
            b->notice.pre_timeout || b->notice.send_failed || b->notice.indeterminate ||
            b->queued < a->queued || b->dequeued < a->dequeued ||
            b->switched < a->switched) return false;
    }
    uint64_t seen[ITEMS/64] = {0};
    for (unsigned i = 0; i < ITEMS; ++i) {
        const Work *j = &p->jobs[i%p->workers];
        uint64_t n = p->locks[i].order - 1;
        if (n >= ITEMS || (seen[n/64] & (UINT64_C(1) << (n%64))) ||
            p->locks[i].begin < j->start || p->locks[i].acquired < p->locks[i].begin ||
            p->locks[i].leaving < p->locks[i].acquired || p->locks[i].leaving > j->end)
            return false;
        seen[n/64] |= UINT64_C(1) << (n%64);
    }
    const lock_statistics_t *a = &p->before.locks[LOCK_CLASS_LOCK_TEST];
    const lock_statistics_t *b = &p->after.locks[LOCK_CLASS_LOCK_TEST];
    return digest == p->digest && b->attempts-a->attempts == ITEMS &&
        b->acquired-a->acquired == ITEMS && b->released-a->released == ITEMS &&
        b->wait_unavailable-a->wait_unavailable == ITEMS &&
        b->hold_unavailable-a->hold_unavailable == ITEMS;
}

int scaling_probe_command(int argc, char **argv)
{
    ScaleReport *p = &g_scaling_probe;
    if (argc != 3 || !g_cpu_count || g_cpu_count > HOBBYOS_MAX_CPUS) return 1;
    unsigned count = !strcmp(argv[2],"1") ? 1 : !strcmp(argv[2],"4") ? 4 :
                     !strcmp(argv[2],"24") ? 24 : !strcmp(argv[2],"48") ? 48 : 0;
    uint64_t fresh = UNTOUCHED;
    if (!count || !__atomic_compare_exchange_n(&p->state, &fresh, PREPARING, false,
                                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 1;
    unsigned created = 0, signalled = 0, error = 1;
    hpet_counter_stats_t geometry;
    p->prepare = clock_monotonic_ns();
    p->version = 2;
    p->cpus = g_cpu_count;
    p->workers = count;
    p->classes = LOCK_CLASS_COUNT;
    p->items = ITEMS;
    p->words = WORDS;
    p->group = GROUP;
    p->source = clocksource_current();
    p->epoch = clocksource_epoch();
    hpet_counter_stats_snapshot(&geometry);
    if (geometry.counter_width_bits != 64 ||
        geometry.read_mode != HPET_COUNTER_READ_SPLIT64_STABLE ||
        lock_validator_timing_state().enabled) goto out;
    for (unsigned i = 0; i < ITEMS; ++i)
        for (unsigned j = 0; j < WORDS; ++j)
            data[i][j] = ((uint64_t)i << 32) | j;

    error = 2;

    for (unsigned i = 0; i < count; ++i) {
        Work *w = &p->jobs[i];
        sem_init(&gates[i], 0);
        w->target = target_for(i, count, g_cpu_count);
        cpu_topology_mask_t mask = {0};
        mask.words[w->target/64] = UINT64_C(1) << (w->target%64);
        task_create_options_t options = {.name="scale-job", .task_class=TASK_CLASS_NORMAL,
            .flags=TASK_FLAG_SYSTEM | TASK_FLAG_KILL_PROTECTED, .affinity=&mask};
        if (!thread_create_ex_handle(worker, w, &options, &w->task)) goto out;
        ++created;
    }
    error = 3;
    for (unsigned i = 0; i < count; ++i)
        if (!parked(&p->jobs[i], p->prepare)) goto out;
    p->ready = clock_monotonic_ns();
    if (p->ready-p->prepare > LIMIT_NS) goto out;
    error = 4;
    p->generation = lock_validator_timing_state().generation;
    if (!census(&p->before)) goto out;
    error = 5;
    p->start = clock_monotonic_ns();
    for (unsigned i = 0; i < count; ++i) {
        p->jobs[i].posted = clock_monotonic_ns();
        if (sem_signal_detailed(&gates[i]) != SEM_SIGNAL_WOKE_WAITER) goto out;
        ++signalled;
    }
    error = 6;
    for (unsigned i = 0; i < count; ++i) {
        while (!__atomic_load_n(&p->jobs[i].finished, __ATOMIC_ACQUIRE)) {
            if (clock_monotonic_ns() - p->start >= LIMIT_NS) goto out;
            timer_sleep(1);
        }
    }
    p->finish = clock_monotonic_ns();
    error = 7;
    if (!census(&p->after) || p->source != clocksource_current() ||
        p->epoch != clocksource_epoch() ||
        p->generation != lock_validator_timing_state().generation || !correct(p)) goto out;
    error = 0;
out:
    if (error) {
        __atomic_store_n(&abort_work, 1, __ATOMIC_RELEASE);
        for (; signalled < created; ++signalled) (void)sem_signal(&gates[signalled]);
    }
    p->error = error;
    __atomic_store_n(&p->state, error ? REFUSED : COMPLETE, __ATOMIC_RELEASE);
    char line[128];
    int n = ksnprintf(line, sizeof(line), "[SCALING] %s cpus=%u workers=%u reason=%u\n",
                      error ? "FAIL" : "PASS", g_cpu_count, count, error);
    if (n > 0 && (size_t)n < sizeof(line)) serial_write_all(line);
    return !!error;
}
#endif
