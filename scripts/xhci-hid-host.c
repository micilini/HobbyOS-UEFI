/* Production completion, requeue, keyboard and input FIFO. The host supplies
 * a one-request endpoint, doorbells, clock, scheduler and IRQ exclusion. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef XHCI_SOURCE
#define XHCI_SOURCE "../kernel/src/drivers/usb/xhci/xhci.c"
#endif
#include XHCI_SOURCE
#include "../kernel/src/drivers/keyboard.c"

static _Alignas(4096) xhci_trb_t ring[4][256];
static _Alignas(64) uint8_t payload[4][64];
static _Alignas(64) xhci_op_regs_t ops[4];
static _Alignas(64) xhci_doorbell_regs_t bells[4][64];
static spinlock_t *locked[2];
static unsigned depth;
static uint64_t now_ms, reads;
static unsigned watched_hc;
static uint8_t watched_slot;
static enum { IDLE, DMA_REUSE, UNBIND_BEFORE_HID, UNBIND_AFTER_HID } hook;
static bool recycle_at_ep0;

static void reconnect_locked(void)
{
    unsigned hc = watched_hc;
    uint8_t slot = watched_slot;
    assert(depth == 1 && locked[0] == &g_ep0_lock[hc]);
    uint64_t old = keyboard_binding[hc][slot];
    assert(old);
    xhci_keyboard_unbind_locked(hc, slot);
    ++xhci_driver[hc].slot_lifecycle[slot];
    keyboard_binding[hc][slot] = keyboard_usb_attach(hc, slot);
    assert(keyboard_binding[hc][slot] > old);
}

void spinlock_init(spinlock_t *lock) { *lock = (spinlock_t){0}; }
irq_flags_t spin_lock_irqsave(spinlock_t *lock)
{
    assert(depth < 2 && !lock->word);
    if (depth) {
        assert(locked[0] == &g_ep0_lock[watched_hc]);
        assert(lock == &g_usb_lock[watched_hc]);
    }
    lock->word = 1;
    locked[depth++] = lock;
    if (recycle_at_ep0 && lock == &g_ep0_lock[watched_hc]) {
        recycle_at_ep0 = false;
        reconnect_locked();
    }
    return 512;
}
void spin_unlock_irqrestore(spinlock_t *lock, irq_flags_t flags)
{
    assert(depth && locked[depth - 1] == lock && lock->word == 1 && flags == 512);
    --depth;
    lock->word = 0;
}
scheduler_wake_status_t scheduler_wake_one_waiter(wait_queue_t *waiters,
    task_wait_kind_t kind, uintptr_t object, task_wake_reason_t reason)
{
    assert(depth == 1 && locked[0] == &g_keyboard_queue.lock);
    assert(waiters == &g_keyboard_queue.waiters && kind == TASK_WAIT_INPUT_QUEUE);
    assert(object == (uintptr_t)&g_keyboard_queue && reason == TASK_WAKE_SIGNAL);
    return SCHED_WAKE_NO_MATCH;
}
void kpanic(const char *s) { fprintf(stderr, "%s\n", s); abort(); }
uint32_t input_debug_get_trace_flags(void) { assert(!depth); return 0; }
void serial_write_all(const char *s) { (void)s; abort(); }
void serial_write_hex64_all(uint64_t v) { (void)v; abort(); }
void serial_putc_all(char c) { (void)c; abort(); }
uint64_t xhci_dma_address(unsigned hc, const void *cpu, size_t bytes)
{
    /* Requeue must reuse the attached endpoint's own, prevalidated buffer. */
    (void)hc; (void)cpu; (void)bytes; abort();
}

uint64_t timer_get_uptime_ms(void)
{
    assert(!depth);
    ++reads;
    unsigned hc = watched_hc;
    uint8_t slot = watched_slot;
    assert(xhci_driver[hc].slot_kbd_pending[slot] == 1 && bells[hc][slot].Target == 3);
    assert(!memcmp(payload[hc], (uint8_t[8]){0}, 8));
    assert(payload[hc][8] == 0xa5);
    switch (hook) {
    case DMA_REUSE:
        payload[hc][0] = 2;
        payload[hc][2] = 29;
        break;
    case UNBIND_BEFORE_HID: {
        irq_flags_t flags = spin_lock_irqsave(&g_ep0_lock[hc]);
        reconnect_locked();
        spin_unlock_irqrestore(&g_ep0_lock[hc], flags);
        break;
    }
    case UNBIND_AFTER_HID:
        recycle_at_ep0 = true;
        break;
    default:
        break;
    }
    hook = IDLE;
    return now_ms;
}

static uint64_t address(unsigned hc, unsigned index)
{
    return UINT64_C(0x200000) + hc * 0x10000 + index * sizeof(xhci_trb_t);
}
static void prepare(unsigned hc, uint8_t slot)
{
    watched_hc = hc;
    watched_slot = slot;
    xhci_controller_t *d = &xhci_driver[hc];
    d->max_slots = 63;
    d->op_regs = &ops[hc];
    d->db_regs = bells[hc];
    d->slot_lifecycle[slot] = 7;
    d->slot_retiring[slot] = XHCI_SLOT_ACTIVE;
    d->slot_kbd_dci[slot] = 3;
    d->slot_kbd_rings[slot] = ring[hc];
    d->slot_kbd_ring_phys[slot] = address(hc, 0);
    d->slot_kbd_cycle[slot] = 1;
    d->slot_kbd_buffers[slot][0] = payload[hc];
    d->slot_kbd_buffers_phys[slot][0] = UINT64_C(0x300000) + hc * 4096;
    payload[hc][8] = 0xa5;
    keyboard_binding[hc][slot] = keyboard_usb_attach(hc, slot);
    assert(keyboard_binding[hc][slot]);
    xhci_queue_kbd_request_buf(hc, slot, payload[hc]);
    assert(d->slot_kbd_trb_buf[slot][0] == payload[hc] && d->slot_kbd_pending[slot] == 1);
}

static bool complete(unsigned hc, uint8_t slot, unsigned index, uint8_t cc, uint32_t residual)
{
    watched_hc = hc;
    watched_slot = slot;
    xhci_controller_t *d = &xhci_driver[hc];
    assert(d->slot_kbd_trb_buf[slot][index] == payload[hc]);
    bells[hc][slot].Target = 0;
    uint64_t before = reads;
    bool ok = xhci_finish_kbd_event(hc, slot, 3, address(hc, index), false, cc, residual);
    assert(reads == before + 1 && hook == IDLE && !recycle_at_ep0);
    assert(!d->slot_kbd_trb_buf[slot][index]);
    unsigned next = (index + 1) % 255;
    assert(d->slot_kbd_trb_buf[slot][next] == payload[hc]);
    assert(ring[hc][next].Status == 8 && ring[hc][next].Parameter == d->slot_kbd_buffers_phys[slot][0]);
    assert(d->slot_kbd_pending[slot] == 1);
    return ok;
}

static void expect_key(unsigned hc, uint8_t slot, uint8_t value, bool repeated)
{
    input_event_t e;
    assert(input_queue_try_pop(&g_keyboard_queue, &e) == INPUT_QUEUE_POP_OK);
    assert(e.source == INPUT_SOURCE_USB && e.controller == hc && e.slot == slot);
    assert(e.generation == keyboard_binding[hc][slot]);
    assert(e.value == value && e.repeated == repeated);
}
static void empty_fifo(void)
{
    input_event_t e;
    assert(input_queue_try_pop(&g_keyboard_queue, &e) == INPUT_QUEUE_POP_EMPTY);
}

static void ownership(void)
{
    const uint8_t slots[4] = {1, 1, 2, 63};
    for (unsigned hc = 0; hc < 4; ++hc) {
        prepare(hc, slots[hc]);
        payload[hc][2] = 4 + hc;
        payload[hc][0] = hc & 1 ? 2 : 0;
    }
    for (unsigned hc = 0; hc < 4; ++hc) {
        uint8_t slot = slots[hc];
        assert(!xhci_finish_kbd_event(hc, slot, 3, address(hc ^ 1u, 0), false, 1, 0));
        assert(complete(hc, slot, 0, 1, 0));
        assert(keyboard_reports[hc][slot] == 1);
        assert(!xhci_finish_kbd_event(hc, slot, 3, address(hc, 0), false, 1, 0));
        expect_key(hc, slot, (hc & 1 ? 'A' : 'a') + hc, false);
        assert(xhci_driver[hc].slot_kbd_prev_keys[slot][0] == 4 + hc);
        assert(xhci_driver[hc].slot_kbd_repeat_next_ms[slot] == 500);
    }
    for (unsigned hc = 0; hc < 4; ++hc) {
        keyboard_usb_repeat(hc, 500);
        expect_key(hc, slots[hc], (hc & 1 ? 'A' : 'a') + hc, true);
        assert(complete(hc, slots[hc], 1, 1, 0));
        assert(!xhci_driver[hc].slot_kbd_prev_keys[slots[hc]][0]);
        assert(!xhci_driver[hc].slot_kbd_repeat_active[slots[hc]]);
        keyboard_usb_repeat(hc, 1500);
    }
}

static void refuses(void)
{
    prepare(1, 2);
    payload[1][2] = 4;
    uint64_t base = address(1, 0);
    xhci_controller_t *d = &xhci_driver[1];
    assert(!xhci_finish_kbd_event(1, 2, 3, base, true, 1, 0));
    assert(!xhci_finish_kbd_event(1, 2, 2, base, false, 1, 0));
    assert(!xhci_finish_kbd_event(1, 2, 3, base + 1, false, 1, 0));
    assert(!xhci_finish_kbd_event(1, 2, 3, base - 16, false, 1, 0));
    assert(!xhci_finish_kbd_event(1, 2, 3, base + 16, false, 1, 0));
    assert(!xhci_finish_kbd_event(1, 2, 3, base + 4096, false, 1, 0));
    assert(!xhci_finish_kbd_event(1, 1, 3, base, false, 1, 0));
    assert(!xhci_finish_kbd_event(1, 0, 3, base, false, 1, 0));
    assert(!xhci_finish_kbd_event(1, 64, 3, base, false, 1, 0));
    assert(!xhci_finish_kbd_event(1, 255, 3, base, false, 1, 0));
    d->slot_kbd_trb_buf[2][255] = payload[1];
    assert(!xhci_finish_kbd_event(1, 2, 3, address(1, 255), false, 1, 0));
    d->slot_kbd_trb_buf[2][255] = NULL;
    d->slot_lifecycle[2] = 0;
    assert(!xhci_finish_kbd_event(1, 2, 3, base, false, 1, 0));
    d->slot_lifecycle[2] = 7;
    d->slot_retiring[2] = XHCI_SLOT_DISABLING;
    assert(!xhci_finish_kbd_event(1, 2, 3, base, false, 1, 0));
    d->slot_retiring[2] = XHCI_SLOT_ACTIVE;
    d->slot_kbd_pending[2] = 0;
    assert(!xhci_finish_kbd_event(1, 2, 3, base, false, 1, 0));
    assert(!reads && !keyboard_reports[1][2] && payload[1][2] == 4);
    d->slot_kbd_pending[2] = 1;
    assert(complete(1, 2, 0, 1, 0));
    expect_key(1, 2, 'a', false);
}

static void incomplete(void)
{
    prepare(1, 2);
    static const unsigned cases[][2] = {{1,1}, {13,1}, {13,8}, {1,0xffffff}, {6,0}, {0,0}, {5,4}};
    unsigned index = 0;
    for (unsigned i = 0; i < sizeof(cases)/sizeof(*cases); ++i) {
        now_ms = 1000 * i;
        payload[1][2] = 4;
        assert(complete(1, 2, index++, 1, 0));
        expect_key(1, 2, 'a', false);
        payload[1][2] = 5;
        assert(!complete(1, 2, index++, cases[i][0], cases[i][1]));
        assert(!xhci_driver[1].slot_kbd_repeat_active[2]);
        assert(!xhci_driver[1].slot_kbd_prev_keys[2][0]);
        assert(keyboard_reports[1][2] == i + 1);
        keyboard_usb_repeat(1, now_ms + 999);
        empty_fifo();
    }
    keyboard_diagnostics_t d;
    assert(keyboard_diagnostics_snapshot(&d) && d.usb_invalid == 7 && d.usb_events == 7);
    payload[1][2] = 6;
    assert(complete(1, 2, index++, 13, 0));
    expect_key(1, 2, 'c', false);
    payload[1][2] = 1;
    assert(!complete(1, 2, index, 1, 0));
    keyboard_usb_repeat(1, now_ms + 999);
}

static void reuse(void)
{
    prepare(0, 1);
    payload[0][2] = 4;
    hook = DMA_REUSE;
    assert(complete(0, 1, 0, 1, 0));
    expect_key(0, 1, 'a', false);
    assert(payload[0][0] == 2 && payload[0][2] == 29);
    assert(complete(0, 1, 1, 1, 0));
    expect_key(0, 1, 'Z', false);
}

static void disconnected(void)
{
    prepare(3, 63);
    xhci_controller_t *d = &xhci_driver[3];
    payload[3][0] = 2;
    payload[3][2] = 4;
    assert(complete(3, 63, 0, 1, 0));
    expect_key(3, 63, 'A', false);
    assert(xhci_keyboard_disconnect(3, 63) == 7);
    assert(!keyboard_binding[3][63] && !keyboard_reports[3][63]);
    /* Disconnect has revoked the keyboard, but deferred Disable Slot
     * has not yet started. A pending completion must not ring a doorbell. */
    assert(d->slot_retiring[63] == XHCI_SLOT_ACTIVE);
    payload[3][2] = 5;
    bells[3][63].Target = 0;
    assert(!xhci_finish_kbd_event(3, 63, 3, address(3, 1), false, 1, 0));
    assert(!bells[3][63].Target && payload[3][2] == 5);
    assert(d->slot_kbd_enqueue[63] == 2 && d->slot_kbd_trb_buf[63][1] == payload[3]);
    keyboard_usb_repeat(3, 1000);
    assert(reads == 1);
}

static void generation(void)
{
    prepare(2, 63);
    for (unsigned when = UNBIND_BEFORE_HID; when <= UNBIND_AFTER_HID; ++when) {
        uint64_t old = keyboard_binding[2][63];
        payload[2][2] = 4;
        hook = when;
        assert(!complete(2, 63, when - UNBIND_BEFORE_HID, 1, 0));
        assert(keyboard_binding[2][63] > old && !keyboard_reports[2][63]);
        assert(!xhci_driver[2].slot_kbd_prev_keys[63][0]);
        keyboard_usb_repeat(2, 500);
        empty_fifo();
    }
    keyboard_diagnostics_t d;
    input_queue_stats_t q;
    assert(keyboard_diagnostics_snapshot(&d) && keyboard_input_queue_snapshot(&q));
    assert(d.usb_stale == 1 && d.usb_detaches == 2 && d.usb_attaches == 3 && q.stale_pops == 1);
    payload[2][2] = 5;
    assert(complete(2, 63, 2, 1, 0));
    expect_key(2, 63, 'b', false);
}

static void wrap(void)
{
    prepare(3, 1);
    for (unsigned i = 0; i < 600; ++i) {
        now_ms = i;
        payload[3][2] = i & 1 ? 0 : 4;
        assert(complete(3, 1, i % 255, 1, 0));
        if (!(i & 1)) expect_key(3, 1, 'a', false);
        assert(!xhci_finish_kbd_event(3, 1, 3, address(3, i % 255), false, 1, 0));
        if (i % 255 == 254) {
            assert(ring[3][255].Parameter == address(3, 0));
            assert(((ring[3][255].Control >> 10) & 63u) == TRB_TYPE_LINK);
        }
    }
    assert(keyboard_reports[3][1] == 600);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    keyboard_init();
    const struct { const char *name; void (*test)(void); } cases[] = {
        {"ownership", ownership}, {"refusals", refuses}, {"incomplete", incomplete},
        {"reuse", reuse}, {"generation", generation}, {"wrap", wrap},
        {"disconnected", disconnected}
    };
    for (unsigned i = 0; i < sizeof(cases)/sizeof(*cases); ++i) {
        if (strcmp(argv[1], cases[i].name)) continue;
        cases[i].test();
        empty_fifo();
        input_queue_validation_t v;
        assert(keyboard_input_queue_validate(&v) && v.valid && !v.violations);
        assert(!depth);
        printf("PASS %s\n", argv[1]);
        return 0;
    }
    return 2;
}
