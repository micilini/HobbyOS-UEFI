/* Exercise the production hub and hotplug code together. Hardware replies
 * and scheduling are explicit seams. Every controller uses the same ports,
 * slot numbers, lifecycle values and initial ticket sequence. */
#include <assert.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef HOTPLUG_UNIT
#define HOTPLUG_UNIT "../kernel/src/drivers/usb/xhci/usb_hotplug.c"
#endif
#ifndef HUB_UNIT
#define HUB_UNIT "../kernel/src/drivers/usb/xhci/usb_hub.c"
#endif
#include HOTPLUG_UNIT
#include HUB_UNIT

_Static_assert(XHCI_CONTROLLER_LIMIT == 4 && USB_ROOT_PORT_LIMIT == 255, "fixture geometry");
enum { HCS = XHCI_CONTROLLER_LIMIT, LAST = USB_ROOT_PORT_LIMIT };
typedef struct {
    timer_callback_t run;
    void *cookie;
    uint64_t delay;
} event_t;

typedef struct {
    event_t submitted[LAST + 1];
    uint64_t last_ticket;
    unsigned issued, rejected, allocations, releases, configurations, disables;
    unsigned status_reads, expired_at, max_port, copies, frees, failures;
    uint8_t downstream_slot;
    bool refuse, connected, expired, changed;
    uint8_t disconnect_order[64], disable_order[64], fail_disable;
    unsigned disconnected, attempts;
    void *transfer, *config;
    usb_device_context_t child;
} fake_t;

xhci_controller_t xhci_driver[HCS];
static xhci_port_regs_t regs[HCS][LAST];
static xhci_trb_t ring[HCS];
static fake_t mock[HCS];
static _Thread_local unsigned expected;
static _Thread_local bool pause_status, pause_disable, irq;
static uint64_t now;
static pthread_barrier_t meet;
static bool probing;
static unsigned probe_order[64], diagnostics;
static unsigned expected_usb2, expected_usb3, expected_conflicts, expected_invalid;
static uint64_t controller_deadline[HCS];
static uint32_t protocol[48];

static bool xhci_extension_range(unsigned hc, uint64_t address, size_t bytes)
{
    return hc == expected && address >= 0x100 && address + bytes <= 0x100 + sizeof(protocol) &&
           (bytes == 4 || bytes == 12);
}

static void *xhci_register_pointer(unsigned hc, uint64_t address, size_t bytes)
{
    assert(hc == expected && address >= 0x100 && address + bytes <= 0x100 + sizeof(protocol) && bytes == 4);
    return &protocol[(address - 0x100) / 4];
}

static int xhci_port_reset_hs_style(volatile xhci_port_regs_t *port, int index, int usb3)
{
    (void)port; (void)index; (void)usb3;
    assert(0 && "all connected roots already enabled");
    return 0;
}

void serial_write_all(const char *line)
{
    char expected_line[144];
    unsigned total = xhci_driver[expected].max_ports;
    snprintf(expected_line, sizeof(expected_line),
             "[USB_ROOT_PORTS] hc=%u reported=%u usb2=%u usb3=%u excluded=%u conflicts=%u invalid=%u\n",
             expected, total, expected_usb2, expected_usb3, total - expected_usb2 - expected_usb3,
             expected_conflicts, expected_invalid);
    assert(!strcmp(line, expected_line));
    ++diagnostics;
}

void console_write(const char *line) { (void)line; assert(0 && "boot report is serial only"); }

#define ksnprintf snprintf
#include PROBE_UNIT
#undef ksnprintf

static void rendezvous(void)
{
    int result = pthread_barrier_wait(&meet);
    assert(result == 0 || result == PTHREAD_BARRIER_SERIAL_THREAD);
}

irq_flags_t spin_lock_irqsave(spinlock_t *lock)
{
    assert(!__atomic_exchange_n(&lock->word, SPINLOCK_HELD, __ATOMIC_ACQUIRE));
    return 512;
}

void spin_unlock_irqrestore(spinlock_t *lock, irq_flags_t flags)
{
    assert(flags == 512);
    assert(__atomic_exchange_n(&lock->word, 0, __ATOMIC_RELEASE) == SPINLOCK_HELD);
}

uint64_t clock_monotonic_ns(void)
{
    return __atomic_add_fetch(&now, 1, __ATOMIC_RELAXED);
}

void console_write_debug(const char *s)
{
    if (strstr(s, "queue retries exhausted")) ++mock[expected].failures;
}
void console_print_dec_debug(uint64_t n) { (void)n; }
void console_print_hex_debug(uint64_t n) { (void)n; }
void console_set_color_debug(uint32_t a, uint32_t b) { (void)a; (void)b; }
void timer_sleep(uint64_t ms) { assert(ms && ms <= 100); }

static fake_t *device(unsigned hc)
{
    assert(hc == expected && hc < HCS);
    assert(!g_hp_lock[hc].word && !g_usb_hub_lock[hc].word);
    return &mock[hc];
}

static int submit(timer_callback_t run, void *cookie, uint64_t delay)
{
    unsigned hc = ((uintptr_t)cookie >> 8) & 3u;
    unsigned port = (uintptr_t)cookie & 255u;
    uint64_t ticket = (uintptr_t)cookie >> 10;
    fake_t *m = device(hc);
    assert(port <= LAST && ticket > m->last_ticket);
    assert(ticket == (port ? g_port_ctx[hc][port].pending_ticket : g_poll_ticket[hc]));
    assert(run == (port ? (delay ? hp_timer_callback : hp_fsm_run)
                        : (delay ? hp_hub_poll_timer_cb : hp_hub_poll_dpc)));
    m->last_ticket = ticket;
    m->submitted[port] = (event_t){run, cookie, delay};
    ++m->issued;
    if (m->refuse) {
        ++m->rejected;
        return -1;
    }
    return 0;
}

int timers_add(uint64_t delay, timer_callback_t run, void *cookie)
{
    assert(delay);
    return submit(run, cookie, delay);
}

int dpc_enqueue(dpc_callback_t run, void *cookie) { return submit(run, cookie, 0); }

bool xhci_control_blocked(unsigned hc, uint8_t slot_id)
{
    assert(hc < HCS && hc == expected && slot_id && slot_id < 64);
    return false;
}

bool xhci_enumeration_allowed(unsigned hc)
{
    assert(hc < HCS && hc == expected);
    return !mock[hc].expired;
}

void *xhci_transfer_allocate(unsigned hc, size_t bytes)
{
    fake_t *m = device(hc);
    assert(!m->transfer && (bytes == 4 || bytes == 16));
    m->transfer = calloc(1, bytes);
    assert(m->transfer);
    ++m->allocations;
    return m->transfer;
}

bool xhci_transfer_release(unsigned hc, void *cpu)
{
    fake_t *m = device(hc);
    assert(cpu && cpu == m->transfer);
    free(cpu);
    m->transfer = NULL;
    ++m->releases;
    return true;
}

void *xhci_get_config_descriptor(unsigned hc, uint8_t slot, uint16_t *length)
{
    fake_t *m = device(hc);
    assert(slot == 1 && length && !m->config);
    uint8_t descriptor[] = {9,2,18,0,1,1,0,128,50,9,4,0,0,1,9,0,0,0};
    descriptor[11] = 5 + hc;
    m->config = malloc(sizeof(descriptor));
    assert(m->config);
    ++m->copies;
    *length = sizeof(descriptor);
    return memcpy(m->config, descriptor, *length);
}

void kfree(void *ptr)
{
    fake_t *m = device(expected);
    assert(ptr && m->config == ptr);
    free(ptr);
    m->config = NULL;
    ++m->frees;
}

int xhci_set_configuration(unsigned hc, uint8_t slot, uint8_t value)
{
    fake_t *m = device(hc);
    assert(slot == 1 && value == 1 && !m->config);
    return 1;
}

bool xhci_configure_hub(unsigned hc, uint8_t slot, uint8_t ports, uint8_t tt)
{
    assert(!device(hc)->transfer && slot == 1 && ports == 15 && tt == 2);
    return true;
}

int xhci_control_transfer(unsigned hc, uint8_t slot, usb_setup_packet_t *s, void *data)
{
    fake_t *m = device(hc);
    assert(slot == 1 && s && data == m->transfer);
    if (s->Request == HUB_REQUEST_GET_DESCRIPTOR) {
        assert(data && s->Length == 9);
        uint8_t header[] = {11, USB_HUB_DESCRIPTOR_TYPE, 15, 2 << 5, 0, 50, 0};
        memcpy(data, header, sizeof(header));
    } else if (s->Request == HUB_REQUEST_GET_STATUS) {
        assert(data && s->Length == 4 && s->Index >= 1 && s->Index <= 15);
        if (pause_status) {
            pause_status = false;
            rendezvous();
            rendezvous();
        }
        if (s->Index > m->max_port) m->max_port = s->Index;
        if (++m->status_reads == m->expired_at) m->expired = true;
        if (s->Index == 1 && m->changed)
            ((usb_hub_port_status_t *)data)->wPortChange = 1;
        if (s->Index == 1 && m->connected)
            ((usb_hub_port_status_t *)data)->wPortStatus =
                HUB_PORT_STATUS_CONNECTION | HUB_PORT_STATUS_ENABLE | HUB_PORT_STATUS_HIGH_SPEED;
    } else {
        if (s->Request == HUB_REQUEST_CLEAR_FEATURE && s->Index == 1 && s->Value == HUB_C_PORT_CONNECTION)
            m->changed = false;
        assert(!data && (s->Request == HUB_REQUEST_CLEAR_FEATURE || s->Request == HUB_REQUEST_SET_FEATURE));
    }
    return 1;
}

int xhci_configure_device_with_context(unsigned hc, int port, int speed, usb_device_context_t *ctx)
{
    fake_t *m = device(hc);
    assert(port == 0 && speed == USB_SPEED_HIGH && ctx->controller == hc);
    assert(ctx->parent_hub_slot == 1 && ctx->parent_generation == 7 && ctx->route_string == 1);
    assert(usb_hub_context_current(hc, ctx));
    uint64_t *epoch = &xhci_driver[hc].slot_lifecycle[m->downstream_slot];
    *epoch = *epoch ? *epoch + 2 : 11;
    m->child = *ctx;
    ++m->configurations;
    return m->downstream_slot;
}

uint64_t xhci_keyboard_disconnect(unsigned hc, uint8_t slot)
{
    assert(hc == expected && hc < HCS && !g_hp_lock[hc].word && g_usb_hub_lock[hc].word);
    fake_t *m = &mock[hc];
    assert(slot && slot < 64 && m->disconnected < 64);
    m->disconnect_order[m->disconnected++] = slot;
    return xhci_driver[hc].slot_lifecycle[slot];
}

bool xhci_disable_slot_generation(unsigned hc, uint8_t slot, uint64_t generation)
{
    fake_t *m = device(hc);
    assert(!irq && slot && slot < 64 && generation && m->attempts < 64);
    if (pause_disable) {
        pause_disable = false;
        rendezvous();
        rendezvous();
    }
    m->disable_order[m->attempts++] = slot;
    uint64_t current = xhci_driver[hc].slot_lifecycle[slot];
    assert(current >= generation);
    if (current > generation) return true;
    if (slot == m->fail_disable) return false;
    ++m->disables;
    return true;
}

int xhci_configure_owned_root(unsigned hc, int port, int speed, uint64_t generation)
{
    fake_t *m = device(hc);
    if (probing) {
        assert(port >= 0 && port < LAST && m->configurations < 63);
        assert(speed == (xhci_driver[hc].root_protocol[port+1] == 3 ? USB_SPEED_SUPER : USB_SPEED_HIGH));
        probe_order[m->configurations++] = port + 1;
        unsigned slot = m->configurations;
        xhci_driver[hc].slot_lifecycle[slot] = slot + 7;
        assert(usb_hotplug_root_address(hc, port + 1, generation, slot));
        return slot;
    }
    assert(port == LAST - 1 && speed == USB_SPEED_HIGH);
    assert(usb_hotplug_root_address(hc, port + 1, generation, 63));
    ++m->configurations;
    return 63;
}

static void start(unsigned hc)
{
    expected = hc;
    xhci_driver[hc].max_ports = LAST;
    xhci_driver[hc].port_regs = regs[hc];
    xhci_driver[hc].slot_ep0_rings[1] = &ring[hc];
    xhci_driver[hc].slot_lifecycle[1] = 7;
    xhci_driver[hc].slot_speed[1] = USB_SPEED_HIGH;
    mock[hc].downstream_slot = (hc & 1) ? 2 : 63;
    usb_hub_init(hc);
    usb_hotplug_init(hc);
}

static void attach(unsigned hc)
{
    start(hc);
    mock[hc].connected = true;
    uint64_t generation = 0;
    assert(usb_hotplug_begin_root(hc, 1, &generation) && generation);
    assert(usb_hotplug_root_address(hc, 1, generation, 1));
    assert(usb_hub_enumerate(hc, 1, 1, 0, 0, 0, 0, 0) == 0);
    assert(usb_hotplug_finish_root(hc, 1, generation, true));
    assert(usb_hub_get_count(hc) == 1);
    assert(usb_hub_get_root_port(hc, &mock[hc].child) == 1);
    assert(mock[hc].max_port == 15 && mock[hc].frees == mock[hc].copies);
}

static usb_hub_info_t hub(unsigned hc)
{
    usb_hub_info_t s;
    assert(usb_hub_snapshot(hc, 0, &s) && s.valid);
    assert(s.controller == hc && s.slot_id == 1 && s.interface_num == 5 + hc);
    return s;
}

static usb_hotplug_readiness_snapshot_t readiness(unsigned hc)
{
    usb_hotplug_readiness_snapshot_t one;
    assert(usb_hotplug_controller_readiness(hc, &one));
    return one;
}

/* Real protocol walk with synthetic capability words. All HC instances
 * own the same root IDs and slot numbers independently. */
static const uint8_t boundary[] = {25, 31, 32, 33, 63, 64, 65, 127, 128, 254, 255, 9, 15, 16};
static void capability(unsigned index, unsigned major, unsigned first, unsigned count, bool last)
{
    unsigned offset = index * 4;
    assert(index < 12 && first < 256 && count < 256);
    protocol[offset] = (major << 24) | (last ? 0u : 4u << 8) | 2u;
    protocol[offset + 2] = (count << 8) | first;
}

static void prepare_roots(unsigned hc, unsigned total)
{
    static xhci_cap_regs_t caps[HCS];
    expected = hc;
    controller_deadline[hc] = UINT64_MAX;
    xhci_driver[hc].max_ports = total;
    xhci_driver[hc].port_regs = regs[hc];
    xhci_driver[hc].cap_regs = &caps[hc];
    caps[hc].HccParams1 = (0x100u / 4) << 16;
    diagnostics = 0;
    probing = true;
}

static void root_probe(void)
{
    static const unsigned totals[HCS] = {25, 32, 255, 255};
    for (unsigned hc = 0; hc < HCS; ++hc) {
        fake_t *m = &mock[hc];
        unsigned total = totals[hc], count = 0;
        prepare_roots(hc, total);
        expected_usb2 = 16;
        expected_usb3 = total - 16;
        capability(0, 2, 1, 16, false);
        capability(1, 3, 17, total - 16, true);
        for (unsigned i = 0; i < sizeof(boundary); ++i) {
            unsigned port = boundary[i];
            if (port > total) continue;
            ++count;
            regs[hc][port-1].PortSC = 3u | ((port <= 16 ? USB_SPEED_HIGH : USB_SPEED_SUPER) << 10);
        }
        assert(xhci_classify_root_ports(hc) && diagnostics == 1);
        usb_hotplug_init(hc);
        assert(xhci_probe_ports(hc));
        assert(m->configurations == count);
        assert(xhci_driver[hc].max_ports == total);
        unsigned slot = 0;
        for (unsigned i = 0; i < sizeof(boundary); ++i) {
            unsigned port = boundary[i];
            if (port > total) continue;
            usb_root_owner_t root;
            assert(probe_order[slot] == port && usb_hotplug_owner_snapshot(hc, port, &root));
            ++slot;
            assert(root.phase == USB_ROOT_CONFIGURED && root.slot == slot);
        }
        uint64_t generation = 0;
        usb_root_owner_t root;
        unsigned invalid = total < LAST ? total + 1 : 0;
        assert(!usb_hotplug_begin_root(hc, invalid, &generation) && !generation);
        usb_hotplug_handle_root_port_status(hc, invalid, 3);
        assert(!usb_hotplug_owner_snapshot(hc, invalid, &root) && m->issued == 1);
        usb_hotplug_readiness_snapshot_t r = readiness(hc);
        assert(r.initialized && !r.failed && !r.pending_retries && !r.active_enumerations);
    }
}

static void protocol_cases(void)
{
    prepare_roots(0, 255);
    /* Repeated low ranges must never exhaust space for port 255. */
    for (unsigned i = 0; i < 3; ++i) capability(i, 2, 1, 128, false);
    capability(3, 3, 127, 2, false);
    capability(4, 2, 127, 2, false);
    capability(5, 3, 129, 125, false);
    capability(6, 3, 254, 3, false);
    capability(7, 3, 255, 1, false);
    capability(8, 2, 0, 1, false);
    capability(9, 2, 128, 0, true);
    expected_usb2 = 126;
    expected_usb3 = 126;
    expected_conflicts = 2;
    expected_invalid = 3;
    assert(xhci_classify_root_ports(0) && diagnostics == 1);
    usb_hotplug_init(0);
    static const unsigned excluded[] = {127, 128, 254};
    for (unsigned i = 0; i < 3; ++i) {
        unsigned port = excluded[i];
        uint32_t changes = i ? 1u << (17 + i) : 0;
        regs[0][port-1].PortSC = 3 | changes;
        uint64_t generation = 0;
        assert(!usb_hotplug_begin_root(0, port, &generation));
        xhci_root_status_event(0, (uint64_t)port << 24);
        assert(regs[0][port-1].PortSC == (changes ? changes : 3u));
        regs[0][port-1].PortSC = 3;
    }
    regs[0][8].PortSC = 3 | (USB_SPEED_HIGH << 10);
    regs[0][254].PortSC = 3 | (USB_SPEED_SUPER << 10);
    assert(xhci_probe_ports(0));
    assert(mock[0].issued == 1 && mock[0].configurations == 2 && probe_order[0] == 255 && probe_order[1] == 9);
    /* A fresh activation with no protocol declarations keeps the event fallback. */
    assert(usb_hotplug_quiesce(0));
    xhci_driver[0].cap_regs->HccParams1 = 0;
    assert(xhci_classify_root_ports(0) && !xhci_driver[0].protocols_declared);
    usb_hotplug_init(0);
    assert(xhci_probe_ports(0) && mock[0].configurations == 2);
    usb_hotplug_handle_root_port_status(0, 255, 3);
    assert(mock[0].submitted[255].run == hp_timer_callback);
}

static void deliver(unsigned hc, event_t event)
{
    expected = hc;
    assert(event.run && event.cookie);
    event.run(event.cookie);
}

static void consume(unsigned hc, unsigned port, uint64_t delay)
{
    event_t event = mock[hc].submitted[port];
    assert(event.delay == delay);
    deliver(hc, event);
}

static void boundary_events(void)
{
    for (unsigned hc = 0; hc < HCS; ++hc) {
        prepare_roots(hc, LAST);
        expected_usb2 = 16;
        expected_usb3 = LAST - 16;
        capability(0, 2, 1, 16, false);
        capability(1, 3, 17, LAST-16, true);
        assert(xhci_classify_root_ports(hc) && diagnostics == 1);
        usb_hotplug_init(hc);
        assert(xhci_probe_ports(hc) && !mock[hc].configurations);
        xhci_root_status_event(hc, 0);
        assert(mock[hc].issued == 1);
        for (unsigned i = 0; i < sizeof(boundary); ++i) {
            unsigned p = boundary[i];
            uint32_t sc = 3u | ((p <= 16 ? USB_SPEED_HIGH : USB_SPEED_SUPER) << 10);
            uint32_t changes = (1u << 21) | (1u << (17 + i % 7));
            regs[hc][p-1].PortSC = sc | (1u << 9) | changes;
            xhci_root_status_event(hc, (uint64_t)p << 24);
            assert(regs[hc][p-1].PortSC == ((1u << 9) | changes));
            regs[hc][p-1].PortSC = sc;
            consume(hc, p, 150);
            consume(hc, p, 0);
            assert(regs[hc][p-1].PortSC == (1u << 4));
            regs[hc][p-1].PortSC = sc;
            consume(hc, p, 50);
            consume(hc, p, 0);
            consume(hc, p, 0);
            usb_root_owner_t root;
            assert(usb_hotplug_owner_snapshot(hc, p, &root));
            assert(root.phase == USB_ROOT_CONFIGURED && root.slot == i+1 && probe_order[i] == p);
        }
        assert(mock[hc].configurations == sizeof(boundary) && !readiness(hc).active_enumerations);
    }
    for (unsigned hc = 0; hc < HCS; ++hc) {
        expected = hc;
        uint64_t masks[4] = {0};
        for (unsigned i = 0; i < sizeof(boundary); ++i) {
            unsigned p = boundary[i];
            masks[p / 64] |= UINT64_C(1) << (p % 64);
            regs[hc][p-1].PortSC = 1u << 17;
            irq = true;
            xhci_root_status_event(hc, (uint64_t)p << 24);
            irq = false;
            assert(regs[hc][p-1].PortSC == (1u << 17));
            assert(g_port_ctx[hc][p].retired_slot == i+1 && g_retired[hc][i+1].count == 1);
        }
        assert(!memcmp(masks, g_retirement_mask[hc].words, sizeof(masks)));
        assert(readiness(hc).pending_retries && !mock[hc].attempts);
        consume(hc, 0, 2000);
        consume(hc, 0, 0);
        assert(mock[hc].disables == sizeof(boundary) && !g_root_slots[hc]);
        assert(!readiness(hc).pending_retries && !readiness(hc).failed);
        for (unsigned i = 0; i < sizeof(boundary); ++i)
            assert(!g_port_ctx[hc][boundary[i]].retired_slot);
        if (hc+1 < HCS) assert(g_root_slots[hc+1] && !mock[hc+1].disconnected);
    }
}

static void stale(unsigned hc, event_t event)
{
    unsigned issued = mock[hc].issued;
    unsigned configured = mock[hc].configurations;
    uint64_t polls = readiness(hc).poll_completions;
    deliver(hc, event);
    assert(issued == mock[hc].issued && configured == mock[hc].configurations);
    assert(polls == readiness(hc).poll_completions);
}

static void isolation(void)
{
    for (unsigned hc = 0; hc < HCS; ++hc) attach(hc);
    for (unsigned hc = 0; hc < HCS; ++hc) {
        usb_hub_info_t foreign = hub(hc);
        assert(foreign.root_generation == 1 && foreign.child_slot[1] == mock[hc].downstream_slot);
        for (unsigned other = 0; other < HCS; ++other) {
            if (other == hc) continue;
            assert(mock[hc].submitted[0].cookie != mock[other].submitted[0].cookie);
            assert(!usb_hub_context_current(other, &mock[hc].child));
            assert(!usb_hub_get_root_port(other, &mock[hc].child));
            /* Equal generations, and for half the peers even equal child slots. */
            g_usb_hub_probing[other][0] = 1;
            assert(!detach_child(other, 0, &foreign, 1));
            uint8_t *slot = &usb_hub_list[other][0].child_slot[1];
            assert(*slot == mock[other].downstream_slot);
            *slot = 0;
            assert(!publish_child(other, 0, &mock[hc].child, 2) && !*slot);
            *slot = mock[other].downstream_slot;
            g_usb_hub_probing[other][0] = 0;
        }
    }
    for (unsigned hc = 0; hc < HCS; ++hc) consume(hc, 0, 2000);
    mock[2].connected = false;
    for (unsigned hc = HCS; hc-- > 0;) consume(hc, 0, 0);
    usb_hotplug_readiness_snapshot_t all;
    assert(usb_hotplug_readiness_snapshot(&all) && all.initialized && !all.failed);
    assert(all.poll_completions == HCS && !all.active_enumerations && all.last_activity_ns == now);
    for (unsigned hc = 0; hc < HCS; ++hc) {
        assert(hub(hc).child_slot[1] == (hc == 2 ? 0 : mock[hc].downstream_slot));
        assert(mock[hc].disables == (hc == 2));
    }
    event_t old = mock[2].submitted[0];
    usb_device_context_t prior = mock[2].child;
    assert(usb_hotplug_quiesce(2));
    stale(2, old);
    attach(2);
    stale(2, old);
    assert(!usb_hub_context_current(2, &prior));
    assert(hub(2).root_generation == 2);
    for (unsigned hc = 0; hc < HCS; ++hc) {
        if (hc != 2) assert(hub(hc).root_generation == 1);
        assert(usb_hub_context_current(hc, &mock[hc].child));
    }
    assert(usb_hotplug_readiness_snapshot(&all) && all.poll_completions == HCS);
}

static void queue_cases(void)
{
    mock[0].refuse = true;
    for (unsigned hc = 0; hc < HCS; ++hc) start(hc);
    expected = 0;
    for (unsigned p = 1; p <= LAST; ++p) usb_hotplug_handle_root_port_status(0, p, 3);
    assert(usb_hotplug_has_pending(0) && !usb_hotplug_has_pending(1));
    for (unsigned w = 0; w < 4; ++w) assert(g_pending[0].words[w] == UINT64_MAX);
    usb_hotplug_readiness_snapshot_t all;
    assert(usb_hotplug_readiness_snapshot(&all) && !all.initialized && all.pending_retries);
    assert(all.active_enumerations == LAST && !all.failed);
    event_t failed_timer = mock[0].submitted[LAST];
    /* A detached port drops only its own retry. No stale callback can
     * advance that port, or a newly admitted attachment of the same port. */
    usb_hotplug_handle_root_port_status(0, 1, 0);
    assert(!(g_pending[0].words[0] & (1u << 1)));
    mock[0].refuse = false;
    usb_hotplug_process_pending(0);
    assert(!usb_hotplug_has_pending(0) && !readiness(0).pending_retries);
    assert(mock[0].issued == 2 * LAST + 1 && mock[0].rejected == LAST + 1);
    stale(0, failed_timer);
    for (unsigned p = 2; p < LAST; ++p) usb_hotplug_handle_root_port_status(0, p, 0);
    mock[0].refuse = true;
    consume(0, LAST, 150);
    consume(0, 0, 2000);
    event_t rejected_root = mock[0].submitted[LAST], rejected_poll = mock[0].submitted[0];
    assert(g_pending[0].words[0] == 1 && g_pending[0].words[3] == (UINT64_C(1) << 63));
    assert(!g_pending[0].words[1] && !g_pending[0].words[2]);
    stale(0, rejected_root);
    stale(0, rejected_poll);
    consume(1, 0, 2000);
    consume(1, 0, 0);
    assert(readiness(1).poll_completions == 1 && !readiness(0).poll_completions);
    mock[0].refuse = false;
    expected = 0;
    usb_hotplug_process_pending(0);
    assert(!usb_hotplug_has_pending(0));
    stale(0, rejected_root);
    stale(0, rejected_poll);
    consume(0, 0, 0);
    assert(readiness(0).poll_completions == 1);
    regs[0][LAST-1].PortSC = 3;
    consume(0, LAST, 0);
    assert(regs[0][LAST-1].PortSC == (1u << 4));
    for (unsigned hc = 1; hc < HCS; ++hc) assert(!regs[hc][LAST-1].PortSC);
    regs[0][LAST-1].PortSC = 3 | (USB_SPEED_HIGH << 10);
    consume(0, LAST, 50);
    consume(0, LAST, 0);
    event_t last = mock[0].submitted[LAST];
    consume(0, LAST, 0);
    stale(0, last);
    usb_root_owner_t root;
    assert(usb_hotplug_owner_snapshot(0, LAST, &root) && root.slot == 63 && root.phase == USB_ROOT_CONFIGURED);
    /* Both queues remain full through three further passes on another HC. */
    expected = 3;
    mock[3].refuse = true;
    usb_hotplug_handle_root_port_status(3, LAST, 3);
    consume(3, 0, 2000);
    for (unsigned i = 0; i < 3; ++i) {
        assert(usb_hotplug_has_pending(3) && !readiness(3).failed);
        usb_hotplug_process_pending(3);
    }
    assert(!usb_hotplug_has_pending(3) && readiness(3).failed && mock[3].failures == 2);
    assert(mock[3].rejected == 8 && !readiness(3).active_enumerations);
    assert(usb_hotplug_owner_snapshot(3, LAST, &root) && root.phase == USB_ROOT_RETAINED);
    assert(usb_hotplug_readiness_snapshot(&all) && all.failed && all.poll_completions == 2);
    assert(!readiness(0).failed && !readiness(1).failed);
    assert(usb_hotplug_quiesce(3));
    mock[3].refuse = false;
    start(3);
    assert(usb_hotplug_readiness_snapshot(&all) && all.initialized && !all.failed);
    assert(!all.active_enumerations && all.poll_completions == 2);
    /* Closing with a retained timer drops the obligation for this HC only. */
    expected = 2;
    mock[2].refuse = true;
    usb_hotplug_handle_root_port_status(2, LAST, 3);
    assert(usb_hotplug_has_pending(2));
    event_t closed = mock[2].submitted[LAST];
    usb_hotplug_close_admission(2);
    usb_hotplug_process_pending(2);
    assert(!usb_hotplug_has_pending(2) && mock[2].issued == 2);
    assert(usb_hotplug_quiesce(2));
    mock[2].refuse = false;
    start(2);
    stale(2, closed);
    assert(!usb_hotplug_has_pending(2));
}

static void *paused_poll(void *arg)
{
    (void)arg;
    pause_status = true;
    consume(3, 0, 0);
    assert(!pause_status);
    return NULL;
}

static void overlap(void)
{
    for (unsigned hc = 0; hc < HCS; ++hc) {
        attach(hc);
        consume(hc, 0, 2000);
    }
    assert(!pthread_barrier_init(&meet, NULL, 2));
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, paused_poll, NULL));
    rendezvous();
    assert(!usb_hotplug_quiesce(3));
    assert(mock[3].transfer && !usb_hotplug_quiesce(3));
    unsigned prior = mock[3].issued;
    mock[1].connected = false;
    consume(1, 0, 0);
    assert(readiness(1).poll_completions == 1 && mock[1].disables == 1);
    assert(!hub(1).child_slot[1] && hub(3).child_slot[1] == 2);
    assert(usb_hotplug_quiesce(1));
    attach(1);
    assert(hub(1).root_generation == 2 && hub(3).root_generation == 1);
    rendezvous();
    assert(!pthread_join(thread, NULL));
    assert(!pthread_barrier_destroy(&meet));
    assert(mock[3].issued == prior && !mock[3].transfer);
    assert(readiness(3).poll_completions == 1 && usb_hotplug_quiesce(3));
    attach(3);
    assert(hub(3).root_generation == 2 && hub(0).root_generation == 1);
}

static void deadline(void)
{
    for (unsigned hc = 0; hc < HCS; ++hc) {
        if (hc != 1) {
            attach(hc);
            continue;
        }
        start(1);
        mock[1].expired_at = 1;
        uint64_t generation;
        assert(usb_hotplug_begin_root(1, 1, &generation));
        assert(usb_hotplug_root_address(1, 1, generation, 1));
        assert(usb_hub_enumerate(1, 1, 1, 0, 0, 0, 0, 0) == -1);
        assert(!usb_hotplug_finish_root(1, 1, generation, false));
        assert(mock[1].status_reads == 1 && mock[1].max_port == 1);
        assert(!usb_hub_get_count(1) && !g_usb_hub_initializing[1][0] && !g_usb_hub_probing[1][0]);
        assert(!usb_hub_probe_ports(1, 0) && readiness(1).failed);
    }
    assert(!readiness(0).failed && !readiness(2).failed && !readiness(3).failed);
    consume(2, 0, 2000);
    consume(2, 0, 0);
    assert(readiness(2).poll_completions == 1 && mock[2].max_port == 15);
}

static void root_event(unsigned hc, uint32_t status)
{
    expected = hc;
    irq = true;
    usb_hotplug_handle_root_port_status(hc, 1, status);
    irq = false;
}

static void tree(void)
{
    for (unsigned hc = 0; hc < HCS; ++hc) attach(hc);
    /* A hub and its two leaves behind an already enumerated hub. */
    unsigned hc = 2;
    fake_t *m = &mock[hc];
    usb_hub_info_t second = hub(hc);
    second.slot_id = m->downstream_slot;
    second.slot_generation = 11;
    second.num_ports = 2;
    second.child_slot[1] = 3;
    second.child_slot[2] = 4;
    usb_hub_list[hc][1] = second;
    ++usb_hub_count[hc];
    xhci_driver[hc].slot_lifecycle[3] = 13;
    xhci_driver[hc].slot_lifecycle[4] = 15;
    root_event(hc, 0);
    assert(m->disconnected == 4 && !m->attempts && !usb_hub_get_count(hc));
    assert(!memcmp(m->disconnect_order, (uint8_t[]){1, 63, 3, 4}, 4));
    assert(readiness(hc).pending_retries && !usb_hub_context_current(hc, &m->child));
    root_event(hc, 3);
    event_t timer = m->submitted[1];
    root_event(hc, 0);
    assert(g_port_ctx[hc][1].retired_slot == 1 && !m->attempts && m->disconnected == 4);
    stale(hc, timer);
    /* A delayed worker may see a different owner of slot 63. */
    xhci_driver[hc].slot_lifecycle[63] = 17;
    consume(hc, 0, 2000);
    assert(!m->attempts);
    consume(hc, 0, 0);
    assert(m->attempts == 4 && m->disables == 3);
    assert(!memcmp(m->disable_order, (uint8_t[]){4, 3, 63, 1}, 4));
    assert(!g_port_ctx[hc][1].retired_slot && !readiness(hc).pending_retries && !readiness(hc).failed);
    for (unsigned other = 0; other < HCS; ++other) {
        if (other == hc) continue;
        assert(hub(other).child_slot[1] == mock[other].downstream_slot);
        assert(!mock[other].attempts && !mock[other].disconnected);
    }
}

static void replacement(void)
{
    unsigned hc = 1;
    attach(hc);
    fake_t *m = &mock[hc];
    m->changed = true;
    consume(hc, 0, 2000);
    consume(hc, 0, 0);
    assert(!m->changed && m->disables == 1 && m->disconnected == 1 && m->configurations == 2);
    assert(hub(hc).child_slot[1] == 2 && xhci_driver[hc].slot_lifecycle[2] == 13);
    consume(hc, 0, 1000);
    consume(hc, 0, 0);
    assert(m->configurations == 2 && m->disables == 1);
    root_event(hc, 3 | (1u << 17));
    assert(m->disconnected == 3 && m->disables == 1 && !usb_hub_get_count(hc));
    assert(g_port_ctx[hc][1].owner.generation == 3 && g_port_ctx[hc][1].retired_slot == 1);
    root_event(hc, 3 | (1u << 17));
    regs[hc][0].PortSC = 3;
    consume(hc, 1, 150);
    consume(hc, 1, 0);
    assert(m->disables == 3 && m->attempts == 3 && !g_port_ctx[hc][1].retired_slot);
    assert(!memcmp(m->disable_order, (uint8_t[]){2, 2, 1}, 3));
    assert(g_port_ctx[hc][1].state == HP_STATE_WAIT_RESET);
}

static void retained(void)
{
    for (unsigned hc = 0; hc < 2; ++hc) {
        attach(hc);
        fake_t *m = &mock[hc];
        if (hc) xhci_driver[hc].slot_lifecycle[m->downstream_slot] = 0;
        else m->fail_disable = m->downstream_slot;
        root_event(hc, 0);
        consume(hc, 0, 2000);
        consume(hc, 0, 0);
        assert(readiness(hc).failed && g_port_ctx[hc][1].retired_slot == 1);
        assert(!m->disables && m->attempts == !hc);
        assert(g_retired[hc][1].count == 2);
        root_event(hc, 3);
        regs[hc][0].PortSC = 3;
        consume(hc, 1, 150);
        consume(hc, 1, 0);
        assert(g_port_ctx[hc][1].owner.phase == USB_ROOT_RETAINED);
        assert(regs[hc][0].PortSC == 3 && m->attempts == !hc && !m->disables);
    }
}

static void interrupted(void)
{
    attach(3);
    consume(3, 0, 2000);
    assert(!pthread_barrier_init(&meet, NULL, 2));
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, paused_poll, NULL));
    rendezvous();
    root_event(3, 0);
    assert(mock[3].disconnected == 2 && !mock[3].attempts && !usb_hub_get_count(3));
    rendezvous();
    assert(!pthread_join(thread, NULL));
    assert(!pthread_barrier_destroy(&meet));
    assert(readiness(3).poll_completions == 1 && mock[3].disconnected == 2);
    consume(3, 0, 1000);
    consume(3, 0, 0);
    assert(mock[3].attempts == 2 && mock[3].disables == 2 && mock[3].configurations == 1);
}

static void *paused_disable(void *arg)
{
    (void)arg;
    pause_disable = true;
    consume(3, 0, 0);
    assert(!pause_disable);
    return NULL;
}

static void reconnect(void)
{
    unsigned hc = 3;
    attach(hc);
    root_event(hc, 0);
    consume(hc, 0, 2000);
    assert(!pthread_barrier_init(&meet, NULL, 2));
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, paused_disable, NULL));
    rendezvous();
    assert(g_port_ctx[hc][1].retirement_busy && g_port_ctx[hc][1].retired_slot == 1);
    uint64_t generation;
    assert(usb_hotplug_begin_root(hc, 255, &generation));
    assert(!usb_hotplug_root_address(hc, 255, generation, 1));
    regs[hc][0].PortSC = 3;
    root_event(hc, 3);
    consume(hc, 1, 150);
    consume(hc, 1, 0);
    assert(!mock[hc].attempts && regs[hc][0].PortSC == 3);
    assert(g_port_ctx[hc][1].state == HP_STATE_WAIT_CONNECTION_STABLE);
    rendezvous();
    assert(!pthread_join(thread, NULL));
    assert(!pthread_barrier_destroy(&meet));
    assert(!g_port_ctx[hc][1].retired_slot && mock[hc].attempts == 2);
    assert(usb_hotplug_root_address(hc, 255, generation, 1));
    assert(usb_hotplug_finish_root(hc, 255, generation, true));
    consume(hc, 1, 50);
    consume(hc, 1, 0);
    assert(mock[hc].attempts == 2 && regs[hc][0].PortSC == (1u << 4));
    assert(g_port_ctx[hc][1].state == HP_STATE_WAIT_RESET && !readiness(hc).failed);
}

static void invalid(void)
{
    for (unsigned hc = 0; hc < HCS; ++hc) start(hc);
    const unsigned indexes[] = {HCS, UINT_MAX};
    for (unsigned i = 0; i < 2; ++i) {
        unsigned hc = indexes[i];
        usb_hotplug_readiness_snapshot_t r;
        usb_root_owner_t owner;
        usb_hub_info_t snapshot;
        usb_device_context_t ctx = {0};
        uint64_t generation = 0;
        usb_hotplug_init(hc);
        usb_hotplug_close_admission(hc);
        usb_hotplug_handle_root_port_status(hc, 1, 3);
        usb_hotplug_process_pending(hc);
        assert(!usb_hotplug_quiesce(hc) && !usb_hotplug_has_pending(hc));
        assert(!usb_hotplug_begin_root(hc, 1, &generation));
        assert(!usb_hotplug_controller_readiness(hc, &r) && !usb_hotplug_owner_snapshot(hc, 1, &owner));
        assert(!usb_hotplug_root_current(hc, 1, 1) && !usb_hotplug_root_identity(hc, 1, &generation));
        assert(!usb_hotplug_root_address(hc, 1, 1, 1) && !usb_hotplug_finish_root(hc, 1, 1, true));
        usb_hub_init(hc);
        usb_hub_invalidate_by_slot(hc, 1);
        usb_hub_poll_all(hc);
        assert(!usb_hub_snapshot(hc, 0, &snapshot) && !usb_hub_get_count(hc));
        assert(!usb_hub_get_list(hc) && !usb_hub_find_by_slot(hc, 1));
        assert(!usb_hub_probe_ports(hc, 0) && !usb_hub_context_current(hc, &ctx));
        assert(!usb_hub_build_device_context(hc, 1, 1, USB_SPEED_LOW, &ctx));
        assert(usb_hub_enumerate(hc, 1, 1, 0, 0, 0, 0, 0) == -1);
        assert(usb_hub_calc_route_string(hc, 0, 1) == UINT32_MAX);
    }
    for (unsigned hc = 0; hc < HCS; ++hc) {
        event_t poll = mock[hc].submitted[0];
        expected = hc;
        hp_hub_poll_timer_cb((void *)((uintptr_t)poll.cookie | 1));
        hp_hub_poll_dpc((void *)UINTPTR_MAX);
        hp_timer_callback(NULL);
        hp_fsm_run((void *)UINTPTR_MAX);
        assert(mock[hc].issued == 1);
        deliver(hc, poll);
        assert(mock[hc].issued == 2);
    }
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    if (!strcmp(argv[1], "isolation")) isolation();
    else if (!strcmp(argv[1], "root-probe")) root_probe();
    else if (!strcmp(argv[1], "protocols")) protocol_cases();
    else if (!strcmp(argv[1], "boundary-events")) boundary_events();
    else if (!strcmp(argv[1], "queues")) queue_cases();
    else if (!strcmp(argv[1], "overlap")) overlap();
    else if (!strcmp(argv[1], "deadline")) deadline();
    else if (!strcmp(argv[1], "invalid")) invalid();
    else if (!strcmp(argv[1], "tree")) tree();
    else if (!strcmp(argv[1], "replacement")) replacement();
    else if (!strcmp(argv[1], "retained")) retained();
    else if (!strcmp(argv[1], "interrupted")) interrupted();
    else if (!strcmp(argv[1], "reconnect")) reconnect();
    else assert(0);
    unsigned issued = 0, refused = 0, copies = 0, configured = 0;
    for (unsigned hc = 0; hc < HCS; ++hc) {
        fake_t *m = &mock[hc];
        assert(!m->transfer && !m->config && m->allocations == m->releases && m->copies == m->frees);
        assert(!g_hp_lock[hc].word && !g_usb_hub_lock[hc].word);
        assert(usb_hotplug_quiesce(hc));
        issued += m->issued;
        refused += m->rejected;
        copies += m->frees;
        configured += m->configurations;
    }
    printf("MULTI_USB case=%s hc=%u issued=%u refused=%u configs=%u copies_freed=%u PASS\n",
           argv[1], HCS, issued, refused, configured, copies);
    return 0;
}
