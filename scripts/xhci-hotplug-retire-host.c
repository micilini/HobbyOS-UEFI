/* Actual hotplug callbacks and USB ownership, with deterministic scheduling
 * and a two-thread stop at selected points inside a real callback. */
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include "../kernel/src/drivers/usb/xhci/usb_hotplug.c"

typedef struct {
    timer_callback_t run;
    void *cookie;
    uint64_t delay;
} event_t;

xhci_controller_t xhci_driver[XHCI_CONTROLLER_LIMIT];
static xhci_port_regs_t ports[USB_ROOT_PORT_LIMIT];
static event_t events[2048];
static unsigned queued, polls, configured, disabled, invalidated, rejected, held;
static unsigned publications;
static int configure_result = 7;
static enum { LINK_UNCHANGED, LOST_CCS, NEW_GENERATION } address_change;
static uint64_t last_ticket, now;
static bool fail_schedule;
enum hold_point { NONE, BEFORE_CONSUME, WITH_LOCK, QUEUE, CONFIGURE, HUB, INVALIDATE };
static enum hold_point hold;
static pthread_barrier_t rendezvous;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static void meet(void)
{
    int rc = pthread_barrier_wait(&rendezvous);
    assert(rc == 0 || rc == PTHREAD_BARRIER_SERIAL_THREAD);
}

static void pause_at(enum hold_point point)
{
    if (hold != point) return;
    hold = NONE;
    ++held;
    meet();
    meet();
}

irq_flags_t spin_lock_irqsave(spinlock_t *p)
{
    pause_at(BEFORE_CONSUME);
    assert(!pthread_mutex_lock(&lock));
    assert(p >= &g_hp_lock[0] && p < &g_hp_lock[XHCI_CONTROLLER_LIMIT] && !p->word);
    p->word = SPINLOCK_HELD;
    pause_at(WITH_LOCK);
    return 512;
}

void spin_unlock_irqrestore(spinlock_t *p, irq_flags_t flags)
{
    assert(p >= &g_hp_lock[0] && p < &g_hp_lock[XHCI_CONTROLLER_LIMIT] && p->word == SPINLOCK_HELD && flags == 512);
    p->word = 0;
    assert(!pthread_mutex_unlock(&lock));
}

uint64_t clock_monotonic_ns(void) { return ++now; }
void console_write_debug(const char *s) { (void)s; }

static int schedule(uint64_t ms, timer_callback_t callback, void *cookie)
{
    assert(!g_hp_lock[0].word && queued < sizeof(events)/sizeof(*events));
    bool root = callback == hp_timer_callback || callback == hp_fsm_run;
    assert(root || callback == hp_hub_poll_timer_cb || callback == hp_hub_poll_dpc);
    assert((ms != 0) == (callback == hp_timer_callback || callback == hp_hub_poll_timer_cb));
    uint64_t ticket = (uintptr_t)cookie;
    if (root) {
        unsigned port = ticket & 255;
        assert(port && port <= USB_ROOT_PORT_LIMIT);
        ticket >>= 10;
        assert(ticket == g_port_ctx[0][port].pending_ticket);
    } else {
        assert((ticket & 255) == 0);
        ticket >>= 10;
        assert(ticket == g_poll_ticket[0]);
    }
    assert(ticket && ticket == g_ticket[0] && ticket > last_ticket);
    last_ticket = ticket;
    pause_at(QUEUE);
    events[queued++] = (event_t){callback, cookie, ms};
    return fail_schedule ? -1 : 0;
}

int timers_add(uint64_t ms, timer_callback_t callback, void *cookie)
{
    assert(ms);
    return schedule(ms, callback, cookie);
}

int dpc_enqueue(dpc_callback_t callback, void *cookie)
{
    return schedule(0, callback, cookie);
}

int usb_hub_get_count(unsigned hc) { assert(hc == 0); return 1; }
void usb_hub_poll_all(unsigned hc)
{ assert(hc == 0);
    assert(!g_hp_lock[0].word);
    pause_at(HUB);
    ++polls;
}
void usb_hub_disconnect_tree(unsigned hc, uint8_t slot, usb_hub_retirement_t *tree)
{ assert(hc == 0);
    assert(!g_hp_lock[0].word && slot);
    pause_at(INVALIDATE);
    tree->count = 1;
    tree->slots[0] = slot;
    tree->generation[0] = 7;
    ++invalidated;
}
bool usb_hub_retire_tree(unsigned hc, usb_hub_retirement_t *tree)
{ assert(hc == 0);
    assert(!g_hp_lock[0].word && tree->count == 1 && tree->slots[0] && tree->generation[0] == 7);
    tree->count = 0;
    ++disabled;
    return true;
}
int xhci_configure_owned_root(unsigned hc, int port, int speed, uint64_t generation)
{ assert(hc == 0);
    assert(!g_hp_lock[0].word && speed == 3 && usb_hotplug_root_current(0, port+1, generation));
    pause_at(CONFIGURE);
    ++configured;
    if (address_change != LINK_UNCHANGED) {
        assert(configure_result == XHCI_ROOT_ADDRESS_RETRY);
        ports[port].PortSC = 0;
        if (address_change == NEW_GENERATION) {
            /* Reclaim directly so the new owner also has no pending timer
             * and is in CONFIGURE_DEVICE when the old result arrives. */
            uint64_t fresh = 0;
            usb_hotplug_handle_root_port_status(hc, port+1, 0);
            ports[port].PortSC = (3u << 10) | 3u;
            assert(usb_hotplug_begin_root(hc, port+1, &fresh) && fresh > generation);
        }
        address_change = LINK_UNCHANGED;
    }
    if (configure_result <= 0) return configure_result;
    if (!usb_hotplug_root_address(0, port+1, generation, 7)) return 0;
    ++publications;
    return 7;
}

static unsigned gate(void)
{
    return __atomic_load_n(&g_callbacks[0], __ATOMIC_ACQUIRE);
}

typedef struct {
    hp_port_context_t context[USB_ROOT_PORT_LIMIT+1];
    xhci_port_regs_t regs[USB_ROOT_PORT_LIMIT];
    uint64_t ticket, poll, completed, activity, changed;
    hp_mask_t pending, retirement_mask;
    uint64_t root_slots;
    usb_hub_retirement_t retired[HP_SLOT_COUNT];
    hp_retry_t retries[USB_ROOT_PORT_LIMIT+1];
    unsigned callbacks, active, queued, polls, configured, publications, disabled, invalidated;
    bool initialized, failed;
} observed_t;

static void observe(observed_t *s)
{
    memset(s, 0, sizeof(*s));
    memcpy(s->context, g_port_ctx[0], sizeof(g_port_ctx[0]));
    memcpy(s->regs, ports, sizeof(ports));
    s->pending = g_pending[0];
    s->retirement_mask = g_retirement_mask[0];
    s->root_slots = g_root_slots[0];
    memcpy(s->retired, g_retired[0], sizeof(s->retired));
    memcpy(s->retries, g_retries[0], sizeof(s->retries));
    s->ticket = g_ticket[0];
    s->poll = g_poll_ticket[0];
    s->completed = g_poll_completions[0];
    s->activity = g_hp_activity_generation[0];
    s->changed = g_hp_last_activity_ns[0];
    s->callbacks = gate();
    s->active = g_hp_active_enumerations[0];
    s->queued = queued;
    s->polls = polls;
    s->configured = configured;
    s->publications = publications;
    s->disabled = disabled;
    s->invalidated = invalidated;
    s->initialized = g_hp_initialized[0];
    s->failed = g_poll_failed[0];
}

static void unchanged(const observed_t *before)
{
    observed_t after;
    observe(&after);
    assert(!memcmp(before, &after, sizeof(after)));
    ++rejected;
}

static void deliver(event_t e)
{
    assert(e.run && e.cookie);
    e.run(e.cookie);
}

static void stale(event_t e)
{
    observed_t before;
    observe(&before);
    deliver(e);
    unchanged(&before);
}

static void reject_entries(void)
{
    observed_t before;
    observe(&before);
    uint64_t gen = 0;
    assert(!usb_hotplug_begin_root(0, 2, &gen) && !gen);
    usb_hotplug_handle_root_port_status(0, 3, 3);
    usb_hotplug_handle_root_port_status(0, 1, 0);
    unchanged(&before);
}

static void reject_old(unsigned count)
{
    for (unsigned i = 0; i < count; ++i)
        stale(events[i]);
}

/* Stop may time out waiting for controller users before it can retire the
 * port state. Even valid, not-yet-consumed tickets must already be inert. */
static void close_before_drain(void)
{
    observed_t before;
    observe(&before);
    assert(before.initialized);
    before.callbacks |= HP_CLOSED;
    usb_hotplug_close_admission(0);
    usb_hotplug_close_admission(0);
    usb_hotplug_init(0);
    unchanged(&before);
    reject_entries();
    reject_old(queued);
}

static event_t follow(event_t previous, timer_callback_t run, uint64_t delay)
{
    unsigned index = queued;
    deliver(previous);
    assert(queued == index+1 && events[index].run == run && events[index].delay == delay);
    stale(previous);
    return events[index];
}

static event_t start(void)
{
    unsigned i = queued;
    xhci_driver[0].max_ports = USB_ROOT_PORT_LIMIT;
    xhci_driver[0].port_regs = ports;
    usb_hotplug_init(0);
    usb_hotplug_init(0);
    uint64_t invalid = 0;
    assert(!usb_hotplug_begin_root(0, 0, &invalid));
    assert(!usb_hotplug_begin_root(0, 1, NULL));
    usb_hotplug_handle_root_port_status(0, 0, 3);
    assert(g_hp_initialized[0] && !gate() && queued == i+1);
    assert(events[i].run == hp_hub_poll_timer_cb && events[i].delay == 2000);
    return events[i];
}

static event_t attach(unsigned port)
{
    uint32_t sc = (3u << 10) | 3u;
    unsigned i = queued;
    ports[port-1].PortSC = sc;
    usb_hotplug_handle_root_port_status(0, port, sc);
    usb_hotplug_handle_root_port_status(0, port, sc);
    assert(queued == i+1 && events[i].run == hp_timer_callback && events[i].delay == 150);
    assert(g_port_ctx[0][port].owner.phase == USB_ROOT_ENUMERATING);
    return events[i];
}

static event_t prepare_after_polls(event_t root, unsigned port, unsigned polls_before_enable)
{
    event_t dpc = follow(root, hp_fsm_run, 0);
    event_t wait = follow(dpc, hp_timer_callback, 50);
    assert(ports[port-1].PortSC & (1u << 4));
    /* Keep CCS set but PED clear. Each new reset must have its own full
     * polling budget, independent of timer admission and addressing. */
    for (unsigned i = 0; i < polls_before_enable; ++i) {
        ports[port-1].PortSC = (3u << 10) | 1u;
        dpc = follow(wait, hp_fsm_run, 0);
        wait = follow(dpc, hp_timer_callback, 50);
    }
    ports[port-1].PortSC = (3u << 10) | 3u;
    dpc = follow(wait, hp_fsm_run, 0);
    return follow(dpc, hp_fsm_run, 0);
}

static event_t prepare_configure(event_t root, unsigned port)
{
    return prepare_after_polls(root, port, 0);
}

static void closed(void)
{
    unsigned n = queued;
    assert(usb_hotplug_quiesce(0) && usb_hotplug_quiesce(0));
    assert(!g_hp_initialized[0] && gate() == HP_CLOSED && !g_poll_ticket[0]);
    assert(!hp_pending(0) && !g_root_slots[0] && !g_hp_active_enumerations[0] && !g_poll_failed[0] && n == queued);
    for (unsigned i = 1; i <= USB_ROOT_PORT_LIMIT; ++i) {
        const hp_port_context_t *p = &g_port_ctx[0][i];
        assert(!p->pending_ticket && !p->pending_generation && !p->retired_slot);
        assert(!p->owner.slot && p->owner.phase == USB_ROOT_DETACHED && !p->readiness_active);
    }
    xhci_driver[0].port_regs = NULL;
    reject_entries();
}

/* Deliver actual stale timer/DPC pairs both before and after each new event.
 * A stale completion must leave every owner, register and readiness fact intact. */
static void restart(unsigned port, uint64_t old_generation)
{
    unsigned old = queued;
    unsigned initial_polls = polls, initial_configured = configured;
    closed();
    assert(!usb_hotplug_root_current(0, port, old_generation));
    reject_old(old);
    event_t poll = start();
    reject_old(old);
    event_t root = attach(port);
    uint64_t fresh = g_port_ctx[0][port].owner.generation;
    assert(fresh > old_generation && usb_hotplug_root_current(0, port, fresh));
    observed_t before;
    observe(&before);
    assert(!usb_hotplug_root_address(0, port, old_generation, 8));
    assert(!usb_hotplug_finish_root(0, port, old_generation, true));
    hp_timer_callback(NULL);
    hp_fsm_run((void *)(uintptr_t)(((uintptr_t)root.cookie & ~255u) | 17u));
    hp_hub_poll_timer_cb(NULL);
    hp_hub_poll_dpc((void *)UINTPTR_MAX);
    unchanged(&before);
    reject_old(old);
    event_t poll_dpc = follow(poll, hp_hub_poll_dpc, 0);
    reject_old(old);
    (void)follow(poll_dpc, hp_hub_poll_timer_cb, 1000);
    assert(polls == initial_polls+1);
    reject_old(old);
    event_t configure = prepare_configure(root, port);
    reject_old(old);
    deliver(configure);
    stale(configure);
    reject_old(old);
    assert(configured == initial_configured+1 && !disabled);
    uint64_t current = 0;
    assert(usb_hotplug_root_identity(0, port, &current) && current == fresh);
    assert(!usb_hotplug_root_current(0, port, old_generation));
    usb_hotplug_readiness_snapshot_t s;
    assert(usb_hotplug_readiness_snapshot(&s) && s.initialized && !s.failed);
    assert(!s.active_enumerations && s.poll_completions == polls);
    closed();
    reject_old(queued);
}

static void *worker(void *arg)
{
    deliver(*(event_t *)arg);
    return NULL;
}

static void direct_begin(void *ctx)
{
    uint64_t generation = 0;
    assert(usb_hotplug_begin_root(0, (uintptr_t)ctx, &generation) && generation);
}

static void direct_event(void *ctx)
{
    usb_hotplug_handle_root_port_status(0, (uintptr_t)ctx, 3);
}

static void direct_detach(void *ctx)
{
    usb_hotplug_handle_root_port_status(0, (uintptr_t)ctx, 0);
}

static void overlap(event_t active, enum hold_point point)
{
    unsigned initial = queued;
    unsigned pins = point == INVALIDATE && active.run == hp_fsm_run ? 2 : 1;
    assert(!pthread_barrier_init(&rendezvous, NULL, 2));
    hold = point;
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, worker, &active));
    meet();
    assert(gate() == pins);
    close_before_drain();
    assert(!usb_hotplug_quiesce(0));
    assert(gate() == (HP_CLOSED | pins) && !usb_hotplug_quiesce(0));
    assert(g_hp_initialized[0]);
    reject_entries();
    reject_old(queued);
    meet();
    assert(!pthread_join(thread, NULL) && !pthread_barrier_destroy(&rendezvous));
    assert(held == 1 && gate() == HP_CLOSED);
    /* Only a submission already inside the external queue may finish. */
    assert(queued == initial + (point == QUEUE));
    close_before_drain();
}

/* Simulate the outcome of one complete, unpublished Address Device attempt.
 * The command and Disable Slot handshake itself belongs to the enumeration
 * suite. Here the real FSM owns all tickets, resets and root publication. */
enum { ADDRESS_PORT = 10 };

static void check_address_owner(uint64_t generation, usb_root_phase_t phase)
{
    const hp_port_context_t *p = &g_port_ctx[0][ADDRESS_PORT];
    usb_hotplug_readiness_snapshot_t s;
    assert(usb_hotplug_controller_readiness(0, &s) && s.initialized);
    assert(p->owner.generation == generation && p->owner.phase == phase);
    assert(s.active_enumerations == (phase == USB_ROOT_ENUMERATING));
    assert(p->readiness_active == s.active_enumerations);
    assert(s.failed == (phase == USB_ROOT_RETAINED));
    assert(!disabled && !invalidated && !p->retired_slot);
    if (phase == USB_ROOT_CONFIGURED) {
        assert(publications == 1 && g_root_slots[0] == (UINT64_C(1) << 7));
        assert(p->owner.slot == 7 && p->slot_id == 7 && p->state == HP_STATE_DONE);
    } else {
        assert(!publications && !g_root_slots[0] && !p->owner.slot && !p->slot_id);
    }
    if (phase != USB_ROOT_ENUMERATING) assert(!s.pending_retries && !p->pending_ticket);
}

static event_t address_retry(event_t configure, uint64_t generation, unsigned refusals)
{
    const unsigned calls = configured;
    configure_result = XHCI_ROOT_ADDRESS_RETRY;
    fail_schedule = refusals > 0;
    event_t timer = follow(configure, hp_timer_callback, 150);
    for (unsigned i = 0; i < refusals; ++i) {
        unsigned index = queued;
        assert(usb_hotplug_has_pending(0));
        check_address_owner(generation, USB_ROOT_ENUMERATING);
        stale(timer);
        fail_schedule = i + 1 < refusals;
        usb_hotplug_process_pending(0);
        assert(queued == index+1 && events[index].run == hp_timer_callback && events[index].delay == 150);
        stale(timer);
        timer = events[index];
    }
    assert(configured == calls+1 && !usb_hotplug_has_pending(0));
    check_address_owner(generation, USB_ROOT_ENUMERATING);
    assert(g_port_ctx[0][ADDRESS_PORT].state == HP_STATE_WAIT_CONNECTION_STABLE);
    assert(g_port_ctx[0][ADDRESS_PORT].pending_generation == generation);
    /* The active retry must not match a different port or a previous DPC. */
    stale((event_t){timer.run, (void *)((uintptr_t)timer.cookie ^ 1u), timer.delay});
    stale(configure);
    return timer;
}

static void address_cases(const char *test)
{
    _Static_assert(XHCI_ROOT_ADDRESS_RETRY == -1, "root address result contract");
    _Static_assert(HP_RETRY_LIMIT == 3, "queue refusal budget");
    start();
    event_t timer = attach(ADDRESS_PORT);
    uint64_t generation = g_port_ctx[0][ADDRESS_PORT].owner.generation;
    const bool budget = !strcmp(test, "address-budget");
    const bool reconnect = !strcmp(test, "address-reconnect");
    const bool exhausted = !strcmp(test, "address-exhausted");
    const bool generic = !strcmp(test, "address-generic");
    if (!strcmp(test, "address-stop")) {
        configure_result = XHCI_ROOT_ADDRESS_RETRY;
        overlap(prepare_configure(timer, ADDRESS_PORT), CONFIGURE);
        assert(configured == 1 && !publications && !usb_hotplug_has_pending(0));
        assert(!g_port_ctx[0][ADDRESS_PORT].address_retries);
    } else if (!strcmp(test, "address-disconnect") || !strcmp(test, "address-superseded")) {
        const bool superseded = !strcmp(test, "address-superseded");
        const hp_port_context_t *p = &g_port_ctx[0][ADDRESS_PORT];
        event_t attempt = prepare_configure(timer, ADDRESS_PORT);
        unsigned count = queued;
        configure_result = XHCI_ROOT_ADDRESS_RETRY;
        address_change = superseded ? NEW_GENERATION : LOST_CCS;
        deliver(attempt);
        stale(attempt);
        assert(address_change == LINK_UNCHANGED && configured == 1 && queued == count);
        assert(!p->pending_ticket && !p->address_retries && !usb_hotplug_has_pending(0));
        if (superseded) {
            assert(p->owner.generation > generation && p->state == HP_STATE_CONFIGURE_DEVICE);
            assert(!usb_hotplug_root_current(0, ADDRESS_PORT, generation));
            generation = p->owner.generation;
            check_address_owner(generation, USB_ROOT_ENUMERATING);
        } else {
            check_address_owner(generation + 1, USB_ROOT_DETACHED);
        }
        usb_hotplug_handle_root_port_status(0, ADDRESS_PORT, 0);
        check_address_owner(p->owner.generation, USB_ROOT_DETACHED);
    } else {
        if (reconnect) {
            for (unsigned n = 0; n < 2; ++n)
                timer = address_retry(prepare_configure(timer, ADDRESS_PORT), generation, 0);
            event_t abandoned = timer;
            usb_hotplug_handle_root_port_status(0, ADDRESS_PORT, 0);
            assert(!usb_hotplug_root_current(0, ADDRESS_PORT, generation));
            stale(abandoned);
            timer = attach(ADDRESS_PORT);
            uint64_t fresh = g_port_ctx[0][ADDRESS_PORT].owner.generation;
            assert(fresh > generation);
            uint64_t ticket = g_port_ctx[0][ADDRESS_PORT].pending_ticket;
            hp_root_status(0, ADDRESS_PORT, 0, generation);
            assert(ticket && g_port_ctx[0][ADDRESS_PORT].pending_ticket == ticket);
            assert(usb_hotplug_root_current(0, ADDRESS_PORT, fresh));
            generation = fresh;
            stale(abandoned);
        }
        unsigned retries = generic ? 0 : !strcmp(test, "address-once") ? 1 : 2;
        assert(generic || budget || reconnect || exhausted || retries == 1);
        for (unsigned n = 0; n < retries; ++n) {
            event_t attempt = prepare_after_polls(timer, ADDRESS_PORT, budget ? 5 : 0);
            timer = address_retry(attempt, generation, budget ? 3 : 0);
        }
        event_t final = prepare_after_polls(timer, ADDRESS_PORT, budget ? 5 : 0);
        unsigned count = queued;
        configure_result = generic ? 0 : exhausted ? XHCI_ROOT_ADDRESS_RETRY : 7;
        deliver(final);
        stale(final);
        assert(queued == count && configured == (reconnect ? 2u : 0u) + retries + 1);
        check_address_owner(generation, generic || exhausted ? USB_ROOT_RETAINED : USB_ROOT_CONFIGURED);
        /* Neither a duplicate connected event nor expired tickets can
         * revive a terminal failure or publish a second successful slot. */
        for (unsigned i = 1; i < count; ++i) stale(events[i]);
        observed_t before;
        observe(&before);
        usb_hotplug_handle_root_port_status(0, ADDRESS_PORT, (3u << 10) | 3u);
        unchanged(&before);
    }
    configure_result = 7;
    restart(ADDRESS_PORT, generation);
}

static void exhaustion(void)
{
    g_ticket[0] = (UINT64_MAX >> 10) - 2;
    event_t poll = start();
    event_t root = attach(1);
    assert(g_ticket[0] == UINT64_MAX >> 10);
    deliver(root);
    deliver(poll);
    assert(queued == 2 && g_poll_failed[0] && g_port_ctx[0][1].owner.phase == USB_ROOT_RETAINED);
    assert(!hp_pending(0) && !g_hp_active_enumerations[0]);
    g_port_ctx[0][1].owner.generation = UINT64_MAX;
    closed();
    usb_hotplug_init(0);
    uint64_t generation;
    assert(!usb_hotplug_begin_root(0, 1, &generation));
    reject_old(queued);
    assert(queued == 2 && g_poll_failed[0] && g_ticket[0] == UINT64_MAX >> 10);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    const char *test = argv[1];
    xhci_driver[0].max_ports = USB_ROOT_PORT_LIMIT;
    reject_entries();
    if (!strncmp(test, "address-", 8)) {
        address_cases(test);
    } else if (!strcmp(test, "exhaustion")) {
        exhaustion();
    } else if (!strcmp(test, "sequence")) {
        for (unsigned i = 0; i < 300; ++i) {
            event_t poll = start();
            event_t root = attach(1);
            assert(g_port_ctx[0][1].owner.generation == i+1);
            if (i) {
                stale(events[0]);
                stale(events[1]);
                stale(events[queued-3]);
            }
            closed();
            stale(poll);
            stale(root);
        }
        assert(queued == 600);
    } else {
        unsigned port = !strcmp(test, "last-port") ? 255 : !strcmp(test, "port-25") ? 25 : 1;
        event_t poll = start();
        event_t root = attach(port);
        uint64_t generation = g_port_ctx[0][port].owner.generation;
        if (!strcmp(test, "timers") || !strcmp(test, "last-port") || !strcmp(test, "port-25")) {
            assert(queued == 2);
        } else if (!strcmp(test, "close-timers") || !strcmp(test, "close-work")) {
            if (!strcmp(test, "close-work")) {
                (void)follow(root, hp_fsm_run, 0);
                (void)follow(poll, hp_hub_poll_dpc, 0);
            }
            close_before_drain();
            assert(!polls && !configured && g_poll_ticket[0] && g_port_ctx[0][port].pending_ticket);
        } else if (!strcmp(test, "work")) {
            (void)follow(root, hp_fsm_run, 0);
            (void)follow(poll, hp_hub_poll_dpc, 0);
        } else if (!strcmp(test, "reset")) {
            event_t dpc = follow(root, hp_fsm_run, 0);
            (void)follow(dpc, hp_timer_callback, 50);
        } else if (!strcmp(test, "ready")) {
            deliver(prepare_configure(root, port));
            usb_hotplug_handle_root_port_status(0, port, 0);
            assert(g_port_ctx[0][port].retired_slot && invalidated == 1);
        } else if (!strcmp(test, "queue-failure")) {
            fail_schedule = true;
            deliver(root);
            deliver(poll);
            for (unsigned i = 0; i < HP_RETRY_LIMIT; ++i) {
                assert(usb_hotplug_has_pending(0) && !g_poll_failed[0]);
                stale(events[queued-2]);
                stale(events[queued-1]);
                usb_hotplug_process_pending(0);
            }
            assert(!usb_hotplug_has_pending(0));
            fail_schedule = false;
            assert(g_poll_failed[0] && g_port_ctx[0][port].owner.phase == USB_ROOT_RETAINED);
        } else if (!strcmp(test, "enter")) {
            overlap(root, BEFORE_CONSUME);
        } else if (!strcmp(test, "locked-root")) {
            overlap(root, WITH_LOCK);
        } else if (!strcmp(test, "locked-hub")) {
            overlap(poll, WITH_LOCK);
        } else if (!strcmp(test, "nested-detach")) {
            event_t dpc = follow(root, hp_fsm_run, 0);
            assert(usb_hotplug_root_address(0, port, generation, 7));
            ports[port-1].PortSC = 0;
            overlap(dpc, INVALIDATE);
            assert(invalidated == 1);
        } else if (!strcmp(test, "direct-begin")) {
            overlap((event_t){direct_begin, (void *)4, 0}, BEFORE_CONSUME);
        } else if (!strcmp(test, "direct-event")) {
            overlap((event_t){direct_event, (void *)4, 0}, BEFORE_CONSUME);
        } else if (!strcmp(test, "direct-queue")) {
            overlap((event_t){direct_event, (void *)4, 0}, QUEUE);
        } else if (!strcmp(test, "direct-detach")) {
            deliver(prepare_configure(root, port));
            overlap((event_t){direct_detach, (void *)1, 0}, INVALIDATE);
            assert(invalidated == 1);
        } else if (!strcmp(test, "root-timer")) {
            overlap(root, QUEUE);
        } else if (!strcmp(test, "poll-timer")) {
            overlap(poll, QUEUE);
        } else if (!strcmp(test, "configure")) {
            overlap(prepare_configure(root, port), CONFIGURE);
        } else if (!strcmp(test, "hub-work")) {
            overlap(follow(poll, hp_hub_poll_dpc, 0), HUB);
        } else {
            assert(0 && "unknown test");
        }
        restart(port, generation);
    }
    printf("HOTPLUG case=%s issued=%u stale_checks=%u overlaps=%u polls=%u configured=%u PASS\n",
           test, queued, rejected, held, polls, configured);
}
