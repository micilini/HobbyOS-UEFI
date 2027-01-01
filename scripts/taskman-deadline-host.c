/* Real timer bases, queue, router, spinlocks, preemption and navigation.
 * Deterministic scheduler boundaries inject one winner in either order. */
#define main timer_reference_main
#include "timer-base-host.c"
#undef main
#include "../kernel/src/core/input_queue.c"
#include "../kernel/src/core/input_router.h"

enum delivery {
    AT_ARM_KEY, AT_ARM_TIMEOUT, AT_ARM_CLOSE, SIGNAL, TIMEOUT, SIGNAL_TIMEOUT,
    TIMEOUT_SIGNAL, BEFORE_CANCEL, AFTER_CANCEL, SPURIOUS, OLD_CALLBACK, MIGRATE
};
static enum delivery injection;
static uint64_t deadline;
static uint64_t route;
static task_handle_t owner = {37, UINT64_C(0x100000001)};
static bool blocked;
static unsigned prepares, commits, signals, expirations, sent, popped;
static task_wait_result_t wait_outcome;

static void send_arrow(void)
{
    input_router_dispatch_special(sent++ % 2 ? KEY_SPECIAL_UP : KEY_SPECIAL_DOWN);
}

static bool publish(uint64_t delay, timer_callback_t callback, void *ctx, timer_handle_t *out)
{
    REQUIRE(enabled && !preempt_count() && now + delay == deadline, "arm-deadline");
    if (!timers_add_callback(delay, callback, ctx, out)) return false;
    if (injection == AT_ARM_KEY) send_arrow();
    if (injection == AT_ARM_CLOSE) REQUIRE(input_router_end_modal(NULL), "close");
    if (injection == AT_ARM_TIMEOUT) step(here, now = deadline);
    return true;
}

#ifndef ROUTER_UNIT
#define ROUTER_UNIT "../kernel/src/core/input_router.c"
#endif
#define timers_add_callback publish
#include ROUTER_UNIT
#undef timers_add_callback
#ifndef TASKMAN_UNIT
#define TASKMAN_UNIT "../kernel/src/shell/commands/cmd_taskman.c"
#endif
#include TASKMAN_UNIT

bool keyboard_source_current(input_event_t e) { return input_event_is_valid(e); }
void serial_write_hex64_all(uint64_t n) { (void)n; abort(); }
bool scheduler_wait_admit(scheduler_wait_admission_t *a, uint32_t refs)
{
    REQUIRE(enabled && !preempt_count() && !blocked && refs == 1, "admission");
    *a = (scheduler_wait_admission_t){.admitted=1, .owner=owner, .object_references=refs};
    return true;
}

scheduler_block_prepare_result_t scheduler_prepare_block_interruptible(
    wait_queue_t *w, task_state_t state, task_wait_kind_t kind, uintptr_t obj,
    task_block_token_t *token, const scheduler_wait_admission_t *a)
{
    REQUIRE(!enabled && preempt_count() == 1 && spinlock_owned(&g_modal_queue.lock) &&
            obj == (uintptr_t)&g_modal_queue && w == &g_modal_queue.waiters &&
            state == TASK_BLOCKED && kind == TASK_WAIT_INPUT_QUEUE &&
            !g_modal_queue.count && !blocked && a->admitted, "atomic-empty");
    ++prepares;
    if (injection == BEFORE_CANCEL) return SCHED_BLOCK_CANCELLED;
    *token = (task_block_token_t){.prepared=1, .wait_generation=prepares};
    blocked = true;
    wait_outcome = TASK_WAIT_RESULT_ERROR;
    return SCHED_BLOCK_PREPARED;
}

scheduler_wake_status_t scheduler_wake_one_waiter(wait_queue_t *w, task_wait_kind_t kind,
                                                  uintptr_t obj, task_wake_reason_t reason)
{
    REQUIRE(!enabled && spinlock_owned(&g_modal_queue.lock) && w == &g_modal_queue.waiters &&
            kind == TASK_WAIT_INPUT_QUEUE && obj == (uintptr_t)&g_modal_queue &&
            (reason == TASK_WAKE_SIGNAL || reason == TASK_WAKE_TIMEOUT), "wake-contract");
    if (!blocked) return SCHED_WAKE_NO_MATCH;
    blocked = false;
    if (reason == TASK_WAKE_SIGNAL) {
        ++signals;
        wait_outcome = TASK_WAIT_RESULT_OK;
    } else {
        ++expirations;
        wait_outcome = TASK_WAIT_RESULT_TIMEOUT;
    }
    return SCHED_WAKE_WON;
}

task_wait_result_t scheduler_commit_block(task_block_token_t *token)
{
    REQUIRE(!enabled && !preempt_count() && blocked && token->prepared &&
            token->wait_generation == prepares, "commit-contract");
    ++commits;
    if (injection == AFTER_CANCEL || injection == SPURIOUS) {
        blocked = false;
        return injection == AFTER_CANCEL ? TASK_WAIT_RESULT_CANCELLED : TASK_WAIT_RESULT_SPURIOUS;
    }
    if (injection == OLD_CALLBACK) {
        step(BSP, now);
        REQUIRE(blocked && wait_outcome == TASK_WAIT_RESULT_ERROR, "old-callback");
    }
    if (injection == SIGNAL_TIMEOUT) send_arrow();
    if (injection == SIGNAL_TIMEOUT || injection == TIMEOUT || injection == TIMEOUT_SIGNAL)
        step(BSP, now = deadline);
    if (injection == SIGNAL || injection == TIMEOUT_SIGNAL ||
        injection == OLD_CALLBACK || injection == MIGRATE) send_arrow();
    if (injection == MIGRATE) here = SECOND;
    REQUIRE(!blocked && wait_outcome != TASK_WAIT_RESULT_ERROR, "wake-obligation");
    return wait_outcome;
}

modal_input_result_t modal_session_try_pop(modal_session_token_t token, input_event_t *event)
{
    REQUIRE(token.route_generation == route, "route");
    input_queue_entry_t entry;
    if (input_router_modal_try_pop_entry(&entry) == INPUT_QUEUE_POP_EMPTY)
        return MODAL_INPUT_EMPTY;
    REQUIRE(entry.destination == INPUT_DEST_MODAL && entry.route_generation == route &&
            entry.queue_sequence == ++popped, "queue-sequence");
    *event = entry.event;
    return MODAL_INPUT_OK;
}

static void consume(void)
{
    input_event_t event;
    REQUIRE(modal_session_try_pop((modal_session_token_t){.route_generation=route}, &event) ==
            MODAL_INPUT_OK && event.type == INPUT_EVENT_SPECIAL &&
            event.value == (popped % 2 ? KEY_SPECIAL_DOWN : KEY_SPECIAL_UP), "one-event");
}

static void open_route(void)
{
    input_router_transition_result_t r;
    REQUIRE(input_router_begin_modal(&r) && !r.modal_drained && !r.default_drained, "open");
    route = r.generation;
    deadline = now + 50;
}

static void wait_for(enum delivery action, task_wait_result_t expected)
{
    injection = action;
    REQUIRE(input_router_modal_wait_until(owner, route, deadline) == expected, "wait-result");
    scope(true);
    REQUIRE(!blocked, "still-blocked");
}

static void no_timer(void)
{
    REQUIRE(!g_modal_alarm.active && !pins && allocations == frees &&
            timers_validate() && !stats().pending && !stats().claimed_now, "timer-residue");
}

static void grid(void)
{
    for (unsigned period = 50; period <= 2000; period += 50) {
        uint64_t next = 0;
        for (uint64_t i = 0; i < 3*period; ++i) {
            REQUIRE(sample_due(1000+i, period, &next) == !(i % period), "sample-boundary");
            REQUIRE(next == 1000 + (i/period+1)*period, "drifting-grid");
        }
        REQUIRE(sample_due(1007+9*period, period, &next) && next == 1000+10*period,
                "lagged-sample");
    }
}

static void prior(void *p) { REQUIRE(!p, "prior-timer"); }

int main(void)
{
    setup(false);
    input_router_init();
    open_route();
    grid();
    REQUIRE(input_router_modal_wait_until(owner, route-1, deadline) == TASK_WAIT_RESULT_ERROR &&
            input_router_modal_wait_until(TASK_HANDLE_INVALID, route, deadline) == TASK_WAIT_RESULT_ERROR,
            "reject-identity");
    send_arrow();
    wait_for(SIGNAL, TASK_WAIT_RESULT_OK);
    REQUIRE(!prepares && !allocations, "queued-before-arm");
    consume();
    wait_for(AT_ARM_KEY, TASK_WAIT_RESULT_OK);
    REQUIRE(!prepares && allocations == 1, "arrival-before-prepare");
    consume();
    for (unsigned i = 0; i < 100; ++i) {
        wait_for(SIGNAL, TASK_WAIT_RESULT_OK);
        consume();
        REQUIRE(allocations == 1 && !frees, "rearm-on-navigation");
    }
    wait_for(SPURIOUS, TASK_WAIT_RESULT_SPURIOUS);
    wait_for(TIMEOUT, TASK_WAIT_RESULT_TIMEOUT);
    REQUIRE(allocations == 1 && g_modal_queue.spurious_wakes == 1, "spurious");
    no_timer();
    deadline = now + 50;
    wait_for(AT_ARM_TIMEOUT, TASK_WAIT_RESULT_TIMEOUT);
    no_timer();
    deadline = now + 50;
    wait_for(SIGNAL_TIMEOUT, TASK_WAIT_RESULT_OK);
    consume();
    no_timer();
    deadline = now + 50;
    wait_for(TIMEOUT_SIGNAL, TASK_WAIT_RESULT_TIMEOUT);
    consume();
    no_timer();
    deadline = now + 50;
    wait_for(BEFORE_CANCEL, TASK_WAIT_RESULT_CANCELLED);
    no_timer();
    wait_for(AFTER_CANCEL, TASK_WAIT_RESULT_CANCELLED);
    REQUIRE(g_modal_queue.cancelled_waits == 2, "cancellation");
    no_timer();
    exhausted = true;
    wait_for(SIGNAL, TASK_WAIT_RESULT_ERROR);
    exhausted = false;
    no_timer();
    wait_for(MIGRATE, TASK_WAIT_RESULT_OK);
    consume();
    REQUIRE(here == SECOND && timers_handle_owner(g_modal_alarm.handle) == BSP, "remote-owner");
    input_router_modal_disarm(route);
    no_timer();
    here = BSP;
    wait_for(AT_ARM_CLOSE, TASK_WAIT_RESULT_ERROR);
    no_timer();
    open_route();
    /* The first due timer dispatches, leaving the modal timeout already
     * claimed. Its eventual callback must not wake the new session. */
    REQUIRE(timers_add_callback(50, prior, NULL, NULL), "prior-publish");
    wait_for(SIGNAL, TASK_WAIT_RESULT_OK);
    consume();
    step(BSP, now = deadline);
    REQUIRE(stats().claimed_now == 1, "claimed");
    input_router_modal_disarm(route);
    REQUIRE(input_router_end_modal(NULL), "old-end");
    ++owner.lifecycle_generation;
    open_route();
    wait_for(OLD_CALLBACK, TASK_WAIT_RESULT_OK);
    consume();
    input_router_modal_disarm(route);
    no_timer();
    /* Two arrows and Escape queued together must produce two distinct
     * selection updates before exit, even without a sample in between. */
    taskman_ui_context_t ui = {.model.count=3, .layout.visible_task_rows=3};
    modal_session_token_t token = {.route_generation=route};
    if (sent % 2) { send_arrow(); consume(); }
    send_arrow(); send_arrow(); input_router_dispatch_char(27); ++sent;
    REQUIRE(process_input(&ui,token) == TASKMAN_ACTION_SELECTION &&
            ui.nav.selected_index == 1 && ui.inputs == 1, "first-visible");
    REQUIRE(process_input(&ui,token) == TASKMAN_ACTION_SELECTION &&
            ui.nav.selected_index == 0 && ui.inputs == 2, "second-visible");
    REQUIRE(process_input(&ui,token) == TASKMAN_ACTION_EXIT && ui.inputs == 3, "escape");
    REQUIRE(input_router_end_modal(NULL) && sent == popped && !g_modal_queue.drops &&
            g_modal_queue.pushes == g_modal_queue.pops && !g_modal_queue.count, "input-conservation");
    scope(true);
    printf("PASS events=%u prepares=%u commits=%u signals=%u timeouts=%u arms=%u frees=%u\n",
           sent, prepares, commits, signals, expirations, allocations, frees);
    return 0;
}
