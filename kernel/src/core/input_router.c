#include "input_router.h"
#include "../shell/serial_console.h"
#include "scheduler.h"
#include "spinlock.h"
#include "panic.h"
#include "../drivers/serial.h"
#include "clock.h"
#include "timers.h"

#define INPUT_ROUTER_QUEUE_CAPACITY 128u

typedef struct {
    spinlock_t lock;
    input_route_state_t state;
    uint64_t generation, dispatch_sequence;
    uint64_t dispatched, chars, specials, invalid_events;
    uint64_t default_routed, modal_routed;
    uint64_t begin_transitions, end_transitions, transition_failures;
    uint64_t default_drained, modal_drained;
    uint64_t default_drops, modal_drops, stale_sources;
} input_router_state_t;

static input_queue_entry_t g_default_storage[INPUT_ROUTER_QUEUE_CAPACITY];
static input_queue_entry_t g_modal_storage[INPUT_ROUTER_QUEUE_CAPACITY];
static input_queue_t g_default_queue, g_modal_queue;
static input_router_state_t g_router;
static volatile uint32_t g_trace_flags;
static volatile uint32_t g_test_hook_point;
static volatile uint8_t g_test_hook_entered;
static volatile uint8_t g_test_hook_release;
static volatile uint8_t g_test_reject_next_end;
static volatile uint8_t g_test_reject_next_begin;

#ifdef HOBBYOS_INPUT_COST_ENABLED
/* One controller opens and closes the window. The producer and the consumer
 * never wait for the observer. Clock reads are outside both router locks and
 * the record update. A stale callback cannot write into a later window. */
static uint64_t g_input_cost_epoch, g_input_cost_uncontended;
static uint32_t g_input_cost_busy;
static uint32_t g_input_cost_completed;
static input_cost_result_t g_input_cost;
static input_event_t g_input_cost_event;
static bool g_input_cost_modal;

static bool input_cost_claim(void)
{
    uint32_t free = 0;
    return __atomic_compare_exchange_n(&g_input_cost_busy, &free, 1, false,
                                       __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static void input_cost_release(void)
{
    __atomic_store_n(&g_input_cost_busy, 0, __ATOMIC_RELEASE);
}

bool input_cost_begin(bool modal)
{
    uint64_t epoch = __atomic_load_n(&g_input_cost_epoch, __ATOMIC_ACQUIRE);
    if ((epoch & 1) || epoch >= UINT64_MAX - 1 || !input_cost_claim())
        return false;
    g_input_cost = (input_cost_result_t){0};
    g_input_cost_modal = modal;
    __atomic_store_n(&g_input_cost_completed, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_input_cost_uncontended, epoch + 1, __ATOMIC_RELEASE);
    input_cost_release();
    __atomic_store_n(&g_input_cost_epoch, epoch + 1, __ATOMIC_RELEASE);
    return true;
}

uint32_t input_cost_progress(void)
{
    return __atomic_load_n(&g_input_cost_completed, __ATOMIC_ACQUIRE);
}

static bool input_cost_same_source(input_event_t a, input_event_t b)
{
    return a.source == b.source && a.generation == b.generation &&
           a.controller == b.controller && a.slot == b.slot;
}

static void input_cost_observe(input_event_t event, bool finish, bool modal)
{
    uint64_t epoch = __atomic_load_n(&g_input_cost_epoch, __ATOMIC_ACQUIRE);
    if (!(epoch & 1) || event.type != INPUT_EVENT_SPECIAL ||
        (event.value != KEY_SPECIAL_UP && event.value != KEY_SPECIAL_DOWN) ||
        (event.source != INPUT_SOURCE_PS2 && event.source != INPUT_SOURCE_USB) ||
        input_cost_progress() == INPUT_COST_SAMPLES)
        return;
    uint64_t now = 0;
    bool valid = clock_monotonic_read_ns(&now) && now;
    if (!input_cost_claim()) {
        /* Invalidate only the observation that was in progress on entry.
         * A delayed producer may return after a new window was armed. */
        __atomic_compare_exchange_n(&g_input_cost_uncontended, &epoch, 0, false,
                                    __ATOMIC_RELEASE, __ATOMIC_RELAXED);
        return;
    }
    if (epoch != __atomic_load_n(&g_input_cost_epoch, __ATOMIC_ACQUIRE)) {
        input_cost_release();
        return;
    }
    unsigned n = g_input_cost.completed;
    if (n < INPUT_COST_SAMPLES) {
        bool down = g_input_cost_modal != ((n & 1u) != 0);
        valid = valid && event.generation && !event.repeated && !event.modifiers &&
                event.value == (down ? KEY_SPECIAL_DOWN : KEY_SPECIAL_UP);
        if (!finish) {
            ++g_input_cost.received;
            if (valid && g_input_cost.received == n + 1 &&
                (!n || (input_cost_same_source(event, g_input_cost_event) &&
                        now >= g_input_cost.end_ns[n - 1]))) {
                g_input_cost_event = event;
                g_input_cost.start_ns[n] = now;
            } else {
                ++g_input_cost.errors;
            }
        } else if (valid && modal == g_input_cost_modal && g_input_cost.received == n + 1 &&
                   g_input_cost.start_ns[n] && now > g_input_cost.start_ns[n] &&
                   input_cost_same_source(event, g_input_cost_event) &&
                   event.usage == g_input_cost_event.usage) {
            g_input_cost.end_ns[n] = now;
            ++g_input_cost.completed;
            __atomic_store_n(&g_input_cost_completed, n + 1, __ATOMIC_RELEASE);
        } else {
            ++g_input_cost.errors;
        }
    }
    input_cost_release();
}

void input_cost_finish(bool modal, input_event_t event)
{
    input_cost_observe(event, true, modal);
}

bool input_cost_end(input_cost_result_t *out)
{
    uint64_t epoch = __atomic_load_n(&g_input_cost_epoch, __ATOMIC_ACQUIRE);
    if (!out || !(epoch & 1)) return false;
    __atomic_store_n(&g_input_cost_epoch, epoch + 1, __ATOMIC_RELEASE);
    if (!input_cost_claim()) {
        *out = (input_cost_result_t){.errors = 1};
        return false;
    }
    *out = g_input_cost;
    out->errors += __atomic_load_n(&g_input_cost_uncontended, __ATOMIC_ACQUIRE) != epoch;
    input_cost_release();
    return !out->errors && out->completed == INPUT_COST_SAMPLES &&
           out->received == out->completed;
}
#endif

static void router_test_hook(input_test_hook_point_t point)
{
    if (__atomic_load_n(&g_test_hook_point, __ATOMIC_ACQUIRE) != (uint32_t)point)
        return;
    __atomic_store_n(&g_test_hook_entered, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&g_test_hook_release, __ATOMIC_ACQUIRE))
        __asm__ volatile("pause");
    __atomic_store_n(&g_test_hook_entered, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_test_hook_point, INPUT_TEST_HOOK_NONE, __ATOMIC_RELEASE);
}

void input_router_test_hook_arm(input_test_hook_point_t point)
{
    __atomic_store_n(&g_test_hook_entered, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_test_hook_release, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_test_hook_point, (uint32_t)point, __ATOMIC_RELEASE);
}

bool input_router_test_hook_entered(void)
{
    return __atomic_load_n(&g_test_hook_entered, __ATOMIC_ACQUIRE) != 0;
}

void input_router_test_hook_release(void)
{
    __atomic_store_n(&g_test_hook_release, 1, __ATOMIC_RELEASE);
}

void input_router_test_reject_next_end(bool reject)
{
    __atomic_store_n(&g_test_reject_next_end, reject ? 1u : 0u,
                     __ATOMIC_RELEASE);
}

void input_router_test_reject_next_begin(bool reject)
{
    __atomic_store_n(&g_test_reject_next_begin, reject ? 1u : 0u,
                     __ATOMIC_RELEASE);
}

static void router_trace(input_event_t event, uint8_t destination,
                         uint64_t generation)
{
    if (!(input_debug_get_trace_flags() & INPUT_TRACE_ROUTER))
        return;
    serial_write_all("[INPUT-TRACE][ROUTER] destination=");
    serial_write_hex64_all(destination);
    serial_write_all(" generation=");
    serial_write_hex64_all(generation);
    serial_write_all(" type=");
    serial_write_hex64_all(event.type);
    serial_write_all(" value=");
    serial_write_hex64_all(event.value);
    serial_write_all("\n");
}

void input_debug_set_trace_flags(uint32_t flags)
{
    __atomic_store_n(&g_trace_flags, flags & INPUT_TRACE_ALL, __ATOMIC_RELEASE);
}

uint32_t input_debug_get_trace_flags(void)
{
    return __atomic_load_n(&g_trace_flags, __ATOMIC_ACQUIRE);
}

void input_router_init(void)
{
    spinlock_init_named(&g_router.lock, LOCK_CLASS_INPUT_ROUTER);
    g_router.state = INPUT_ROUTE_DEFAULT;
    g_router.generation = 1;
    g_router.dispatch_sequence = 0;
    g_router.dispatched = g_router.chars = g_router.specials = 0;
    g_router.invalid_events = 0;
    g_router.default_routed = g_router.modal_routed = 0;
    g_router.begin_transitions = g_router.end_transitions = 0;
    g_router.transition_failures = 0;
    g_router.default_drained = g_router.modal_drained = 0;
    g_router.stale_sources = 0;
    g_router.default_drops = g_router.modal_drops = 0;
    input_queue_init(&g_default_queue, g_default_storage,
                     INPUT_ROUTER_QUEUE_CAPACITY, "input-default");
    input_queue_init(&g_modal_queue, g_modal_storage,
                     INPUT_ROUTER_QUEUE_CAPACITY, "input-modal");
    input_debug_set_trace_flags(INPUT_TRACE_NONE);
    input_router_test_hook_arm(INPUT_TEST_HOOK_NONE);
    input_router_test_hook_release();
}

void input_router_dispatch_event(input_event_t event)
{
#ifdef HOBBYOS_INPUT_COST_ENABLED
    input_cost_observe(event, false, false);
#endif
    uint8_t destination = 0;
    uint64_t generation = 0;
    bool fatal = false;
    irq_flags_t flags = spin_lock_irqsave(&g_router.lock);
    g_router.dispatch_sequence++;
    if (!input_event_is_valid(event)) {
        g_router.invalid_events++;
        spin_unlock_irqrestore(&g_router.lock, flags);
        return;
    }
    input_queue_t *queue = NULL;
    if (g_router.state == INPUT_ROUTE_DEFAULT) {
        queue = &g_default_queue;
        destination = INPUT_DEST_DEFAULT;
    } else if (g_router.state == INPUT_ROUTE_MODAL) {
        queue = &g_modal_queue;
        destination = INPUT_DEST_MODAL;
    } else {
        g_router.invalid_events++;
        spin_unlock_irqrestore(&g_router.lock, flags);
        return;
    }
    generation = g_router.generation;
    input_queue_push_result_t pushed = input_queue_push(
        queue, event, generation, destination, NULL);
    if (pushed == INPUT_QUEUE_PUSH_OK) {
        g_router.dispatched++;
        if (event.type == INPUT_EVENT_CHAR) g_router.chars++;
        else g_router.specials++;
        if (destination == INPUT_DEST_DEFAULT) g_router.default_routed++;
        else g_router.modal_routed++;
    } else if (pushed == INPUT_QUEUE_PUSH_STALE) {
        g_router.stale_sources++;
    } else if (pushed == INPUT_QUEUE_PUSH_FULL) {
        if (destination == INPUT_DEST_DEFAULT) g_router.default_drops++;
        else g_router.modal_drops++;
    } else {
        fatal = true;
    }
    spin_unlock_irqrestore(&g_router.lock, flags);
#ifdef HOBBYOS_SERIAL_CONSOLE
    if (destination == INPUT_DEST_DEFAULT && pushed == INPUT_QUEUE_PUSH_OK)
        serial_console_notify();
#endif
    router_trace(event, destination, generation);
    if (fatal)
        kpanic("INPUT_ROUTER: destination enqueue failed");
}

void input_router_dispatch_char(char c)
{
    input_router_dispatch_event(input_event_char(c));
}

void input_router_dispatch_special(uint8_t key)
{
    input_router_dispatch_event(input_event_special(key));
}

#if defined(HOBBYOS_SERIAL_PLATFORM_CONTROL) && !defined(HOBBYOS_SCALING_PROBE)
/* Never let a delayed exit key reach a new modal owner or the shell. */
bool input_router_live_escape(uint64_t route)
{
    input_event_t event = input_event_char(27);
    irq_flags_t flags = spin_lock_irqsave(&g_router.lock);
    if (!route || g_router.state != INPUT_ROUTE_MODAL || g_router.generation != route) {
        spin_unlock_irqrestore(&g_router.lock, flags);
        return false;
    }
    ++g_router.dispatch_sequence;
    input_queue_push_result_t pushed = input_queue_push(
        &g_modal_queue, event, route, INPUT_DEST_MODAL, NULL);
    if (pushed == INPUT_QUEUE_PUSH_OK) {
        ++g_router.dispatched;
        ++g_router.chars;
        ++g_router.modal_routed;
    } else if (pushed == INPUT_QUEUE_PUSH_FULL) ++g_router.modal_drops;
    else if (pushed == INPUT_QUEUE_PUSH_STALE) ++g_router.stale_sources;
    spin_unlock_irqrestore(&g_router.lock, flags);
    if (pushed != INPUT_QUEUE_PUSH_OK && pushed != INPUT_QUEUE_PUSH_FULL &&
        pushed != INPUT_QUEUE_PUSH_STALE)
        kpanic("INPUT_ROUTER: modal exit enqueue failed");
    return pushed == INPUT_QUEUE_PUSH_OK;
}
#endif

static input_event_t wait_event(input_queue_t *queue)
{
    input_event_t event = {0};
    input_queue_pop_result_t result = input_queue_wait_pop(queue, &event);
    if (result == INPUT_QUEUE_POP_CANCELLED)
        task_cancel_point();
    if (result != INPUT_QUEUE_POP_OK)
        kpanic("INPUT_ROUTER: wait failed");
    return event;
}

input_event_t input_router_default_wait(void)
{
    return wait_event(&g_default_queue);
}

bool input_router_default_try_pop(input_event_t *out)
{
    return out && input_queue_try_pop(&g_default_queue, out) == INPUT_QUEUE_POP_OK;
}

bool input_router_begin_modal(input_router_transition_result_t *out)
{
    input_router_transition_result_t result = {0};
    irq_flags_t flags = spin_lock_irqsave(&g_router.lock);
    if (__atomic_exchange_n(&g_test_reject_next_begin, 0, __ATOMIC_ACQ_REL) ||
        g_router.state != INPUT_ROUTE_DEFAULT) {
        g_router.transition_failures++;
        spin_unlock_irqrestore(&g_router.lock, flags);
        return false;
    }
    g_router.state = INPUT_ROUTE_OPENING;
    router_test_hook(INPUT_TEST_HOOK_BEGIN_OPENING);
    result.default_drained = input_queue_drain(&g_default_queue);
    result.modal_drained = input_queue_drain(&g_modal_queue);
    if (g_router.generation == UINT64_MAX) {
        spin_unlock_irqrestore(&g_router.lock, flags);
        kpanic("INPUT_ROUTER: generation exhausted");
    }
    result.generation = ++g_router.generation;
    g_router.default_drained += result.default_drained;
    g_router.modal_drained += result.modal_drained;
    g_router.begin_transitions++;
    router_test_hook(INPUT_TEST_HOOK_BEGIN_BEFORE_ACTIVE);
    g_router.state = INPUT_ROUTE_MODAL;
    spin_unlock_irqrestore(&g_router.lock, flags);
    if (out) *out = result;
    return true;
}

bool input_router_end_modal(input_router_transition_result_t *out)
{
    input_router_transition_result_t result = {0};
    irq_flags_t flags = spin_lock_irqsave(&g_router.lock);
    if (__atomic_exchange_n(&g_test_reject_next_end, 0,
                            __ATOMIC_ACQ_REL)) {
        g_router.transition_failures++;
        spin_unlock_irqrestore(&g_router.lock, flags);
        return false;
    }
    if (g_router.state != INPUT_ROUTE_MODAL) {
        g_router.transition_failures++;
        spin_unlock_irqrestore(&g_router.lock, flags);
        return false;
    }
    g_router.state = INPUT_ROUTE_CLOSING;
    router_test_hook(INPUT_TEST_HOOK_END_CLOSING);
    result.modal_drained = input_queue_drain(&g_modal_queue);
    if (g_router.generation == UINT64_MAX) {
        spin_unlock_irqrestore(&g_router.lock, flags);
        kpanic("INPUT_ROUTER: generation exhausted");
    }
    result.generation = ++g_router.generation;
    g_router.modal_drained += result.modal_drained;
    g_router.end_transitions++;
    router_test_hook(INPUT_TEST_HOOK_END_BEFORE_DEFAULT);
    g_router.state = INPUT_ROUTE_DEFAULT;
    spin_unlock_irqrestore(&g_router.lock, flags);
    if (out) *out = result;
    return true;
}

bool input_router_set_modal_active(void)
{
    return input_router_begin_modal(NULL);
}

void input_router_clear_modal(void)
{
    (void)input_router_end_modal(NULL);
}

bool input_router_has_modal(void)
{
    input_route_state_t state = input_router_route_state();
    return state != INPUT_ROUTE_DEFAULT;
}

input_route_state_t input_router_route_state(void)
{
    irq_flags_t flags = spin_lock_irqsave(&g_router.lock);
    input_route_state_t state = g_router.state;
    spin_unlock_irqrestore(&g_router.lock, flags);
    return state;
}

input_event_t input_router_modal_wait(void)
{
    return wait_event(&g_modal_queue);
}

bool input_router_modal_try_pop(input_event_t *out)
{
    return out && input_queue_try_pop(&g_modal_queue, out) == INPUT_QUEUE_POP_OK;
}

input_queue_pop_result_t input_router_modal_try_pop_entry(input_queue_entry_t *out)
{
    return input_queue_try_pop_entry(&g_modal_queue, out);
}

input_queue_pop_result_t input_router_modal_wait_entry(input_queue_entry_t *out)
{
    return input_queue_wait_pop_entry(&g_modal_queue, out);
}

/* A modal session has one consumer. The queue lock protects the alarm and
 * the transition from observing an empty queue to registering its waiter.
 * A timer carries a unique integer cookie, never a task or stack pointer.
 * Timer publication and cancellation happen outside the queue lock. */
static struct {
    uint64_t serial, active, route, queue_generation, deadline;
    timer_handle_t handle;
    bool waiting;
} g_modal_alarm;

static void modal_timeout(void *context)
{
    input_queue_t *q = &g_modal_queue;
    irq_flags_t f = spin_lock_irqsave(&q->lock);
    if (g_modal_alarm.active == (uintptr_t)context) {
        g_modal_alarm.active = 0;
        if (g_modal_alarm.waiting && g_modal_alarm.queue_generation == q->generation) {
            scheduler_wake_status_t w = scheduler_wake_one_waiter(
                &q->waiters, TASK_WAIT_INPUT_QUEUE, (uintptr_t)q, TASK_WAKE_TIMEOUT);
            if (w != SCHED_WAKE_WON && w != SCHED_WAKE_NO_MATCH)
                kpanic("INPUT_ROUTER: modal timeout delivery failed");
        }
    }
    spin_unlock_irqrestore(&q->lock, f);
}

void input_router_modal_disarm(uint64_t route)
{
    if (!route) return;
    timer_handle_t handle = {0};
    irq_flags_t f = spin_lock_irqsave(&g_modal_queue.lock);
    if (g_modal_alarm.active && g_modal_alarm.route == route) {
        handle = g_modal_alarm.handle;
        g_modal_alarm.active = 0;
    }
    spin_unlock_irqrestore(&g_modal_queue.lock, f);
    /* A claimed callback can still run. Its cookie has already retired. */
    if (handle.id) (void)timers_cancel(handle);
}

task_wait_result_t input_router_modal_wait_until(task_handle_t owner,
    uint64_t route, uint64_t deadline_ms)
{
    scheduler_wait_admission_t admission = {0};
    if (!scheduler_wait_admit(&admission, 1) || !route ||
        admission.owner.id != owner.id ||
        admission.owner.lifecycle_generation != owner.lifecycle_generation)
        return TASK_WAIT_RESULT_ERROR;
    input_queue_t *q = &g_modal_queue;
    irq_flags_t f = spin_lock_irqsave(&g_router.lock);
    if (g_router.state != INPUT_ROUTE_MODAL || g_router.generation != route) {
        spin_unlock_irqrestore(&g_router.lock, f);
        return TASK_WAIT_RESULT_ERROR;
    }
    spin_lock(&q->lock);
    bool ready = q->count != 0;
    bool arm = !g_modal_alarm.active || g_modal_alarm.deadline != deadline_ms ||
               g_modal_alarm.route != route;
    timer_handle_t old = {0};
    if (ready || (arm && g_modal_alarm.serial == UINT64_MAX)) {
        spin_unlock(&q->lock);
        spin_unlock_irqrestore(&g_router.lock, f);
        return ready ? TASK_WAIT_RESULT_OK : TASK_WAIT_RESULT_ERROR;
    }
    if (arm) {
        if (g_modal_alarm.active) old = g_modal_alarm.handle;
        g_modal_alarm.active = ++g_modal_alarm.serial;
        g_modal_alarm.route = route;
        g_modal_alarm.queue_generation = q->generation;
        g_modal_alarm.deadline = deadline_ms;
        g_modal_alarm.handle = (timer_handle_t){0};
        g_modal_alarm.waiting = false;
    }
    uint64_t cookie = g_modal_alarm.active;
    spin_unlock(&q->lock);
    spin_unlock_irqrestore(&g_router.lock, f);
    if (old.id) (void)timers_cancel(old);
    uint64_t now = clock_monotonic_ms();
    if (now >= deadline_ms) {
        input_router_modal_disarm(route);
        return TASK_WAIT_RESULT_TIMEOUT;
    }
    timer_handle_t handle = {0};
    if (arm && !timers_add_callback(deadline_ms - now, modal_timeout,
                                    (void *)(uintptr_t)cookie, &handle)) {
        input_router_modal_disarm(route);
        return TASK_WAIT_RESULT_ERROR;
    }
    now = clock_monotonic_ms();
    f = spin_lock_irqsave(&q->lock);
    if (g_modal_alarm.active != cookie) {
        spin_unlock_irqrestore(&q->lock, f);
        return TASK_WAIT_RESULT_TIMEOUT;
    }
    if (arm) g_modal_alarm.handle = handle;
    if (g_modal_alarm.queue_generation != q->generation || now >= deadline_ms) {
        bool changed = g_modal_alarm.queue_generation != q->generation;
        spin_unlock_irqrestore(&q->lock, f);
        input_router_modal_disarm(route);
        return changed ? TASK_WAIT_RESULT_ERROR : TASK_WAIT_RESULT_TIMEOUT;
    }
    if (q->count) {
        spin_unlock_irqrestore(&q->lock, f);
        return TASK_WAIT_RESULT_OK;
    }
    task_block_token_t token;
    scheduler_block_prepare_result_t prepared = scheduler_prepare_block_interruptible(
        &q->waiters, TASK_BLOCKED, TASK_WAIT_INPUT_QUEUE, (uintptr_t)q, &token, &admission);
    if (prepared != SCHED_BLOCK_PREPARED) {
        if (prepared == SCHED_BLOCK_CANCELLED) ++q->cancelled_waits;
        spin_unlock_irqrestore(&q->lock, f);
        input_router_modal_disarm(route);
        return prepared == SCHED_BLOCK_CANCELLED ? TASK_WAIT_RESULT_CANCELLED :
                                                  TASK_WAIT_RESULT_ERROR;
    }
    g_modal_alarm.waiting = true;
    spin_unlock(&q->lock);
    task_wait_result_t result = scheduler_commit_block(&token);
    irq_restore(f);
    f = spin_lock_irqsave(&q->lock);
    if (g_modal_alarm.active == cookie) g_modal_alarm.waiting = false;
    if (result == TASK_WAIT_RESULT_CANCELLED) ++q->cancelled_waits;
    if (result == TASK_WAIT_RESULT_SPURIOUS) ++q->spurious_wakes;
    spin_unlock_irqrestore(&q->lock, f);
    if (result != TASK_WAIT_RESULT_OK && result != TASK_WAIT_RESULT_SPURIOUS)
        input_router_modal_disarm(route);
    return result;
}

bool input_router_diagnostics_snapshot(input_router_diagnostics_t *out)
{
    if (!out) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_router.lock);
    *out = (input_router_diagnostics_t){
        .state = g_router.state, .route_generation = g_router.generation,
        .dispatch_sequence = g_router.dispatch_sequence,
        .dispatched = g_router.dispatched, .chars = g_router.chars,
        .specials = g_router.specials, .invalid = g_router.invalid_events,
        .default_routed = g_router.default_routed,
        .modal_routed = g_router.modal_routed,
        .begin_transitions = g_router.begin_transitions,
        .end_transitions = g_router.end_transitions,
        .transition_failures = g_router.transition_failures,
        .typed_ahead_default_dropped = g_router.default_drained,
        .modal_tail_dropped = g_router.modal_drained,
        .default_drops = g_router.default_drops,
        .stale_sources = g_router.stale_sources,
        .modal_drops = g_router.modal_drops
    };
    input_queue_snapshot(&g_default_queue, &out->default_queue);
    input_queue_snapshot(&g_modal_queue, &out->modal_queue);
    spin_unlock_irqrestore(&g_router.lock, flags);
    return true;
}

bool input_router_validate(uint64_t *violations)
{
    input_router_diagnostics_t diagnostics;
    input_queue_validation_t default_validation, modal_validation;
    uint64_t count = 0;
    if (!input_router_diagnostics_snapshot(&diagnostics)) count++;
    if (!input_queue_validate(&g_default_queue, &default_validation))
        count += default_validation.violations;
    if (!input_queue_validate(&g_modal_queue, &modal_validation))
        count += modal_validation.violations;
    if (diagnostics.state != INPUT_ROUTE_DEFAULT &&
        diagnostics.state != INPUT_ROUTE_MODAL)
        count++;
    if (!diagnostics.route_generation)
        count++;
    if (diagnostics.dispatched != diagnostics.default_routed +
                                  diagnostics.modal_routed)
        count++;
    if (diagnostics.dispatch_sequence != diagnostics.dispatched +
                                         diagnostics.invalid +
                                         diagnostics.stale_sources +
                                         diagnostics.default_drops +
                                         diagnostics.modal_drops)
        count++;
    if (violations) *violations = count;
    return count == 0;
}

bool input_router_test_nonatomic_route_negative(void)
{
#ifdef HOBBYOS_INPUT_NEGATIVE_ROUTE_AFTER_UNLOCK
    input_event_t event = input_event_char('N');
    input_queue_t *stale_destination;
    uint64_t stale_generation;
    irq_flags_t flags = spin_lock_irqsave(&g_router.lock);
    if (g_router.state != INPUT_ROUTE_MODAL) {
        spin_unlock_irqrestore(&g_router.lock, flags);
        return false;
    }
    stale_destination = &g_modal_queue;
    stale_generation = g_router.generation;
    spin_unlock_irqrestore(&g_router.lock, flags);
    if (!input_router_end_modal(NULL)) return false;
    if (input_queue_push(stale_destination, event, stale_generation,
                         INPUT_DEST_MODAL, NULL) != INPUT_QUEUE_PUSH_OK)
        return false;
    input_event_t leaked;
    bool detected = input_queue_try_pop(stale_destination, &leaked) == INPUT_QUEUE_POP_OK &&
                    leaked.value == event.value && g_router.state == INPUT_ROUTE_DEFAULT;
    return detected;
#else
    return false;
#endif
}
