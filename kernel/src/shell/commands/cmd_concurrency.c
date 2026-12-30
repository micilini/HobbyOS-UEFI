#include "cmd_concurrency.h"
#include "cmd_accounttest.h"
#ifdef HOBBYOS_SERIAL_WORKLOAD_MEASURE
#include "cmd_lockdiag.h"
#if !defined(HOBBYOS_SERIAL_WORKLOAD_CONTROL) || !defined(HOBBYOS_SELFTEST) || \
    !defined(HOBBYOS_LOCK_VALIDATOR) || !HOBBYOS_LOCK_VALIDATOR || \
    !defined(HOBBYOS_CONCURRENCY_MEASURE) || !HOBBYOS_CONCURRENCY_MEASURE
#error "Workload windows require the exclusive W1 measurement profile"
#endif
#endif
#include "../../core/concurrency_measurement.h"
#include "../../core/scheduler.h"
#include "../../core/semaphore.h"
#include "../../core/clock.h"
#include "../../core/clocksource.h"
#include "../../drivers/timer.h"
#include "../../drivers/serial.h"
#include "../../libc/string.h"
#include "../../libc/memory.h"
#if defined(HOBBYOS_MEASUREMENT_PLAN) || defined(HOBBYOS_SERIAL_WORKLOAD_MEASURE)
#include "../../memory/heap.h"
#include "../../core/lock_validator.h"
#endif

#ifndef HOBBYOS_CONCURRENCY_WAKE_BATCHES
#define HOBBYOS_CONCURRENCY_WAKE_BATCHES 1
#endif
#define WORK_BATCH 8192u
#define WAKE_LOOPS 64u
#define WINDOW_MS 3000u
#define DRAIN_MS 30000u

typedef struct {
    uint64_t operations, batches, checksum, participating_slots;
    uint32_t index, mode, task_class, sleeps, started, finished;
    uint32_t normal_complete, cleanup_count, wait_errors;
} concurrency_worker_t;

static concurrency_worker_t g_workers[CONCURRENCY_WORKER_CAPACITY];
static task_handle_t g_handles[CONCURRENCY_WORKER_CAPACITY];
static uint64_t g_initial_wait[CONCURRENCY_WORKER_CAPACITY];
static semaphore_t g_start;
static uint32_t g_busy, g_abort, g_record_errors;
static uint64_t g_deadline;
#if defined(HOBBYOS_MEASUREMENT_PLAN) || defined(HOBBYOS_SERIAL_WORKLOAD_MEASURE)
static uint64_t *slot_batches;
static lock_statistics_t initial[LOCK_GRAPH_CLASSES], final[LOCK_GRAPH_CLASSES];
static uint64_t collection;
static bool capture_counts(lock_statistics_t *dst)
{
    uint64_t seq, pending, owned;
    return lock_validator_snapshot(dst, &seq, &pending, &owned) == LOCK_OK;
}
#endif

/* The command owns this buffer until all workers and recorder writers drain. */
static void record(const char *format, ...)
{
    static char line[1024];
    va_list args;
    va_start(args, format);
    int length = kvsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (length < 0 || (size_t)length >= sizeof(line)) {
        ++g_record_errors;
        return;
    }
    serial_write_all(line);
}

#if defined(HOBBYOS_MEASUREMENT_PLAN) || defined(HOBBYOS_SERIAL_WORKLOAD_MEASURE)
static void export_counts(void)
{
    record("\n[WINDOW][TIMING] collection=%llu source=%u divisor=%u unit=ns validation=continuous\n",
           (unsigned long long)collection, (unsigned)clocksource_current(), lock_validator_sample_divisor());
    for (unsigned i = 1; i < LOCK_CLASS_COUNT; ++i) {
        const lock_statistics_t *a = &initial[i], *b = &final[i];
        bool measured = b->collection == collection;
#define CHANGE(field) ((unsigned long long)(b->field - a->field))
        record("\n[WINDOW][LOCK] collection=%llu id=%u acquired=%llu released=%llu contended=%llu "
               "wait_ns=%llu wait_peak_ns=%llu waits=%llu wait_invalid=%llu wait_unavailable=%llu "
               "hold_ns=%llu hold_peak_ns=%llu holds=%llu hold_invalid=%llu hold_unavailable=%llu\n",
            (unsigned long long)collection, i, CHANGE(acquired), CHANGE(released), CHANGE(contended),
            CHANGE(wait_total), (unsigned long long)(measured ? b->recent_wait_max : 0),
            CHANGE(wait_valid), CHANGE(wait_invalid), CHANGE(wait_unavailable),
            CHANGE(hold_total), (unsigned long long)(measured ? b->recent_hold_max : 0),
            CHANGE(hold_valid), CHANGE(hold_invalid), CHANGE(hold_unavailable));
#undef CHANGE
    }
}
#endif

static uint64_t arithmetic_batch(uint64_t value)
{
    for (uint32_t i = 0; i < WORK_BATCH; ++i) {
        value ^= value << 13;
        value ^= value >> 7;
        value ^= value << 17;
    }
    return value;
}

static void worker_cleanup(void *opaque)
{
    concurrency_worker_t *worker = opaque;
    ++worker->cleanup_count;
    __atomic_store_n(&worker->finished, 1, __ATOMIC_RELEASE);
}

static void worker(void *opaque)
{
    concurrency_worker_t *worker = opaque;
    uint64_t value = arithmetic_batch(UINT64_C(0x6a09e667f3bcc909) + worker->index);
    __atomic_store_n(&worker->started, 1, __ATOMIC_RELEASE);
    task_wait_result_t start = sem_wait_interruptible(&g_start);
    if (start != TASK_WAIT_RESULT_OK) {
        ++worker->wait_errors;
        return;
    }
    while (!__atomic_load_n(&g_abort, __ATOMIC_ACQUIRE)) {
        task_cancel_point();
        if (worker->mode == 0) {
#if HOBBYOS_CONCURRENCY_WAKE_BATCHES > 1
            if (worker->batches == WAKE_LOOPS * HOBBYOS_CONCURRENCY_WAKE_BATCHES) break;
#else
            if (worker->batches == WAKE_LOOPS) break;
#endif
        } else if (clock_monotonic_ns() >= __atomic_load_n(&g_deadline, __ATOMIC_ACQUIRE))
            break;
#if HOBBYOS_CONCURRENCY_WAKE_BATCHES > 1
        uint32_t batches = worker->mode == 0 ? HOBBYOS_CONCURRENCY_WAKE_BATCHES : 1u;
        for (uint32_t batch = 0; batch < batches; ++batch) {
#endif
        value = arithmetic_batch(value);
        ++worker->batches;
        worker->operations += WORK_BATCH;
        scheduler_cpu_pin_t pin;
        if (scheduler_cpu_pin(&pin)) {
            if (pin.slot < 64) worker->participating_slots |= UINT64_C(1) << pin.slot;
#if defined(HOBBYOS_MEASUREMENT_PLAN) || defined(HOBBYOS_SERIAL_WORKLOAD_MEASURE)
            ++slot_batches[(size_t)worker->index * g_cpu_count + pin.slot];
#endif
            scheduler_cpu_unpin(&pin);
        }
#if defined(HOBBYOS_MEASUREMENT_PLAN) || defined(HOBBYOS_SERIAL_WORKLOAD_MEASURE)
        else ++worker->wait_errors;
#endif
#if HOBBYOS_CONCURRENCY_WAKE_BATCHES > 1
        }
#endif
        if (worker->mode == 0 || worker->task_class == TASK_CLASS_INTERACTIVE) {
            uint32_t delay = (worker->mode == 0 ? 1u : 5u) + (worker->index % 4u);
            task_wait_result_t result = timer_sleep_interruptible(delay);
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
            scheduler_concurrency_measure_resume();
#endif
            ++worker->sleeps;
            if (result != TASK_WAIT_RESULT_OK && result != TASK_WAIT_RESULT_TIMEOUT) {
                ++worker->wait_errors;
                break;
            }
        }
    }
    worker->checksum = value;
    worker->normal_complete = !__atomic_load_n(&g_abort, __ATOMIC_ACQUIRE) &&
        !worker->wait_errors;
}

static bool barrier_ready(uint32_t count)
{
    uint64_t deadline = clock_monotonic_ms() + DRAIN_MS;
    while (clock_monotonic_ms() < deadline) {
        bool ready = true;
        for (uint32_t i = 0; i < count; ++i) {
            task_snapshot_t snapshot;
            if (!__atomic_load_n(&g_workers[i].started, __ATOMIC_ACQUIRE) ||
                !scheduler_snapshot_task_by_handle(g_handles[i], &snapshot) ||
                snapshot.state != TASK_BLOCKED || snapshot.on_cpu ||
                snapshot.wait_kind != TASK_WAIT_SEMAPHORE || !snapshot.wait_active) {
                ready = false;
                break;
            }
            g_initial_wait[i] = snapshot.wait_generation;
        }
        if (ready) return true;
        timer_sleep(1);
    }
    return false;
}

static bool workers_finished(uint32_t count)
{
    uint64_t deadline = clock_monotonic_ms() + DRAIN_MS;
    while (clock_monotonic_ms() < deadline) {
        uint32_t finished = 0;
        for (uint32_t i = 0; i < count; ++i)
            finished += __atomic_load_n(&g_workers[i].finished, __ATOMIC_ACQUIRE) != 0;
        if (finished == count) return true;
        timer_sleep(1);
    }
    return false;
}

#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
static bool pack_hex(char *out, size_t capacity, size_t *used, uint64_t value)
{
    static const char digits[] = "0123456789abcdef";
    char reverse[16];
    size_t count = 0;
    do { reverse[count++] = digits[value & 15u]; value >>= 4; } while (value);
    if (*used + count >= capacity) return false;
    while (count) out[(*used)++] = reverse[--count];
    return true;
}

#ifdef HOBBYOS_SERIAL_WORKLOAD_MEASURE
/* Post-window wire encoding only: every stored field, including invalid
 * samples, remains present. Four maximum-width records fit below 640 bytes. */
static bool pack_events(char *out, size_t capacity,
                        const concurrency_event_t *events, uint32_t count)
{
    if (!out || !capacity || !events || !count || count > 4u) return false;
    size_t used = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const concurrency_event_t *e = &events[i];
        const uint64_t values[] = {e->kind, e->id, e->lifecycle,
            e->wait_generation, e->wake_sequence, e->slot, e->ns, e->aux, e->valid};
        for (uint32_t field = 0; field < 9u; ++field) {
            if (!pack_hex(out, capacity, &used, values[field])) return false;
            if (field != 8u || i + 1u != count) {
                if (used + 1u >= capacity) return false;
                out[used++] = field == 8u ? ';' : ',';
            }
        }
    }
    out[used] = 0;
    return true;
}
#endif

/* Lossless unsigned deltas are decoded modulo 2^64, including invalid samples. */
static bool pack_accounts(char *out, size_t capacity,
                          const concurrency_account_t *samples, uint32_t count)
{
    if (!out || !capacity || !samples || !count || count > 16u) return false;
    size_t used = 0;
    uint64_t previous = samples[0].before_ns;
    for (uint32_t i = 0; i < count; ++i) {
        if (samples[i].valid > 1u) return false;
        const uint64_t values[] = {samples[i].before_ns - previous,
            samples[i].after_ns - samples[i].before_ns,
            samples[i].empty_after_ns - samples[i].after_ns, samples[i].valid};
        for (uint32_t field = 0; field < 4u; ++field) {
            if (!pack_hex(out, capacity, &used, values[field])) return false;
            if (field != 3u || i + 1u != count) {
                if (used + 1u >= capacity) return false;
                out[used++] = field == 3u ? ';' : ',';
            }
        }
        previous = samples[i].before_ns;
    }
    out[used] = 0;
    return true;
}

static void export_reference_point(uint32_t sequence, uint32_t side,
                                    const pvclock_reference_t *point)
{
    record(
        "\n[CONCURRENCY][REFERENCEPOINT] sequence=%u side=%u tsc0=%llu ns0=%llu ver0=%u mul0=%u shift0=%d flags0=%u retry0=%u stopped0=%u tsc1=%llu ns1=%llu ver1=%u mul1=%u shift1=%d flags1=%u retry1=%u stopped1=%u ticks=%llu ns=%llu period=%llu mode=%u retries=%u valid=%u\n",
        sequence,side,(unsigned long long)point->before.tsc,
        (unsigned long long)point->before.ns,point->before.version,
        point->before.multiplier,point->before.shift,point->before.flags,
        point->before.retries,point->before.stopped,
        (unsigned long long)point->after.tsc,(unsigned long long)point->after.ns,
        point->after.version,point->after.multiplier,point->after.shift,
        point->after.flags,point->after.retries,point->after.stopped,
        (unsigned long long)point->ticks,(unsigned long long)point->ns,
        (unsigned long long)point->period_fs,point->mode,point->retries,point->valid);
}

static bool export_measurement(void)
{
    const concurrency_snapshot_t *snapshot = concurrency_measurement_snapshot();
    if (!snapshot) return false;
    record(
        "\n[CONCURRENCY][SESSION] schema=%u generation=%llu begin_ns=%llu end_ns=%llu source=%u epoch=%llu hpet_period_fs=%llu cpus=%u workers=%u events=%u references=%u dropped=%llu invalid=%llu begin_valid=%u end_valid=%u event_capacity=%u account_capacity=%u reference_capacity=%u\n",
        5u,
        (unsigned long long)snapshot->generation, (unsigned long long)snapshot->begin_ns,
        (unsigned long long)snapshot->end_ns, snapshot->source,
        (unsigned long long)snapshot->epoch, (unsigned long long)snapshot->hpet_period_fs,
        snapshot->cpus, snapshot->workers, snapshot->events,snapshot->references,
        (unsigned long long)snapshot->dropped, (unsigned long long)snapshot->invalid,
        snapshot->begin_valid, snapshot->end_valid,
        CONCURRENCY_EVENT_CAPACITY, CONCURRENCY_ACCOUNT_CAPACITY,
        CONCURRENCY_REFERENCE_CAPACITY);
    for (uint32_t slot = 0; slot < snapshot->cpus; ++slot) {
        const concurrency_cpu_t *cpu = &snapshot->cpu[slot];
        record(
            "\n[CONCURRENCY][CPU] slot=%u blocking_attempts=%llu blocking_completions=%llu contended=%llu try_attempts=%llu try_successes=%llu try_failures=%llu maximum_distance=%u eligible_ticks=%llu gate_skips=%llu no_request=%llu irq_try_misses=%llu accounting_calls=%llu intervals=%u interactive_choices=%llu normal_choices=%llu class_violations=%llu decision_ticks=%llu\n",
            slot, (unsigned long long)cpu->blocking_attempts,
            (unsigned long long)cpu->blocking_completions, (unsigned long long)cpu->contended,
            (unsigned long long)cpu->try_attempts, (unsigned long long)cpu->try_successes,
            (unsigned long long)cpu->try_failures, cpu->maximum_distance,
            (unsigned long long)cpu->eligible_ticks, (unsigned long long)cpu->gate_skips,
            (unsigned long long)cpu->no_request, (unsigned long long)cpu->irq_try_misses,
            (unsigned long long)cpu->accounting_calls,
            cpu->intervals, (unsigned long long)cpu->interactive_choices,
            (unsigned long long)cpu->normal_choices, (unsigned long long)cpu->class_violations,
            (unsigned long long)cpu->decision_ticks);
        for (uint32_t i = 0; i < cpu->intervals && i < CONCURRENCY_ACCOUNT_CAPACITY; i += 16u) {
            const concurrency_account_t *sample = &cpu->account[i];
            uint32_t remaining = cpu->intervals - i;
            if (remaining > CONCURRENCY_ACCOUNT_CAPACITY - i)
                remaining = CONCURRENCY_ACCOUNT_CAPACITY - i;
            uint32_t count = remaining < 16u ? remaining : 16u;
            static char packed[896];
            if (!pack_accounts(packed, sizeof(packed), sample, count)) return false;
            record(
                "\n[CONCURRENCY][PACKED] cpu=%u first=%u count=%u base_ns=%llu samples=%s\n",
                slot, i, count, (unsigned long long)sample->before_ns, packed);
        }
    }
#ifdef HOBBYOS_SERIAL_WORKLOAD_MEASURE
    for (uint32_t i = 0; i < snapshot->events && i < CONCURRENCY_EVENT_CAPACITY; i += 4u) {
        uint32_t remaining = snapshot->events - i;
        if (remaining > CONCURRENCY_EVENT_CAPACITY - i)
            remaining = CONCURRENCY_EVENT_CAPACITY - i;
        uint32_t count = remaining < 4u ? remaining : 4u;
        static char packed_events[640];
        if (!pack_events(packed_events, sizeof(packed_events), &snapshot->event[i], count))
            return false;
        record("\n[CONCURRENCY][EVENTSHEX] first=%u count=%u samples=%s\n",
               i, count, packed_events);
    }
#else
    for (uint32_t i = 0; i < snapshot->events && i < CONCURRENCY_EVENT_CAPACITY; ++i) {
        const concurrency_event_t *event = &snapshot->event[i];
        record(
            "\n[CONCURRENCY][EVENT] sequence=%u kind=%u task_id=%llu lifecycle=%llu wait_generation=%llu wake_sequence=%llu slot=%u ns=%llu aux=%u valid=%u\n",
            i, event->kind, (unsigned long long)event->id, (unsigned long long)event->lifecycle,
            (unsigned long long)event->wait_generation, (unsigned long long)event->wake_sequence,
            event->slot, (unsigned long long)event->ns, event->aux, event->valid);
    }
#endif
    for(uint32_t i=0;i<snapshot->references && i<CONCURRENCY_REFERENCE_CAPACITY;++i) {
        const concurrency_reference_t *reference=&snapshot->reference[i];
        if (snapshot->source==CLOCKSOURCE_TSC) {
            record("\n[CONCURRENCY][TSCREFERENCE] sequence=%u cpu=%u attempt=%u outcome=%u frequency=%llu\n",
                i,reference->slot,reference->attempt,reference->outcome,
                (unsigned long long)reference->native_frequency);
            for (unsigned side=0;side<2;++side) {
                const tsc_reference_t *p=side ? &reference->native_current : &reference->native_previous;
                record("\n[CONCURRENCY][TSCPOINT] sequence=%u side=%u before=%llu after=%llu ticks=%llu ns=%llu period=%llu mode=%u retries=%u valid=%u\n",
                    i,side,(unsigned long long)p->before,(unsigned long long)p->after,
                    (unsigned long long)p->ticks,(unsigned long long)p->ns,
                    (unsigned long long)p->period_fs,p->mode,p->retries,p->valid);
            }
            continue;
        }
        record("\n[CONCURRENCY][REFERENCE] sequence=%u cpu=%u attempt=%u outcome=%u\n",
            i,reference->slot,reference->attempt,reference->outcome);
        export_reference_point(i,0,&reference->previous);
        export_reference_point(i,1,&reference->current);
    }
    return !snapshot->dropped && !snapshot->invalid && snapshot->begin_valid && snapshot->end_valid;
}
#endif

int cmd_concurrency(int argc, char **argv)
{
    uint32_t mode;
    if (argc != 2 || !argv || !argv[1]) return 2;
    if (!strcmp(argv[1], "wake-churn")) mode = 0;
    else if (!strcmp(argv[1], "cpu-batch")) mode = 1;
    else if (!strcmp(argv[1], "mixed-priority")) mode = 2;
    else return 2;
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&g_busy, &expected, 1, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return 3;
    uint32_t normal = g_cpu_count < 4u ? g_cpu_count : 4u;
    uint32_t requested = mode == 0 ? 4u * g_cpu_count : mode == 1 ? normal : normal + g_cpu_count;
    uint32_t created = 0, started = 0, completed = 0, cleaned = 0, cancelled = 0;
    bool ok = requested && requested <= CONCURRENCY_WORKER_CAPACITY;
    const char *reason = ok ? "none" : "capacity";
    uint64_t begin = 0, end = 0;
    clock_stats_t clock_before, clock_after;
    clock_stats_snapshot(&clock_before);
    g_record_errors = 0;
    memset(g_workers, 0, sizeof(g_workers));
    memset(g_handles, 0, sizeof(g_handles));
    memset(g_initial_wait, 0, sizeof(g_initial_wait));
#ifdef HOBBYOS_SERIAL_WORKLOAD_MEASURE
    char *stats_args[] = {"lockdiag", "stats"};
    record("\n[WORKLOAD_MEASURE] schema=1 profile=lock-window-v1 events=hex4 batches=per-worker-cpu\n");
    if (ok && cmd_lockdiag(2, stats_args)) { ok = false; reason = "outer-statistics-before"; }
#endif
#if defined(HOBBYOS_MEASUREMENT_PLAN) || defined(HOBBYOS_SERIAL_WORKLOAD_MEASURE)
    size_t bytes = (size_t)requested * g_cpu_count * sizeof(*slot_batches);
    slot_batches = ok ? kmalloc(bytes) : NULL;
    if (slot_batches) memset(slot_batches, 0, bytes);
    else { ok = false; reason = "distribution-storage"; }
#endif
    __atomic_store_n(&g_abort, 0, __ATOMIC_RELEASE);
    sem_init(&g_start, 0);
    for (uint32_t i = 0; ok && i < requested; ++i) {
        concurrency_worker_t *context = &g_workers[i];
        context->index = i;
        context->mode = mode;
        context->task_class = mode == 2 && i >= normal ? TASK_CLASS_INTERACTIVE : TASK_CLASS_NORMAL;
        task_create_options_t options = {.name="concurrency-worker",
            .task_class=(int)context->task_class, .flags=TASK_FLAG_SYSTEM | TASK_FLAG_KILLABLE,
            .cleanup_fn=worker_cleanup, .cleanup_ctx=context};
        if (!thread_create_ex_handle(worker, context, &options, &g_handles[i])) {
            ok = false;
            reason = "creation";
        } else ++created;
    }
    if (ok && !barrier_ready(created)) { ok = false; reason = "start-barrier"; }
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
    bool active = false, recorder_released = true;
    if (ok) {
        bool prepared = concurrency_measurement_prepare(g_handles, g_initial_wait, created);
        active = prepared && scheduler_concurrency_measure_activate();
        if (!active) {
            ok = false;
            reason = "recorder-start";
            if (prepared) recorder_released = concurrency_measurement_abort_prepared();
        }
    }
#endif
#if defined(HOBBYOS_MEASUREMENT_PLAN) || defined(HOBBYOS_SERIAL_WORKLOAD_MEASURE)
    /* No lock timestamps during page mapping, quiescence or UART export. */
    bool timed = ok && !lock_validator_timing_state().enabled && capture_counts(initial) &&
                 lock_validator_timing_set(true) == LOCK_OK;
    collection = lock_validator_timing_state().generation;
    if (ok && !timed) { ok = false; reason = "timing-start"; }
#endif
    begin = clock_monotonic_ns();
    __atomic_store_n(&g_deadline, begin + WINDOW_MS * UINT64_C(1000000), __ATOMIC_RELEASE);
    if (!ok) __atomic_store_n(&g_abort, 1, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < created; ++i)
        if (!sem_signal(&g_start)) { ok = false; reason = "barrier-release"; }
    if (!workers_finished(created)) {
        ok = false;
        reason = "completion-timeout";
        __atomic_store_n(&g_abort, 1, __ATOMIC_RELEASE);
    }
    end = clock_monotonic_ns();
#if defined(HOBBYOS_MEASUREMENT_PLAN) || defined(HOBBYOS_SERIAL_WORKLOAD_MEASURE)
    bool measured = timed && lock_validator_timing_set(false) == LOCK_OK &&
                    lock_validator_timing_state().generation == collection + 1 &&
                    capture_counts(final);
    if (ok && !measured) { ok = false; reason = "timing-stop"; }
#endif
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
    if (active) concurrency_measurement_close();
#endif
    accounttest_worker_quiescence_t quiescence = {0};
    bool retired = !created || accounttest_wait_workers_reaped(g_handles, created, DRAIN_MS, &quiescence);
    if (!retired) { ok = false; reason = "retirement-timeout"; }
    clock_stats_snapshot(&clock_after);
#ifdef HOBBYOS_SERIAL_WORKLOAD_MEASURE
    if (cmd_lockdiag(2, stats_args)) { ok = false; reason = "outer-statistics-after"; }
#endif
#if defined(HOBBYOS_MEASUREMENT_PLAN) || defined(HOBBYOS_SERIAL_WORKLOAD_MEASURE)
    if (measured) export_counts();
#endif
    for (uint32_t i = 0; i < created; ++i) {
        const concurrency_worker_t *context = &g_workers[i];
        started += __atomic_load_n(&context->started, __ATOMIC_ACQUIRE) != 0;
        if (!__atomic_load_n(&context->finished, __ATOMIC_ACQUIRE))
            continue; /* Never inspect fields still owned by a running worker. */
#if defined(HOBBYOS_MEASUREMENT_PLAN) || defined(HOBBYOS_SERIAL_WORKLOAD_MEASURE)
        uint64_t total = 0;
        for (unsigned slot = 0; slot < g_cpu_count; ++slot) {
            uint64_t n = slot_batches[(size_t)i * g_cpu_count + slot];
            total += n;
            if (n) record("\n[WINDOW][BATCH] index=%u slot=%u batches=%llu\n",
                          i, slot, (unsigned long long)n);
        }
        if (total != context->batches) { ok = false; reason = "distribution"; }
#endif
        completed += context->normal_complete != 0;
        cleaned += context->cleanup_count;
        cancelled += __atomic_load_n(&context->finished, __ATOMIC_ACQUIRE) && !context->normal_complete;
        if (!context->normal_complete || context->cleanup_count != 1 || context->wait_errors ||
            !context->operations || context->operations != context->batches * WORK_BATCH ||
#if HOBBYOS_CONCURRENCY_WAKE_BATCHES > 1
            (mode == 0 && (context->batches != WAKE_LOOPS * HOBBYOS_CONCURRENCY_WAKE_BATCHES || context->sleeps != WAKE_LOOPS)))
#else
            (mode == 0 && (context->batches != WAKE_LOOPS || context->sleeps != WAKE_LOOPS)))
#endif
        { ok = false; if (!strcmp(reason, "none")) reason = "worker-reconciliation"; }
        record(
            "\n[CONCURRENCY][WORKER] index=%u task_id=%llu lifecycle=%llu initial_wait=%llu class=%u operations=%llu batches=%llu sleeps=%u checksum=%llu slots=%llu started=%u completed=%u cleanup=%u wait_errors=%u\n",
            i, (unsigned long long)g_handles[i].id, (unsigned long long)g_handles[i].lifecycle_generation,
            (unsigned long long)g_initial_wait[i], context->task_class,
            (unsigned long long)context->operations, (unsigned long long)context->batches,
            context->sleeps, (unsigned long long)context->checksum,
            (unsigned long long)context->participating_slots, context->started,
            context->normal_complete, context->cleanup_count, context->wait_errors);
    }
    unsigned recorder = 0;
#if defined(HOBBYOS_MEASUREMENT_PLAN) || defined(HOBBYOS_SERIAL_WORKLOAD_MEASURE)
    if (retired && slot_batches) { kfree(slot_batches); slot_batches = NULL; }
#endif
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
    recorder = 1;
    if (active && !export_measurement()) { ok = false; reason = "recorder-incomplete"; }
    if (active) recorder_released = concurrency_measurement_release();
    if (!recorder_released) { ok = false; reason = "recorder-drain"; }
#endif
    record(
        "\n[CONCURRENCY][CLOCK] api_regressions=%llu local_regressions=%llu clamps=%llu retry_exhaustions=%llu saturations=%llu unknown_cpu=%llu corruptions=%llu max_lag_ns=%llu\n",
        (unsigned long long)(clock_after.api_regressions-clock_before.api_regressions),
        (unsigned long long)(clock_after.source_local_regressions-clock_before.source_local_regressions),
        (unsigned long long)(clock_after.cross_cpu_lag_clamps-clock_before.cross_cpu_lag_clamps),
        (unsigned long long)(clock_after.source_retry_exhaustions-clock_before.source_retry_exhaustions),
        (unsigned long long)(clock_after.saturations-clock_before.saturations),
        (unsigned long long)(clock_after.unknown_cpu_reads-clock_before.unknown_cpu_reads),
        (unsigned long long)(clock_after.state_corruptions-clock_before.state_corruptions),
        (unsigned long long)clock_after.max_cross_cpu_lag_ns);
    if (g_record_errors) { ok = false; reason = "record-capacity"; }
    record(
        "\n[CONCURRENCY][RESULT] schema=1 workload=%s recorder=%u cpus=%u requested_workers=%u created_workers=%u started_workers=%u completed_workers=%u cancelled_workers=%u cleanup_count=%u retired_workers=%u stable_absence=%u free_inflight=%llu begin_ns=%llu end_ns=%llu status=%s reason=%s\n",
        argv[1], recorder, g_cpu_count, requested, created, started, completed, cancelled,
        cleaned, quiescence.handles_gone, quiescence.stable_passes,
        (unsigned long long)quiescence.free_inflight, (unsigned long long)begin,
        (unsigned long long)end, ok ? "PASS" : "FAIL", reason);
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
    retired = retired && recorder_released;
#endif
    if (retired) __atomic_store_n(&g_busy, 0, __ATOMIC_RELEASE);
    return ok && !g_record_errors ? 0 : 1;
}
