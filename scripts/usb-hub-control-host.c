/* Hosted control-transfer regression. Three hubs on one controller.
 * Slot 13 owns two unrelated children. Slot 2 owns the keyboard on slot 4.
 * Exercise the real hub polling, EP0 publication/completion, DMA ownership,
 * keyboard requeue, disconnect and retirement paths. The host substitutes
 * physical memory, MMIO, time, incoming events, command replies and the
 * keyboard consumer. It neither boots a guest nor accesses USB hardware. */
#define HOBBYOS_USB_HOST 1
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include "xhci.c"
#include "kernel/src/memory/physical_translation.h"
#include "kernel/src/memory/pmem.h"

enum { OWNER = 131077, KBD = 4, BINDING = 51, BANK = 256 };

static bool enabled = true, fail_memory;
static unsigned acquired, released, calls[64], events, waits, departures, disabled[64], n_disabled,
    delivered;
static unsigned code = 4, stage = 1;
static uint64_t now;
static _Alignas(4096) uint8_t ram[BANK][4096];
static _Alignas(64) xhci_doorbell_regs_t bells[64];
static _Alignas(64) xhci_op_regs_t op;
static bool freed[BANK];
static uint64_t last_addr;
static void *failed_buffer;

enum scenario {
    BASIC,
    KEYBOARD_GONE,
    NO_MEMORY,
    DISABLE_FAILED,
    NO_ERDP,
    SECOND_PORT,
    OTHER_REQUEST,
    REPEAT_FAULT,
    SHORT_DATA,
    DISABLE_RACE,
    WRAP_DATA,
    WRAP_STATUS
};
static enum scenario scenario;
/* Count complete TDs irrespective of the order in which hubs are polled. */
static unsigned per_port[64][5];
static uint64_t keyboard_base;
static unsigned allocation_attempts, failed_status_logs;

static bool replacement_life, again, disable_during_handoff;
static uint64_t stale_td;
#define REQUIRE(c)                                                                                         \
    do {                                                                                                   \
        if (!(c)) {                                                                                        \
            fprintf(stderr, "hub-control:%d: %s\n", __LINE__, #c);                                         \
            abort();                                                                                       \
        }                                                                                                  \
    } while (0)

/* Recompile only the actual Disable Slot functions with one substituted
 * command reply. The production implementation is otherwise unchanged. */
static uint8_t fake_command(unsigned hc, uint32_t type, uint64_t param, uint32_t control)
{
    REQUIRE(!hc && type == TRB_TYPE_DISABLE_SLOT && !param && n_disabled < 64 && enabled);
    unsigned slot = control >> 24;
    disabled[n_disabled++] = slot;
    if (scenario == DISABLE_FAILED && slot == 13)
        return 0;
    return slot;
}

#define xhci_send_command_wait fake_command
#define xhci_disable_slot_owned fixture_disable_owned
#define xhci_disable_slot_generation fixture_disable_generation
#define xhci_disable_slot fixture_disable
#include "slot.actual.inc"
#undef xhci_send_command_wait

static int no_new_device(unsigned hc, int port, int speed, usb_device_context_t *ctx)
{
    (void)hc;
    (void)port;
    (void)speed;
    (void)ctx;
    abort();
}

/* Count requests before the DMA allocator can reject them. A zero
 * change in the final census alone could hide allocations and frees. */
static void *count_transfer(unsigned hc, size_t bytes)
{
    ++allocation_attempts;
    return xhci_transfer_allocate(hc, bytes);
}

#define xhci_transfer_allocate count_transfer
#define xhci_configure_device_with_context no_new_device
#include "usb_hub.c"
#undef xhci_configure_device_with_context
#undef xhci_transfer_allocate
#undef xhci_disable_slot_owned
#undef xhci_disable_slot_generation
#undef xhci_disable_slot

void spinlock_init(spinlock_t *p) { memset(p, 0, sizeof(*p)); }

irq_flags_t spin_lock_irqsave(spinlock_t *p)
{
    REQUIRE(!p->word);
    p->word = 1;
    irq_flags_t prior = enabled ? 512 : 0;
    enabled = false;
    return prior;
}

void spin_unlock_irqrestore(spinlock_t *p, irq_flags_t old)
{
    REQUIRE(p->word && !enabled);
    p->word = 0;
    enabled = (old & 512) != 0;
    /* Deterministic interleaving after marking the endpoint blocked but
     * before acquiring the DMA lock. The competing disable wins the race. */
    if (scenario == DISABLE_RACE && p == &g_ep0_lock[0] && !disable_during_handoff &&
        g_ep0_owner[0].phase == USB_EP0_REJECTED && slot_pages[0][13].control_blocked &&
        !slot_pages[0][13].retained_control.generation) {
        disable_during_handoff = true;
        REQUIRE(enabled && !fixture_disable_generation(0, 13, 1));
        REQUIRE(xhci_driver[0].slot_retiring[13] == XHCI_SLOT_RETAINED);
    }
}

bool irq_is_enabled(void) { return enabled; }

void kpanic(const char *s)
{
    fprintf(stderr, "panic: %s\n", s);
    abort();
}

uint64_t clock_monotonic_ns(void) { return now * 1000000 + 1; }

uint64_t timer_get_uptime_ms(void) { return now; }

void timer_sleep(uint64_t ms)
{
    REQUIRE(enabled && ms == 1);
    ++waits;
    now += ms;
}

void console_set_color_debug(uint32_t fg, uint32_t bg)
{
    (void)fg;
    (void)bg;
}

void console_write_debug(const char *s)
{
    if (strstr(s, "[USB_HUB] Failed to get port "))
        ++failed_status_logs;
    fputs(s, stdout);
}

void serial_write_all(const char *s) { fputs(s, stdout); }

int ksnprintf(char *dst, size_t size, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(dst, size, fmt, args);
    va_end(args);
    REQUIRE(n >= 0 && (size_t)n < size);
    return n;
}

void console_print_dec_debug(uint64_t n) { printf("%llu", (unsigned long long)n); }

void console_print_hex_debug(uint64_t n) { printf("%016llX", (unsigned long long)n); }

uint64_t physical_allocation_ceiling(void) { return UINT64_C(1) << 32; }

bool pmm_dma_acquire(PmmDmaRun *run, size_t n, size_t a, uint64_t limit, uint64_t *addr)
{
    REQUIRE(n == 1 && a == 1 && acquired < BANK);
    if (fail_memory && g_usb_hub_probing[0][2] && !calls[13]) {
        fail_memory = false;
        return false;
    }
    *addr = 0x200000 + acquired++ * 4096;
    REQUIRE(*addr + 4095 <= limit);
    *run = (PmmDmaRun){NULL, *addr, n};
    return true;
}

void pmm_dma_release(PmmDmaRun *run)
{
    unsigned i = (run->physical - 0x200000) / 4096;
    REQUIRE(i < acquired && run->pages == 1 && !freed[i]);
    freed[i] = true;
    ++released;
    *run = (PmmDmaRun){0};
}

bool physical_pointer_range(uint64_t addr, size_t n, physical_kind_t domain, void **out)
{
    REQUIRE(domain == PHYSICAL_RAM && addr >= 0x200000 && addr + n <= 0x300000);
    *out = (uint8_t *)ram + (addr - 0x200000);
    return true;
}

bool usb_hotplug_root_current(unsigned hc, uint8_t port, uint64_t generation)
{
    REQUIRE(!hc);
    return port == 10 ? generation == 23 : (port == 2 || port == 25) && generation == 1;
}

bool keyboard_usb_detach(unsigned hc, uint8_t slot, uint64_t gen)
{
    REQUIRE(!hc && slot == KBD && gen == BINDING && !departures);
    departures++;
    return true;
}

bool keyboard_usb_report(unsigned hc, uint8_t slot, uint64_t gen, const uint8_t data[8], uint64_t ms)
{
    REQUIRE(!hc && slot == KBD && gen == BINDING && data && data[2] == 4 && ms == now && !departures);
    ++delivered;
    return true;
}

bool keyboard_usb_pressed(unsigned hc, uint8_t slot, uint64_t gen, keyboard_pressed_t *v)
{
    REQUIRE(!hc && slot == KBD && gen == BINDING);
    *v = (keyboard_pressed_t){0};
    return true;
}

static xhci_dma_snapshot_t snapshot(void)
{
    xhci_dma_snapshot_t s;
    REQUIRE(xhci_dma_session_snapshot(0, OWNER, 1, &s));
    REQUIRE(!s.users && !s.in_flight && s.buffers == acquired - released && s.bytes == 4096ULL * s.buffers);
    return s;
}

static void describe(const char *phase)
{
    xhci_dma_snapshot_t s = snapshot();
    printf("STAGE %s hubs=%d slot4_binding=%llu slot4_pending=%u slot4_reports=%llu td1=%u td2=%u td13=%u "
           "disabled=%u detached=%u accepting=%u isolated=%u uncertain=%u buffers=%u persistent=%u "
           "released=%u\n",
           phase, usb_hub_get_count(0), (unsigned long long)keyboard_binding[0][KBD],
           xhci_driver[0].slot_kbd_pending[KBD], (unsigned long long)keyboard_reports[0][KBD], calls[1],
           calls[2], calls[13], n_disabled, departures, s.accepting, s.isolated, (unsigned)s.uncertain,
           (unsigned)s.buffers, (unsigned)s.persistent, released);
}

void usb_host_control_events(void)
{
    usb_ep0_owner_t *o = &g_ep0_owner[0];
    if (scenario == NO_ERDP && o->phase == USB_EP0_OBSERVED) {
        REQUIRE(o->result == 4 && o->slot == 13 && enabled);
        return;
    }
    REQUIRE(o->lifecycle == (replacement_life && o->slot == 13 ? 3u : 1u));
    REQUIRE(o->phase == USB_EP0_ACTIVE && o->count == 3 && enabled);
    uint8_t slot = o->slot;
    REQUIRE(slot == 1 || slot == 2 || slot == 13);
    xhci_trb_t *setup = xhci_dma_cpu(0, o->trb[0], 16);
    xhci_trb_t *data = xhci_dma_cpu(0, o->trb[1], 16);
    usb_setup_packet_t q;
    memcpy(&q, &setup->Parameter, sizeof(q));
    if (scenario == OTHER_REQUEST)
        REQUIRE(q.RequestType == 0x80 && q.Request == 6 && q.Length == 4);
    else {
        REQUIRE(q.RequestType == 0xa3 && q.Request == HUB_REQUEST_GET_STATUS && q.Index && q.Index <= 4 &&
                !q.Value && q.Length == 4);
        /* An IN data stage must request the short-packet event before
         * the fixture is allowed to deliver a CC=13 completion. */
        REQUIRE(((data->Control >> 10) & 0x3f) == TRB_TYPE_DATA_STAGE);
        REQUIRE(data->Control & (1u << 16));
        REQUIRE(data->Control & (1u << 2));
    }
    REQUIRE(bells[slot].Target == 1 && data->Status == 4);
    uint8_t *reply = xhci_dma_cpu(0, data->Parameter, 4);
    if (o->trb[0] != last_addr) {
        REQUIRE(q.Index >= 1 && q.Index <= 4);
        ++calls[slot];
        ++per_port[slot][q.Index];
        last_addr = o->trb[0];
    }
    bool failure = slot == 13 && q.Index == (scenario == SECOND_PORT ? 2u : 1u) && code != 1;
    if (replacement_life && slot == 13)
        failure = again;
    if (failure && (scenario == WRAP_DATA || scenario == WRAP_STATUS)) {
        xhci_trb_t *ring = xhci_driver[0].slot_ep0_rings[13];
        REQUIRE(setup == &ring[scenario == WRAP_DATA ? 254 : 253]);
        REQUIRE((setup->Control & 1) && (ring[255].Control & 3) == 3);
        REQUIRE((data->Control & 1) == (scenario == WRAP_STATUS));
        REQUIRE(xhci_dma_cpu(0, o->trb[stage], 16) == &ring[0] && !(ring[0].Control & 1));
    }
    if (stale_td && stale_td != o->trb[2])
        REQUIRE(!usb_ep0_event(o, 13, 1, 1, stale_td, false, 1));
    if (failure) {
        REQUIRE(q.Index == (scenario == SECOND_PORT ? 2 : 1));
        stale_td = o->trb[2];
        failed_buffer = reply;
        if (!code)
            return;
    }
    usb_hub_info_t *hub = usb_hub_find_by_slot(0, slot);
    REQUIRE(hub && hub->num_ports == 4);
    bool connected = hub->child_slot[q.Index] != 0;
    if (scenario == KEYBOARD_GONE && slot == 2 && q.Index == 3)
        connected = false;
    reply[0] = connected ? 3 : 0;
    reply[1] = reply[2] = reply[3] = 0;
    uint64_t p = o->trb[failure ? stage : 2];
    irq_flags_t flags = spin_lock_irqsave(&g_ep0_lock[0]);
    REQUIRE(!usb_ep0_event(o, slot, 2, o->lifecycle, p, false, 4));
    REQUIRE(!usb_ep0_event(o, slot, 1, o->lifecycle + 1, p, false, 4));
    REQUIRE(!usb_ep0_event(o, slot, 1, o->lifecycle, p, true, 4));
    if (scenario == SHORT_DATA && slot == 13 && calls[13] == 1) {
        REQUIRE(!usb_ep0_event(o, slot, 1, o->lifecycle, o->trb[1], false, 13));
        REQUIRE(o->short_data);
        /* A short status must never turn the zero-filled buffer into a detach. */
        reply[0] = 0;
    }
    REQUIRE(!usb_ep0_event(o, slot == 1 ? 2 : 1, 1, o->lifecycle, p, false, 4));
    REQUIRE(!usb_ep0_event(o, slot, 1, o->lifecycle, p + 1, false, 4));
    REQUIRE(usb_ep0_event(o, slot, 1, o->lifecycle, p, false, failure ? code : 1));
    if (failure && code == 4 && scenario != OTHER_REQUEST) {
        REQUIRE(o->phase == USB_EP0_OBSERVED && o->result == 4);
        REQUIRE(o->matched_stage == stage);
        if (scenario != NO_ERDP) {
            usb_ep0_event_retired(o);
            REQUIRE(o->phase == USB_EP0_REJECTED);
        }
    } else {
        usb_ep0_event_retired(o);
        REQUIRE(o->phase == (failure ? USB_EP0_QUARANTINED : USB_EP0_COMPLETE));
    }
    ++events;
    spin_unlock_irqrestore(&g_ep0_lock[0], flags);
}

static void topology(void)
{
    REQUIRE(xhci_dma_session_open(0, OWNER, 1, 1));
    xhci_controller_t *x = &xhci_driver[0];
    x->max_slots = 63;
    x->max_ports = 25;
    x->op_regs = &op;
    x->db_regs = bells;
    x->dcbaa = xhci_dma_allocate(0, 4096, 4096);
    REQUIRE(x->dcbaa);
    const uint8_t slots[] = {1, 2, 3, 4, 13, 14, 15};
    for (unsigned i = 0; i < sizeof(slots); ++i) {
        unsigned s = slots[i];
        x->slot_ep0_rings[s] = xhci_dma_allocate(0, 4096, 4096);
        REQUIRE(x->slot_ep0_rings[s]);
        x->slot_ep0_cycle[s] = 1;
        x->slot_lifecycle[s] = 1;
        x->dcbaa[s] = 0x1000000 + s * 4096;
    }
    x->slot_kbd_dci[KBD] = 3;
    x->slot_kbd_rings[KBD] = xhci_dma_allocate(0, 4096, 4096);
    x->slot_kbd_ring_phys[KBD] = xhci_dma_address(0, (const void *)x->slot_kbd_rings[KBD], 4096);
    keyboard_base = x->slot_kbd_ring_phys[KBD];
    x->slot_kbd_cycle[KBD] = 1;
    x->slot_kbd_enqueue[KBD] = 65;
    keyboard_binding[0][KBD] = BINDING;
    keyboard_reports[0][KBD] = 65;
    for (unsigned i = 0; i < XHCI_KBD_PIPE_DEPTH; ++i) {
        uint8_t *p = xhci_dma_allocate(0, 4096, 4096);
        REQUIRE(p);
        x->slot_kbd_buffers[KBD][i] = p;
        x->slot_kbd_buffers_phys[KBD][i] = xhci_dma_address(0, p, 64);
        xhci_queue_kbd_request_buf(0, KBD, p);
    }
    REQUIRE(x->slot_kbd_enqueue[KBD] == 73 && x->slot_kbd_pending[KBD] == 8);
    /* Opaque persistent pages represent the rest of the reported session. */
    while (acquired < 102)
        REQUIRE(xhci_dma_allocate(0, 4096, 4096));
    usb_hub_info_t *h = usb_hub_list[0];
    h[0] = (usb_hub_info_t){.valid = 1,
                            .slot_id = 1,
                            .num_ports = 4,
                            .root_port = 25,
                            .root_generation = 1,
                            .slot_generation = 1,
                            .is_usb3 = 1,
                            .speed = 4};
    h[1] = (usb_hub_info_t){.valid = 1,
                            .slot_id = 2,
                            .num_ports = 4,
                            .root_port = 2,
                            .root_generation = 1,
                            .slot_generation = 1,
                            .child_slot = {[2] = 3, [3] = 4},
                            .speed = 3};
    h[2] = (usb_hub_info_t){.valid = 1,
                            .slot_id = 13,
                            .num_ports = 4,
                            .root_port = 10,
                            .root_generation = 23,
                            .slot_generation = 1,
                            .child_slot = {[1] = 14, [2] = 15},
                            .speed = 3};
    usb_hub_count[0] = 3;
}

static bool simulate_keyboard(unsigned nth)
{
    xhci_controller_t *x = &xhci_driver[0];
    if (x->slot_kbd_trb_buf[KBD][65 + nth])
        x->slot_kbd_trb_buf[KBD][65 + nth][2] = 4;
    uint64_t pointer = keyboard_base + (65 + nth) * sizeof(xhci_trb_t);
    return xhci_finish_kbd_event(0, KBD, 3, pointer, false, 1, 0);
}

static void revoked(void *buffer)
{
    dma_buffer_t probe = {0};
    uint64_t bus = 0;
    REQUIRE(buffer && !xhci_transfer_release(0, buffer) &&
            !xhci_transfer_begin(0, buffer, 4, &probe, &bus));
    REQUIRE(!usb_ep0_event(&g_ep0_owner[0], 13, 1, 1, stale_td, false, 1));
}

static void local_retention(void)
{
    xhci_controller_t *x = &xhci_driver[0];
    xhci_dma_snapshot_t s = snapshot();
    REQUIRE(s.accepting && !s.isolated && s.uncertain == 1 && s.buffers == 103 && s.persistent == 102);
    REQUIRE(x->slot_kbd_pending[KBD] == 8 && keyboard_reports[0][KBD] == 67);
    REQUIRE(g_ep0_owner[0].phase == USB_EP0_IDLE && slot_pages[0][13].control_blocked);
    REQUIRE(!slot_pages[0][1].control_blocked && !slot_pages[0][2].control_blocked);
    REQUIRE(xhci_control_blocked(0, 13) && !xhci_control_blocked(0, 1) && !xhci_control_blocked(0, 2));
    for (unsigned port = 1; port <= 4; ++port) {
        REQUIRE(per_port[1][port] == 2 && per_port[2][port] == 2);
        REQUIRE(per_port[13][port] == (unsigned)(port <= (scenario == SECOND_PORT ? 2u : 1u)));
    }
    REQUIRE(calls[1] == 8 && calls[2] == 8 && calls[13] == (scenario == SECOND_PORT ? 2u : 1u));
    REQUIRE(events == calls[1] + calls[2] + calls[13] && waits == events);
    xhci_trb_t *old = x->slot_ep0_rings[13];
    uint16_t enq = x->slot_ep0_enqueue[13];
    uint64_t previous = g_ep0_owner[0].generation;
    void *retained = failed_buffer;
    mapping_handle_t handle = slot_pages[0][13].retained_control;
    dma_owner_t own;
    dma_lifetime_t life;
    REQUIRE(dma_buffer_owner(handle, &own, &life) && own.id == OWNER && own.generation == 1 &&
            life == DMA_UNCERTAIN);
    usb_hub_port_status_t status;
    revoked(retained);
    for (unsigned n = 0; n < 5; ++n)
        REQUIRE(!usb_hub_get_port_status(0, 13, 1, &status));
    REQUIRE(previous == g_ep0_owner[0].generation && enq == x->slot_ep0_enqueue[13]);
    REQUIRE(snapshot().uncertain == 1 && snapshot().buffers == 103);
    REQUIRE(usb_hub_get_port_status(0, 1, 1, &status) && usb_hub_get_port_status(0, 2, 3, &status));
    REQUIRE(status.wPortStatus == 3 && status.wPortChange == 0);
    REQUIRE(!fixture_disable_generation(0, 13, 0) && !fixture_disable_generation(0, 13, 2));
    REQUIRE(slot_pages[0][13].control_blocked && !n_disabled);
    usb_hub_retirement_t tree;
    usb_hub_disconnect_tree(0, 13, &tree);
    REQUIRE(tree.count == 3 && usb_hub_get_count(0) == 2);
    bool disabled_tree = usb_hub_retire_tree(0, &tree);
    REQUIRE(disabled_tree == (scenario != DISABLE_FAILED));
    REQUIRE(n_disabled == 3 && disabled[0] == 15 && disabled[1] == 14 && disabled[2] == 13);
    REQUIRE(!departures && keyboard_binding[0][4] == BINDING && simulate_keyboard(2));
    revoked(retained);
    REQUIRE(snapshot().uncertain == 1);
    REQUIRE(dma_buffer_owner(handle, &own, &life) && life == DMA_UNCERTAIN);
    if (!disabled_tree) {
        REQUIRE(slot_pages[0][13].control_blocked && x->slot_retiring[13] == XHCI_SLOT_RETAINED);
        REQUIRE(x->slot_ep0_rings[13] == old && !usb_hub_get_port_status(0, 13, 1, &status));
        REQUIRE(usb_hub_get_port_status(0, 2, 3, &status));
        describe("failed-disable");
        return;
    }
    REQUIRE(!slot_pages[0][13].control_blocked && x->slot_retiring[13] == XHCI_SLOT_DISABLED);
    REQUIRE(!xhci_control_blocked(0, 13));
    REQUIRE(!x->slot_ep0_rings[13] && x->slot_lifecycle[13] == 2);
    /* Model a fresh Enable/Address command and exercise the real alternate page bank. */
    slot_pages[0][13].configuring = true;
    slot_pages[0][13].disconnected = false;
    x->slot_retiring[13] = XHCI_SLOT_ACTIVE;
    ++x->slot_lifecycle[13];
    x->slot_ep0_rings[13] = xhci_slot_page(0, 13, SLOT_CONTROL_RING);
    REQUIRE(x->slot_ep0_rings[13] && x->slot_ep0_rings[13] != old);
    x->slot_ep0_cycle[13] = 1;
    slot_pages[0][13].configuring = false;
    replacement_life = true;
    usb_hub_list[0][2] = (usb_hub_info_t){.valid = 1,
                                          .slot_id = 13,
                                          .num_ports = 4,
                                          .root_port = 10,
                                          .root_generation = 25,
                                          .slot_generation = 3,
                                          .speed = 3};
    ++usb_hub_count[0];
    REQUIRE(fixture_disable_generation(0, 13, 1) && n_disabled == 3);
    REQUIRE(usb_hub_get_port_status(0, 13, 1, &status) && x->slot_ep0_enqueue[13] == 3);
    REQUIRE(x->slot_lifecycle[13] == 3 && !slot_pages[0][13].control_blocked);
    revoked(retained);
    REQUIRE(snapshot().accepting && snapshot().uncertain == 1 && simulate_keyboard(3));
    describe("fresh-life");
    if (scenario == REPEAT_FAULT) {
        again = true;
        REQUIRE(!usb_hub_get_port_status(0, 13, 1, &status) && failed_buffer != retained);
        revoked(failed_buffer);
        revoked(retained);
        s = snapshot();
        REQUIRE(!s.accepting && s.isolated && s.uncertain == 2);
        REQUIRE(!xhci_transfer_allocate(0, 4) && simulate_keyboard(4));
        describe("second-fault");
    }
}

int main(int argc, char **argv)
{
    REQUIRE(argc == 4);
    setvbuf(stdout, NULL, _IONBF, 0);
    code = atoi(argv[1]);
    stage = atoi(argv[2]);
    scenario = atoi(argv[3]);
    REQUIRE(stage <= 2 && scenario <= WRAP_STATUS);
    fail_memory = scenario == NO_MEMORY;
    topology();
    if (scenario == WRAP_DATA || scenario == WRAP_STATUS)
        xhci_driver[0].slot_ep0_enqueue[13] = scenario == WRAP_DATA ? 254 : 253;
    REQUIRE(xhci_control_blocked(0, 0) && xhci_control_blocked(0, 64) &&
            xhci_control_blocked(XHCI_CONTROLLER_LIMIT, 1));
    describe("initial");
    if (scenario == OTHER_REQUEST) {
        usb_setup_packet_t q = {.RequestType = 0x80, .Request = 6, .Index = 1, .Length = 4};
        void *data = xhci_transfer_allocate(0, 4);
        REQUIRE(data && !xhci_control_transfer(0, 13, &q, data));
        REQUIRE(!xhci_transfer_release(0, data));
    }
    usb_hub_poll_all(0);
    describe("after-poll-1");
    bool keyboard1 = simulate_keyboard(0);
    unsigned attempts_before = allocation_attempts, pages_before = acquired, logs_before = failed_status_logs;
    usb_hub_poll_all(0);
    bool keyboard2 = simulate_keyboard(1);
    describe("after-poll-2");
    xhci_dma_snapshot_t s = snapshot();
    bool fault = code != 1;
    REQUIRE(enabled && !g_usb_hub_probing[0][0] && !g_usb_hub_probing[0][1] && !g_usb_hub_probing[0][2]);
    /* A lost handoff must fence the complete session, just like a timeout.
     * A matched, consumed CC=4 on a hub status TD is the only local case. */
    if (scenario == DISABLE_RACE) {
        REQUIRE(disable_during_handoff && n_disabled == 1 && disabled[0] == 13);
        REQUIRE(g_ep0_owner[0].phase == USB_EP0_QUARANTINED);
        REQUIRE(keyboard1 && keyboard2 && delivered == 2 && !departures && usb_hub_get_count(0) == 3);
        REQUIRE(!s.accepting && s.isolated && s.uncertain == 1 && s.buffers == 103);
        REQUIRE(!xhci_transfer_allocate(0, 4));
        revoked(failed_buffer);
    } else if (fault && code == 4 && scenario != NO_ERDP && scenario != OTHER_REQUEST) {
        /* Only hubs 1 and 2 can allocate a status page for each of their
         * four ports. The blocked hub must stay silent on later polls. */
        REQUIRE(g_ep0_owner[0].phase == USB_EP0_IDLE);
        REQUIRE(allocation_attempts - attempts_before == 8 && acquired - pages_before == 8);
        REQUIRE(failed_status_logs == logs_before);
        REQUIRE(keyboard1 && keyboard2 && delivered == 2 && !n_disabled && !departures &&
                usb_hub_get_count(0) == 3);
        local_retention();
    } else if (fault) {
        REQUIRE(allocation_attempts == attempts_before && acquired == pages_before);
        REQUIRE(failed_status_logs == logs_before && xhci_control_blocked(0, 2));
        REQUIRE(!s.accepting && s.isolated && s.uncertain == 1 && s.buffers == 103 && s.persistent == 102);
        REQUIRE(keyboard1 && keyboard2 && delivered == 2 && !n_disabled && !departures &&
                usb_hub_get_count(0) == 3);
        REQUIRE(!xhci_transfer_allocate(0, 4));
        revoked(failed_buffer);
        REQUIRE(calls[1] == (scenario == OTHER_REQUEST ? 0u : 4u) && calls[2] == calls[1] &&
                calls[13] == 1);
        REQUIRE(waits == (scenario == OTHER_REQUEST ? 1u : scenario == NO_ERDP || !code ? 3008u : 9u));
    } else {
        REQUIRE(s.accepting && !s.isolated && !s.uncertain && s.buffers == 102 &&
                usb_hub_get_count(0) == 3);
        if (scenario == KEYBOARD_GONE) {
            REQUIRE(!keyboard1 && !keyboard2 && departures == 1 && n_disabled == 1 && disabled[0] == 4);
        } else {
            REQUIRE(keyboard1 && keyboard2 && delivered == 2 && !departures && !n_disabled);
            REQUIRE(calls[13] == (scenario == NO_MEMORY ? 4u : scenario == SHORT_DATA ? 5u : 8u));
        }
    }
    printf("OBSERVED code=%u trb=%u scenario=%u delivered=%u waits=%u events=%u\n", code, stage,
           (unsigned)scenario, delivered, waits, events);
    mapping_handle_t token = slot_pages[0][13].retained_control;
    dma_owner_t own;
    dma_lifetime_t state;
    if (token.generation)
        REQUIRE(dma_buffer_owner(token, &own, &state) && state == DMA_UNCERTAIN);
    unsigned before = released;
    REQUIRE(xhci_dma_session_close(0, OWNER, 1));
    REQUIRE(!xhci_dma_session_retire(0, OWNER, 1, false, true) && released == before);
    REQUIRE(!xhci_dma_session_retire(0, OWNER, 1, true, false) && released == before);
    REQUIRE(!xhci_dma_session_retire(0, OWNER, 2, true, true) && released == before);
    REQUIRE(xhci_dma_session_retire(0, OWNER, 1, true, true) && released == acquired);
    REQUIRE(xhci_dma_session_retire(0, OWNER, 1, true, true) && released == acquired);
    REQUIRE(!dma_buffer_owner(token, &own, &state));
    printf("HOST_ASSERTIONS PASS stopped_drained_model=1 released=%u\n", released);
    return 0;
}
