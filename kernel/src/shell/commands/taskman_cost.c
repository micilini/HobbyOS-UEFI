/* Laboratory-only comparison. No printing, allocation or host readback in the
 * observer between the first key and the last presentation. */
#include "taskman_cost.h"
#include "../../core/clock.h"
#include "../../core/input_router.h"
#include "../../core/modal_session.h"
#include "../../core/spinlock.h"
#include "../../core/task_registry.h"
#include "../../drivers/serial.h"
#include "../../drivers/timer.h"
#include "../../libc/memory.h"
#include "../../libc/string.h"

enum { FRAME_LIMIT = 512, HEARTBEAT_LIMIT = 32768, KEY_COUNT = INPUT_COST_SAMPLES };
typedef struct {
    uint64_t start, collect, collected, finish, cpu_start, cpu_end;
    uint64_t live, peak, sequence, grows, jobs, stale;
    uint64_t sample_ns, next_ms;
} DisplaySample;

/* Plain 64-bit words in a fixed order for readback after the guest has
 * closed the run. Keep the test buffer separate from the measured heap. */
typedef struct {
    uint64_t modal, begin, end, shell_start, shell_end, frames, jobs, load_cpu;
    uint64_t received, completed, errors, worker, ui, shell, missed, complete;
    uint64_t input[KEY_COUNT][2];
    DisplaySample frame[FRAME_LIMIT];
    uint64_t beat[HEARTBEAT_LIMIT];
} DisplayCost;
static DisplayCost g_taskman_cost;
static input_cost_result_t keys;
static task_handle_t load_task, display_task, shell_task;
static uint32_t active, stop, bad_load, load_done;
static bool measured, opened, failed;
static uint64_t sampled, previous_sample_finish;
static input_event_t selected;
static DisplaySample current;

/* Project the local task's committed run time up to the same timestamp
 * used to bound the frame. Preemption and sleep are not charged as CPU. */
static bool stamp(task_handle_t *owner, uint64_t *at, uint64_t *cpu)
{
    scheduler_local_accounting_sample_t sample;
    irq_flags_t f = irq_save();
    bool ok = scheduler_local_accounting_sample(&sample);
    if (ok) *at = clock_monotonic_ns();
    irq_restore(f);
    if (!ok || *at < sample.last_ns ||
        *at - sample.last_ns > UINT64_MAX - sample.runtime_ns) return false;
    if (!owner->id) *owner = sample.task;
    if (owner->id != sample.task.id ||
        owner->lifecycle_generation != sample.task.lifecycle_generation) return false;
    *cpu = sample.runtime_ns + (*at - sample.last_ns);
    return true;
}

static void work(void *unused)
{
    (void)unused;
    task_handle_t task = {0};
    uint64_t start = 0, base = 0, end = 0, total = 0;
    bool ok = stamp(&task, &start, &base);
    while (ok && !__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
        uint64_t index = __atomic_load_n(&g_taskman_cost.jobs, __ATOMIC_RELAXED);
        if (index == HEARTBEAT_LIMIT || clock_monotonic_ns() - start > 40000000000ULL) {
            ok = false;
            break;
        }
        for (unsigned j = 0; j < 64; ++j) {
            size_t n = (j & 1) ? 103 : 512;
            void *ptr = kmalloc(n);
            if (!ptr) { ok = false; break; }
            memset(ptr, j, n);
            if (!heap_test_free(ptr)) { ok = false; break; }
        }
        if (!ok) break;
        g_taskman_cost.beat[index] = clock_monotonic_ns();
        __atomic_store_n(&g_taskman_cost.jobs, index + 1, __ATOMIC_RELEASE);
        timer_sleep(1);
    }
    if (!ok || !stamp(&task, &end, &total) || total < base)
        __atomic_store_n(&bad_load, 1, __ATOMIC_RELEASE);
    else g_taskman_cost.load_cpu = total - base;
    __atomic_store_n(&load_done, 1, __ATOMIC_RELEASE);
}

void taskman_cost_begin_frame(void)
{
    if (!measured) return;
    current = (DisplaySample){0};
    selected = (input_event_t){0};
    if (!stamp(&display_task, &current.start, &current.cpu_start)) failed = true;
}

void taskman_cost_collect(bool start)
{
    if (!measured) return;
    if (start) current.collect = clock_monotonic_ns();
    else current.collected = clock_monotonic_ns();
}

void taskman_cost_selection(input_event_t e)
{
    if (measured) selected = e;
}

bool taskman_cost_end_frame(const taskman_model_t *m, bool rendered,
                            uint64_t samples, uint64_t next_ms)
{
    if (!measured) return true;
    DisplayCost *c = &g_taskman_cost;
    if (rendered && selected.type == INPUT_EVENT_SPECIAL) input_cost_finish(true, selected);
    HeapTaskUsage usage;
    bool fresh = current.collect != 0;
    if (!stamp(&display_task, &current.finish, &current.cpu_end) ||
        !heap_task_usage(display_task.id, display_task.lifecycle_generation, &usage) ||
        failed || !rendered || !m || !m->count || m->allocation_failed || m->truncated ||
        !m->sample_time_ns || !next_ms || samples != sampled + fresh ||
        c->frames >= FRAME_LIMIT || !current.collected ||
        (!fresh && (!sampled || selected.type != INPUT_EVENT_SPECIAL)) ||
        __atomic_load_n(&bad_load, __ATOMIC_ACQUIRE)) {
        failed = true;
        return false;
    }
    current.jobs = __atomic_load_n(&c->jobs, __ATOMIC_ACQUIRE);
    current.live = usage.live_bytes;
    current.peak = usage.peak_bytes;
    current.sequence = heap_test_charge_sequence(display_task.id, display_task.lifecycle_generation);
    current.grows = m->reallocations;
    current.stale = m->capture_stale;
    current.sample_ns = m->sample_time_ns;
    current.next_ms = next_ms;
    if (c->frames) {
        const DisplaySample *prev = &c->frame[c->frames - 1];
        if (current.finish < prev->finish) failed = true;
        else if (fresh) {
            if (current.sample_ns <= prev->sample_ns || current.next_ms <= prev->next_ms ||
                (current.next_ms - prev->next_ms) % 50) failed = true;
            uint64_t periods = (current.finish - previous_sample_finish) / UINT64_C(50000000);
            if (periods > 1) c->missed += periods - 1;
        } else if (current.sample_ns != prev->sample_ns || current.next_ms != prev->next_ms)
            failed = true;
        const DisplaySample *first = &c->frame[0];
        if (first->live != current.live || first->peak != current.peak ||
            first->sequence != current.sequence || first->grows != current.grows)
            failed = true;
    }
    if (fresh) {
        sampled = samples;
        previous_sample_finish = current.finish;
    }
    c->frame[c->frames++] = current;
    if (c->frames == 1) {
        c->ui = display_task.id;
        opened = input_cost_begin(true);
        if (!opened) failed = true;
        else serial_write_all("[TASKMANTEST][COST_READY] open\n");
    }
    return !failed;
}

static bool absent(task_handle_t task)
{
    if (!task.id) return true;
    task_registry_reference_t reference;
    task_registry_result_t r = task_registry_get(task, &reference);
    if (r == TASK_REGISTRY_OK) {
        if (task_registry_put(&reference) != TASK_REGISTRY_OK) failed = true;
        return false;
    }
    return r == TASK_REGISTRY_NOT_FOUND || r == TASK_REGISTRY_STALE;
}

static bool finish(void)
{
    DisplayCost *c = &g_taskman_cost;
    if (!active || measured) return false;
    bool ok = stamp(&shell_task, &c->end, &c->shell_end);
    __atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
    if (!opened || !input_cost_end(&keys)) ok = false;
    uint64_t start = clock_monotonic_ns();
    for (;;) {
        scheduler_reap_zombies(0);
        if (absent(load_task) && absent(display_task) && scheduler_test_retirements_complete()) break;
        if (clock_monotonic_ns() - start >= 30000000000ULL) {
            serial_write_all("[TASKMANTEST][COST] FAIL retirement\n");
            return false;
        }
        timer_sleep(10);
    }
    ok = ok && !failed && __atomic_load_n(&load_done, __ATOMIC_ACQUIRE) &&
         !__atomic_load_n(&bad_load, __ATOMIC_ACQUIRE) && c->jobs >= KEY_COUNT &&
         c->shell_end >= c->shell_start && c->end > c->begin && c->load_cpu &&
         (c->modal ? sampled >= KEY_COUNT : !c->frames);
    c->received = keys.received;
    c->completed = keys.completed;
    c->errors = keys.errors;
    for (unsigned i = 0; i < KEY_COUNT; ++i) {
        c->input[i][0] = keys.start_ns[i];
        c->input[i][1] = keys.end_ns[i];
    }
    ok = ok && c->received == KEY_COUNT && c->completed == KEY_COUNT && !c->errors;
    c->complete = ok;
    active = 0;
    serial_write_all(ok ? "[TASKMANTEST][COST] PASS\n" : "[TASKMANTEST][COST] FAIL measurement\n");
    return ok;
}

bool taskman_cost_command(const char *mode)
{
    if (!strcmp(mode, "report")) return finish();
    bool modal = !strcmp(mode, "open");
    if ((!modal && strcmp(mode, "closed")) || active || modal_session_is_active() ||
        !taskman_test_controls_default()) return false;
    DisplayCost *c = &g_taskman_cost;
    memset(c, 0, sizeof(*c));
    memset(&keys, 0, sizeof(keys));
    load_task = display_task = shell_task = (task_handle_t){0};
    stop = bad_load = load_done = 0;
    failed = opened = false;
    sampled = previous_sample_finish = 0;
    c->modal = modal;
    if (!stamp(&shell_task, &c->begin, &c->shell_start) ||
        !thread_create_named_with_class_flags_handle(work, NULL, TASK_CLASS_NORMAL,
            "cost-load", TASK_FLAG_SYSTEM, &load_task)) return false;
    active = 1;
    c->worker = load_task.id;
    c->shell = shell_task.id;
    console_clear(CONSOLE_COLOR_HOBBYOS_BLUE);
    if (modal) {
        char *args[] = {"taskman", "50"};
        measured = true;
        int result = cmd_taskman(2, args);
        measured = false;
        if (result || !opened || input_cost_progress() != KEY_COUNT) failed = true;
    } else {
        opened = input_cost_begin(false);
        if (opened) serial_write_all("[TASKMANTEST][COST_READY] closed\n");
        else failed = true;
    }
    if (failed) return finish();
    return true;
}
