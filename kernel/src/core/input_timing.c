/* One bounded keyboard acquisition per boot. A token travels in the laboratory
 * event itself. Both queues transfer the observation with their normal locks.
 * A missing dequeue, a duplicate edge or a full array invalidates the run. */
#ifdef HOBBYOS_INPUT_TIMING
#include "input_timing.h"
#include "input_intervals.h"
#include "input_queue.h"
#include "clocksource.h"
#include "interrupt_vectors.h"
#include "scheduler.h"
#include "clock.h"
#include "../drivers/timer.h"
#include "../memory/kernel_tlb.h"
#include "../memory/paging_private.h"
#include "../drivers/keyboard.h"
#include "../drivers/serial.h"
#include "../libc/string.h"
#include "../shell/commands/cmd_taskman.h"

enum { MAX_KEYS = 160, MAX_POSTS = 768 };
enum { ORIGIN, SERVICE, DECODE, TRANSLATED, FIRST_QUEUE, SECOND_QUEUE = FIRST_QUEUE + 3,
       DRAW = SECOND_QUEUE + 3, PRESENT, STAGES };
typedef struct {
    input_stamp_t start, service;
    uint64_t reason;
} work_t;
typedef struct {
    uint64_t sequence, wake, task, generation;
} queue_visit_t;
typedef struct {
    uint64_t token, source, controller, slot, generation;
    uint64_t type, value, usage, repeated, cause, service, glyphs;
    queue_visit_t queue[2];
    input_stamp_t stamp[STAGES];
} key_row_t;
typedef struct {
    uint64_t version, level, modal, poll, source, epoch, begin, end;
    uint64_t seen, presented, errors, posted, coalesced, closed;
    uint64_t maintenance_count, maintenance_task;
    keyboard_diagnostics_t before, after;
    key_row_t row[MAX_KEYS];
} key_trace_t;
_Static_assert(sizeof(key_row_t)==44*8 && sizeof(key_trace_t)==(42+44*MAX_KEYS)*8,
               "input telemetry layout");

static key_trace_t g_input_timing;
static uint32_t recording;
static uint32_t running, stop_requested;
static uint32_t measurements_sealed;
/* Kernel-owned, permanently mapped WB storage. No alias or DMA transition.
 * Failed requests never cause this range to be released or recycled. */
static volatile uint64_t maintenance_page[512] __attribute__((aligned(4096)));
static uint64_t drawing;
static work_t posts[MAX_POSTS];
static uint64_t servicing[XHCI_CONTROLLER_LIMIT];

static bool enabled(void)
{
    return __atomic_load_n(&recording, __ATOMIC_ACQUIRE) == 1;
}

static void fail(void)
{
    __atomic_fetch_add(&g_input_timing.errors, 1, __ATOMIC_RELAXED);
}

input_stamp_t input_timing_now(void)
{
    input_stamp_t value = {0};
    if (enabled()) {
        uint32_t slot;
        if (!input_intervals_stamp(&value.ns, &slot)) fail();
        else value.cpu = slot;
    }
    return value;
}

bool input_timing_poll_only(void)
{
    return enabled() && g_input_timing.poll;
}

/* Keep the notification index and the device generation in one mailbox.
 * A worker can be preempted after taking the word. A new post must never
 * replace that worker's observation or lose its own. A drain can include
 * multiple TRBs. Its first notification does not identify the MSI's TRB. */
bool input_timing_post(uint64_t *pending, uint64_t binding, unsigned cause, input_stamp_t start)
{
    uint64_t id = 0;
    if (start.ns && enabled()) {
        if ((cause != INPUT_USB_IRQ && cause != INPUT_USB_POLL) ||
            (g_input_timing.poll && cause != INPUT_USB_POLL)) {
            fail();
        } else {
            uint64_t i = __atomic_fetch_add(&g_input_timing.posted, 1, __ATOMIC_RELAXED);
            if (i >= MAX_POSTS) fail();
            else {
                posts[i] = (work_t){.start=start, .reason=cause};
                id = i+1;
            }
        }
    }
    uint64_t prior = 0, ticket = (id << 32) | binding;
    if (__atomic_compare_exchange_n(pending, &prior, ticket, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return true;
    /* Same binding: the existing permit and first notification suffice.
     * Otherwise preserve the normal generation replacement, including the
     * possible intervening take. No retry loop in interrupt context. */
    if ((uint32_t)prior != binding)
        prior = __atomic_exchange_n(pending, ticket, __ATOMIC_ACQ_REL);
    if (prior && id) __atomic_fetch_add(&g_input_timing.coalesced, 1, __ATOMIC_RELAXED);
    return !prior;
}

void input_timing_deferred(unsigned hc, uint64_t ticket)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return;
    uint64_t id = ticket >> 32;
    if (id > MAX_POSTS) { fail(); id = 0; }
    if (id && g_input_timing.level) posts[id-1].service = input_timing_now();
    __atomic_store_n(&servicing[hc], id, __ATOMIC_RELEASE);
}

void input_timing_key(input_event_t *event, input_stamp_t decoded, input_stamp_t irq)
{
    if (!enabled() || (event->type == INPUT_EVENT_CHAR &&
                       (event->value == '\n' || event->value == 27))) return;
    if ((event->source != INPUT_SOURCE_PS2 && event->source != INPUT_SOURCE_USB) ||
        event->timing || (g_input_timing.level && !decoded.ns)) { fail(); return; }
    uint64_t i = __atomic_fetch_add(&g_input_timing.seen, 1, __ATOMIC_RELAXED);
    if (i >= MAX_KEYS) { fail(); return; }
    event->timing = i+1;
    key_row_t *r = &g_input_timing.row[i];
    *r = (key_row_t){.token=i+1, .source=event->source, .controller=event->controller,
        .slot=event->slot, .generation=event->generation, .type=event->type,
        .value=event->value, .usage=event->usage, .repeated=event->repeated};
    if (event->source == INPUT_SOURCE_USB && !event->repeated) {
        if (event->controller >= XHCI_CONTROLLER_LIMIT) { fail(); return; }
        uint64_t id = __atomic_load_n(&servicing[event->controller], __ATOMIC_ACQUIRE);
        if (!id || id > MAX_POSTS) { fail(); return; }
        work_t *work = &posts[id-1];
        r->service = id;
        r->cause = work->reason;
        r->stamp[ORIGIN] = work->start;
        r->stamp[SERVICE] = work->service;
    } else {
        if (!irq.ns) { fail(); return; }
        r->cause = event->repeated && event->source == INPUT_SOURCE_USB ?
                   INPUT_USB_REPEAT : INPUT_PS2_IRQ;
        r->stamp[ORIGIN] = irq;
    }
    if (g_input_timing.level) {
        r->stamp[DECODE] = decoded;
        r->stamp[TRANSLATED] = input_timing_now();
    }
}

static key_row_t *lookup(input_event_t k)
{
    if (!k.timing || !enabled()) return NULL;
    if (k.timing > MAX_KEYS) { fail(); return NULL; }
    key_row_t *r = &g_input_timing.row[k.timing-1];
    if (r->token != k.timing || r->generation != k.generation || r->source != k.source ||
        r->controller != k.controller || r->slot != k.slot || r->value != k.value ||
        r->usage != k.usage || r->type != k.type || r->repeated != k.repeated || k.modifiers) {
        fail();
        return NULL;
    }
    return r;
}

void input_timing_queue(input_event_t key, unsigned destination, unsigned action,
                        uint64_t sequence, bool woke)
{
    key_row_t *r = lookup(key);
    if (!r || !g_input_timing.level) return;
    bool second = destination != INPUT_DEST_KEYBOARD_FIFO;
    unsigned step = (second ? SECOND_QUEUE : FIRST_QUEUE) + action;
    queue_visit_t *v = &r->queue[second];
    if ((second && destination != (g_input_timing.modal ? INPUT_DEST_MODAL : INPUT_DEST_DEFAULT)) ||
        action > INPUT_TAKE || !sequence || r->stamp[step].ns || !r->stamp[step-1].ns ||
        (action && sequence != v->sequence)) { fail(); return; }
    r->stamp[step] = input_timing_now();
    if (action == INPUT_ADMIT) v->sequence = sequence;
    if (action == INPUT_WAKE) v->wake = woke;
    if (action == INPUT_TAKE) {
        /* The queue lock still excludes local preemption. Identify the
         * actual consumer, even when no wake was needed to run it. */
        scheduler_local_accounting_sample_t s;
        if (!scheduler_local_accounting_sample(&s)) { fail(); return; }
        v->task = s.task.id;
        v->generation = s.task.lifecycle_generation;
    }
}

void input_timing_begin_draw(input_event_t key)
{
    key_row_t *r = lookup(key);
    if (!r) return;
    /* The consumer must have dequeued this exact event before drawing.
     * Edges-only measurements intentionally leave intermediate stamps empty. */
    uint64_t idle = 0;
    if (key.timing != g_input_timing.presented + 1 ||
        (g_input_timing.level && !r->stamp[SECOND_QUEUE + INPUT_TAKE].ns) ||
        !__atomic_compare_exchange_n(&drawing, &idle, key.timing, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) { fail(); return; }
    if (g_input_timing.level) r->stamp[DRAW] = input_timing_now();
}

/* Called with the console locked after the glyph stores. Ignore output
 * from a different task while the command line is preempted. */
void input_timing_glyph(void)
{
    uint64_t id = __atomic_load_n(&drawing, __ATOMIC_ACQUIRE);
    if (!id || !g_input_timing.level) return;
    key_row_t *r = &g_input_timing.row[id-1];
    scheduler_local_accounting_sample_t s;
    if (scheduler_local_accounting_sample(&s) && s.task.id == r->queue[1].task &&
        s.task.lifecycle_generation == r->queue[1].generation) ++r->glyphs;
}

void input_timing_present(input_event_t key)
{
    key_row_t *r = lookup(key);
    if (!r) return;
    /* Batch completion bounds the last framebuffer store. This is not a
     * physical scanout timestamp. */
    __asm__ volatile("sfence" ::: "memory");
    input_stamp_t end = input_timing_now();
    uint64_t id = key.timing;
    if (!__atomic_compare_exchange_n(&drawing, &id, 0, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED) ||
        (g_input_timing.level && !r->glyphs) || !end.ns) { fail(); return; }
    r->stamp[PRESENT] = end;
    ++g_input_timing.presented;
}

static void maintain(void *unused)
{
    (void)unused;
    const uint64_t start = clock_monotonic_ns();
    const uint64_t address = (uintptr_t)maintenance_page;
    uint64_t physical = 0;
    bool ok = paging_query_range(address, sizeof(maintenance_page), &physical);
    uint64_t completed = 0;
    /* The range never changes ownership. Exercise the actual translation
     * and cache request protocols, including every participant's ACK. */
    while (ok && !__atomic_load_n(&stop_requested, __ATOMIC_ACQUIRE)) {
        if (clock_monotonic_ns() - start > UINT64_C(10000000000)) { ok = false; break; }
        uint64_t marker = ++completed ^ UINT64_C(0x8c3570bbdf0237a4);
        for (unsigned n=0; n<512; n++) maintenance_page[n] = marker ^ n;
        ok = kernel_mapping_invalidate(address, sizeof(maintenance_page)).status == CPU_REQUEST_OK &&
             kernel_cache_range(address, sizeof(maintenance_page), physical).status == CPU_REQUEST_OK;
        if (!ok) break;
        for (unsigned n=0; n<512; n++) if (maintenance_page[n] != (marker ^ n)) ok = false;
        if (ok) timer_sleep(5);
    }
    if (!ok || !completed) fail();
    g_input_timing.maintenance_count = completed;
    __atomic_store_n(&running, 0, __ATOMIC_RELEASE);
    /* Keep stack retirement out of the closing interval. */
    while (!__atomic_load_n(&measurements_sealed, __ATOMIC_ACQUIRE) &&
        clock_monotonic_ns() - start < UINT64_C(12000000000)) {
        timer_sleep(1);
    }
}

void input_timing_finish(void)
{
    if (!enabled()) return;
    key_trace_t *t = &g_input_timing;
    t->end = input_timing_now().ns;
    __atomic_store_n(&recording, 2, __ATOMIC_RELEASE);
    if (!keyboard_diagnostics_snapshot(&t->after) || !t->seen ||
        t->seen != t->presented || t->epoch != clocksource_epoch() ||
        clocksource_current() != CLOCKSOURCE_KVM) fail();
    __atomic_store_n(&stop_requested, 1, __ATOMIC_RELEASE);
    uint64_t start = clock_monotonic_ns();
    while (__atomic_load_n(&running, __ATOMIC_ACQUIRE)) {
        if (clock_monotonic_ns() - start >= UINT64_C(1000000000)) { fail(); break; }
        timer_sleep(1);
    }
    if (t->level == 2 && !input_intervals_stop()) fail();
    __atomic_store_n(&measurements_sealed, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&t->closed, 1, __ATOMIC_RELEASE);
    serial_write_all(t->errors ? "[KEY_TIMING] FAIL\n" : "[KEY_TIMING] COMPLETE\n");
}

int input_timing_command(int argc, char **argv)
{
    if (argc != 4 || __atomic_load_n(&recording, __ATOMIC_ACQUIRE)) return 1;
    if (clocksource_current() != CLOCKSOURCE_KVM) {
        serial_write_all("[KEY_TIMING] START_REFUSED cause=provider\n");
        return 1;
    }
    key_trace_t *t = &g_input_timing;
    t->modal = !strcmp(argv[2],"monitor");
    t->poll = !strcmp(argv[2],"poll");
    bool load = !strcmp(argv[2],"maintenance");
    if (!t->modal && !t->poll && !load && strcmp(argv[2],"shell")) return 1;
    if (!strcmp(argv[3],"full")) t->level = 2;
    else if (!strcmp(argv[3],"keys")) t->level = 1;
    else if (strcmp(argv[3],"edges")) return 1;
    t->version = 1;
    t->source = clocksource_current();
    t->epoch = clocksource_epoch();
    if (!keyboard_diagnostics_snapshot(&t->before) ||
        (t->level == 2 && !input_intervals_start())) {
        serial_write_all("[KEY_TIMING] START_REFUSED cause=");
        serial_write_all(input_intervals_start_error());
        serial_write_all("\n");
        return 1;
    }
    __atomic_store_n(&recording, 1, __ATOMIC_RELEASE);
    t->begin = input_timing_now().ns;
    if (load) {
        __atomic_store_n(&running, 1, __ATOMIC_RELEASE);
        task_handle_t worker;
        if (!thread_create_named_with_class_flags_handle(maintain, NULL, TASK_CLASS_NORMAL,
                "timing-maintain", TASK_FLAG_SYSTEM | TASK_FLAG_KILL_PROTECTED, &worker)) {
            __atomic_store_n(&running, 0, __ATOMIC_RELEASE);
            fail();
            input_timing_finish();
            return 1;
        }
        t->maintenance_task = worker.id;
    }
    serial_write_all("[KEY_TIMING] READY\n");
    if (!t->modal) return 0;
    char *args[] = {"taskman", "50"};
    int result = cmd_taskman(2, args);
    if (enabled()) { fail(); input_timing_finish(); }
    return result;
}
#endif
