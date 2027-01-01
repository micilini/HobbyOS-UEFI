/* Exercise the real HID and Set 1 decoders, FIFO, router, destination queue and
 * display observer. The host supplies ports, clock, wake result, task identity
 * and glyph callbacks. There is no guest or display latency claim here. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef TIMING_UNIT
#define TIMING_UNIT "input_timing.c"
#endif
#ifndef QUEUE_UNIT
#define QUEUE_UNIT "input_queue.c"
#endif
#ifndef KEYBOARD_UNIT
#define KEYBOARD_UNIT "keyboard.c"
#endif
#include TIMING_UNIT
#include QUEUE_UNIT
#include "input_router.c"
#include "io.h"
static uint8_t test_port(uint16_t port);
#define inb test_port
#include KEYBOARD_UNIT
#undef inb

#define CHECK(condition, why) do { if (!(condition)) { \
    fprintf(stderr, "TIMING_FAIL %s\n", why); exit(1); } } while (0)
#define TRACE g_input_timing
static unsigned locks, wakes, slot, starts, stops, incoming;
static uint64_t ticks = 1000, epoch = 2;
static bool no_clock, no_consumer, no_start, no_stop;
static char output[512];
static uint64_t generation[2], pending[2];
static task_handle_t actor;
static const task_handle_t worker = {.id=7, .lifecycle_generation=UINT64_C(0x1000000007)};
static const task_handle_t consumer = {.id=8, .lifecycle_generation=UINT64_C(0x2000000008)};

void spinlock_init(spinlock_t *lock) { lock->word = 0; }
irq_flags_t spin_lock_irqsave(spinlock_t *lock)
{
    CHECK(!lock->word, "recursion");
    return lock->word = ++locks;
}
void spin_unlock_irqrestore(spinlock_t *lock, irq_flags_t flags)
{
    CHECK(locks && lock->word == locks && flags == locks, "unlock");
    lock->word = 0;
    --locks;
}
void kpanic(const char *m) { fprintf(stderr, "%s\n", m); abort(); }
void serial_write_all(const char *s)
{
    CHECK(strlen(output) + strlen(s) < sizeof(output), "serial");
    strcat(output, s);
}
void serial_write_hex64_all(uint64_t n) { (void)n; abort(); }
void serial_putc_all(char c) { (void)c; abort(); }
bool scheduler_local_accounting_sample(scheduler_local_accounting_sample_t *s)
{
    if (no_consumer) return false;
    s->task = actor;
    return true;
}
scheduler_wake_status_t scheduler_wake_one_waiter(wait_queue_t *w, task_wait_kind_t kind,
                                                 uintptr_t object, task_wake_reason_t reason)
{
    input_queue_t *q = (input_queue_t *)object;
    CHECK(q->lock.word && w == &q->waiters && kind == TASK_WAIT_INPUT_QUEUE &&
          reason == TASK_WAKE_SIGNAL, "waiter");
    ++wakes;
    return q == &g_keyboard_queue ? SCHED_WAKE_WON : SCHED_WAKE_NO_MATCH;
}
clocksource_id_t clocksource_current(void) { return CLOCKSOURCE_KVM; }
uint64_t clocksource_epoch(void) { return epoch; }
bool input_intervals_start(void) { ++starts; return !no_start; }
const char *input_intervals_start_error(void) { return "calibration-cpu"; }
bool input_intervals_stop(void) { ++stops; return !no_stop; }
bool input_intervals_stamp(uint64_t *ns, uint32_t *cpu)
{
    if (no_clock) return false;
    *ns = ++ticks;
    *cpu = slot;
    return true;
}
uint64_t clock_monotonic_ns(void) { return ++ticks; }
bool thread_create_named_with_class_flags_handle(void (*entry)(void *), void *arg,
    int task_class, const char *name, uint32_t flags, task_handle_t *out)
{
    CHECK(entry == maintain && !arg && task_class == TASK_CLASS_NORMAL &&
          !strcmp(name, "timing-maintain") && (flags & TASK_FLAG_SYSTEM) && out, "create");
    return false;
}
void timer_sleep(uint64_t n) { (void)n; abort(); }
bool paging_query_range(uint64_t va, size_t len, uint64_t *out)
{ (void)va; (void)len; (void)out; abort(); }
cpu_request_result_t kernel_mapping_invalidate(uint64_t a, uint64_t b)
{ (void)a; (void)b; abort(); }
cpu_request_result_t kernel_cache_range(uint64_t a, uint64_t b, uint64_t c)
{ (void)a; (void)b; (void)c; abort(); }
static uint8_t test_port(uint16_t port)
{
    if (port == PS2_STATUS_PORT) return !!incoming;
    CHECK(port == PS2_DATA_PORT && incoming, "PS2_port");
    uint8_t raw = incoming;
    incoming = 0;
    return raw;
}

static int start(char *kind, char *level)
{
    char *args[] = {"taskmantest", "timing", kind, level};
    return input_timing_command(4, args);
}
static void ps2(unsigned raw)
{
    slot = 0;
    incoming = raw;
    keyboard_handle_interrupt();
    CHECK(!incoming, "PS2_receive");
}
static void report(unsigned hc, unsigned a, unsigned b, uint64_t now)
{
    uint8_t data[8] = {0, 0, a, b};
    slot = 1;
    CHECK(keyboard_usb_report(hc, 1, generation[hc], data, now), "report");
}
static bool post_binding(unsigned hc, uint32_t binding, unsigned cause)
{
    slot = 0;
    return input_timing_post(&pending[hc], binding, cause, input_timing_now());
}
static bool notify(unsigned hc, unsigned cause)
{
    return post_binding(hc, hc+1, cause);
}
static uint64_t take(unsigned hc)
{
    return __atomic_exchange_n(&pending[hc], 0, __ATOMIC_ACQ_REL);
}
static input_event_t transfer(void)
{
    actor = worker;
    slot = 2;
    input_queue_entry_t e, pop;
    CHECK(input_queue_try_pop_entry(&g_keyboard_queue, &e) == INPUT_QUEUE_POP_OK &&
          e.destination == INPUT_DEST_KEYBOARD_FIFO && e.event.timing, "FIFO");
    input_router_dispatch_event(e.event);
    actor = consumer;
    slot = 3;
    input_queue_t *q = TRACE.modal ? &g_modal_queue : &g_default_queue;
    CHECK(input_queue_try_pop_entry(q, &pop) == INPUT_QUEUE_POP_OK &&
          !memcmp(&e.event, &pop.event, sizeof(e.event)), "destination");
    return pop.event;
}

static void draw(input_event_t event)
{
    key_row_t *r = &TRACE.row[event.timing-1];
    input_timing_begin_draw(event);
    actor.id += UINT64_C(1) << 32;
    input_timing_glyph();
    actor = consumer;
    actor.lifecycle_generation += UINT64_C(1) << 32;
    input_timing_glyph();
    actor = consumer;
    CHECK(!r->glyphs, "foreign_glyph");
    input_timing_glyph();
    input_timing_glyph();
    input_timing_present(event);
    input_timing_glyph();
    CHECK(r->glyphs == (TRACE.level ? 2u : 0u), "glyphs");
    CHECK(!drawing && !TRACE.errors && TRACE.presented == event.timing, "presentation");
}

static void verify(input_event_t e, unsigned index, unsigned cause, unsigned service,
                   unsigned value, unsigned repeat)
{
    key_row_t *r = &TRACE.row[index-1];
    CHECK(e.timing == index && r->token == index && r->cause == cause &&
          r->service == service && r->value == value && r->repeated == repeat, "source");
    CHECK(r->stamp[ORIGIN].ns && r->stamp[PRESENT].ns > r->stamp[ORIGIN].ns, "endpoints");
    if (!TRACE.level) {
        for (unsigned i = SERVICE; i < PRESENT; ++i) CHECK(!r->stamp[i].ns, "edges_only");
        CHECK(!r->queue[0].sequence && !r->queue[1].sequence, "edge_sequence");
        return;
    }
    for (unsigned i=0; i<2; ++i) {
        queue_visit_t *v = &r->queue[i];
        task_handle_t t = i ? consumer : worker;
        CHECK(v->sequence == (i ? UINT64_C(0x100000000)+index : index) &&
              v->wake == !i, "sequence");
        CHECK(v->task == t.id && v->generation == t.lifecycle_generation, "owner");
    }
    CHECK(r->stamp[FIRST_QUEUE+2].cpu == 2 && r->stamp[SECOND_QUEUE+2].cpu == 3,
          "consumer_cpu");
    uint64_t prior = r->stamp[ORIGIN].ns;
    for (unsigned i = SERVICE; i < STAGES; ++i) {
        if (i == SERVICE && !service) { CHECK(!r->stamp[i].ns, "borrowed_service"); continue; }
        CHECK(r->stamp[i].ns >= prior &&
              (r->stamp[i].ns > prior || (i == DECODE && cause == INPUT_USB_REPEAT)),
              "chronology");
        prior = r->stamp[i].ns;
    }
}

static void finish(unsigned count)
{
    input_timing_finish();
    input_timing_finish();
    CHECK(TRACE.seen == count && TRACE.presented == count && TRACE.closed && !TRACE.errors &&
          TRACE.end > TRACE.begin && TRACE.end >= TRACE.row[count-1].stamp[PRESENT].ns,
          "closed");
    CHECK(!strcmp(output, "[KEY_TIMING] READY\n[KEY_TIMING] COMPLETE\n") &&
          !enabled() && !input_timing_poll_only() && !input_timing_now().ns &&
          starts == (TRACE.level == 2) && starts == stops, "completion");
    input_queue_t *q = TRACE.modal ? &g_modal_queue : &g_default_queue;
    CHECK(g_keyboard_queue.pushes == count && g_keyboard_queue.pops == count &&
          !g_keyboard_queue.count && !g_keyboard_queue.drops && q->pushes == count &&
          q->pops == count && !q->count && !q->drops && wakes == count*2, "loss");
}

static void usb(bool poll, bool edge)
{
    CHECK(!start(poll ? "poll" : "shell", edge ? "edges" : "full") &&
          input_timing_poll_only() == poll, "arm");
    unsigned cause = poll ? INPUT_USB_POLL : INPUT_USB_IRQ;
    CHECK(notify(0, cause) && notify(1, cause) && !notify(0, INPUT_USB_POLL), "wake");
    slot = 1;
    input_timing_deferred(0, take(0));
    input_timing_deferred(1, take(1));
    report(0, 4, 5, 10);
    report(1, 6, 0, 20);
    input_timing_deferred(0, 0);
    input_timing_deferred(1, 0);
    CHECK(TRACE.posted == 3 && TRACE.coalesced == 1 &&
          TRACE.row[0].stamp[ORIGIN].ns == posts[0].start.ns &&
          TRACE.row[1].stamp[ORIGIN].ns == posts[0].start.ns &&
          TRACE.row[2].stamp[ORIGIN].ns == posts[1].start.ns, "coalescing");
    keyboard_usb_repeat(0, 509);
    CHECK(TRACE.seen == 3, "early_repeat");
    keyboard_usb_repeat(0, 510);
    keyboard_usb_repeat(0, 511);
    report(0, 0, 0, 520);
    keyboard_usb_repeat(0, 800);
    CHECK(TRACE.seen == 4, "repeat");
    for (unsigned i=1; i<=4; ++i) {
        input_event_t event = transfer();
        draw(event);
        verify(event, i, i == 4 ? INPUT_USB_REPEAT : cause, i == 4 ? 0 : i == 3 ? 2 : 1,
               i == 4 ? 'b' : 'a'+i-1, i == 4);
    }
    finish(4);
    CHECK(TRACE.after.usb_events == 4 && TRACE.after.usb_repeats == 1 &&
          !TRACE.after.usb_drops, "USB_totals");
}

/* A is already private to the worker when B is posted to the same controller.
 * The origin and service of both keys must survive that intervening post. */
static void taken(void)
{
    CHECK(!start("shell", "keys"), "arm");
    CHECK(notify(0, INPUT_USB_IRQ), "wake_a");
    uint64_t a = take(0);
    CHECK(a == UINT64_C(0x100000001) && notify(0, INPUT_USB_POLL), "wake_b");
    slot = 1;
    input_timing_deferred(0, a);
    CHECK(servicing[0] == 1 && posts[0].service.ns > posts[1].start.ns &&
          posts[1].start.ns > posts[0].start.ns && !posts[1].service.ns, "taken_a");
    report(0, 4, 0, 10);
    input_timing_deferred(0, 0);
    uint64_t b = take(0);
    CHECK(!servicing[0] && b == UINT64_C(0x200000001) && !take(0), "pending_b");
    input_timing_deferred(0, b);
    CHECK(servicing[0] == 2 && posts[1].service.ns > posts[0].service.ns, "taken_b");
    report(0, 5, 0, 20);
    input_timing_deferred(0, 0);
    CHECK(!servicing[0] && TRACE.posted == 2 && !TRACE.coalesced, "consumed");
    for (unsigned i=0; i<2; ++i) {
        input_event_t e = transfer();
        draw(e);
        verify(e, i+1, i ? INPUT_USB_POLL : INPUT_USB_IRQ, i+1, 'a'+i, 0);
        CHECK(TRACE.row[i].stamp[ORIGIN].ns == posts[i].start.ns &&
              TRACE.row[i].stamp[SERVICE].ns == posts[i].service.ns, "ticket_stamps");
    }
    finish(2);
}

/* A changed controller binding replaces the entire word but reuses the wake.
 * An unchanged one keeps its first cause, including at the unsigned limit. */
static void rebind(void)
{
    CHECK(!start("shell", "keys"), "arm");
    CHECK(notify(0, INPUT_USB_IRQ) && !notify(0, INPUT_USB_POLL) &&
          pending[0] == UINT64_C(0x100000001), "same_binding");
    CHECK(!post_binding(0, UINT32_MAX, INPUT_USB_POLL) &&
          pending[0] == UINT64_C(0x3ffffffff), "replace_binding");
    CHECK(!post_binding(0, UINT32_MAX, INPUT_USB_IRQ), "extra_wake");
    uint64_t ticket = take(0);
    CHECK(ticket == UINT64_C(0x3ffffffff), "max_binding");
    slot = 1;
    input_timing_deferred(0, ticket);
    report(0, 4, 0, 10);
    input_timing_deferred(0, 0);
    CHECK(post_binding(0, UINT32_MAX, INPUT_USB_IRQ) && !notify(0, INPUT_USB_IRQ),
          "wake_after_take");
    ticket = take(0);
    CHECK(ticket == UINT64_C(0x600000001) && !take(0), "new_binding");
    slot = 1;
    input_timing_deferred(0, ticket);
    report(0, 5, 0, 20);
    input_timing_deferred(0, 0);
    CHECK(TRACE.posted == 6 && TRACE.coalesced == 4, "binding_counts");
    for (unsigned i=0; i<6; ++i)
        CHECK(!!posts[i].service.ns == (i == 2 || i == 5), "stale_service");
    for (unsigned i=0; i<2; ++i) {
        input_event_t e = transfer();
        draw(e);
        verify(e, i+1, i ? INPUT_USB_IRQ : INPUT_USB_POLL, (i+1)*3, 'a'+i, 0);
    }
    finish(2);
}

static void untimed(void)
{
    CHECK(post_binding(0, UINT32_MAX, INPUT_USB_IRQ) && pending[0] == UINT32_MAX &&
          !TRACE.posted && !TRACE.errors, "inactive_binding");
    CHECK(!start("shell", "keys"), "arm");
    CHECK(!post_binding(0, UINT32_MAX, INPUT_USB_POLL) && take(0) == UINT32_MAX &&
          TRACE.posted == 1 && TRACE.coalesced == 1, "untimed_first");
    CHECK(notify(0, INPUT_USB_IRQ), "wake");
    input_stamp_t before_close = input_timing_now();
    slot = 1;
    input_timing_deferred(0, take(0));
    report(0, 4, 0, 10);
    input_timing_deferred(0, 0);
    input_event_t e = transfer();
    draw(e);
    verify(e, 1, INPUT_USB_IRQ, 2, 'a', 0);
    finish(1);
    CHECK(input_timing_post(&pending[0], 1, INPUT_USB_IRQ, before_close) &&
          take(0) == 1 && TRACE.posted == 2 && !TRACE.errors, "closed_binding");
}

static void ps2_keys(bool burst)
{
    CHECK(!start("shell", "keys"), "arm");
    unsigned n = burst ? MAX_KEYS : 2;
    for (unsigned i=0; i<n; ++i) {
        ps2(0x1e);
        input_event_t event = transfer();
        draw(event);
        verify(event, i+1, INPUT_PS2_IRQ, 0, 'a', !!i);
    }
    ps2(0x9e);
    finish(n);
    CHECK(TRACE.after.ps2_events == n && TRACE.after.ps2_repeats == n-1 &&
          !TRACE.after.ps2_drops, "PS2_totals");
}

int cmd_taskman(int argc, char **argv)
{
    CHECK(argc == 2 && !strcmp(argv[0], "taskman") && !strcmp(argv[1], "50") &&
          TRACE.modal && input_router_begin_modal(NULL), "modal");
    CHECK(notify(0, INPUT_USB_IRQ), "wake");
    slot = 1;
    input_timing_deferred(0, take(0));
    report(0, 0x51, 0, 0);
    input_timing_deferred(0, 0);
    input_event_t e = transfer();
    draw(e);
    verify(e, 1, INPUT_USB_IRQ, 1, KEY_SPECIAL_DOWN, 0);
    finish(1);
    return 0;
}
static void command(void)
{
    CHECK(!input_timing_now().ns && !input_timing_poll_only(), "inactive");
    CHECK(start("malformed", "keys") && start("shell", "malformed") &&
          input_timing_command(0, NULL), "unexpected_command");
    no_start = true;
    CHECK(start("shell", "full") && !enabled() &&
          !strcmp(output, "[KEY_TIMING] START_REFUSED cause=calibration-cpu\n"), "start_refusal");
}
static void stale(void)
{
    CHECK(!start("shell", "keys"), "arm");
    CHECK(notify(0, INPUT_USB_IRQ), "wake");
    input_timing_deferred(0, take(0));
    report(0, 4, 0, 10);
    input_timing_deferred(0, 0);
    CHECK(keyboard_usb_detach(0, 1, generation[0]) &&
          keyboard_usb_attach(0, 1) != generation[0], "reattach");
    input_event_t e;
    CHECK(input_queue_try_pop(&g_keyboard_queue, &e) == INPUT_QUEUE_POP_EMPTY &&
          g_keyboard_queue.stale_pops == 1 && !TRACE.row[0].stamp[FIRST_QUEUE+INPUT_TAKE].ns,
          "stale");
    input_timing_finish();
    CHECK(TRACE.errors && TRACE.closed && !TRACE.presented, "lost");
}

static void identity(void)
{
    CHECK(!start("shell", "keys"), "arm");
    CHECK(notify(0, INPUT_USB_IRQ), "wake");
    input_timing_deferred(0, take(0));
    report(0, 4, 0, 10);
    input_timing_deferred(0, 0);
    input_event_t original = transfer();
#define CHANGE(field, amount) do { \
    input_event_t altered = original; \
    altered.field ^= (amount); \
    uint64_t errors = TRACE.errors; \
    input_timing_begin_draw(altered); \
    CHECK(TRACE.errors == errors+1 && !drawing && !TRACE.row[0].stamp[DRAW].ns, #field); \
} while (0)
    CHANGE(generation, UINT64_C(1) << 32);
    CHANGE(type, 1);
    CHANGE(usage, 1);
    CHANGE(controller, 1);
    CHANGE(slot, 1);
    CHANGE(repeated, 1);
    CHANGE(source, 3);
    CHANGE(value, 1);
    CHANGE(modifiers, 1);
    CHANGE(timing, 2);
    CHANGE(timing, UINT64_C(1) << 32);
#undef CHANGE
    CHECK(TRACE.errors == 11 && !TRACE.presented, "identity_count");
}
static void missing(const char *kind)
{
    CHECK(!start("shell", "keys"), "arm");
    input_event_t e = {.type=INPUT_EVENT_CHAR, .value='a', .source=INPUT_SOURCE_PS2,
                       .generation=1, .usage=4};
    input_stamp_t t = input_timing_now();
    input_timing_key(&e, t, t);
    if (!strcmp(kind,"skip-fifo"))
        input_timing_queue(e, INPUT_DEST_DEFAULT, INPUT_ADMIT, 11, false);
    else if (!strcmp(kind,"skip-take"))
        input_timing_begin_draw(e);
    else if (!strcmp(kind,"bad-action"))
        input_timing_queue(e, INPUT_DEST_KEYBOARD_FIFO, UINT32_MAX, 1, false);
    else {
        input_timing_queue(e, INPUT_DEST_KEYBOARD_FIFO, INPUT_ADMIT, 1, false);
        if (!strcmp(kind,"skip-wake"))
            input_timing_queue(e, INPUT_DEST_KEYBOARD_FIFO, INPUT_TAKE, 1, false);
        else if (!strcmp(kind,"bad-sequence"))
            input_timing_queue(e, INPUT_DEST_KEYBOARD_FIFO, INPUT_WAKE,
                               UINT64_C(0x100000001), true);
        else if (!strcmp(kind,"duplicate"))
            input_timing_queue(e, INPUT_DEST_KEYBOARD_FIFO, INPUT_ADMIT, 1, false);
        else if (!strcmp(kind,"wrong-queue")) {
            input_timing_queue(e, INPUT_DEST_KEYBOARD_FIFO, INPUT_WAKE, 1, true);
            actor = worker;
            input_timing_queue(e, INPUT_DEST_KEYBOARD_FIFO, INPUT_TAKE, 1, false);
            input_timing_queue(e, INPUT_DEST_MODAL, INPUT_ADMIT, 1, false);
        } else CHECK(false, "queue_case");
    }
    CHECK(TRACE.errors == 1 && !drawing && !TRACE.row[0].stamp[DRAW].ns &&
          !TRACE.row[0].stamp[SECOND_QUEUE].ns, "order");
}
static void display_fault(const char *kind)
{
    CHECK(!start("shell", "keys"), "arm");
    ps2(0x1e);
    ps2(0x30);
    input_event_t a = transfer(), b = transfer();
    if (!strcmp(kind,"out-of-order")) {
        input_timing_begin_draw(b);
        CHECK(!drawing && TRACE.errors == 1, "presentation_order");
    } else if (!strcmp(kind,"missing-draw")) {
        input_timing_present(a);
        CHECK(!TRACE.row[0].stamp[PRESENT].ns && TRACE.errors == 1, "missing_draw");
    } else {
        input_timing_begin_draw(a);
        if (!strcmp(kind,"wrong-frame")) {
            input_timing_glyph();
            input_timing_present(b);
            CHECK(drawing == a.timing && !TRACE.row[1].stamp[PRESENT].ns &&
                  TRACE.errors == 1, "wrong_frame");
        } else if (!strcmp(kind,"empty")) {
            actor = worker;
            input_timing_glyph();
            input_timing_present(a);
            CHECK(!TRACE.row[0].glyphs && !TRACE.presented && TRACE.errors == 1, "empty");
        } else if (!strcmp(kind,"redraw")) {
            input_timing_begin_draw(a);
            CHECK(drawing == a.timing && TRACE.errors == 1, "duplicate_draw");
        } else CHECK(false, "draw_case");
    }
}
static void failures(const char *kind)
{
    if (!strcmp(kind,"worker")) {
        CHECK(start("maintenance","full") && TRACE.errors && TRACE.closed &&
              !running && stops == 1, "worker_refusal");
        return;
    }
    CHECK(!start(!strcmp(kind,"poll-irq") ? "poll" : "shell", "full"), "arm");
    if (!strcmp(kind,"cause") || !strcmp(kind,"poll-irq")) {
        unsigned cause = !strcmp(kind,"cause") ? INPUT_PS2_IRQ : INPUT_USB_IRQ;
        CHECK(notify(0, cause) && TRACE.errors == 1 && !TRACE.posted && take(0) == 1,
              "cause");
        CHECK(notify(0, INPUT_USB_POLL) && !post_binding(0, UINT32_MAX, cause) &&
              take(0) == UINT32_MAX && TRACE.errors == 2 && TRACE.posted == 1,
              "unmeasured_rebind");
    } else if (!strcmp(kind,"service")) {
        CHECK(notify(1, INPUT_USB_IRQ), "wake");
        input_timing_deferred(1, take(1));
        report(0, 4, 0, 1);
        CHECK(TRACE.errors && !TRACE.row[0].service && !TRACE.row[0].stamp[ORIGIN].ns,
              "service");
    } else if (!strcmp(kind,"clock")) {
        no_clock = true;
        CHECK(notify(0, INPUT_USB_IRQ) && take(0) == 1 && TRACE.errors == 1 &&
              !TRACE.posted, "clock");
    } else if (!strcmp(kind,"invalid-ticket")) {
        CHECK(notify(0, INPUT_USB_IRQ), "wake");
        input_timing_deferred(0, take(0));
        CHECK(servicing[0] == 1, "valid_service");
        input_timing_deferred(0, ((uint64_t)(MAX_POSTS+1) << 32) | 1);
        CHECK(!servicing[0] && TRACE.errors == 1, "invalid_ticket");
    } else if (!strcmp(kind,"stamps")) {
        for (unsigned i=0; i<MAX_POSTS; ++i)
            CHECK(notify(0, INPUT_USB_IRQ) == !i, "post_wake");
        CHECK(!TRACE.errors && TRACE.coalesced == MAX_POSTS-1 &&
              TRACE.posted == MAX_POSTS && pending[0] == UINT64_C(0x100000001), "last_post");
        CHECK(!notify(0, INPUT_USB_IRQ) && TRACE.errors == 1 && TRACE.posted == MAX_POSTS+1 &&
              take(0) == UINT64_C(0x100000001), "max_posts");
        CHECK(notify(0, INPUT_USB_IRQ) && take(0) == 1 && TRACE.errors == 2 &&
              TRACE.posted == MAX_POSTS+2, "overflow_binding");
    } else if (!strcmp(kind,"capacity")) {
        for (unsigned i=0; i<MAX_KEYS; ++i) ps2(0x1e);
        CHECK(!TRACE.errors && TRACE.seen == MAX_KEYS, "last_key");
        ps2(0x1e);
        CHECK(TRACE.seen == MAX_KEYS+1 && TRACE.errors == 1 &&
              TRACE.row[MAX_KEYS-1].token == MAX_KEYS, "max_keys");
    } else if (!strcmp(kind,"consumer")) {
        ps2(0x1e);
        no_consumer = true;
        (void)transfer();
        CHECK(TRACE.errors == 2 && !TRACE.row[0].queue[0].task &&
              !TRACE.row[0].queue[1].generation, "no_consumer");
    } else if (!strcmp(kind,"loss")) {
        for (unsigned i=0; i<USB_KBD_FIFO_SIZE; ++i)
            CHECK(keyboard_test_enqueue_event(input_event_char('x')), "fill");
        ps2(0x1e);
        input_timing_finish();
        CHECK(TRACE.seen == 1 && TRACE.after.ps2_drops == 1 && TRACE.errors &&
              !TRACE.presented && !TRACE.row[0].stamp[FIRST_QUEUE].ns, "loss");
    } else {
        ps2(0x1e);
        input_event_t e = transfer();
        draw(e);
        if (!strcmp(kind,"epoch")) epoch = 3;
        else if (!strcmp(kind,"stop")) no_stop = true;
        else CHECK(false, "case");
        input_timing_finish();
        CHECK(TRACE.closed && TRACE.errors && strstr(output, "[KEY_TIMING] FAIL"), "finish");
    }
}

int main(int argc, char **argv)
{
    CHECK(argc == 2, "arguments");
    keyboard_init();
    input_router_init();
    g_default_queue.next_sequence = g_modal_queue.next_sequence = UINT64_C(0x100000001);
    for (unsigned hc=0; hc<2; ++hc) {
        g_usb_keys[hc][1].last_generation = UINT64_C(1) << 32;
        generation[hc] = keyboard_usb_attach(hc, 1);
        CHECK(generation[hc] == UINT64_C(0x100000001), "attachment");
    }
    const char *c = argv[1];
    if (!strcmp(c,"usb")) usb(false,false);
    else if (!strcmp(c,"taken")) taken();
    else if (!strcmp(c,"rebind")) rebind();
    else if (!strcmp(c,"untimed")) untimed();
    else if (!strcmp(c,"poll")) usb(true,false);
    else if (!strcmp(c,"edges")) usb(false,true);
    else if (!strcmp(c,"ps2")) ps2_keys(false);
    else if (!strcmp(c,"burst")) ps2_keys(true);
    else if (!strcmp(c,"modal")) CHECK(!start("monitor","keys"), "monitor");
    else if (!strcmp(c,"command")) command();
    else if (!strcmp(c,"stale")) stale();
    else if (!strcmp(c,"identity")) identity();
    else if (!strncmp(c,"skip-",5) || !strncmp(c,"bad-",4) ||
             !strcmp(c,"duplicate") || !strcmp(c,"wrong-queue")) missing(c);
    else if (!strcmp(c,"out-of-order") || !strcmp(c,"empty") || !strcmp(c,"wrong-frame") ||
             !strcmp(c,"redraw") || !strcmp(c,"missing-draw")) display_fault(c);
    else failures(c);
    CHECK(!locks, "locks");
    printf("PASS %s keys=%llu presented=%llu wakes=%u\n", c,
           (unsigned long long)TRACE.seen, (unsigned long long)TRACE.presented, wakes);
    return 0;
}
