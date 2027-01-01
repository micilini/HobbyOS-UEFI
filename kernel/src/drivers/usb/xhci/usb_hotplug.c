#include "usb_hotplug.h"
#include "xhci.h"
#include "../../../core/spinlock.h"
#include "../../../core/dpc.h"
#include "../../../core/timers.h"
#include "../../../graphics/console.h"
#include "../../../core/clock.h"

#define HP_RETRY_LIMIT 3u
#define HP_ADDRESS_RETRY_LIMIT 2u
#define HP_CONNECTION_STABLE_MS 150u

enum { HP_WORDS = (USB_ROOT_PORT_LIMIT + 1u) / 64u, HP_SLOT_COUNT = 64u };
typedef struct { uint64_t words[HP_WORDS]; } hp_mask_t;
static uint64_t hp_bit(uint8_t port) { return UINT64_C(1) << (port & 63u); }

static spinlock_t g_hp_lock[XHCI_CONTROLLER_LIMIT] = {
    [0 ... XHCI_CONTROLLER_LIMIT - 1] = SPINLOCK_INITIALIZER(LOCK_CLASS_USB_HOTPLUG)
};
static hp_port_context_t g_port_ctx[XHCI_CONTROLLER_LIMIT][USB_ROOT_PORT_LIMIT + 1];
/* A root that owns a slot reserves its tree until the worker has confirmed
 * retirement. No stack allocation in the IRQ path, and a port with no
 * assigned slot needs no tree. Slot zero is never allocated. */
static usb_hub_retirement_t g_retired[XHCI_CONTROLLER_LIMIT][HP_SLOT_COUNT];
static uint64_t g_root_slots[XHCI_CONTROLLER_LIMIT];
static hp_mask_t g_retirement_mask[XHCI_CONTROLLER_LIMIT];
static uint8_t g_hp_initialized[XHCI_CONTROLLER_LIMIT];
static volatile uint32_t g_hp_active_enumerations[XHCI_CONTROLLER_LIMIT];
static volatile uint64_t g_hp_activity_generation[XHCI_CONTROLLER_LIMIT];
static volatile uint64_t g_hp_last_activity_ns[XHCI_CONTROLLER_LIMIT];
static uint64_t g_ticket[XHCI_CONTROLLER_LIMIT], g_poll_ticket[XHCI_CONTROLLER_LIMIT];
static bool g_poll_failed[XHCI_CONTROLLER_LIMIT];

/* One reserved retry per port and one for hub polling (bit zero). The
 * worker can observe the mask without locking in the periodic poll path.
 * The retry payload itself is only accessed under the controller lock. */
typedef struct {
    uint64_t generation;
    uint32_t delay;
    unsigned attempts;
} hp_retry_t;

static hp_retry_t g_retries[XHCI_CONTROLLER_LIMIT][USB_ROOT_PORT_LIMIT + 1];
static hp_mask_t g_pending[XHCI_CONTROLLER_LIMIT];

static bool hp_pending(unsigned hc)
{
    for (unsigned w = 0; w < HP_WORDS; ++w)
        if (__atomic_load_n(&g_pending[hc].words[w], __ATOMIC_ACQUIRE)) return true;
    return false;
}

/* Tickets are monotonically issued across controller restarts. A queued
 * timer holds only a ticket, never a pointer to a controller or DMA ring.
 * This gate covers callbacks from before ticket consumption to their last
 * register access, including any requeue. */
#define HP_CLOSED (1u << 31)
static unsigned g_callbacks[XHCI_CONTROLLER_LIMIT];

/* Bits 0..7 select the port, 8..9 select the controller and the high
 * 54 bits identify a submission. Never recycle tickets at exhaustion. */
#define HP_TICKET_SHIFT 10u
_Static_assert(sizeof(uintptr_t) == 8 && XHCI_CONTROLLER_LIMIT <= 4, "USB callback cookie capacity");
static unsigned hp_cookie_controller(void *cookie)
{
    return ((uintptr_t)cookie >> 8) & 3u;
}

static void *hp_cookie(unsigned hc, uint8_t port, uint64_t ticket)
{
    return (void *)(uintptr_t)((ticket << HP_TICKET_SHIFT) | (hc << 8) | port);
}

static bool hp_enter(unsigned hc)
{
    unsigned state = __atomic_load_n(&g_callbacks[hc], __ATOMIC_ACQUIRE);
    while (state < HP_CLOSED - 1u) {
        if (__atomic_compare_exchange_n(&g_callbacks[hc], &state, state + 1u, false,
                                         __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return true;
    }
    return false;
}

static void hp_leave(unsigned hc)
{
    __atomic_sub_fetch(&g_callbacks[hc], 1u, __ATOMIC_RELEASE);
}

void usb_hotplug_close_admission(unsigned hc)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return;
    __atomic_fetch_or(&g_callbacks[hc], HP_CLOSED, __ATOMIC_ACQ_REL);
}

static bool hp_closed(unsigned hc)
{
    return (__atomic_load_n(&g_callbacks[hc], __ATOMIC_ACQUIRE) & HP_CLOSED) != 0;
}

static uint64_t g_poll_completions[XHCI_CONTROLLER_LIMIT];

static void hp_readiness_activity(unsigned hc)
{
    __atomic_add_fetch(&g_hp_activity_generation[hc], 1, __ATOMIC_RELAXED);
    __atomic_store_n(&g_hp_last_activity_ns[hc], clock_monotonic_ns(),
                     __ATOMIC_RELEASE);
}

static void hp_readiness_begin(unsigned hc, hp_port_context_t *port)
{
    if (!port || __atomic_exchange_n(&port->readiness_active, 1,
                                     __ATOMIC_ACQ_REL))
        return;
    __atomic_add_fetch(&g_hp_active_enumerations[hc], 1, __ATOMIC_ACQ_REL);
    hp_readiness_activity(hc);
}

static void hp_readiness_end(unsigned hc, hp_port_context_t *port)
{
    if (!port || !__atomic_exchange_n(&port->readiness_active, 0,
                                      __ATOMIC_ACQ_REL))
        return;
    uint32_t active = __atomic_load_n(&g_hp_active_enumerations[hc],
                                      __ATOMIC_ACQUIRE);
    while (active && !__atomic_compare_exchange_n(
        &g_hp_active_enumerations[hc], &active, active - 1u, false,
        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {}
    hp_readiness_activity(hc);
}

static void hp_fsm_run(void *ctx);
static void hp_timer_callback(void *ctx);

static void hp_hub_poll_dpc(void *ctx);
static void hp_hub_poll_timer_cb(void *ctx);
static void hp_poll_schedule(unsigned hc, bool timer);

_Static_assert(offsetof(xhci_port_regs_t, PortSC) % sizeof(uint32_t) == 0,
               "xHCI PortSC must be naturally aligned");

static volatile uint32_t *hp_portsc_reg(unsigned hc, uint8_t port_1based)
{
    size_t offset = (size_t)(port_1based - 1u) *
                        sizeof(xhci_port_regs_t) +
                    offsetof(xhci_port_regs_t, PortSC);
    return (volatile uint32_t *)((volatile uint8_t *)xhci_driver[hc].port_regs +
                                 offset);
}

static uint32_t hp_read_portsc(unsigned hc, uint8_t port_1based)
{
    if (port_1based == 0 || port_1based > xhci_driver[hc].max_ports)
        return 0;
    return xhci_driver[hc].port_regs[port_1based - 1].PortSC;
}

static void hp_write_portsc(unsigned hc, uint8_t port_1based, uint32_t val)
{
    if (port_1based == 0 || port_1based > xhci_driver[hc].max_ports)
        return;
    volatile uint32_t *reg = hp_portsc_reg(hc, port_1based);

    *reg = val;
}

/* Called only after new submissions have been closed and all other driver
 * activity has drained. A false result requires a retry or quarantine. */
bool usb_hotplug_quiesce(unsigned hc)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return false;
    usb_hotplug_close_admission(hc);
    if (__atomic_load_n(&g_callbacks[hc], __ATOMIC_ACQUIRE) != HP_CLOSED)
        return false;
    irq_flags_t flags = spin_lock_irqsave(&g_hp_lock[hc]);
    g_poll_ticket[hc] = 0;
    g_poll_failed[hc] = false;
    g_retirement_mask[hc] = (hp_mask_t){0};
    g_root_slots[hc] = 0;
    for (unsigned w = 0; w < HP_WORDS; ++w)
        __atomic_store_n(&g_pending[hc].words[w], 0, __ATOMIC_RELEASE);
    for (unsigned slot = 1; slot < HP_SLOT_COUNT; ++slot)
        g_retired[hc][slot].count = 0;
    for (unsigned i = 0; i <= USB_ROOT_PORT_LIMIT; ++i) {
        g_retries[hc][i] = (hp_retry_t){0};
        hp_port_context_t *port = &g_port_ctx[hc][i];
        uint64_t generation = port->owner.generation;
        *port = (hp_port_context_t){ .owner.generation = generation };
    }
    __atomic_store_n(&g_hp_active_enumerations[hc], 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_hp_initialized[hc], 0, __ATOMIC_RELEASE);
    hp_readiness_activity(hc);
    spin_unlock_irqrestore(&g_hp_lock[hc], flags);
    return true;
}

void usb_hotplug_init(unsigned hc)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return;
    if (__atomic_load_n(&g_hp_initialized[hc], __ATOMIC_ACQUIRE))
        return;

    /* The statically named lock also protects callbacks from older boots. */
    __atomic_store_n(&g_hp_active_enumerations[hc], 0, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_hp_activity_generation[hc], 1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_hp_last_activity_ns[hc], clock_monotonic_ns(),
                     __ATOMIC_RELEASE);

    for (unsigned i = 0; i <= USB_ROOT_PORT_LIMIT; i++)
    {
        g_port_ctx[hc][i].state = HP_STATE_IDLE;
        g_port_ctx[hc][i].root_port_1based = i;
        g_port_ctx[hc][i].retries = 0;
        g_port_ctx[hc][i].slot_id = 0;
        g_port_ctx[hc][i].readiness_active = 0;
    }

    __atomic_store_n(&g_callbacks[hc], 0, __ATOMIC_RELEASE);
    hp_poll_schedule(hc, true);
    __atomic_store_n(&g_hp_initialized[hc], 1, __ATOMIC_RELEASE);
    console_write_debug("[USB] Hotplug State Machine Initialized.\n");
}

/* Callback cookies contain immutable ticket/port values, never a pointer to
 * mutable lifecycle state. A ticket is consumed exactly once under the lock. */
static bool valid_port(unsigned hc, uint8_t port)
{ return port && port <= xhci_driver[hc].max_ports; }

static bool hp_protocol_allowed(unsigned hc, uint8_t port)
{
    uint8_t major = xhci_driver[hc].root_protocol[port];
    return !xhci_driver[hc].protocols_declared || major == 2 || major == 3;
}

/* Direct producers also pin the controller before checking its port count.
 * Keep admission through the last slot invalidation or queue submission. */
static bool hp_submission_enter(unsigned hc, uint8_t port)
{
    if (!__atomic_load_n(&g_hp_initialized[hc], __ATOMIC_ACQUIRE) || !hp_enter(hc))
        return false;
    if (valid_port(hc, port))
        return true;
    hp_leave(hc);
    return false;
}

static void hp_fail_locked(unsigned hc, uint8_t port, uint64_t generation)
{
    if (!port) {
        g_poll_failed[hc] = true;
        g_poll_ticket[hc] = 0;
        return;
    }
    hp_port_context_t *p = &g_port_ctx[hc][port];
    if (usb_root_matches(&p->owner, generation)) {
        p->owner.phase = USB_ROOT_RETAINED; p->state = HP_STATE_ERROR;
        p->pending_ticket = 0; hp_readiness_end(hc, p);
    }
}

static void hp_fail(unsigned hc, uint8_t port, uint64_t generation)
{
    irq_flags_t flags = spin_lock_irqsave(&g_hp_lock[hc]);
    hp_fail_locked(hc, port, generation);
    spin_unlock_irqrestore(&g_hp_lock[hc], flags);
}

/* Every attempt, including a retry, issues a different cookie. Invalidate
 * a rejected submission before retaining its obligation. Late deliveries
 * cannot consume its replacement even after a controller restart. */
static void hp_try_queue(unsigned hc, uint8_t port, hp_retry_t request)
{
    uint64_t bit = hp_bit(port);
    uint64_t *word = &g_pending[hc].words[port / 64u];
    irq_flags_t flags = spin_lock_irqsave(&g_hp_lock[hc]);
    hp_port_context_t *p = &g_port_ctx[hc][port];
    uint64_t *pending = port ? &p->pending_ticket : &g_poll_ticket[hc];
    if (hp_closed(hc) || *pending || (__atomic_load_n(word, __ATOMIC_RELAXED) & bit) ||
        (port ? !usb_root_matches(&p->owner, request.generation) : g_poll_failed[hc])) {
        spin_unlock_irqrestore(&g_hp_lock[hc], flags);
        return;
    }
    if (g_ticket[hc] >= (UINT64_MAX >> HP_TICKET_SHIFT)) {
        hp_fail_locked(hc, port, request.generation);
        spin_unlock_irqrestore(&g_hp_lock[hc], flags);
        console_write_debug("[USB] Hotplug ticket space exhausted.\\n");
        return;
    }
    uint64_t ticket = ++g_ticket[hc];
    *pending = ticket;
    if (port) p->pending_generation = request.generation;
    spin_unlock_irqrestore(&g_hp_lock[hc], flags);

    void *cookie = hp_cookie(hc, port, ticket);
    int result = request.delay ?
        timers_add(request.delay, port ? hp_timer_callback : hp_hub_poll_timer_cb, cookie) :
        dpc_enqueue(port ? hp_fsm_run : hp_hub_poll_dpc, cookie);
    if (result >= 0) return;

    bool exhausted = false;
    flags = spin_lock_irqsave(&g_hp_lock[hc]);
    if (*pending == ticket) {
        *pending = 0;
        if (request.attempts < HP_RETRY_LIMIT) {
            ++request.attempts;
            g_retries[hc][port] = request;
            __atomic_fetch_or(word, bit, __ATOMIC_RELEASE);
        } else {
            hp_fail_locked(hc, port, request.generation);
            exhausted = true;
        }
    }
    spin_unlock_irqrestore(&g_hp_lock[hc], flags);
    if (exhausted)
        console_write_debug("[USB] Hotplug queue retries exhausted.\\n");
}

static void hp_schedule(unsigned hc, uint8_t port, uint64_t generation, uint32_t delay)
{
    hp_try_queue(hc, port, (hp_retry_t){.generation = generation, .delay = delay});
}

static bool hp_consume(unsigned hc, void *ctx, uint8_t *port, uint64_t *generation)
{
    uint64_t cookie = (uintptr_t)ctx, ticket = cookie >> HP_TICKET_SHIFT;
    *port = cookie & UINT8_MAX;
    if (!ticket || !valid_port(hc, *port)) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_hp_lock[hc]);
    hp_port_context_t *p = &g_port_ctx[hc][*port];
    bool ok = p->pending_ticket == ticket && usb_root_matches(&p->owner, p->pending_generation);
    if (ok) { *generation = p->pending_generation; p->pending_ticket = 0; }
    spin_unlock_irqrestore(&g_hp_lock[hc], flags);
    return ok;
}
static void hp_timer_callback_active(unsigned hc, void *ctx);
static void hp_timer_callback(void *ctx)
{
    unsigned hc = hp_cookie_controller(ctx);
    if (hc >= XHCI_CONTROLLER_LIMIT || !hp_enter(hc)) return;
    hp_timer_callback_active(hc, ctx);
    hp_leave(hc);
}

static void hp_timer_callback_active(unsigned hc, void *ctx)
{
    uint8_t port; uint64_t generation;
    if (hp_consume(hc, ctx, &port, &generation)) hp_schedule(hc, port, generation, 0);
}

bool usb_hotplug_begin_root(unsigned hc, uint8_t port, uint64_t *generation)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return false;
    if (!generation || !hp_submission_enter(hc, port)) return false;
    if (!hp_protocol_allowed(hc, port)) { hp_leave(hc); return false; }
    irq_flags_t flags = spin_lock_irqsave(&g_hp_lock[hc]);
    hp_port_context_t *p = &g_port_ctx[hc][port];
    bool ok = !p->retired_slot && usb_root_claim(&p->owner, generation);
    if (ok) {
        p->state = HP_STATE_CONFIGURE_DEVICE;
        p->retries = p->address_retries = 0;
        hp_readiness_begin(hc, p);
    }
    spin_unlock_irqrestore(&g_hp_lock[hc], flags);
    hp_leave(hc);
    return ok;
}
bool usb_hotplug_root_current(unsigned hc, uint8_t port, uint64_t generation)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return false;
    if (!valid_port(hc, port)) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_hp_lock[hc]);
    bool ok = usb_root_matches(&g_port_ctx[hc][port].owner, generation);
    spin_unlock_irqrestore(&g_hp_lock[hc], flags); return ok;
}
bool usb_hotplug_root_identity(unsigned hc, uint8_t port, uint64_t *generation)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return false;
    if (!valid_port(hc, port) || !generation) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_hp_lock[hc]);
    hp_port_context_t *p = &g_port_ctx[hc][port];
    bool ok = p->owner.slot && usb_root_matches(&p->owner, p->owner.generation);
    if (ok) *generation = p->owner.generation;
    spin_unlock_irqrestore(&g_hp_lock[hc], flags); return ok;
}
bool usb_hotplug_root_address(unsigned hc, uint8_t port, uint64_t generation, uint8_t slot)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return false;
    if (!valid_port(hc, port)) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_hp_lock[hc]);
    hp_port_context_t *p = &g_port_ctx[hc][port];
    /* Hardware may recycle a just-disabled slot before its previous worker
     * returns. Refuse publication until the former tree has been released. */
    bool ok = !p->retired_slot && slot && slot < HP_SLOT_COUNT &&
              !(g_root_slots[hc] & hp_bit(slot)) && usb_root_address(&p->owner, generation, slot);
    if (ok) {
        g_root_slots[hc] |= hp_bit(slot);
        p->slot_id = slot;
    }
    spin_unlock_irqrestore(&g_hp_lock[hc], flags); return ok;
}
bool usb_hotplug_finish_root(unsigned hc, uint8_t port, uint64_t generation, bool success)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return false;
    if (!valid_port(hc, port)) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_hp_lock[hc]);
    hp_port_context_t *p = &g_port_ctx[hc][port];
    bool current = usb_root_matches(&p->owner, generation);
    bool ok = usb_root_finish(&p->owner, generation, success);
    if (current) { p->state = ok ? HP_STATE_DONE : HP_STATE_ERROR; hp_readiness_end(hc, p); }
    spin_unlock_irqrestore(&g_hp_lock[hc], flags); return ok;
}

typedef enum { HP_RETIRED, HP_RETIRING, HP_RETIRE_FAILED } hp_retirement_t;

/* A new attach or another detach cannot erase an older slot obligation.
 * Both the IRQ snapshot and the worker hold exclusive ownership of the
 * slot's tree while busy. Neither operation holds the hotplug lock. */
static hp_retirement_t hp_retire_pending(unsigned hc, uint8_t port)
{
    irq_flags_t flags = spin_lock_irqsave(&g_hp_lock[hc]);
    hp_port_context_t *p = &g_port_ctx[hc][port];
    if (!p->retired_slot || p->retirement_busy || p->retirement_failed) {
        hp_retirement_t result = p->retirement_failed ? HP_RETIRE_FAILED :
                                 p->retirement_busy ? HP_RETIRING : HP_RETIRED;
        spin_unlock_irqrestore(&g_hp_lock[hc], flags);
        return result;
    }
    p->retirement_busy = true;
    uint8_t slot = p->retired_slot;
    spin_unlock_irqrestore(&g_hp_lock[hc], flags);

    bool ok = usb_hub_retire_tree(hc, &g_retired[hc][slot]);
    flags = spin_lock_irqsave(&g_hp_lock[hc]);
    p->retirement_busy = false;
    p->retirement_failed = !ok;
    if (ok) {
        p->retired_slot = 0;
        g_root_slots[hc] &= ~hp_bit(slot);
    }
    g_retirement_mask[hc].words[port / 64u] &= ~hp_bit(port);
    spin_unlock_irqrestore(&g_hp_lock[hc], flags);
    return ok ? HP_RETIRED : HP_RETIRE_FAILED;
}

static void hp_fsm_run_active(unsigned hc, void *ctx);
static void hp_fsm_run(void *ctx)
{
    unsigned hc = hp_cookie_controller(ctx);
    if (hc >= XHCI_CONTROLLER_LIMIT || !hp_enter(hc)) return;
    hp_fsm_run_active(hc, ctx);
    hp_leave(hc);
}

static void hp_root_status(unsigned hc, uint8_t port, uint32_t portsc, uint64_t expected_generation);

/* The controller has already retired the unpublished slot. Keep the same
 * enumeration and readiness pin while the port settles before a fresh
 * reset. Reset polls and queue admission have independent budgets. */
static bool hp_retry_address(unsigned hc, uint8_t port, uint64_t generation)
{
    irq_flags_t flags = spin_lock_irqsave(&g_hp_lock[hc]);
    hp_port_context_t *p = &g_port_ctx[hc][port];
    bool owned = !hp_closed(hc) && p->state == HP_STATE_CONFIGURE_DEVICE &&
                 p->owner.phase == USB_ROOT_ENUMERATING &&
                 usb_root_matches(&p->owner, generation) &&
                 !p->owner.slot && !p->retired_slot && !p->retirement_busy &&
                 !p->retirement_failed && !p->pending_ticket;
    bool disconnected = owned && !(hp_read_portsc(hc, port) & 1u);
    bool retry = owned && !disconnected && p->address_retries < HP_ADDRESS_RETRY_LIMIT;
    if (retry) {
        ++p->address_retries;
        p->retries = 0;
        p->state = HP_STATE_WAIT_CONNECTION_STABLE;
    }
    spin_unlock_irqrestore(&g_hp_lock[hc], flags);
    if (disconnected) hp_root_status(hc, port, 0, generation);
    if (retry) {
        console_write_debug("[HP] Address transaction failed. Retired slot, scheduling port reset.\n");
        hp_schedule(hc, port, generation, HP_CONNECTION_STABLE_MS);
    }
    return retry;
}

static void hp_fsm_run_active(unsigned hc, void *ctx)
{
    uint8_t port; uint64_t generation;
    if (!hp_consume(hc, ctx, &port, &generation)) return;
    uint32_t sc = hp_read_portsc(hc, port);
    if (!(sc & 1u)) { hp_root_status(hc, port, sc, generation); return; }
    hp_state_t state;
    uint8_t retired;
    irq_flags_t flags = spin_lock_irqsave(&g_hp_lock[hc]);
    hp_port_context_t *p = &g_port_ctx[hc][port];
    if (!usb_root_matches(&p->owner, generation)) { spin_unlock_irqrestore(&g_hp_lock[hc], flags); return; }
    state = p->state; retired = p->retired_slot;
    spin_unlock_irqrestore(&g_hp_lock[hc], flags);
    if (retired) {
        hp_retirement_t result = hp_retire_pending(hc, port);
        if (result == HP_RETIRING) { hp_schedule(hc, port, generation, 50); return; }
        if (result == HP_RETIRE_FAILED) { hp_fail(hc, port, generation); return; }
        sc = hp_read_portsc(hc, port);
        if (!(sc & 1u)) { hp_root_status(hc, port, sc, generation); return; }
    }
    if (!usb_hotplug_root_current(hc, port, generation)) return;
    if (state == HP_STATE_WAIT_CONNECTION_STABLE) {
        flags = spin_lock_irqsave(&g_hp_lock[hc]);
        if (!usb_root_matches(&p->owner, generation)) {
            spin_unlock_irqrestore(&g_hp_lock[hc], flags);
            return;
        }
        sc = hp_read_portsc(hc, port);
        if (!(sc & 1u)) {
            spin_unlock_irqrestore(&g_hp_lock[hc], flags);
            hp_root_status(hc, port, sc, generation);
            return;
        }
        hp_write_portsc(hc, port, (sc & (1u << 9)) | (1u << 4));
        p->state = HP_STATE_WAIT_RESET;
        spin_unlock_irqrestore(&g_hp_lock[hc], flags);
        hp_schedule(hc, port, generation, 50);
    } else if (state == HP_STATE_WAIT_RESET) {
        if (sc & (1u << 1)) {
            flags = spin_lock_irqsave(&g_hp_lock[hc]);
            if (usb_root_matches(&p->owner, generation)) p->state = HP_STATE_CONFIGURE_DEVICE;
            spin_unlock_irqrestore(&g_hp_lock[hc], flags);
            hp_schedule(hc, port, generation, 0);
        } else {
            flags = spin_lock_irqsave(&g_hp_lock[hc]);
            bool retry = usb_root_matches(&p->owner, generation) && p->retries++ < 5;
            spin_unlock_irqrestore(&g_hp_lock[hc], flags);
            if (retry) hp_schedule(hc, port, generation, 50); else hp_fail(hc, port, generation);
        }
    } else if (state == HP_STATE_CONFIGURE_DEVICE) {
        int slot = xhci_configure_owned_root(hc, port - 1, (sc >> 10) & 15, generation);
        if (slot == XHCI_ROOT_ADDRESS_RETRY && hp_retry_address(hc, port, generation)) return;
        if (usb_hotplug_finish_root(hc, port, generation, slot > 0)) console_write_debug("[HP] Enumeration DONE.\n");
        else console_write_debug("[HP] Enumeration failed or attachment retired.\n");
    }
}

static void hp_root_status(unsigned hc, uint8_t port, uint32_t portsc, uint64_t expected_generation)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return;
    if (!hp_submission_enter(hc, port)) return;
    if (!hp_protocol_allowed(hc, port)) { hp_leave(hc); return; }
    uint64_t generation = 0; uint8_t detached = 0;
    irq_flags_t flags = spin_lock_irqsave(&g_hp_lock[hc]);
    hp_port_context_t *p = &g_port_ctx[hc][port];
    /* A worker's disconnect sample may predate an interrupt that already
     * admitted a replacement. Validate and detach in the same critical section. */
    if (expected_generation && !usb_root_matches(&p->owner, expected_generation)) {
        spin_unlock_irqrestore(&g_hp_lock[hc], flags);
        hp_leave(hc);
        return;
    }
    bool connected = (portsc & 1u) != 0;
    bool replaced = (portsc & (1u << 17)) && p->owner.phase == USB_ROOT_CONFIGURED;
    if ((!connected || replaced) && p->owner.phase != USB_ROOT_DETACHED) {
        detached = usb_root_detach(&p->owner);
        __atomic_fetch_and(&g_pending[hc].words[port / 64u], ~hp_bit(port), __ATOMIC_RELEASE);
        p->pending_ticket = 0; p->slot_id = 0;
        if (detached) {
            p->retired_slot = detached;
            p->retirement_busy = true;
            g_retirement_mask[hc].words[port / 64u] |= hp_bit(port);
        }
        p->state = HP_STATE_IDLE; hp_readiness_end(hc, p);
    }
    if (connected && usb_root_claim(&p->owner, &generation)) {
        p->state = HP_STATE_WAIT_CONNECTION_STABLE;
        p->retries = p->address_retries = 0;
        hp_readiness_begin(hc, p);
    }
    spin_unlock_irqrestore(&g_hp_lock[hc], flags);
    if (detached) {
        usb_hub_disconnect_tree(hc, detached, &g_retired[hc][detached]);
        flags = spin_lock_irqsave(&g_hp_lock[hc]);
        p->retirement_busy = false;
        spin_unlock_irqrestore(&g_hp_lock[hc], flags);
    }
    if (generation) hp_schedule(hc, port, generation, HP_CONNECTION_STABLE_MS);
    hp_leave(hc);
}

void usb_hotplug_handle_root_port_status(unsigned hc, uint8_t port, uint32_t portsc)
{
    hp_root_status(hc, port, portsc, 0);
}

static void hp_poll_schedule(unsigned hc, bool timer)
{
    uint32_t delay = __atomic_load_n(&g_hp_initialized[hc], __ATOMIC_ACQUIRE) ? 1000 : 2000;
    hp_try_queue(hc, 0, (hp_retry_t){.delay = timer ? delay : 0});
}

static bool hp_poll_consume(unsigned hc, void *ctx)
{
    if ((uintptr_t)ctx & UINT8_MAX) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_hp_lock[hc]);
    bool valid = !g_poll_failed[hc] && g_poll_ticket[hc] && g_poll_ticket[hc] == ((uintptr_t)ctx >> HP_TICKET_SHIFT);
    if (valid) g_poll_ticket[hc] = 0;
    spin_unlock_irqrestore(&g_hp_lock[hc], flags); return valid;
}
static void hp_hub_poll_dpc_active(unsigned hc, void *ctx);
static void hp_hub_poll_dpc(void *ctx)
{
    unsigned hc = hp_cookie_controller(ctx);
    if (hc >= XHCI_CONTROLLER_LIMIT || !hp_enter(hc)) return;
    hp_hub_poll_dpc_active(hc, ctx);
    hp_leave(hc);
}

static void hp_hub_poll_dpc_active(unsigned hc, void *ctx)
{
    if (!hp_poll_consume(hc, ctx)) return;
    /* Retire unplugged devices even if the port stays empty. */
    irq_flags_t flags = spin_lock_irqsave(&g_hp_lock[hc]);
    hp_mask_t snapshot = g_retirement_mask[hc];
    spin_unlock_irqrestore(&g_hp_lock[hc], flags);
    for (unsigned w = 0; w < HP_WORDS; ++w)
        for (uint64_t mask = snapshot.words[w]; mask; mask &= mask - 1u)
            (void)hp_retire_pending(hc, w * 64u + (unsigned)__builtin_ctzll(mask));
    if (usb_hub_get_count(hc) > 0) usb_hub_poll_all(hc);
    __atomic_add_fetch(&g_poll_completions[hc],1,__ATOMIC_RELEASE);
    hp_poll_schedule(hc, true);
}
static void hp_hub_poll_timer_cb_active(unsigned hc, void *ctx);
static void hp_hub_poll_timer_cb(void *ctx)
{
    unsigned hc = hp_cookie_controller(ctx);
    if (hc >= XHCI_CONTROLLER_LIMIT || !hp_enter(hc)) return;
    hp_hub_poll_timer_cb_active(hc, ctx);
    hp_leave(hc);
}

static void hp_hub_poll_timer_cb_active(unsigned hc, void *ctx)
{
    if (hp_poll_consume(hc, ctx)) hp_poll_schedule(hc, false);
}

bool usb_hotplug_has_pending(unsigned hc)
{
    return hc < XHCI_CONTROLLER_LIMIT && !hp_closed(hc) && hp_pending(hc);
}

void usb_hotplug_process_pending(unsigned hc)
{
    if (!usb_hotplug_has_pending(hc) || !hp_enter(hc)) return;
    /* At most one attempt per bit in this pass. Never spin waiting for
     * queue space or submit work while holding the hotplug lock. */
    for (unsigned w = 0; w < HP_WORDS; ++w) {
        uint64_t *word = &g_pending[hc].words[w];
        uint64_t mask = __atomic_load_n(word, __ATOMIC_ACQUIRE);
        while (mask) {
            unsigned port = w * 64u + (unsigned)__builtin_ctzll(mask);
            uint64_t bit = hp_bit(port);
            mask &= ~bit;
            irq_flags_t flags = spin_lock_irqsave(&g_hp_lock[hc]);
            uint64_t old = __atomic_fetch_and(word, ~bit, __ATOMIC_ACQ_REL);
            hp_retry_t request = g_retries[hc][port];
            spin_unlock_irqrestore(&g_hp_lock[hc], flags);
            if (old & bit) hp_try_queue(hc, port, request);
        }
    }
    hp_leave(hc);
}

bool usb_hotplug_controller_readiness(unsigned hc, usb_hotplug_readiness_snapshot_t *out)
{
    if (hc >= XHCI_CONTROLLER_LIMIT || !out) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_hp_lock[hc]);
    out->failed = g_poll_failed[hc];
    out->pending_retries = hp_pending(hc);
    for (unsigned w = 0; w < HP_WORDS; ++w)
        out->pending_retries |= g_retirement_mask[hc].words[w] != 0;
    out->poll_completions = __atomic_load_n(&g_poll_completions[hc],__ATOMIC_ACQUIRE);
    out->initialized = __atomic_load_n(&g_hp_initialized[hc], __ATOMIC_ACQUIRE);
    unsigned ports = out->initialized ? xhci_driver[hc].max_ports : 0;
    for (unsigned i=1;i<=ports;++i)
        out->failed |= g_port_ctx[hc][i].retirement_failed ||
                       g_port_ctx[hc][i].owner.phase == USB_ROOT_RETAINED;
    out->active_enumerations = __atomic_load_n(&g_hp_active_enumerations[hc],
                                               __ATOMIC_ACQUIRE);
    out->activity_generation = __atomic_load_n(&g_hp_activity_generation[hc],
                                               __ATOMIC_ACQUIRE);
    out->last_activity_ns = __atomic_load_n(&g_hp_last_activity_ns[hc],
                                            __ATOMIC_ACQUIRE);
    spin_unlock_irqrestore(&g_hp_lock[hc], flags);
    return out->active_enumerations <= USB_ROOT_PORT_LIMIT;
}

/* The global readiness observer never holds two controller locks. Keep
 * completed polls and activity monotonic through a single-controller stop. */
bool usb_hotplug_readiness_snapshot(usb_hotplug_readiness_snapshot_t *out)
{
    if (!out) return false;
    usb_hotplug_readiness_snapshot_t all = {0};
    for (unsigned hc = 0; hc < XHCI_CONTROLLER_LIMIT; ++hc) {
        usb_hotplug_readiness_snapshot_t one;
        if (!usb_hotplug_controller_readiness(hc, &one)) return false;
        all.initialized |= one.initialized;
        all.failed |= one.failed;
        all.pending_retries |= one.pending_retries;
        all.active_enumerations += one.active_enumerations;
        all.activity_generation += one.activity_generation;
        all.poll_completions += one.poll_completions;
        if (one.last_activity_ns > all.last_activity_ns)
            all.last_activity_ns = one.last_activity_ns;
    }
    if (all.pending_retries) all.initialized = 0;
    *out = all;
    return true;
}

bool usb_hotplug_owner_snapshot(unsigned hc, uint8_t port, usb_root_owner_t *out)
{
    if (hc >= XHCI_CONTROLLER_LIMIT || !out || !hp_submission_enter(hc, port)) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_hp_lock[hc]);
    *out = g_port_ctx[hc][port].owner;
    spin_unlock_irqrestore(&g_hp_lock[hc], flags);
    hp_leave(hc);
    return true;
}
