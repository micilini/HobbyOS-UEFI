/* The slot setup and command transaction are the driver's actual functions.
 * Local RAM stands in for DMA. The synthetic doorbell controls completion. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../kernel/src/drivers/usb/xhci/xhci_slot_pages.h"
#include "../kernel/src/drivers/usb/xhci/usb_hub.h"
#include "../kernel/src/drivers/driver_lifecycle.h"
#include "../kernel/src/core/spinlock.h"

enum { SLOT = 63 };
enum action {
    SUCCESS, NO_PAGE, BAD_ADDRESS, DISCONNECT_ALLOC, CHANGE_ALLOC, COMMAND_ERROR,
    WRONG_SLOT, NO_REPLY, DISCONNECT_WAIT, CHANGE_WAIT, RESTART_WAIT, END_SETUP
};
#define DEVICE_DMA UINT64_C(0x100001000)
#define INPUT_DMA  UINT64_C(0x100002000)
#define RING_DMA   UINT64_C(0x100003000)

xhci_controller_t xhci_driver[XHCI_CONTROLLER_LIMIT];
static driver_lifecycle_t controller_life[XHCI_CONTROLLER_LIMIT];
static spinlock_t g_ep0_lock[XHCI_CONTROLLER_LIMIT];
static uint64_t keyboard_binding[XHCI_CONTROLLER_LIMIT][64], controller_deadline[XHCI_CONTROLLER_LIMIT];
static uint64_t g_cmd_state[XHCI_CONTROLLER_LIMIT];
static unsigned command_uncertain[XHCI_CONTROLLER_LIMIT], g_xhci_command_owner[XHCI_CONTROLLER_LIMIT];
static _Alignas(4096) uint32_t device[1024], input[1024], original[1024];
static _Alignas(64) xhci_trb_t ring[4];
static xhci_cap_regs_t caps;
static uint64_t dcbaa[64];
static unsigned hc, allocations, calls, waits, cases;
static uint32_t status;
static enum action action;
static bool interrupts;
#define XHCI_OP_REG(field) (&status)

bool irq_is_enabled(void) { return interrupts; }
irq_flags_t spin_lock_irqsave(spinlock_t *lock)
{
    assert(lock == &g_ep0_lock[hc] && !lock->word && interrupts);
    interrupts = false;
    lock->word = SPINLOCK_HELD;
    return 512;
}
void spin_unlock_irqrestore(spinlock_t *lock, irq_flags_t flags)
{
    assert(lock == &g_ep0_lock[hc] && lock->word && flags == 512 && !interrupts);
    lock->word = 0;
    interrupts = true;
}
static void sem_wait(unsigned *owner)
{
    assert(owner == &g_xhci_command_owner[hc] && !*owner && interrupts);
    *owner = 1;
}
static void sem_signal(unsigned *owner)
{
    assert(owner == &g_xhci_command_owner[hc] && *owner && interrupts);
    *owner = 0;
}
uint64_t clock_monotonic_ns(void) { return 11; }
void console_write_debug(const char *s) { (void)s; }
void console_print_dec_debug(uint64_t n) { (void)n; }
void console_print_hex_debug(uint64_t n) { (void)n; }
uint32_t xhci_read32(volatile uint32_t *p) { return *p; }

void *xhci_dma_allocate(unsigned owner, size_t size, size_t alignment)
{
    assert(owner == hc && interrupts && size == 4096 && alignment == 4096);
    assert(++allocations == 1);
    if (action == DISCONNECT_ALLOC) slot_pages[hc][SLOT].disconnected = true;
    if (action == CHANGE_ALLOC) ++xhci_driver[hc].slot_lifecycle[SLOT];
    return action == NO_PAGE ? NULL : input;
}
uint64_t xhci_dma_address(unsigned owner, const void *ptr, size_t size)
{
    assert(owner == hc && interrupts);
    if (ptr == ring && size == sizeof(*ring)) return RING_DMA;
    assert(size == 4096 && (ptr == input || ptr == device));
    if (ptr == device) return DEVICE_DMA;
    return INPUT_DMA + (action == BAD_ADDRESS);
}
void xhci_ring_command_doorbell(unsigned owner);
void timer_sleep(uint64_t ms);
#include HUB_CONTEXT_UNIT

void xhci_ring_command_doorbell(unsigned owner)
{
    assert(owner == hc && interrupts && g_xhci_command_owner[hc]);
    assert(++calls == 1 && ring[0].Parameter == INPUT_DMA && !ring[0].Status);
    uint32_t command = caps.HciVersion > 0x95 ? TRB_TYPE_CONFIG_EP : TRB_TYPE_EVALUATE_CONTEXT;
    assert(ring[0].Control == ((SLOT << 24) | (command << 10) | 33u));
    assert(command_binding[hc].address == RING_DMA && command_binding[hc].connection == 17);
    assert(command_binding[hc].activation == 8 && g_cmd_state[hc] == RING_DMA);
    assert(!xhci_complete_command(hc, 7, RING_DMA, 1, SLOT));
    assert(!xhci_complete_command(hc, 8, RING_DMA + 16, 1, SLOT));
    assert(!xhci_complete_command(hc, 8, RING_DMA, 1, SLOT - 1));
    if (action == NO_REPLY || action == WRONG_SLOT) return;
    assert(xhci_complete_command(hc, 8, RING_DMA, action == COMMAND_ERROR ? 5 : 1, SLOT));
    assert(!xhci_complete_command(hc, 8, RING_DMA, 1, SLOT));
}
void timer_sleep(uint64_t ms)
{
    assert(ms == 1 && interrupts && calls == 1 && ++waits <= 3000);
    if (action == DISCONNECT_WAIT) slot_pages[hc][SLOT].disconnected = true;
    if (action == CHANGE_WAIT) ++xhci_driver[hc].slot_lifecycle[SLOT];
    if (action == RESTART_WAIT) controller_life[hc].gate = UINT64_C(9) << 32;
    if (action == END_SETUP) slot_pages[hc][SLOT].configuring = false;
}
void xhci_process_events(unsigned owner) { assert(owner == hc && interrupts); }

static void prepare(uint8_t speed, uint16_t version, unsigned wide)
{
    assert(!g_xhci_command_owner[hc] && !g_cmd_state[hc] && !g_ep0_lock[hc].word);
    ++cases;
    action = SUCCESS;
    allocations = calls = waits = status = 0;
    controller_life[hc].gate = UINT64_C(8) << 32;
    command_uncertain[hc] = controller_deadline[hc] = keyboard_binding[hc][SLOT] = 0;
    interrupts = true;
    caps = (xhci_cap_regs_t){.HciVersion = version, .HccParams1 = wide ? 4u : 0u};
    memset(ring, 0, sizeof(ring));
    memset(device, 0xff, sizeof(device));
    memset(input, 0xa5, sizeof(input));
    device[0] = (1u << 27) | (3u << 24) | (speed << 20) | 0xf2au;
    device[1] = 0x88ff002au;
    device[2] = 0x557f0000u | (speed == USB_SPEED_FULL ? 0x1f3eu : 0);
    memcpy(original, device, sizeof(device));
    dcbaa[SLOT] = DEVICE_DMA;
    xhci_controller_t *d = &xhci_driver[hc];
    memset(d, 0, sizeof(*d));
    d->cap_regs = &caps;
    d->max_slots = SLOT;
    d->max_ports = 255;
    d->slot_speed[SLOT] = speed;
    d->slot_lifecycle[SLOT] = 17;
    d->dcbaa = dcbaa;
    d->cmd_ring_base = ring;
    d->cmd_ring_size = 4;
    d->cmd_ring_cycle_bit = 1;
    xhci_slot_pages_t *s = &slot_pages[hc][SLOT];
    *s = (xhci_slot_pages_t){.issued = 1u << SLOT_DEVICE_CONTEXT, .bank = hc & 1u, .configuring = true};
    s->pages[s->bank][SLOT_DEVICE_CONTEXT] = device;
}

static void layout(void)
{
    const uint16_t versions[] = {0x95, 0x96, 0x110};
    const uint8_t speeds[] = {USB_SPEED_FULL, USB_SPEED_HIGH, USB_SPEED_SUPER, USB_SPEED_SUPER_PLUS};
    for (unsigned i = 0; i < 3; ++i)
    for (unsigned wide = 0; wide < 2; ++wide)
    for (unsigned j = 0; j < 4; ++j) {
        unsigned speed = speeds[j];
        unsigned ports = speed >= USB_SPEED_SUPER ? 15 : 31;
        for (unsigned tt = 0; tt < (speed == USB_SPEED_HIGH ? 4u : 1u); ++tt) {
            prepare(speed, versions[i], wide);
            assert(xhci_configure_hub(hc, SLOT, ports, tt));
            assert(calls == 1 && allocations == 1 && waits == 1);
            assert(!memcmp(device, original, sizeof(device)));
            unsigned offset = wide ? 16 : 8;
            assert(input[1] == 1);
            assert(input[offset] == (0x0c000f2au | (speed << 20)));
            assert(input[offset+1] == (0xff002au | (i ? ports << 24 : 0)));
            assert(input[offset+2] == (0x55400000u | (speed == USB_SPEED_FULL ? 0x1f3eu : 0) |
                                      (i ? tt << 16 : 0)));
            for (unsigned w = 0; w < 1024; ++w)
                if (w != 1 && (w < offset || w > offset+2)) assert(input[w] == 0);
            assert(!xhci_configure_hub(hc, SLOT, ports, tt) && calls == 1 && allocations == 1);
        }
    }
}

static void invalid(void)
{
    for (unsigned n = 0; n < 27; ++n) {
        prepare(USB_SPEED_HIGH, 0x100, 1);
        unsigned owner = hc, slot = SLOT, ports = 3, tt = 0;
        xhci_controller_t *d = &xhci_driver[hc];
        xhci_slot_pages_t *s = &slot_pages[hc][SLOT];
        switch (n) {
        case 0: owner = XHCI_CONTROLLER_LIMIT; break;
        case 1: slot = 0; break;
        case 2: slot = 64; break;
        case 3: d->max_slots = 62; break;
        case 4: ports = 0; break;
        case 5: tt = 4; break;
        case 6: d->slot_speed[SLOT] = USB_SPEED_FULL; tt = 1; break;
        case 7: d->slot_speed[SLOT] = USB_SPEED_LOW; break;
        case 8: d->slot_speed[SLOT] = USB_SPEED_SUPER; ports = 16; break;
        case 9: d->cap_regs = NULL; break;
        case 10: d->dcbaa = NULL; break;
        case 11: dcbaa[SLOT] += 4096; break;
        case 12: d->slot_retiring[SLOT] = XHCI_SLOT_DISABLING; break;
        case 13: d->slot_lifecycle[SLOT] = 0; break;
        case 14: s->configuring = false; break;
        case 15: s->disconnected = true; break;
        case 16: s->issued = 0; break;
        case 17: s->pages[s->bank][SLOT_DEVICE_CONTEXT] = NULL; break;
        case 18: keyboard_binding[hc][SLOT] = 13; break;
        case 19: caps.HciVersion = 0; break;
        case 20: caps.HciVersion = UINT16_MAX; break;
        case 21: caps.HccParams1 = UINT32_MAX; break;
        case 22: controller_life[hc].gate = 0; break;
        case 23: controller_deadline[hc] = 11; break;
        case 24: interrupts = false; break;
        case 25: s->issued |= 1u << SLOT_INTERRUPT_CONTEXT; break;
        case 26: ports = 32; break;
        }
        assert(!xhci_configure_hub(owner, slot, ports, tt));
        assert(!calls && !allocations && !waits);
    }
}

static void interruptions(void)
{
    for (unsigned n = NO_PAGE; n <= END_SETUP; ++n) {
        prepare(USB_SPEED_HIGH, 0x110, 0);
        action = n;
        assert(!xhci_configure_hub(hc, SLOT, 4, 1));
        assert(allocations == 1 && calls == (n >= COMMAND_ERROR));
        bool timeout = n == WRONG_SLOT || n == NO_REPLY;
        assert(waits == (timeout ? 3000u : calls));
        assert(command_uncertain[hc] == timeout && !g_cmd_state[hc] && !g_xhci_command_owner[hc]);
        assert(!memcmp(device, original, sizeof(device)));
        if (timeout) {
            assert(!xhci_complete_command(hc, 8, RING_DMA, 1, SLOT));
            assert(slot_pages[hc][SLOT].issued & (1u << SLOT_INTERRUPT_CONTEXT));
            assert(!xhci_configure_hub(hc, SLOT, 4, 1) && calls == 1);
        }
    }
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    for (hc = 0; hc < XHCI_CONTROLLER_LIMIT; ++hc) {
        if (!strcmp(argv[1], "layout")) layout();
        else if (!strcmp(argv[1], "invalid")) invalid();
        else if (!strcmp(argv[1], "interruptions")) interruptions();
        else return 2;
    }
    printf("XHCI_HUB_CONTEXT case=%s controllers=%u cases=%u PASS\n", argv[1], hc, cases);
    return 0;
}
