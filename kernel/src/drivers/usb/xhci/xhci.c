#ifdef HOBBYOS_INPUT_TIMING
#include "../../../core/input_timing.h"
#endif
#include "xhci_slot_pages.h"
#include "usb_hub.h"
#include "usb_hotplug.h"
#include "xhci.h"
#include "../../../memory/mmio_mapping.h"
#include "xhci_dma.h"
#include "../../../core/panic.h"
#include "../../../memory/heap.h"
#include "../../../graphics/console.h"
#include "../../../libc/string.h"
#include "../../../drivers/timer.h"
#include "../../../libc/memory.h"
#include "../../keyboard.h"
#include "../../pci.h"
#include "../../../core/idt.h"
#include "../../../core/spinlock.h"
#include "../../../core/semaphore.h"
#include "../../../core/scheduler.h"
#include "../../../core/clock.h"
#include "../../driver_lifecycle.h"
#include "../../serial.h"

/* Physical BAR offsets resolve only through this persistent owned extent. */
static mapping_view_t g_xhci_mapping[XHCI_CONTROLLER_LIMIT];
static void *xhci_register_pointer(unsigned hc, uint64_t physical, size_t bytes)
{
    void *pointer;
    uint64_t base = xhci_driver[hc].pci_base_address;
    if (physical < base || physical - base >= g_xhci_mapping[hc].bytes ||
        bytes > g_xhci_mapping[hc].bytes - (physical - base) ||
        !owned_mapping_subview(g_xhci_mapping[hc].handle, physical - base, bytes, &pointer))
        return NULL;
    return pointer;
}

/* The command semaphore admits one waiter. Zero is idle, a 16-byte aligned
 * TRB address is pending and bit zero tags an indivisible completion. */
static uint64_t g_cmd_state[XHCI_CONTROLLER_LIMIT];

static bool xhci_publish_command_completion(unsigned hc, uint64_t pointer, uint8_t cc, uint8_t slot)
{
    if (!pointer || (pointer & 15u) || !cc)
        return false;

    uint64_t result = 1u | ((uint64_t)cc << 8) | ((uint64_t)slot << 16);
    return __atomic_compare_exchange_n(&g_cmd_state[hc], &pointer, result, false,
                                       __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}

static usb_ep0_owner_t g_ep0_owner[XHCI_CONTROLLER_LIMIT];
static spinlock_t g_ep0_lock[XHCI_CONTROLLER_LIMIT] = { [0 ... XHCI_CONTROLLER_LIMIT - 1] = SPINLOCK_INITIALIZER(LOCK_CLASS_XHCI_EP0) };

uint64_t xhci_read64(uint64_t addr);
void xhci_write64(uint64_t addr, uint64_t value);

int xhci_port_reset_hs_style(volatile xhci_port_regs_t *port, int port_index, int is_usb3);

static void xhci_queue_kbd_request_buf(unsigned hc, uint8_t slot, uint8_t *buf);
void xhci_parse_config(void *config_buffer, uint16_t len, usb_device_info_t *info);

static volatile uint64_t xhci_dbg_isr_count[XHCI_CONTROLLER_LIMIT];
static volatile uint64_t xhci_dbg_last_progress_ms[XHCI_CONTROLLER_LIMIT];

static volatile uint32_t xhci_dbg_last_evt_processed[XHCI_CONTROLLER_LIMIT];
static volatile uint32_t xhci_dbg_last_kbd_processed[XHCI_CONTROLLER_LIMIT];

static volatile uint32_t xhci_dbg_no_progress_streak[XHCI_CONTROLLER_LIMIT];

static spinlock_t g_xhci_event_lock[XHCI_CONTROLLER_LIMIT] = { [0 ... XHCI_CONTROLLER_LIMIT - 1] = SPINLOCK_INITIALIZER(LOCK_CLASS_XHCI_EVENT) };
/* Command submission owns one transaction across timer waits. Event IRQs do
 * not acquire this semaphore: they publish completion through the existing
 * event-ring protocol. A preemption-disabling spinlock cannot span the wait. */
static semaphore_t g_xhci_command_owner[XHCI_CONTROLLER_LIMIT];
static volatile uint32_t xhci_lock_flag[XHCI_CONTROLLER_LIMIT];

static volatile uint64_t xhci_dbg_last_kbd_ms[XHCI_CONTROLLER_LIMIT][64];
static volatile uint32_t xhci_dbg_repeat_zombie_hits[XHCI_CONTROLLER_LIMIT][64];

static volatile int xhci_processing_events[XHCI_CONTROLLER_LIMIT];

static volatile uint64_t xhci_total_events_processed[XHCI_CONTROLLER_LIMIT];
static volatile uint64_t xhci_total_kbd_events[XHCI_CONTROLLER_LIMIT];
static volatile uint64_t xhci_last_successful_process_ms[XHCI_CONTROLLER_LIMIT];

static uint64_t irq_binding[XHCI_CONTROLLER_LIMIT];
static unsigned command_uncertain[XHCI_CONTROLLER_LIMIT];
static driver_lifecycle_t controller_life[XHCI_CONTROLLER_LIMIT];
static uint64_t controller_pci[XHCI_CONTROLLER_LIMIT];
static uint64_t controller_base[XHCI_CONTROLLER_LIMIT];
static uint64_t controller_reservation[XHCI_CONTROLLER_LIMIT];
static uint32_t controller_owner[XHCI_CONTROLLER_LIMIT];
static unsigned controller_control[XHCI_CONTROLLER_LIMIT];
static bool controller_mapped[XHCI_CONTROLLER_LIMIT];
static bool controller_registers[XHCI_CONTROLLER_LIMIT];
static bool controller_dma[XHCI_CONTROLLER_LIMIT];
static uint64_t controller_deadline[XHCI_CONTROLLER_LIMIT];

#define CONTROLLER_START_NS UINT64_C(60000000000)
#define CONTROLLER_STOP_NS UINT64_C(5000000000)

/* During boot, controllers are probed in PCI order. Reserve a full stop
 * and two seconds of margin per sibling inside the first 60 s activation.
 * Publish every viable route before spending any retry budget. */
static uint64_t boot_probe_budget(unsigned count)
{
    if (count <= 1) return CONTROLLER_START_NS;
    if (count > XHCI_CONTROLLER_LIMIT) return 0;
    return CONTROLLER_START_NS / count - CONTROLLER_STOP_NS - UINT64_C(2000000000);
}

bool xhci_enumeration_allowed(unsigned hc)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return false;
    uint64_t limit = __atomic_load_n(&controller_deadline[hc], __ATOMIC_ACQUIRE);
    return !limit || clock_monotonic_ns() < limit;
}

static bool controller_stop_owned(unsigned hc);
static bool controller_start_owned(unsigned hc);
static bool controller_prepare_registers(unsigned hc, uint32_t *stage);

/* The device echoes the command TRB address, not a software cookie. A
 * live command owns its address until completion. After a timeout the ring
 * is unusable until an exclusive halt, DMA retirement and controller reset.
 * The slot epoch is protected by the same lock as disable and readdress. */
typedef struct {
    uint64_t address, activation, connection;
    uint32_t type;
    uint8_t slot;
} xhci_command_t;

static xhci_command_t command_binding[XHCI_CONTROLLER_LIMIT];

static void xhci_bind_command(unsigned hc, uint64_t address, uint32_t type, uint32_t control)
{
    uint8_t slot = (uint8_t)(control >> 24);
    irq_flags_t flags = spin_lock_irqsave(&g_ep0_lock[hc]);
    command_binding[hc] = (xhci_command_t){
        address, driver_lifecycle_generation(&controller_life[hc]),
        slot && slot < 64 ? xhci_driver[hc].slot_lifecycle[slot] : 0, type, slot
    };
    spin_unlock_irqrestore(&g_ep0_lock[hc], flags);
}

static bool xhci_complete_command(unsigned hc, uint64_t activation, uint64_t address,
                                  uint8_t cc, uint8_t slot)
{
    if (hc >= XHCI_CONTROLLER_LIMIT || !activation || slot >= 64 ||
        slot > xhci_driver[hc].max_slots)
        return false;
    irq_flags_t flags = spin_lock_irqsave(&g_ep0_lock[hc]);
    xhci_command_t cmd = command_binding[hc];
    bool matches = activation == cmd.activation && address == cmd.address &&
                   activation == driver_lifecycle_generation(&controller_life[hc]);
    if (cmd.type == TRB_TYPE_ENABLE_SLOT)
        matches = matches && !cmd.slot && (cc != 1 || slot);
    else if (cmd.type == TRB_TYPE_NOOP)
        matches = matches && !cmd.slot && !slot;
    else
        matches = matches && cmd.slot && slot == cmd.slot && cmd.connection &&
                  xhci_driver[hc].slot_lifecycle[slot] == cmd.connection &&
                  xhci_driver[hc].slot_retiring[slot] ==
                  (cmd.type == TRB_TYPE_DISABLE_SLOT ? XHCI_SLOT_DISABLING : XHCI_SLOT_ACTIVE);
    bool accepted = matches && xhci_publish_command_completion(hc, address, cc, slot);
    spin_unlock_irqrestore(&g_ep0_lock[hc], flags);
    return accepted;
}

static bool controller_enter(unsigned hc)
{
    unsigned expected = 0;
    return __atomic_compare_exchange_n(&controller_control[hc], &expected, 1u, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static void controller_leave(unsigned hc)
{
    __atomic_store_n(&controller_control[hc], 0, __ATOMIC_RELEASE);
}

bool xhci_interrupt_state_ready_on(unsigned hc)
{
    return hc < XHCI_CONTROLLER_LIMIT && __atomic_load_n(&irq_binding[hc], __ATOMIC_ACQUIRE) != 0;
}

static inline int xhci_try_lock(unsigned hc)
{
    uint32_t old = 1;
    __asm__ volatile(
        "xchgl %0, %1"
        : "=r"(old), "+m"(xhci_lock_flag[hc])
        : "0"(old)
        : "memory");
    return (old == 0) ? 1 : 0;
}

static inline void xhci_unlock(unsigned hc)
{
    __asm__ volatile("mfence" ::: "memory");
    xhci_lock_flag[hc] = 0;
    __asm__ volatile("mfence" ::: "memory");
}

volatile uint32_t xhci_debug_flags = 0;

void xhci_set_debug_flags(uint32_t flags)
{
    xhci_debug_flags = flags;
}

uint32_t xhci_get_debug_flags(void)
{
    return xhci_debug_flags;
}

static inline int xhci_dbg_on(uint32_t f)
{
    return (xhci_debug_flags & f) != 0;
}

void xhci_write64(uint64_t addr, uint64_t val);
uint32_t xhci_read32(volatile uint32_t *reg);
void xhci_write32(volatile uint32_t *reg, uint32_t val);

uint8_t xhci_send_command_wait(unsigned hc, uint32_t type, uint64_t param, uint32_t control_bits);
static uint8_t xhci_send_command_result(unsigned hc, uint32_t type, uint64_t param,
                                        uint32_t control_bits, uint8_t *completion);
int xhci_control_transfer(unsigned hc, uint8_t slot_id, usb_setup_packet_t *setup, void *data);
void xhci_ring_command_doorbell(unsigned hc);
void xhci_ring_ep_doorbell(unsigned hc, uint8_t slot_id, uint8_t endpoint_id);

int xhci_evaluate_context(unsigned hc, uint8_t slot_id, uint16_t new_mps, int port_id, int speed_id);
int xhci_get_descriptor_device(unsigned hc, uint8_t slot_id, usb_device_descriptor_t *out_desc, uint16_t len);
void *xhci_get_config_descriptor(unsigned hc, uint8_t slot_id, uint16_t *out_len);
void xhci_parse_config(void *config_buffer, uint16_t len, usb_device_info_t *info);

int xhci_set_configuration(unsigned hc, uint8_t slot_id, uint8_t config_value);
int xhci_set_protocol(unsigned hc, uint8_t slot_id, uint8_t interface_num, uint8_t protocol);
int xhci_configure_endpoint_irq(unsigned hc, uint8_t slot_id, int port_id, int speed_id, uint8_t ep_addr, uint16_t mps, uint8_t interval);
int xhci_configure_device(unsigned hc, int port_id, int speed_id);
void xhci_queue_kbd_request(unsigned hc, uint8_t slot_id);
void xhci_poll_keyboard_test(unsigned hc, uint8_t slot_id);
void xhci_process_events(unsigned hc);

_Static_assert(offsetof(xhci_op_regs_t, UsbCmd) % sizeof(uint32_t) == 0,
               "xHCI UsbCmd must be naturally aligned");
_Static_assert(offsetof(xhci_op_regs_t, UsbSts) % sizeof(uint32_t) == 0,
               "xHCI UsbSts must be naturally aligned");
_Static_assert(offsetof(xhci_op_regs_t, Config) % sizeof(uint32_t) == 0,
               "xHCI Config must be naturally aligned");
_Static_assert(offsetof(xhci_doorbell_regs_t, Target) % sizeof(uint32_t) == 0,
               "xHCI doorbell must be naturally aligned");

static volatile uint32_t *xhci_mmio32_at(volatile void *base, size_t offset)
{
    return (volatile uint32_t *)((volatile uint8_t *)base + offset);
}

#define XHCI_OP_REG(member) \
    xhci_mmio32_at(xhci_driver[hc].op_regs, offsetof(xhci_op_regs_t, member))

static volatile uint32_t *xhci_doorbell_reg(unsigned hc, uint8_t slot_id)
{
    return xhci_mmio32_at(
        xhci_driver[hc].db_regs,
        (size_t)slot_id * sizeof(xhci_doorbell_regs_t) +
            offsetof(xhci_doorbell_regs_t, Target));
}

static volatile int *xhci_kbd_led_pending_ptr(unsigned hc)
{
    static volatile int pending[XHCI_CONTROLLER_LIMIT];
    return &pending[hc];
}

static volatile uint8_t *xhci_kbd_led_slot_ptr(unsigned hc)
{
    static volatile uint8_t slot[XHCI_CONTROLLER_LIMIT];
    return &slot[hc];
}

static volatile uint8_t *xhci_kbd_led_iface_ptr(unsigned hc)
{
    static volatile uint8_t iface[XHCI_CONTROLLER_LIMIT];
    return &iface[hc];
}

static volatile uint8_t *xhci_kbd_led_value_ptr(unsigned hc)
{
    static volatile uint8_t leds[XHCI_CONTROLLER_LIMIT];
    return &leds[hc];
}

/* Kept for the frozen xHCI fence inventory; the legacy LED queue is dormant. */
static void __attribute__((unused))
xhci_kbd_led_schedule(unsigned hc, uint8_t slot, uint8_t interface_num,
                      uint8_t leds_bitmap)
{
    volatile int *p_pending = xhci_kbd_led_pending_ptr(hc);
    volatile uint8_t *p_slot = xhci_kbd_led_slot_ptr(hc);
    volatile uint8_t *p_iface = xhci_kbd_led_iface_ptr(hc);
    volatile uint8_t *p_leds = xhci_kbd_led_value_ptr(hc);

    *p_slot = slot;
    *p_iface = interface_num;
    *p_leds = leds_bitmap;

    __asm__ volatile("mfence" ::: "memory");
    *p_pending = 1;
    __asm__ volatile("mfence" ::: "memory");
}

static int __attribute__((unused))
xhci_kbd_led_take(unsigned hc, uint8_t *out_slot, uint8_t *out_iface,
                  uint8_t *out_leds)
{
    volatile int *p_pending = xhci_kbd_led_pending_ptr(hc);
    volatile uint8_t *p_slot = xhci_kbd_led_slot_ptr(hc);
    volatile uint8_t *p_iface = xhci_kbd_led_iface_ptr(hc);
    volatile uint8_t *p_leds = xhci_kbd_led_value_ptr(hc);

    __asm__ volatile("mfence" ::: "memory");
    if (!(*p_pending))
        return 0;

    *p_pending = 0;
    __asm__ volatile("mfence" ::: "memory");

    if (out_slot)
        *out_slot = *p_slot;
    if (out_iface)
        *out_iface = *p_iface;
    if (out_leds)
        *out_leds = *p_leds;
    return 1;
}

static volatile int *xhci_kbd_recover_pending_ptr(unsigned hc)
{
    static volatile int pending[XHCI_CONTROLLER_LIMIT];
    return &pending[hc];
}

static volatile uint8_t *xhci_kbd_recover_slot_ptr(unsigned hc)
{
    static volatile uint8_t slot[XHCI_CONTROLLER_LIMIT];
    return &slot[hc];
}

static volatile uint8_t *xhci_kbd_recover_ep_id_ptr(unsigned hc)
{
    static volatile uint8_t ep_id[XHCI_CONTROLLER_LIMIT];
    return &ep_id[hc];
}

static void xhci_kbd_recover_schedule(unsigned hc, uint8_t slot, uint8_t ep_id)
{
    volatile int *p_pending = xhci_kbd_recover_pending_ptr(hc);
    volatile uint8_t *p_slot = xhci_kbd_recover_slot_ptr(hc);
    volatile uint8_t *p_epid = xhci_kbd_recover_ep_id_ptr(hc);

    *p_slot = slot;
    *p_epid = ep_id;

    __asm__ volatile("mfence" ::: "memory");
    *p_pending = 1;
    __asm__ volatile("mfence" ::: "memory");
}

static int xhci_kbd_recover_take(unsigned hc, uint8_t *out_slot, uint8_t *out_ep_id)
{
    volatile int *p_pending = xhci_kbd_recover_pending_ptr(hc);
    volatile uint8_t *p_slot = xhci_kbd_recover_slot_ptr(hc);
    volatile uint8_t *p_epid = xhci_kbd_recover_ep_id_ptr(hc);

    __asm__ volatile("mfence" ::: "memory");
    if (!(*p_pending))
        return 0;

    *p_pending = 0;
    __asm__ volatile("mfence" ::: "memory");

    if (out_slot)
        *out_slot = *p_slot;
    if (out_ep_id)
        *out_ep_id = *p_epid;
    return 1;
}

xhci_controller_t xhci_driver[XHCI_CONTROLLER_LIMIT];

#define CONSOLE_COLOR_CYAN 0xFF00FFFF
#define CONSOLE_COLOR_ORANGE 0xFFFFA500
#define XHCI_RING_SIZE 256

#define MK_SLOT_CTX_DW0(entries, speed) \
    (((entries & 0x1F) << 27) | ((speed & 0xF) << 20))

#define MK_SLOT_CTX_DW1(root_port) \
    (((root_port & 0xFF) << 16))

#define MK_EP_CTX_DW0(type, max_packet, interval) \
    (((interval & 0xFF) << 16) | ((type & 0x7) << 3))

#define MK_EP_CTX_DW1(max_packet, error_count, type) \
    (((max_packet & 0xFFFF) << 16) | ((type & 0x7) << 3) | ((error_count & 0x3) << 1))

static uint32_t g_diag_counter[XHCI_CONTROLLER_LIMIT];

static void __attribute__((unused)) xhci_diag_print(unsigned hc, const char *where)
{
    g_diag_counter[hc]++;

    if (g_diag_counter[hc] % 50 != 0)
        return;

    volatile xhci_trb_t *evt = &xhci_driver[hc].event_ring[xhci_driver[hc].event_ring_dequeue_idx];
    __asm__ volatile("mfence" ::: "memory");

    uint32_t ctrl = evt->Control;
    uint8_t evt_cycle = ctrl & 1;
    uint8_t our_cycle = xhci_driver[hc].event_ring_cycle_bit;

    console_write_debug("[DIAG:");
    console_write_debug(where);
    console_write_debug("] ev_idx=");
    console_print_dec_debug(xhci_driver[hc].event_ring_dequeue_idx);
    console_write_debug(" ev_cyc=");
    console_print_dec_debug(evt_cycle);
    console_write_debug("/");
    console_print_dec_debug(our_cycle);
    console_write_debug(" lock=");
    console_print_dec_debug(xhci_processing_events[hc]);
    console_write_debug("\n");
}

static uint8_t floor_log2_u32(uint32_t x)
{
    uint8_t r = 0;
    while (x > 1)
    {
        x >>= 1;
        r++;
    }
    return r;
}

static uint8_t calc_xhci_interval(uint8_t usb_speed, uint8_t bInterval)
{
    if (bInterval == 0)
        bInterval = 1;

    if (usb_speed == 1 || usb_speed == 2)
    {
        uint32_t period_uf = (uint32_t)bInterval * 8u;

        uint8_t ilog = floor_log2_u32(period_uf);

        if (ilog < 3)
            ilog = 3;
        if (ilog > 15)
            ilog = 15;

        return ilog;
    }

    uint8_t v = bInterval;
    if (v < 1)
        v = 1;
    if (v > 16)
        v = 16;
    return (uint8_t)(v - 1);
}

int xhci_set_configuration(unsigned hc, uint8_t slot_id, uint8_t config_value)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return 0;
    usb_setup_packet_t setup;
    setup.RequestType = 0x00;
    setup.Request = 0x09;
    setup.Value = config_value;
    setup.Index = 0;
    setup.Length = 0;

    if (xhci_control_transfer(hc, slot_id, &setup, 0))
    {
        console_write_debug(" -> SetConfig(");
        console_print_dec_debug(config_value);
        console_write_debug(") OK.\n");
        return 1;
    }
    else
    {
        console_write_debug(" -> SetConfig Failed.\n");
        return 0;
    }
}

static int xhci_clear_endpoint_halt(unsigned hc, uint8_t slot_id, uint8_t ep_addr)
{
    usb_setup_packet_t setup;

    setup.RequestType = 0x02;
    setup.Request = 0x01;
    setup.Value = 0x0000;
    setup.Index = ep_addr;
    setup.Length = 0;

    return xhci_control_transfer(hc, slot_id, &setup, 0);
}

int xhci_set_protocol(unsigned hc, uint8_t slot_id, uint8_t interface_num, uint8_t protocol)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return 0;
    usb_setup_packet_t setup;

    setup.RequestType = 0x21;
    setup.Request = USB_REQ_SET_PROTOCOL;
    setup.Value = protocol;
    setup.Index = interface_num;
    setup.Length = 0;

    if (xhci_control_transfer(hc, slot_id, &setup, 0))
    {
        console_write_debug(" -> SetProto(");
        console_print_dec_debug(protocol);
        console_write_debug(") OK.\n");
        return 1;
    }
    else
    {
        console_write_debug(" -> SetProto Failed.\n");
        return 0;
    }
}

/* EP0 ownership protects the mapping from a live slot to its input
 * generation. The generation is independent of the controller's lifetime. */
static uint64_t keyboard_binding[XHCI_CONTROLLER_LIMIT][64];
static uint64_t keyboard_reports[XHCI_CONTROLLER_LIMIT][64];

static void xhci_keyboard_unbind_locked(unsigned hc, uint8_t slot)
{
    uint64_t binding = keyboard_binding[hc][slot];
    if (binding) {
        keyboard_binding[hc][slot] = 0;
        (void)keyboard_usb_detach(hc, slot, binding);
    }
    keyboard_reports[hc][slot] = 0;
}

uint64_t xhci_keyboard_disconnect(unsigned hc, uint8_t slot)
{
    if (hc >= XHCI_CONTROLLER_LIMIT || !slot || slot >= 64) return 0;
    uint64_t generation = 0;
    irq_flags_t flags = spin_lock_irqsave(&g_ep0_lock[hc]);
    if (xhci_driver[hc].slot_retiring[slot] == XHCI_SLOT_ACTIVE) {
        generation = xhci_driver[hc].slot_lifecycle[slot];
        slot_pages[hc][slot].disconnected = true;
        xhci_keyboard_unbind_locked(hc, slot);
    }
    spin_unlock_irqrestore(&g_ep0_lock[hc], flags);
    return generation;
}

static int xhci_slot_setup_finish(unsigned hc, uint8_t slot, int result)
{
    irq_flags_t flags = spin_lock_irqsave(&g_ep0_lock[hc]);
    slot_pages[hc][slot].configuring = false;
    if (slot_pages[hc][slot].disconnected) result = 0;
    spin_unlock_irqrestore(&g_ep0_lock[hc], flags);
    return result;
}

int xhci_configure_endpoint_irq(unsigned hc, uint8_t slot_id, int port_id, int speed_id,
                                uint8_t ep_addr, uint16_t mps, uint8_t interval)
{
    if (hc >= XHCI_CONTROLLER_LIMIT || !slot_id || slot_id >= 64 ||
        slot_id > xhci_driver[hc].max_slots || !(ep_addr & 0x80u) || !(ep_addr & 15u))
        return -1;
    (void)port_id;
    irq_flags_t flags = spin_lock_irqsave(&g_ep0_lock[hc]);
    uint64_t connection = xhci_driver[hc].slot_lifecycle[slot_id];
    bool active = connection && xhci_driver[hc].slot_retiring[slot_id] == XHCI_SLOT_ACTIVE &&
                  !slot_pages[hc][slot_id].disconnected && !keyboard_binding[hc][slot_id];
    spin_unlock_irqrestore(&g_ep0_lock[hc], flags);
    if (!active) return -1;

    uint8_t ep_num = ep_addr & 0x0F;
    uint8_t dir_in = (ep_addr & 0x80) ? 1 : 0;
    uint8_t dci = (ep_num == 0) ? 1 : (uint8_t)(2 * ep_num + (dir_in ? 1 : 0));

    xhci_driver[hc].slot_kbd_dci[slot_id] = dci;

    void *ring_cpu = xhci_slot_page(hc, slot_id, SLOT_INTERRUPT_RING);
    if (!ring_cpu) return -1;
    uint64_t ring_phys = xhci_dma_address(hc, ring_cpu, 4096);
    uint64_t ring_virt = (uintptr_t)ring_cpu;


    memset((void *)ring_virt, 0, 4096);

    xhci_driver[hc].slot_kbd_rings[slot_id] = (volatile xhci_trb_t *)ring_virt;
    xhci_driver[hc].slot_kbd_enqueue[slot_id] = 0;
    xhci_driver[hc].slot_kbd_cycle[slot_id] = 1;

    xhci_driver[hc].slot_kbd_ring_phys[slot_id] = ring_phys;
    for (int i = 0; i < 256; i++)
    {
        xhci_driver[hc].slot_kbd_trb_buf[slot_id][i] = NULL;
    }

    volatile xhci_trb_t *link = &xhci_driver[hc].slot_kbd_rings[slot_id][255];
    link->Parameter = ring_phys;
    link->Status = 0;

    uint32_t pcs = (xhci_driver[hc].slot_kbd_cycle[slot_id] & 1u);
    xhci_dma_write_barrier();
    link->Control = (TRB_TYPE_LINK << 10) | (1u << 1) | pcs;

    __asm__ __volatile__("mfence" ::: "memory");

    for (int q = 0; q < XHCI_KBD_PIPE_DEPTH; q++)
    {
        void *buf_cpu = xhci_slot_page(hc, slot_id, SLOT_REPORT_BASE + q);
        if (!buf_cpu) return -1;
        uint64_t buf_phys = xhci_dma_address(hc, buf_cpu, 4096);
        uint64_t buf_virt = (uintptr_t)buf_cpu;


        memset((void *)buf_virt, 0, 64);

        xhci_driver[hc].slot_kbd_buffers[slot_id][q] = (uint8_t *)buf_virt;
        xhci_driver[hc].slot_kbd_buffers_phys[slot_id][q] = buf_phys;
    }

    xhci_driver[hc].slot_kbd_buffer[slot_id] = xhci_driver[hc].slot_kbd_buffers[slot_id][0];

    uint8_t interval_log = calc_xhci_interval(speed_id, interval);
    uint8_t ep_type = dir_in ? 7 : 3;

    uint32_t ctx_size = 32;
    if ((xhci_driver[hc].cap_regs->HccParams1 >> 2) & 1)
        ctx_size = 64;

    uint64_t in_bytes = ctx_size * 33;
    if (in_bytes < 4096)
        in_bytes = 4096;

    void *input_ctx = xhci_slot_page(hc, slot_id, SLOT_INTERRUPT_CONTEXT);
    if (!input_ctx)
        return -1;

    uint64_t inp_phys = xhci_dma_address(hc, (const void *)input_ctx, 4096);
    memset(input_ctx, 0, in_bytes);

    uint32_t *icc = (uint32_t *)input_ctx;

    icc[1] = (1u << dci) | 1u;

    uint64_t out_phys = xhci_driver[hc].dcbaa[slot_id];
    if (out_phys)
    {
        uint64_t out_bytes = ctx_size * 32;
        if (out_bytes < 4096)
            out_bytes = 4096;


        uint8_t *out_ctx = xhci_dma_cpu(hc, out_phys, out_bytes);

        uint32_t *slot_ctx = (uint32_t *)((uint8_t *)input_ctx + ctx_size);
        uint32_t *ep0_ctx = (uint32_t *)((uint8_t *)input_ctx + (ctx_size * 2));

        memcpy(slot_ctx, out_ctx + (ctx_size * 0), ctx_size);
        memcpy(ep0_ctx, out_ctx + (ctx_size * 1), ctx_size);

        uint32_t current_entries = (slot_ctx[0] >> 27) & 0x1F;
        if (dci > current_entries)
        {
            slot_ctx[0] &= ~(0x1Fu << 27);
            slot_ctx[0] |= ((uint32_t)dci << 27);
        }

        if (ctx_size == 64)
        {

            for (int i = 8; i < 16; i++)
            {
                slot_ctx[i] = 0;
                ep0_ctx[i] = 0;
            }
        }
    }

    uint32_t *ep_ctx = (uint32_t *)((uint8_t *)input_ctx + (ctx_size * (dci + 1)));

    uint32_t max_esit_payload = (uint32_t)mps;
    uint32_t avg_trb_len = 0x400;

    uint32_t dw0 = ((uint32_t)interval_log << 16);
    dw0 |= ((max_esit_payload >> 16) & 0xFFu) << 24;
    ep_ctx[0] = dw0;

    ep_ctx[1] = ((uint32_t)mps << 16) | ((uint32_t)ep_type << 3) | (3u << 1);

    ep_ctx[2] = (uint32_t)(ring_phys & 0xFFFFFFFF) | 1u;
    ep_ctx[3] = (uint32_t)(ring_phys >> 32);

    ep_ctx[4] = (avg_trb_len & 0xFFFFu) | ((max_esit_payload & 0xFFFFu) << 16);

    __asm__ __volatile__("mfence" ::: "memory");

    uint8_t res = xhci_send_command_wait(hc, TRB_TYPE_CONFIG_EP, inp_phys, (slot_id << 24));

    if (res != slot_id)
    {
        console_write_debug("[XHCI] CONFIGURE_ENDPOINT failed.\n");
        return -1;
    }

    flags = spin_lock_irqsave(&g_ep0_lock[hc]);
    bool bound = false;
    if (connection == xhci_driver[hc].slot_lifecycle[slot_id] &&
        xhci_driver[hc].slot_retiring[slot_id] == XHCI_SLOT_ACTIVE &&
        !slot_pages[hc][slot_id].disconnected && !keyboard_binding[hc][slot_id]) {
        keyboard_binding[hc][slot_id] = keyboard_usb_attach(hc, slot_id);
        bound = keyboard_binding[hc][slot_id] != 0;
    }
    spin_unlock_irqrestore(&g_ep0_lock[hc], flags);
    if (!bound) return -1;

    console_write_debug("[XHCI] Endpoint configured SUCCESS: slot=");
    console_print_dec_debug(slot_id);
    console_write_debug(" DCI=");
    console_print_dec_debug(dci);
    console_write_debug("\n");

    return 0;
}

static bool xhci_disable_slot_owned(unsigned hc, uint8_t slot_id, uint64_t expected)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return false;
    if (slot_id == 0 || slot_id >= 64 || slot_id > xhci_driver[hc].max_slots || !xhci_driver[hc].dcbaa)
        return false;

    irq_flags_t owner_flags = spin_lock_irqsave(&g_ep0_lock[hc]);
    uint8_t state = xhci_driver[hc].slot_retiring[slot_id];
    uint64_t current = xhci_driver[hc].slot_lifecycle[slot_id];
    if ((expected && expected != current) || slot_pages[hc][slot_id].configuring) {
        /* An old deferred removal cannot disable a replacement. The
         * intermediate disabling epoch alone proves no retirement. */
        bool retired = current > expected && expected &&
                       (state == XHCI_SLOT_ACTIVE || state == XHCI_SLOT_DISABLED);
        spin_unlock_irqrestore(&g_ep0_lock[hc], owner_flags);
        return retired;
    }
    if (state != XHCI_SLOT_ACTIVE || !xhci_driver[hc].slot_lifecycle[slot_id]) {
        spin_unlock_irqrestore(&g_ep0_lock[hc], owner_flags);
        return state == XHCI_SLOT_DISABLED;
    }
    xhci_driver[hc].slot_retiring[slot_id] = XHCI_SLOT_DISABLING;
    xhci_keyboard_unbind_locked(hc, slot_id);
    if (g_ep0_owner[hc].slot == slot_id) usb_ep0_timeout(&g_ep0_owner[hc]);
    if (xhci_driver[hc].slot_lifecycle[slot_id] != UINT64_MAX) ++xhci_driver[hc].slot_lifecycle[slot_id];
    spin_unlock_irqrestore(&g_ep0_lock[hc], owner_flags);
    console_write_debug("[XHCI] Disabling slot ");
    console_print_dec_debug(slot_id);
    console_write_debug("... ");

    /* Enable Slot precedes EP0 allocation. Its matching Disable Slot is
     * required even when allocation or Address Device failed. */
    uint8_t res = xhci_send_command_wait(hc, TRB_TYPE_DISABLE_SLOT, 0, (uint32_t)slot_id << 24);
    /* The sole interrupter publishes the correlated Disable Slot event
     * under the event lock. Crossing it after completion also waits for
     * ERDP and the last report callback, before allowing bank rotation. */
    if (res == slot_id) {
        irq_flags_t fence = spin_lock_irqsave(&g_xhci_event_lock[hc]);
        spin_unlock_irqrestore(&g_xhci_event_lock[hc], fence);
    }
    owner_flags = spin_lock_irqsave(&g_ep0_lock[hc]);
    if (res != slot_id || (g_ep0_owner[hc].slot == slot_id &&
                           g_ep0_owner[hc].phase != USB_EP0_IDLE)) {
        xhci_driver[hc].slot_retiring[slot_id] = XHCI_SLOT_RETAINED;
        spin_unlock_irqrestore(&g_ep0_lock[hc], owner_flags);
        console_write_debug("(Hardware retirement uncertain; storage retained)\n");
        return false;
    }

    xhci_driver[hc].dcbaa[slot_id] = 0;
    __asm__ volatile("sfence" ::: "memory");

    xhci_driver[hc].slot_ep0_rings[slot_id] = NULL;
    xhci_driver[hc].slot_ep0_enqueue[slot_id] = 0;
    xhci_driver[hc].slot_ep0_cycle[slot_id] = 0;

    xhci_driver[hc].slot_kbd_rings[slot_id] = NULL;
    xhci_driver[hc].slot_kbd_enqueue[slot_id] = 0;
    xhci_driver[hc].slot_kbd_cycle[slot_id] = 0;
    xhci_driver[hc].slot_kbd_dci[slot_id] = 0;
    xhci_driver[hc].slot_kbd_pending[slot_id] = 0;
    xhci_driver[hc].slot_kbd_buffer[slot_id] = NULL;
    xhci_driver[hc].slot_kbd_ring_phys[slot_id] = 0;
    xhci_driver[hc].slot_kbd_repeat_active[slot_id] = 0;
    xhci_driver[hc].slot_kbd_repeat_key[slot_id] = 0;
    xhci_driver[hc].slot_kbd_repeat_mods[slot_id] = 0;
    xhci_driver[hc].slot_kbd_repeat_next_ms[slot_id] = 0;
    xhci_driver[hc].slot_kbd_prev_mods[slot_id] = 0;
    memset(xhci_driver[hc].slot_kbd_prev_keys[slot_id], 0, sizeof(xhci_driver[hc].slot_kbd_prev_keys[slot_id]));
    slot_pages[hc][slot_id].bank ^= 1u;
    slot_pages[hc][slot_id].issued = 0;
    slot_pages[hc][slot_id].control_blocked = false;
    xhci_driver[hc].slot_retiring[slot_id] = XHCI_SLOT_DISABLED;
    spin_unlock_irqrestore(&g_ep0_lock[hc], owner_flags);

    console_write_debug("done\n");
    return true;
}

bool xhci_disable_slot(unsigned hc, uint8_t slot_id)
{
    return xhci_disable_slot_owned(hc, slot_id, 0);
}

bool xhci_disable_slot_generation(unsigned hc, uint8_t slot, uint64_t generation)
{
    return generation && xhci_disable_slot_owned(hc, slot, generation);
}

static void __attribute__((unused)) xhci_drain_events(unsigned hc)
{
    int drained = 0;
    int max_drain = 256;

    while (max_drain-- > 0)
    {
        volatile xhci_trb_t *evt = &xhci_driver[hc].event_ring[xhci_driver[hc].event_ring_dequeue_idx];

        __asm__ volatile("mfence" ::: "memory");

        uint32_t ctrl = evt->Control;
        uint8_t evt_cycle = (uint8_t)(ctrl & 1);

        if (evt_cycle != xhci_driver[hc].event_ring_cycle_bit)
        {
            break;
        }

        drained++;

        xhci_driver[hc].event_ring_dequeue_idx++;
        if (xhci_driver[hc].event_ring_dequeue_idx >= xhci_driver[hc].event_ring_size)
        {
            xhci_driver[hc].event_ring_dequeue_idx = 0;
            xhci_driver[hc].event_ring_cycle_bit ^= 1;
        }
    }

    if (drained > 0)
    {

        uint64_t erdp_phys = xhci_dma_address(hc, (const void *)&xhci_driver[hc].event_ring[xhci_driver[hc].event_ring_dequeue_idx], sizeof(xhci_trb_t));

        uint64_t ir0 = (uint64_t)xhci_driver[hc].run_regs + 0x20;
        xhci_write64(ir0 + 0x18, erdp_phys | (1ULL << 3));

        xhci_write32(XHCI_OP_REG(UsbSts), USBSTS_EINT);
        volatile uint32_t *iman = (volatile uint32_t *)(ir0 + 0x00);
        xhci_write32(iman, xhci_read32(iman) | XHCI_IMAN_IP);

        console_write_debug("[XHCI] Drained ");
        console_print_dec_debug(drained);
        console_write_debug(" stale events\n");
    }
}

/* Do not reset live rings inside a port callback. Once a command timed
 * out, only an exclusive stop and a fresh activation can reuse the HC. */
static int xhci_command_retry_allowed(unsigned hc)
{
    if (__atomic_load_n(&command_uncertain[hc], __ATOMIC_ACQUIRE)) return 0;
    uint64_t crcr = xhci_read64((uint64_t)&xhci_driver[hc].op_regs->Crcr) & ~UINT64_C(63);
    size_t bytes = xhci_driver[hc].cmd_ring_size * sizeof(xhci_trb_t);
    uint64_t base = xhci_dma_address(hc, xhci_driver[hc].cmd_ring_base, bytes);
    return crcr >= base && crcr - base < bytes;
}

void xhci_hotplug_enumerate_port(unsigned hc, uint8_t port_0based)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return;
    if (port_0based < xhci_driver[hc].max_ports)
        usb_hotplug_handle_root_port_status(hc, port_0based + 1,
            xhci_driver[hc].port_regs[port_0based].PortSC);
}

static bool controller_work(unsigned hc, uint64_t ticket)
{
#ifdef HOBBYOS_INPUT_TIMING
    _Static_assert(DRIVER_GENERATION_LIMIT == UINT32_MAX, "event mailbox generation");
    uint64_t binding = (uint32_t)ticket;
#else
    uint64_t binding = ticket;
#endif
    driver_activity_t token = {0};
    if (!driver_activity_enter(&controller_life[hc], binding, DRIVER_ACTIVITY_WORK, &token))
        return false;
#ifdef HOBBYOS_INPUT_TIMING
    input_timing_deferred(hc, ticket);
#endif
    xhci_process_events(hc);
#ifdef HOBBYOS_INPUT_TIMING
    input_timing_deferred(hc, 0);
#endif
    usb_hotplug_process_pending(hc);
    driver_activity_leave(&token);
    return true;
}

/* One preallocated wakeup per device. The event ring remains the queue.
 * A producer finding a full mailbox replaces only its generation, keeping
 * the outstanding permit. A consumer takes the ticket before draining so a
 * concurrent producer can post another wake. No allocation in the IRQ. */
static semaphore_t event_wake[XHCI_CONTROLLER_LIMIT];
static uint64_t event_pending[XHCI_CONTROLLER_LIMIT];
static bool worker_started[XHCI_CONTROLLER_LIMIT];

#ifdef HOBBYOS_INPUT_TIMING
static void controller_schedule(unsigned hc, unsigned cause, input_stamp_t start)
#else
static void controller_schedule(unsigned hc)
#endif
{
    uint64_t ticket = __atomic_load_n(&irq_binding[hc], __ATOMIC_ACQUIRE);
    if (!ticket) return;
#ifdef HOBBYOS_INPUT_TIMING
    uint64_t prior = !input_timing_post(&event_pending[hc], ticket, cause, start);
#else
    uint64_t prior = __atomic_exchange_n(&event_pending[hc], ticket, __ATOMIC_ACQ_REL);
#endif
    if (!prior && !sem_signal(&event_wake[hc]))
        kpanic("xHCI event worker permit failure");
}

static void controller_worker(void *arg)
{
    unsigned hc = (uintptr_t)arg;
    for (;;) {
        sem_wait(&event_wake[hc]);
        uint64_t ticket = __atomic_exchange_n(&event_pending[hc], 0, __ATOMIC_ACQ_REL);
        if (ticket)
            (void)controller_work(hc, ticket);
    }
}

static bool controller_reserve_worker(unsigned hc)
{
    if (worker_started[hc]) return true;
    sem_init(&event_wake[hc], 0);
    worker_started[hc] = thread_create_named_with_class_flags(
        controller_worker, (void *)(uintptr_t)hc, TASK_CLASS_INTERACTIVE, "xhci-events",
        TASK_FLAG_SYSTEM | TASK_FLAG_KILL_PROTECTED);
    return worker_started[hc];
}

static void xhci_queue_kbd_request_buf(unsigned hc, uint8_t slot, uint8_t *buf)
{
    volatile xhci_trb_t *ring = xhci_driver[hc].slot_kbd_rings[slot];
    if (!ring || !buf)
        return;

    uint8_t dci = xhci_driver[hc].slot_kbd_dci[slot];
    if (dci == 0)
        return;

    uint64_t buf_phys = 0;
    for (int q = 0; q < XHCI_KBD_PIPE_DEPTH; q++)
    {
        if (xhci_driver[hc].slot_kbd_buffers[slot][q] == buf)
        {
            buf_phys = xhci_driver[hc].slot_kbd_buffers_phys[slot][q];
            break;
        }
    }

    if (buf_phys == 0)
    {
        buf_phys = xhci_dma_address(hc, (const void *)buf, 64);
    }

    uint32_t idx = xhci_driver[hc].slot_kbd_enqueue[slot];
    uint32_t cycle = xhci_driver[hc].slot_kbd_cycle[slot] & 1;

    uint32_t inflight_before = xhci_driver[hc].slot_kbd_pending[slot];
    int need_db = (inflight_before <= 1);

    if (idx >= 255)
    {
        uint64_t ring_phys = xhci_driver[hc].slot_kbd_ring_phys[slot];

        uint32_t old_cycle = cycle;

        xhci_driver[hc].slot_kbd_cycle[slot] ^= 1;
        cycle = xhci_driver[hc].slot_kbd_cycle[slot] & 1;
        idx = 0;

        xhci_driver[hc].slot_kbd_trb_buf[slot][0] = buf;

        ring[0].Parameter = buf_phys;
        ring[0].Status = (8u << 0);

        xhci_dma_write_barrier();
        ring[0].Control = (TRB_TYPE_NORMAL << 10) | (1u << 5) | (cycle & 1u);

        ring[255].Parameter = ring_phys;
        ring[255].Status = 0;
        xhci_dma_write_barrier();
        ring[255].Control = (TRB_TYPE_LINK << 10) | (1u << 1) | (old_cycle & 1u);

        xhci_driver[hc].slot_kbd_trb_buf[slot][255] = NULL;
        xhci_driver[hc].slot_kbd_enqueue[slot] = 1;

        xhci_driver[hc].slot_kbd_pending[slot] = inflight_before + 1;

        __asm__ volatile("sfence" ::: "memory");

        if (need_db)
        {
            xhci_ring_ep_doorbell(hc, slot, dci);
            (void)xhci_read32(XHCI_OP_REG(UsbSts));
        }

        return;
    }

    xhci_driver[hc].slot_kbd_trb_buf[slot][idx] = buf;

    ring[idx].Parameter = buf_phys;
    ring[idx].Status = (8u << 0);

    xhci_dma_write_barrier();
    ring[idx].Control = (TRB_TYPE_NORMAL << 10) | (1u << 5) | (cycle & 1u);

    xhci_driver[hc].slot_kbd_enqueue[slot] = idx + 1;

    xhci_driver[hc].slot_kbd_pending[slot] = inflight_before + 1;

    __asm__ volatile("sfence" ::: "memory");

    if (need_db)
    {
        xhci_ring_ep_doorbell(hc, slot, dci);
        (void)xhci_read32(XHCI_OP_REG(UsbSts));
    }
}

void xhci_queue_kbd_request(unsigned hc, uint8_t slot_id)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return;
    xhci_queue_kbd_request_buf(hc, slot_id, xhci_driver[hc].slot_kbd_buffer[slot_id]);
}

static int xhci_set_leds(unsigned hc, uint8_t slot_id, uint8_t interface_num,
                         uint8_t leds_bitmap)
{

    if (!xhci_driver[hc].slot_led_buffer[slot_id])
    {
        uint8_t *buf = xhci_transfer_allocate(hc, 64);
        if (!buf)
            return 0;


        xhci_driver[hc].slot_led_buffer[slot_id] = buf;
    }

    uint8_t *buf = xhci_driver[hc].slot_led_buffer[slot_id];
    *buf = leds_bitmap;

    __asm__ volatile("mfence" ::: "memory");

    usb_setup_packet_t setup;
    setup.RequestType = 0x21;
    setup.Request = 0x09;
    setup.Value = (2 << 8) | 0;
    setup.Index = interface_num;
    setup.Length = 1;

    return xhci_control_transfer(hc, slot_id, &setup, buf);
}

void xhci_poll_keyboard_test(unsigned hc, uint8_t ignored_slot_id)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return;
    (void)ignored_slot_id;

    volatile xhci_trb_t *evt = &xhci_driver[hc].event_ring[xhci_driver[hc].event_ring_dequeue_idx];

    if ((evt->Control & 1) == xhci_driver[hc].event_ring_cycle_bit)
    {
        __asm__ volatile("mfence" ::: "memory");

        uint32_t type = (evt->Control >> 10) & 0x3F;
        uint8_t slot = (evt->Control >> 24) & 0xFF;

        if (type == TRB_TYPE_TRANSFER_EVENT && xhci_driver[hc].slot_kbd_buffer[slot] != NULL)
        {

            uint8_t *buf = xhci_driver[hc].slot_kbd_buffer[slot];

            uint8_t modifiers = buf[0];
            if (modifiers != 0)
            {
                console_set_color_debug(CONSOLE_COLOR_CYAN, CONSOLE_COLOR_BLACK);
                console_write_debug("[MOD] Slot ");
                console_print_dec_debug(slot);
                console_write_debug(": ");

                if (modifiers & (1 << 0))
                    console_write_debug("L-CTRL ");
                if (modifiers & (1 << 1))
                    console_write_debug("L-SHIFT ");
                if (modifiers & (1 << 2))
                    console_write_debug("L-ALT ");
                if (modifiers & (1 << 3))
                    console_write_debug("L-WIN ");
                if (modifiers & (1 << 4))
                    console_write_debug("R-CTRL ");
                if (modifiers & (1 << 5))
                    console_write_debug("R-SHIFT ");
                if (modifiers & (1 << 6))
                    console_write_debug("R-ALT ");
                console_write_debug("\n");
            }

            uint8_t keycode = buf[2];
            if (keycode != 0)
            {
                console_set_color_debug(CONSOLE_COLOR_ORANGE, CONSOLE_COLOR_BLACK);
                console_write_debug("[KEY] Slot ");
                console_print_dec_debug(slot);
                console_write_debug(" Code: 0x");
                console_print_hex_debug(keycode);
                console_write_debug("\n");

                static uint8_t leds[XHCI_CONTROLLER_LIMIT];
                if (keycode == 0x53)
                    leds[hc] ^= 1;
                if (keycode == 0x39)
                    leds[hc] ^= 2;
                if (keycode == 0x47)
                    leds[hc] ^= 4;

                if (keycode == 0x53 || keycode == 0x39 || keycode == 0x47)
                {
                    xhci_set_leds(hc, slot, 0, leds[hc]);
                    console_write_debug(" -> LED Toggled!\n");
                }
            }

            console_set_color_debug(CONSOLE_COLOR_WHITE, CONSOLE_COLOR_BLACK);

            xhci_queue_kbd_request(hc, slot);
        }

        xhci_driver[hc].event_ring_dequeue_idx++;
        if (xhci_driver[hc].event_ring_dequeue_idx == xhci_driver[hc].event_ring_size)
        {
            xhci_driver[hc].event_ring_dequeue_idx = 0;
            xhci_driver[hc].event_ring_cycle_bit ^= 1;
        }

        uint64_t erdp = xhci_dma_address(hc, (const void *)&xhci_driver[hc].event_ring[xhci_driver[hc].event_ring_dequeue_idx], sizeof(xhci_trb_t));
        xhci_write64((uint64_t)&xhci_driver[hc].run_regs->Interrupters[0].Erdp, erdp | (1 << 3));
    }
}

/* Serialize initial publication with both early completions and unplug. */
static bool xhci_start_keyboard(unsigned hc, uint8_t slot)
{
    irq_flags_t flags = spin_lock_irqsave(&g_ep0_lock[hc]);
    bool bound = keyboard_binding[hc][slot] && !slot_pages[hc][slot].disconnected &&
                 xhci_driver[hc].slot_retiring[slot] == XHCI_SLOT_ACTIVE;
    if (bound) {
        xhci_driver[hc].slot_kbd_pending[slot] = 0;
        for (unsigned q = 0; q < XHCI_KBD_PIPE_DEPTH; ++q)
            xhci_queue_kbd_request_buf(hc, slot, xhci_driver[hc].slot_kbd_buffers[slot][q]);
    }
    spin_unlock_irqrestore(&g_ep0_lock[hc], flags);
    return bound;
}

int xhci_configure_device(unsigned hc, int port_id, int speed_id)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return 0;
    uint64_t generation;
    if (port_id < 0 || port_id >= xhci_driver[hc].max_ports ||
        !usb_hotplug_begin_root(hc, port_id + 1, &generation)) return 0;
    int slot = xhci_configure_owned_root(hc, port_id, speed_id, generation);
    return usb_hotplug_finish_root(hc, port_id + 1, generation, slot > 0) ? slot : 0;
}

int xhci_configure_owned_root(unsigned hc, int port_id, int speed_id, uint64_t generation)
{
    uint8_t address_completion = 0;
    if (hc >= XHCI_CONTROLLER_LIMIT) return 0;
    if (!xhci_driver[hc].dcbaa || port_id < 0 || port_id >= xhci_driver[hc].max_ports ||
        !usb_hotplug_root_current(hc, port_id + 1, generation)) return 0;
    console_write_debug("[XHCI-DBG] configure_device: port=");
    console_print_dec_debug(port_id);
    console_write_debug(" speed=");
    console_print_dec_debug(speed_id);
    console_write_debug("\n");

    xhci_process_events(hc);

    console_write_debug("[XHCI-DBG] CMD Ring: enq_idx=");
    console_print_dec_debug(xhci_driver[hc].cmd_ring_enqueue_idx);
    console_write_debug(" cycle=");
    console_print_dec_debug(xhci_driver[hc].cmd_ring_cycle_bit);
    console_write_debug("\n");

    console_write_debug("[XHCI-DBG] EVT Ring: deq_idx=");
    console_print_dec_debug(xhci_driver[hc].event_ring_dequeue_idx);
    console_write_debug(" cycle=");
    console_print_dec_debug(xhci_driver[hc].event_ring_cycle_bit);
    console_write_debug("\n");

    uint32_t sts = xhci_read32(XHCI_OP_REG(UsbSts));
    uint32_t cmd = xhci_read32(XHCI_OP_REG(UsbCmd));
    console_write_debug("[XHCI-DBG] STS=0x");
    console_print_hex_debug(sts);
    console_write_debug(" CMD=0x");
    console_print_hex_debug(cmd);
    console_write_debug("\n");

    if (sts & USBSTS_HC_HALTED)
    {
        console_write_debug("[XHCI-DBG] ERROR: Controller is HALTED!\n");
        return 0;
    }

    console_write_debug("[XHCI-DBG] Sending NOOP...\n");
    if (xhci_send_command_wait(hc, TRB_TYPE_NOOP, 0, 0) == 0)
    {
        console_write_debug("[XHCI-DBG] NOOP FAILED! Attempting recovery...\n");
        if (!xhci_command_retry_allowed(hc))
        {
            console_write_debug("[XHCI-DBG] Recovery FAILED! Aborting.\n");
            return 0;
        }
        console_write_debug("[XHCI-DBG] Recovery OK. Retrying NOOP...\n");
        if (xhci_send_command_wait(hc, TRB_TYPE_NOOP, 0, 0) == 0)
        {
            console_write_debug("[XHCI-DBG] NOOP still FAILED after recovery!\n");
            return 0;
        }
    }
    console_write_debug("[XHCI-DBG] NOOP OK\n");

    console_write_debug("[XHCI-DBG] Sending ENABLE_SLOT...\n");
    uint8_t slot_id = xhci_send_command_wait(hc, TRB_TYPE_ENABLE_SLOT, 0, 0);
    if (!slot_id || slot_id >= 64 || slot_id > xhci_driver[hc].max_slots)
    {
        console_write_debug("[XHCI-DBG] ENABLE_SLOT FAILED!\n");
        return 0;
    }
    /* Record the hardware obligation before the first fallible allocation.
     * Never overwrite or disable a slot still owned by another attachment. */
    irq_flags_t lifecycle_flags = spin_lock_irqsave(&g_ep0_lock[hc]);
    if (xhci_driver[hc].slot_lifecycle[slot_id] &&
        xhci_driver[hc].slot_retiring[slot_id] != XHCI_SLOT_DISABLED) {
        spin_unlock_irqrestore(&g_ep0_lock[hc], lifecycle_flags);
        return 0;
    }
    slot_pages[hc][slot_id].configuring = true;
    slot_pages[hc][slot_id].disconnected = false;
    xhci_driver[hc].slot_retiring[slot_id] = XHCI_SLOT_ACTIVE;
    bool exhausted = xhci_driver[hc].slot_lifecycle[slot_id] == UINT64_MAX;
    if (!exhausted) ++xhci_driver[hc].slot_lifecycle[slot_id];
    uint64_t slot_generation = xhci_driver[hc].slot_lifecycle[slot_id];
    spin_unlock_irqrestore(&g_ep0_lock[hc], lifecycle_flags);
    if (exhausted || !usb_hotplug_root_current(hc, port_id + 1, generation)) goto disable_unpublished;
    console_write_debug("[XHCI-DBG] ENABLE_SLOT OK, slot=");
    console_print_dec_debug(slot_id);
    console_write_debug("\n");

    console_write_debug(" [XHCI] Device at Slot ");
    console_print_dec_debug(slot_id);

    uint32_t hcc1 = xhci_driver[hc].cap_regs->HccParams1;
    uint32_t ctx_size = ((hcc1 >> 2) & 1) ? 64 : 32;

    uint64_t out_bytes = ctx_size * 32;
    if (out_bytes < 4096)
        out_bytes = 4096;
    void *dev_ctx = xhci_slot_page(hc, slot_id, SLOT_DEVICE_CONTEXT);
    if (!dev_ctx) goto disable_unpublished;
    uint64_t dev_phys = xhci_dma_address(hc, (const void *)dev_ctx, out_bytes);
    memset(dev_ctx, 0, out_bytes);
    xhci_driver[hc].dcbaa[slot_id] = dev_phys;
    __asm__ volatile("mfence" ::: "memory");

    uint64_t in_bytes = ctx_size * 33;
    if (in_bytes < 4096)
        in_bytes = 4096;
    void *input_ctx = xhci_slot_page(hc, slot_id, SLOT_ADDRESS_CONTEXT);
    if (!input_ctx) goto disable_unpublished;
    uint64_t inp_phys = xhci_dma_address(hc, (const void *)input_ctx, 4096);
    memset(input_ctx, 0, in_bytes);

    uint32_t *icc_add = (uint32_t *)((uint8_t *)input_ctx + 4);
    *icc_add = (1u << 0) | (1u << 1);

    uint32_t *slot_dw = (uint32_t *)((uint8_t *)input_ctx + ctx_size);
    uint32_t *ep0_dw = (uint32_t *)((uint8_t *)input_ctx + (ctx_size * 2));

    slot_dw[0] = ((1u & 0x1Fu) << 27) | (((uint32_t)speed_id & 0xFu) << 20);
    slot_dw[1] = (((uint32_t)((port_id + 1) & 0xFF)) << 16);

    void *tr_ring = xhci_slot_page(hc, slot_id, SLOT_CONTROL_RING);
    if (!tr_ring) goto disable_unpublished;
    uint64_t tr_phys = xhci_dma_address(hc, (const void *)tr_ring, 4096);
    memset(tr_ring, 0, 4096);

    xhci_trb_t *ring = (xhci_trb_t *)tr_ring;
    ring[255].Parameter = tr_phys;
    ring[255].Status = 0;
    xhci_dma_write_barrier();
    ring[255].Control = (TRB_TYPE_LINK << 10) | (1 << 1) | 1;

    uint16_t initial_mps = speed_id >= USB_SPEED_SUPER ? 512 : (speed_id == USB_SPEED_HIGH ? 64 : 8);
    ep0_dw[1] = (initial_mps << 16) | (4u << 3) | (3u << 1);
    ep0_dw[2] = (uint32_t)tr_phys | 1u;
    ep0_dw[3] = (uint32_t)(tr_phys >> 32);
    ep0_dw[4] = 8;

    __asm__ volatile("mfence" ::: "memory");

    if (speed_id <= 3)
        timer_sleep(20);

    if (!usb_hotplug_root_current(hc, port_id + 1, generation)) goto disable_unpublished;
    console_write_debug("[XHCI-DBG] Sending ADDRESS_DEVICE...\n");
    uint8_t res = xhci_send_command_result(hc, TRB_TYPE_ADDRESS_DEVICE, inp_phys,
                                           (uint32_t)slot_id << 24, &address_completion);
    if (res != slot_id)
    {
        console_write_debug("-> Addr Fail.\n");
        goto disable_unpublished;
    }
    console_write_debug("[XHCI-DBG] ADDRESS_DEVICE OK\n");

    xhci_driver[hc].slot_ep0_rings[slot_id] = (xhci_trb_t *)tr_ring;
    xhci_driver[hc].slot_ep0_enqueue[slot_id] = 0;
    xhci_driver[hc].slot_ep0_cycle[slot_id] = 1;

    /* After publication the port owns any later retirement. */
    if (!usb_hotplug_root_address(hc, port_id + 1, generation, slot_id)) goto disable_unpublished;
    xhci_driver[hc].slot_speed[slot_id] = speed_id;
    xhci_driver[hc].slot_tt_hub[slot_id] = xhci_driver[hc].slot_tt_port[slot_id] = 0;

    if (speed_id < 3)
    {
        usb_device_descriptor_t desc_short;
        if (xhci_get_descriptor_device(hc, slot_id, &desc_short, 8))
        {
            int real_mps = desc_short.MaxPacketSize0;
            if (real_mps > 0 && real_mps != initial_mps)
            {
                xhci_evaluate_context(hc, slot_id, (uint16_t)real_mps, port_id, speed_id);
            }
        }
    }

    usb_device_descriptor_t desc;
    if (xhci_get_descriptor_device(hc, slot_id, &desc, 18))
    {
        xhci_driver[hc].slot_descriptor[slot_id] = desc;
        console_write_debug(" (VID=");
        console_print_hex_debug(desc.VendorID);
        console_write_debug(" PID=");
        console_print_hex_debug(desc.ProductID);
        console_write_debug(" Class=");
        console_print_hex_debug(desc.DeviceClass);
        console_write_debug(")");

        if (desc.DeviceClass == USB_CLASS_HUB)
        {
            console_set_color_debug(CONSOLE_COLOR_YELLOW, CONSOLE_COLOR_BLACK);
            console_write_debug("\n[XHCI] USB HUB detected on root port!\n");
            console_set_color_debug(CONSOLE_COLOR_WHITE, CONSOLE_COLOR_BLACK);

            int is_usb3 = (desc.DeviceProtocol >= 3) || (speed_id >= 4);

            int hub_result = usb_hub_enumerate(hc,
                slot_id,
                (uint8_t)(port_id + 1),
                0,
                0,
                0,
                0,
                is_usb3);
            return xhci_slot_setup_finish(hc, slot_id, hub_result >= 0 &&
                                         usb_hotplug_root_current(hc, port_id + 1, generation) ? slot_id : 0);
        }

        uint16_t conf_len = 0;
        void *conf_buf = xhci_get_config_descriptor(hc, slot_id, &conf_len);

        if (conf_buf)
        {
            usb_device_info_t info;
            memset(&info, 0, sizeof(info));
            xhci_parse_config(conf_buf, conf_len, &info);
            kfree(conf_buf);
            if (!usb_hotplug_root_current(hc, port_id + 1, generation)) return xhci_slot_setup_finish(hc, slot_id, 0);

            if (info.found)
            {
                console_set_color_debug(CONSOLE_COLOR_GREEN, CONSOLE_COLOR_BLACK);
                console_write_debug("[XHCI][CFG] HID Boot Keyboard IF=");
                console_print_dec_debug(info.interface_num);
                console_write_debug(" ALT=");
                console_print_dec_debug(info.interface_alt);
                console_write_debug("\n");
                console_set_color_debug(CONSOLE_COLOR_WHITE, CONSOLE_COLOR_BLACK);

                console_write_debug("[XHCI][CFG]  EP cand: IF=");
                console_print_dec_debug(info.interface_num);
                console_write_debug(" ALT=");
                console_print_dec_debug(info.interface_alt);
                console_write_debug(" EP=0x");
                console_print_hex_debug(info.endpoint_addr);
                console_write_debug(" MPS=");
                console_print_dec_debug(info.endpoint_mps);
                console_write_debug(" INT=");
                console_print_dec_debug(info.endpoint_interval);
                console_write_debug("\n");

                console_write_debug(" -> KEYBOARD DETECTED.\n");

                if (xhci_set_configuration(hc, slot_id, info.config_value))
                {
                    console_write_debug("[XHCI][KBD] Using parsed endpoint: IF=");
                    console_print_dec_debug(info.interface_num);
                    console_write_debug(" EP=0x");
                    console_print_hex_debug(info.endpoint_addr);
                    console_write_debug(" MPS=");
                    console_print_dec_debug(info.endpoint_mps);
                    console_write_debug(" INT=");
                    console_print_dec_debug(info.endpoint_interval);
                    console_write_debug("\n");

                    xhci_set_protocol(hc, slot_id, info.interface_num, 0);
                    xhci_set_idle(hc, slot_id, info.interface_num, 0, 0);

                    int result = xhci_configure_endpoint_irq(hc,
                        slot_id,
                        port_id,
                        speed_id,
                        info.endpoint_addr,
                        info.endpoint_mps,
                        info.endpoint_interval);

                    if (result == 0)
                    {
                        if (!usb_hotplug_root_current(hc, port_id + 1, generation)) return xhci_slot_setup_finish(hc, slot_id, 0);
                        console_write_debug("[XHCI] Endpoint configured successfully!\n");

                        if (!xhci_start_keyboard(hc, slot_id)) return xhci_slot_setup_finish(hc, slot_id, 0);

                        console_set_color_debug(CONSOLE_COLOR_GREEN, CONSOLE_COLOR_BLACK);
                        if (!usb_hotplug_root_current(hc, port_id + 1, generation)) return xhci_slot_setup_finish(hc, slot_id, 0);
                        console_write_debug("[XHCI] Keyboard ready! Press keys to test.\n");
                        console_write_debug("       Slot=");
                        console_print_dec_debug(slot_id);
                        console_write_debug(" DCI=");
                        console_print_dec_debug(xhci_driver[hc].slot_kbd_dci[slot_id]);
                        console_write_debug("\n");
                        console_set_color_debug(CONSOLE_COLOR_WHITE, CONSOLE_COLOR_BLACK);
                        return xhci_slot_setup_finish(hc, slot_id, slot_id);
                    }
                }
            }
            else
            {
                console_write_debug(" [Not a keyboard]\n");
                if (info.descriptor_valid && !info.keyboard_interface &&
                    usb_hotplug_root_current(hc, port_id + 1, generation))
                {
                    console_write_debug("[USB][ATTACHED] driver=unsupported state=addressed\n");
                    return xhci_slot_setup_finish(hc, slot_id, slot_id);
                }
            }
        }
    }
    else
    {
        console_write_debug(" -> Device Descriptor Failed.\n");
    }
    return xhci_slot_setup_finish(hc, slot_id, 0);

disable_unpublished:
    (void)xhci_slot_setup_finish(hc, slot_id, 0);
    /* CC 4 is a USB transaction error. Never retry uncertain commands,
     * retained DMA, or failures after publishing a slot to the port. */
    if (xhci_disable_slot_generation(hc, slot_id, slot_generation) &&
        address_completion == 4 && usb_hotplug_root_current(hc, port_id + 1, generation))
        return XHCI_ROOT_ADDRESS_RETRY;
    return 0;
}

uint32_t xhci_read32(volatile uint32_t *reg)
{
    return *reg;
}

void xhci_write32(volatile uint32_t *reg, uint32_t val)
{
    *reg = val;
}

void xhci_write64(uint64_t addr, uint64_t val)
{
    *(volatile uint64_t *)addr = val;
}

uint64_t xhci_read64(uint64_t addr)
{
    return *(volatile uint64_t *)addr;
}

static inline void xhci_port_clear_changes(volatile xhci_port_regs_t *port, uint32_t mask)
{

    port->PortSC = port->PortSC | mask;
    (void)port->PortSC;
}

/* Extended capabilities can be in a gap, including the space between
 * the fixed capability fields and CAPLENGTH. Never interpret a live port,
 * operational register, interrupter or doorbell as a capability. */
static bool xhci_extension_range(unsigned hc, uint64_t address, size_t bytes)
{
    const xhci_controller_t *d = &xhci_driver[hc];
    if (address < d->pci_base_address || !bytes) return false;
    uint64_t offset = address - d->pci_base_address;
    if (offset < sizeof(xhci_cap_regs_t) || offset >= g_xhci_mapping[hc].bytes ||
        bytes > g_xhci_mapping[hc].bytes - offset) return false;
    uint64_t end = offset + bytes;
    uint64_t op = d->cap_regs->CapLength;
    uint32_t params = d->cap_regs->HcsParams1;
    uint64_t ports = op + 0x400;
    uint64_t runtime = d->cap_regs->RtsOff & ~0x1fu;
    uint64_t bells = d->cap_regs->DbOff & ~3u;
    unsigned n = (params >> 8) & 0x7ff;
    uint64_t runtime_end = runtime + sizeof(xhci_runtime_regs_t) +
                           (n ? n : 1u) * sizeof(xhci_interrupter_regs_t);
    uint64_t doorbell_end = bells + (1u + XHCI_MAX_SLOTS(params)) * sizeof(xhci_doorbell_regs_t);
    return !(offset < op + sizeof(xhci_op_regs_t) && end > op) &&
           !(offset < ports + XHCI_MAX_PORTS(params) * sizeof(xhci_port_regs_t) && end > ports) &&
           !(offset < runtime_end && end > runtime) &&
           !(offset < doorbell_end && end > bells);
}

/* Publish only complete ranges. Hardware numbers, not positions in the
 * capability chain, identify roots. A disagreement stays excluded even if a
 * subsequent capability repeats the first declaration. */
static bool xhci_classify_root_ports(unsigned hc)
{
    xhci_controller_t *d = &xhci_driver[hc];
    memset(d->root_protocol, 0, sizeof(d->root_protocol));
    d->protocols_declared = false;
    unsigned invalid = 0;
    uint32_t hcc = xhci_driver[hc].cap_regs->HccParams1;
    uint32_t xecp = (hcc >> 16) & 0xFFFF;
    if (xecp == 0)
        return true;

    uint64_t cap_addr = xhci_driver[hc].pci_base_address + ((uint64_t)xecp * 4);

    for (unsigned linked = 0;; ++linked)
    {
        if (linked == 256 || !xhci_extension_range(hc, cap_addr, 4)) return false;
        volatile uint32_t *dw0p = xhci_register_pointer(hc, cap_addr, sizeof(uint32_t));
        if (!dw0p) return false;
        uint32_t dw0 = *dw0p;

        uint8_t cap_id = (uint8_t)(dw0 & 0xFF);
        uint8_t next = (uint8_t)((dw0 >> 8) & 0xFF);

        if (cap_id == 2)
        {
            d->protocols_declared = true;
            if ((next && next < 3) || !xhci_extension_range(hc, cap_addr, 12)) return false;
            volatile uint32_t *dw2p = xhci_register_pointer(hc, cap_addr + 8, sizeof(uint32_t));
            if (!dw2p) return false;
            uint32_t dw2 = *dw2p;
            unsigned first = dw2 & 0xffu, count = (dw2 >> 8) & 0xffu;
            uint8_t major = dw0 >> 24;
            if (major != 2 && major != 3) major = 1; /* unsupported */
            if (!first || !count || first + count > (unsigned)d->max_ports + 1u) {
                ++invalid;
            } else {
                for (unsigned id = first; id < first + count; ++id) {
                    uint8_t previous = d->root_protocol[id];
                    d->root_protocol[id] = previous && previous != major ? UINT8_MAX : major;
                }
            }
        }

        if (next == 0)
            break;
        cap_addr += ((uint64_t)next * 4);
    }
    if (d->protocols_declared) {
        unsigned usb2 = 0, usb3 = 0, conflicts = 0;
        for (unsigned id = 1; id <= d->max_ports; ++id) {
            usb2 += d->root_protocol[id] == 2;
            usb3 += d->root_protocol[id] == 3;
            conflicts += d->root_protocol[id] == UINT8_MAX;
        }
        console_write_debug("[XHCI] Ports detected: USB2=");
        console_print_dec_debug(usb2);
        console_write_debug(" USB3=");
        console_print_dec_debug(usb3);
        console_write_debug("\n");
        char line[144];
        ksnprintf(line, sizeof(line),
                  "[USB_ROOT_PORTS] hc=%u reported=%u usb2=%u usb3=%u excluded=%u conflicts=%u invalid=%u\n",
                  hc, (unsigned)d->max_ports, usb2, usb3, d->max_ports - usb2 - usb3, conflicts, invalid);
        serial_write_all(line);
    }
    return true;
}

int xhci_port_reset_hs_style(volatile xhci_port_regs_t *port, int port_index, int is_usb3)
{
    (void)port_index;
    const uint32_t PORT_POWER = (1u << 9);

    const uint32_t CHG = (1u << 17) | (1u << 18) | (1u << 20) | (1u << 21) | (1u << 22);

    const uint32_t CCS = (1u << 0);
    const uint32_t PED = (1u << 1);

    uint32_t sc = port->PortSC;
    if ((sc & CCS) == 0)
        return 0;

    if ((sc & PORT_POWER) == 0)
    {
        port->PortSC = PORT_POWER;
        (void)port->PortSC;
        timer_sleep(20);
        sc = port->PortSC;
        if ((sc & PORT_POWER) == 0)
            return 0;
    }

    port->PortSC = PORT_POWER | CHG;
    (void)port->PortSC;

    uint32_t resetBit = is_usb3 ? (1u << 31) : (1u << 4);
    uint32_t resetChange = is_usb3 ? (1u << 19) : (1u << 21);

    port->PortSC = PORT_POWER | resetBit;
    (void)port->PortSC;

    int timeout = 500;
    while (timeout-- > 0)
    {
        if (port->PortSC & resetChange)
            break;
        timer_sleep(1);
    }
    if (timeout <= 0)
        return 0;

    timer_sleep(is_usb3 ? 20 : 50);

    sc = port->PortSC;
    if (sc & PED)
    {

        port->PortSC = PORT_POWER | CHG;
        (void)port->PortSC;
        return 1;
    }

    return 0;
}

static bool xhci_bios_handoff(unsigned hc, uint64_t mmio_base)
{
    unsigned first = xhci_driver[hc].cap_regs->HccParams1 >> 16;
    if (!first) return true;
    uint64_t address = mmio_base + first * 4u;
    for (unsigned linked = 0; linked < 256; ++linked) {
        if (!xhci_extension_range(hc, address, 4)) return false;
        volatile uint32_t *reg = xhci_register_pointer(hc, address, 4);
        if (!reg || *reg == UINT32_MAX) return false;
        uint32_t value = *reg;
        if ((value & 255u) == 1u) {
            if (!xhci_extension_range(hc, address, 8)) return false;
            volatile uint32_t *control = xhci_register_pointer(hc, address + 4, 4);
            if (!control) return false;
            *reg = value | (1u << 24);
            for (unsigned i = 0; i < 100 && (*reg & (1u << 16)); ++i)
                timer_sleep(10);
            if ((*reg & ((1u << 24) | (1u << 16))) != (1u << 24)) return false;
            *control &= 0xffff0000u;
            return true;
        }
        unsigned next = (value >> 8) & 255u;
        if (!next) return true;
        address += next * 4u;
    }
    return false;
}

static bool xhci_alloc_dcbaa(unsigned hc)
{
    console_write_debug("[XHCI] Allocating DCBAA... ");

    uint64_t size = (xhci_driver[hc].max_slots + 1) * sizeof(uint64_t);
    void *dcbaa_virt = xhci_dma_allocate(hc, size, 4096);
    if (!dcbaa_virt) return false;
    uint64_t dcbaa_phys = xhci_dma_address(hc, (const void *)dcbaa_virt, size);


    memset(dcbaa_virt, 0, size);

    xhci_driver[hc].dcbaa = (uint64_t *)dcbaa_virt;

    uint32_t hcs2 = xhci_driver[hc].cap_regs->HcsParams2;
    uint32_t sp_hi = (hcs2 >> 21) & 0x1F;
    uint32_t sp_lo = (hcs2 >> 27) & 0x1F;
    uint32_t sp_count = (sp_hi << 5) | sp_lo;

    if (sp_count > 0)
    {
        console_write_debug("\n[XHCI] Scratchpad Buffers Required: ");
        console_print_dec_debug(sp_count);
        console_write_debug("\n");

        uint64_t sp_array_bytes = (uint64_t)sp_count * sizeof(uint64_t);
        void *sp_array_virt = xhci_dma_allocate(hc, sp_array_bytes, 64);
        if (!sp_array_virt) return false;
        uint64_t sp_array_phys = xhci_dma_address(hc, (const void *)sp_array_virt, sp_array_bytes);


        memset(sp_array_virt, 0, sp_array_bytes);

        for (uint32_t i = 0; i < sp_count; i++)
        {
            void *buf_virt = xhci_dma_allocate(hc, 4096, 4096);
            if (!buf_virt) return false;
            uint64_t buf_phys = xhci_dma_address(hc, (const void *)buf_virt, 4096);


            memset(buf_virt, 0, 4096);

            ((uint64_t *)sp_array_virt)[i] = buf_phys;

            xhci_dma_write_barrier();
        }


        __asm__ volatile("mfence" ::: "memory");

        xhci_driver[hc].dcbaa[0] = sp_array_phys;

        __asm__ volatile("mfence" ::: "memory");
    }

    __asm__ volatile("mfence" ::: "memory");

    xhci_write64((uint64_t)&xhci_driver[hc].op_regs->Dcbaap, (dcbaa_phys & ~0x3FULL));
    (void)xhci_read64((uint64_t)&xhci_driver[hc].op_regs->Dcbaap);

    console_write_debug("OK.\n");
    return true;
}

static bool xhci_init_command_ring(unsigned hc)
{
    console_write_debug("[XHCI] Initializing Command Ring... ");

    xhci_driver[hc].cmd_ring_size = 32;

    uint64_t size = xhci_driver[hc].cmd_ring_size * sizeof(xhci_trb_t);
    void *ptr = xhci_dma_allocate(hc, size, 4096);
    if (!ptr) return false;
    uint64_t phys = xhci_dma_address(hc, (const void *)ptr, size);

    memset(ptr, 0, size);

    xhci_driver[hc].cmd_ring_base = (xhci_trb_t *)ptr;
    xhci_driver[hc].cmd_ring_enqueue_idx = 0;
    xhci_driver[hc].cmd_ring_cycle_bit = 1;

    xhci_trb_t *link = &xhci_driver[hc].cmd_ring_base[xhci_driver[hc].cmd_ring_size - 1];
    link->Parameter = phys;
    link->Status = 0;
    xhci_dma_write_barrier();
    link->Control = (TRB_TYPE_LINK << 10) | (1 << 1) | (xhci_driver[hc].cmd_ring_cycle_bit & 1);

    __asm__ volatile("mfence" ::: "memory");

    uint64_t crcr_val = (phys & ~0x3FULL) | 1ULL;
    xhci_write64((uint64_t)&xhci_driver[hc].op_regs->Crcr, crcr_val);

    (void)xhci_read64((uint64_t)&xhci_driver[hc].op_regs->Crcr);

    __asm__ volatile("mfence" ::: "memory");

    console_write_debug("OK (RCS=1).\n");
    return true;
}

static bool xhci_init_event_ring(unsigned hc)
{
    console_write_debug("[XHCI] Initializing Event Ring... ");

    xhci_driver[hc].event_ring_size = 256;
    uint64_t ring_bytes = xhci_driver[hc].event_ring_size * sizeof(xhci_trb_t);


    void *ring_virt = xhci_dma_allocate(hc, ring_bytes, 4096);
    if (!ring_virt) return false;
    uint64_t ring_phys = xhci_dma_address(hc, (const void *)ring_virt, ring_bytes);
    memset(ring_virt, 0, ring_bytes);

    xhci_driver[hc].event_ring = (xhci_trb_t *)ring_virt;
    xhci_driver[hc].event_ring_dequeue_idx = 0;
    xhci_driver[hc].event_ring_cycle_bit = 1;

    void *erst_virt = xhci_dma_allocate(hc, sizeof(xhci_erst_entry_t), 64);
    if (!erst_virt) return false;
    uint64_t erst_phys = xhci_dma_address(hc, (const void *)erst_virt, sizeof(xhci_erst_entry_t));
    memset(erst_virt, 0, sizeof(xhci_erst_entry_t));

    xhci_driver[hc].erst = (xhci_erst_entry_t *)erst_virt;
    xhci_driver[hc].erst[0].BaseAddress = ring_phys;
    xhci_driver[hc].erst[0].Size = xhci_driver[hc].event_ring_size;

    xhci_dma_write_barrier();
    volatile xhci_interrupter_regs_t *intr = &xhci_driver[hc].run_regs->Interrupters[0];

    intr->Erstsz = 1;

    intr->Erstba = erst_phys;

    intr->Erdp = ring_phys | (1ULL << 3);

    intr->Imod = 0;

    intr->Iman = XHCI_IMAN_IE | XHCI_IMAN_IP;

    __asm__ volatile("mfence" ::: "memory");

    console_write_debug("OK (IMOD=0).\n");
    return true;
}

static bool xhci_probe_ports(unsigned hc)
{
    console_write_debug("\n[XHCI] Probing Ports ...\n");

    /* A connected USB3 hub can also have an active USB2 side. Probe each
     * hardware ID independently, retaining USB3-first order. Without a
     * Supported Protocol capability the existing event path owns discovery. */
    for (unsigned major = 3; major >= 2; --major) {
        for (unsigned id = 1; id <= xhci_driver[hc].max_ports; ++id) {
            if (xhci_driver[hc].root_protocol[id] != major) continue;
            if (clock_monotonic_ns() >= controller_deadline[hc]) return false;
            volatile xhci_port_regs_t *port = &xhci_driver[hc].port_regs[id - 1];
            uint32_t sc = port->PortSC;
            if (!(sc & 1u)) continue;
            uint64_t generation;
            if (!usb_hotplug_begin_root(hc, id, &generation)) continue;

            console_write_debug("[PORT ");
            console_print_dec_debug(id);
            console_write_debug(major == 3 ? "] CONNECTED. [USB3] " : "] CONNECTED. [USB2] ");
            int slot = 0;
            if ((sc & 2u) || xhci_port_reset_hs_style(port, id - 1, major == 3)) {
                unsigned speed = (port->PortSC >> 10) & 15u;
                slot = xhci_configure_owned_root(hc, id - 1, speed, generation);
            }
            usb_hotplug_finish_root(hc, id, generation, slot > 0);
        }
    }
    return true;
}

static volatile int kbd_need_recover[XHCI_CONTROLLER_LIMIT];
static volatile uint8_t kbd_recover_slot[XHCI_CONTROLLER_LIMIT];
static volatile uint8_t kbd_recover_ep_id[XHCI_CONTROLLER_LIMIT];

void xhci_kbd_recover_poll(unsigned hc)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return;
    uint8_t slot = 0, ep_id = 0;
    if (!xhci_kbd_recover_take(hc, &slot, &ep_id))
    {
        return;
    }

    uint8_t ep_num = (ep_id - 1) / 2;
    uint8_t dir_in = (ep_id & 1);
    uint8_t ep_addr = ep_num | (dir_in ? 0x80 : 0x00);

    console_write_debug("[XHCI][KBD] RECOVER start slot=");
    console_print_dec_debug(slot);
    console_write_debug(" ep_id=");
    console_print_dec_debug(ep_id);
    console_write_debug(" ep_addr=0x");
    console_print_hex_debug(ep_addr);
    console_write_debug("\n");

    console_write_debug("[XHCI][KBD] CLEAR_HALT (device)...\n");
    if (!xhci_clear_endpoint_halt(hc, slot, ep_addr))
    {
        console_write_debug("[XHCI][KBD] CLEAR_HALT failed (device). going with no xHC.\n");
    }
    else
    {
        console_write_debug("[XHCI][KBD] CLEAR_HALT ok (device)\n");
    }

    console_write_debug("[XHCI][KBD] STOP_ENDPOINT (xHC)...\n");
    if (!xhci_send_command_wait(hc, 15, 0, ((uint32_t)slot << 24) | ((uint32_t)ep_id << 16)))
    {
        console_write_debug("[XHCI][KBD] STOP_ENDPOINT failed. Reagendando.\n");
        xhci_kbd_recover_schedule(hc, slot, ep_id);
        return;
    }

    volatile xhci_trb_t *ring = xhci_driver[hc].slot_kbd_rings[slot];
    if (!ring)
    {
        console_write_debug("[XHCI][KBD] ring NULL. is not possible to dequeue.\n");
        return;
    }

    xhci_driver[hc].slot_kbd_enqueue[slot] = 0;
    xhci_driver[hc].slot_kbd_cycle[slot] = 1;

    uint64_t ring_phys = xhci_dma_address(hc, (const void *)&ring[0], 4096);
    uint64_t deq = (ring_phys & ~0xFULL) | 1ULL;

    console_write_debug("[XHCI][KBD] SET_TR_DEQ_PTR (xHC)...\n");
    if (!xhci_send_command_wait(hc, 16, deq, ((uint32_t)slot << 24) | ((uint32_t)ep_id << 16)))
    {
        console_write_debug("[XHCI][KBD] SET_TR_DEQ_PTR failed. Rescheduled.\n");
        xhci_kbd_recover_schedule(hc, slot, ep_id);
        return;
    }

    console_write_debug("[XHCI][KBD] RESTART (doorbell) + REARM...\n");
    xhci_ring_ep_doorbell(hc, slot, ep_id);
    xhci_queue_kbd_request(hc, slot);
}

/* Kept for the frozen xHCI fence inventory; resync is not currently called. */
static int __attribute__((unused))
xhci_event_ring_try_resync(unsigned hc, uint64_t ev_ring_phys_base)
{
    if (!xhci_driver[hc].event_ring || !xhci_driver[hc].event_ring_size)
        return 0;

    uint64_t ir0 = (uint64_t)xhci_driver[hc].run_regs + 0x20;
    volatile uint64_t *erdp_reg = (volatile uint64_t *)(ir0 + 0x18);

    uint64_t erdpv = xhci_read64((uint64_t)erdp_reg);

    uint64_t erdp_ptr = (erdpv & ~0xFULL);

    uint64_t ring_bytes = (uint64_t)xhci_driver[hc].event_ring_size * sizeof(xhci_trb_t);
    uint64_t ring_start = ev_ring_phys_base;
    uint64_t ring_end = ev_ring_phys_base + ring_bytes;

    if (erdp_ptr < ring_start || erdp_ptr >= ring_end)
    {
        return 0;
    }

    uint32_t new_idx = (uint32_t)((erdp_ptr - ring_start) / sizeof(xhci_trb_t));
    if (new_idx >= xhci_driver[hc].event_ring_size)
        return 0;

    xhci_driver[hc].event_ring_dequeue_idx = new_idx;

    volatile xhci_trb_t *evt = &xhci_driver[hc].event_ring[new_idx];
    __asm__ volatile("mfence" ::: "memory");

    xhci_driver[hc].event_ring_cycle_bit = (evt->Control & 1);

    uint64_t erdp_write = (erdp_ptr & ~0xFULL) | (1ULL << 3);
    xhci_write64((uint64_t)erdp_reg, erdp_write);
    __asm__ volatile("mfence" ::: "memory");

    return 1;
}

static bool xhci_dma_read_event(volatile const xhci_trb_t *event,
                               uint8_t cycle, xhci_trb_t *out)
{
    uint32_t control = event->Control;
    if ((control & 1u) != cycle) return false;
    xhci_dma_read_barrier();
    *out = (xhci_trb_t){.Parameter = event->Parameter,
                        .Status = event->Status, .Control = control};
    return true;
}

/* The event and slot locks protect the matching transfer until requeue.
 * A link TRB, Event Data, or a completion from a retired ring owns no buffer. */
static uint8_t *xhci_take_kbd_completion(unsigned hc, uint8_t slot, uint8_t dci, uint64_t param, bool event_data)
{
    if (!slot || slot >= 64 || slot > xhci_driver[hc].max_slots || event_data ||
        dci <= 1 || dci != xhci_driver[hc].slot_kbd_dci[slot] ||
        xhci_driver[hc].slot_retiring[slot] != XHCI_SLOT_ACTIVE || slot_pages[hc][slot].disconnected ||
        !xhci_driver[hc].slot_lifecycle[slot] || !xhci_driver[hc].slot_kbd_rings[slot] ||
        !xhci_driver[hc].slot_kbd_pending[slot])
        return NULL;
    uint64_t base = xhci_driver[hc].slot_kbd_ring_phys[slot];
    if (!base || param < base || (param & 15u) || (base & 15u) ||
        param - base >= 255u * sizeof(xhci_trb_t))
        return NULL;
    size_t index = (param - base) / sizeof(xhci_trb_t);
    uint8_t *buf = xhci_driver[hc].slot_kbd_trb_buf[slot][index];
    if (!buf) return NULL;
    xhci_driver[hc].slot_kbd_trb_buf[slot][index] = NULL;
    --xhci_driver[hc].slot_kbd_pending[slot];
    return buf;
}

static bool xhci_finish_kbd_event(unsigned hc, uint8_t slot, uint8_t dci, uint64_t param, bool event_data,
                                  uint8_t cc, uint32_t residual)
{
    uint8_t report[8];
    irq_flags_t flags = spin_lock_irqsave(&g_ep0_lock[hc]);
    uint8_t *buf = xhci_take_kbd_completion(hc, slot, dci, param, event_data);
    if (!buf) {
        spin_unlock_irqrestore(&g_ep0_lock[hc], flags);
        return false;
    }
    uint64_t binding = keyboard_binding[hc][slot];
    /* The TD requests one eight-byte boot report. Never interpret a
     * partial DMA write or refer to the buffer after ringing the doorbell. */
    bool complete = (cc == 1 || cc == 13) && residual == 0;
    if (complete) memcpy(report, buf, sizeof(report));
    memset(buf, 0, sizeof(report));
    xhci_queue_kbd_request_buf(hc, slot, buf);
    spin_unlock_irqrestore(&g_ep0_lock[hc], flags);

    if (!binding) return false;
    uint64_t now = timer_get_uptime_ms();
    bool accepted = keyboard_usb_report(hc, slot, binding, complete ? report : NULL, now);
    keyboard_pressed_t state;
    if (!keyboard_usb_pressed(hc, slot, binding, &state)) return false;
    /* Preserve the transport diagnostics used by the external release
     * observer. Only the keyboard layer drives repeat and translation. */
    flags = spin_lock_irqsave(&g_ep0_lock[hc]);
    if (binding == keyboard_binding[hc][slot]) {
        if (accepted) {
            ++keyboard_reports[hc][slot];
            xhci_dbg_last_kbd_ms[hc][slot] = now;
        }
        memcpy(xhci_driver[hc].slot_kbd_prev_keys[slot], state.keys, sizeof(state.keys));
        xhci_driver[hc].slot_kbd_prev_mods[slot] = state.modifiers;
        xhci_driver[hc].slot_kbd_repeat_key[slot] = state.repeat_key;
        xhci_driver[hc].slot_kbd_repeat_mods[slot] = state.repeat_modifiers;
        xhci_driver[hc].slot_kbd_repeat_active[slot] = state.repeat_active;
        xhci_driver[hc].slot_kbd_repeat_next_ms[slot] = state.repeat_next_ms;
    } else {
        accepted = false;
    }
    spin_unlock_irqrestore(&g_ep0_lock[hc], flags);
    return accepted;
}

/* The TRB uses a one-based Port ID. A valid register needs its change bits
 * acknowledged even if the protocol map rejects that port for enumeration. */
static void xhci_root_status_event(unsigned hc, uint64_t param)
{
    uint8_t id = (uint8_t)(param >> 24);
    if (!id || id > xhci_driver[hc].max_ports) return;
    volatile xhci_port_regs_t *port = &xhci_driver[hc].port_regs[id - 1u];
    uint32_t sc = port->PortSC;
    const uint32_t change_bits = (1u << 17) | (1u << 18) | (1u << 19) |
                                 (1u << 20) | (1u << 21) | (1u << 22) | (1u << 23);
    /* Write one only to observed change bits. A fresh connection change
     * during tree retirement must remain pending for the next event. */
    if (sc & change_bits) port->PortSC = sc & ((1u << 9) | change_bits);
    usb_hotplug_handle_root_port_status(hc, id, sc);
}

void xhci_process_events(unsigned hc)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return;
    if (!spin_trylock(&g_xhci_event_lock[hc]))
    {
        return;
    }

    if (xhci_processing_events[hc])
    {
        spin_unlock(&g_xhci_event_lock[hc]);
        return;
    }

    xhci_processing_events[hc] = 1;

    uint32_t processed = 0;
    uint32_t kbd_processed = 0;
    uint64_t activation = driver_lifecycle_generation(&controller_life[hc]);
    uint64_t ev_ring_phys_base = xhci_dma_address(hc, (const void *)xhci_driver[hc].event_ring, xhci_driver[hc].event_ring_size * sizeof(xhci_trb_t));

    uint32_t safety = 0;
    uint32_t safety_limit = xhci_driver[hc].event_ring_size ? (xhci_driver[hc].event_ring_size * 2) : 512;

    while (safety < safety_limit)
    {
        safety++;
        volatile xhci_trb_t *evt = &xhci_driver[hc].event_ring[xhci_driver[hc].event_ring_dequeue_idx];
        __asm__ volatile("lfence" ::: "memory");

        xhci_trb_t event;
        if (!xhci_dma_read_event(evt, xhci_driver[hc].event_ring_cycle_bit, &event))
            break;

        uint32_t ctrl = event.Control;
        uint32_t sts = event.Status;
        uint64_t param = event.Parameter;
        uint32_t type = (ctrl >> 10) & 0x3F;
        uint8_t slot = (ctrl >> 24) & 0xFF;
        uint8_t ep_id = (ctrl >> 16) & 0x1F;
        uint8_t cc = (sts >> 24) & 0xFF;

        processed++;

        if (type == TRB_TYPE_CMD_COMPLETE)
        {
            (void)xhci_complete_command(hc, activation, param, cc, slot);
        }
        else if (type == TRB_TYPE_TRANSFER_EVENT)
        {

            if (ep_id == 1)
            {
                irq_flags_t owner_flags = spin_lock_irqsave(&g_ep0_lock[hc]);
                if (slot < 64 && usb_ep0_event(&g_ep0_owner[hc], slot, ep_id,
                        xhci_driver[hc].slot_lifecycle[slot], param, (ctrl & (1u << 2)) != 0, cc))
                    g_ep0_owner[hc].event_length = sts & 0xffffffu;
                spin_unlock_irqrestore(&g_ep0_lock[hc], owner_flags);
            }

            else if (xhci_finish_kbd_event(hc, slot, ep_id, param, (ctrl & (1u << 2)) != 0,
                                            cc, sts & 0xffffffu))
                kbd_processed++;
        }
        else if (type == TRB_TYPE_PORT_STATUS)
        {
            xhci_root_status_event(hc, param);
        }

        xhci_driver[hc].event_ring_dequeue_idx++;
        if (xhci_driver[hc].event_ring_dequeue_idx >= xhci_driver[hc].event_ring_size)
        {
            xhci_driver[hc].event_ring_dequeue_idx = 0;
            xhci_driver[hc].event_ring_cycle_bit ^= 1;
        }
    }

    if (processed > 0)
    {
        uint64_t erdp_phys = ev_ring_phys_base +
                             (xhci_driver[hc].event_ring_dequeue_idx * sizeof(xhci_trb_t));

        xhci_write64((uint64_t)&xhci_driver[hc].run_regs->Interrupters[0].Erdp, erdp_phys | (1ULL << 3));
        __asm__ volatile("sfence" ::: "memory");
        irq_flags_t owner_flags = spin_lock_irqsave(&g_ep0_lock[hc]);
        usb_ep0_event_retired(&g_ep0_owner[hc]);
        spin_unlock_irqrestore(&g_ep0_lock[hc], owner_flags);

        xhci_total_events_processed[hc] += processed;
        xhci_total_kbd_events[hc] += kbd_processed;
        xhci_last_successful_process_ms[hc] = timer_get_uptime_ms();
    }

    xhci_dbg_last_evt_processed[hc] = processed;
    xhci_dbg_last_kbd_processed[hc] = kbd_processed;
    xhci_processing_events[hc] = 0;

    spin_unlock(&g_xhci_event_lock[hc]);
}

static volatile uint32_t xhci_isr_in_progress[XHCI_CONTROLLER_LIMIT];

static void xhci_handle_interrupt_active(unsigned hc);

static bool controller_interrupt(unsigned hc, uint64_t binding)
{
    driver_activity_t token = {0};
    if (!binding || !driver_activity_enter(&controller_life[hc], binding, DRIVER_ACTIVITY_IRQ, &token))
        return false;
    xhci_handle_interrupt_active(hc);
    driver_activity_leave(&token);
    return true;
}

void xhci_handle_interrupt_on(unsigned hc)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return;
    controller_interrupt(hc, __atomic_load_n(&irq_binding[hc], __ATOMIC_ACQUIRE));
}

static void xhci_handle_interrupt_active(unsigned hc)
{
#ifdef HOBBYOS_INPUT_TIMING
    input_stamp_t irq = input_timing_now();
#endif
    xhci_dbg_isr_count[hc]++;

    if (!xhci_interrupt_state_ready_on(hc))
        return;
    if (!xhci_driver[hc].op_regs || !xhci_driver[hc].run_regs)
        return;

    if (__atomic_exchange_n(&xhci_isr_in_progress[hc], 1u, __ATOMIC_ACQUIRE))
        return;

    uint64_t ir0 = (uint64_t)xhci_driver[hc].run_regs + 0x20;
    volatile uint32_t *iman = (volatile uint32_t *)(ir0 + 0x00);

    uint32_t iman_val = xhci_read32(iman);
    /* An IRQ never re-enables a source being masked by the owner. */
    if (!(iman_val & XHCI_IMAN_IE)) {
        __atomic_store_n(&xhci_isr_in_progress[hc], 0u, __ATOMIC_RELEASE);
        return;
    }

    /* A physical MSI does not encode the software generation. Even a
     * delayed vector needs fresh pending status from this interrupter.
     * The periodic poll services completions that do not generate MSI. */
    uint32_t usbsts = xhci_read32(XHCI_OP_REG(UsbSts));
    if (iman_val != UINT32_MAX && usbsts != UINT32_MAX &&
        ((iman_val & XHCI_IMAN_IP) || (usbsts & USBSTS_EINT))) {
#ifdef HOBBYOS_INPUT_TIMING
        /* The poll control still acknowledges the real MSI. Only the
         * pre-existing polling path may post the event worker in this run. */
        if (!input_timing_poll_only()) {
            controller_schedule(hc, INPUT_USB_IRQ, irq);
        }
#else
        controller_schedule(hc);
#endif
        if (iman_val & XHCI_IMAN_IP)
            xhci_write32(iman, iman_val | XHCI_IMAN_IP);
        if (usbsts & USBSTS_EINT)
            xhci_write32(XHCI_OP_REG(UsbSts), USBSTS_EINT);
    }
    __atomic_store_n(&xhci_isr_in_progress[hc], 0u, __ATOMIC_RELEASE);
}

static uint32_t xhci_get_ctx_size(unsigned hc)
{

    uint32_t ctx_size = 32;
    if ((xhci_driver[hc].cap_regs->HccParams1 >> 2) & 1u)
        ctx_size = 64;
    return ctx_size;
}

static void xhci_print_hex64(uint64_t v)
{

    console_write_debug("0x");
    console_print_hex_debug((uint32_t)(v >> 32));
    console_write_debug("_");
    console_print_hex_debug((uint32_t)(v & 0xFFFFFFFFu));
}

static void xhci_dump_trb_line(uint32_t idx, volatile xhci_trb_t *trb)
{
    console_write_debug("    TRB[");
    console_print_dec_debug(idx);
    console_write_debug("] P=");
    xhci_print_hex64(trb->Parameter);
    console_write_debug(" S=0x");
    console_print_hex_debug(trb->Status);
    console_write_debug(" C=0x");
    console_print_hex_debug(trb->Control);

    uint32_t type = (trb->Control >> 10) & 0x3F;
    console_write_debug(" (type=");
    console_print_dec_debug(type);
    console_write_debug(" cyc=");
    console_print_dec_debug(trb->Control & 1u);
    console_write_debug(")\n");
}

static volatile uint8_t *xhci_get_output_ctx(unsigned hc, uint8_t slot)
{
    if (!xhci_driver[hc].dcbaa)
        return NULL;

    uint64_t out_phys = xhci_driver[hc].dcbaa[slot];

    out_phys &= ~0x3FULL;
    if (!out_phys)
        return NULL;

    uint32_t ctx_size = xhci_get_ctx_size(hc);
    uint64_t out_bytes = (uint64_t)ctx_size * 32;
    if (out_bytes < 4096)
        out_bytes = 4096;


    return xhci_dma_cpu(hc, out_phys, out_bytes);
}

static volatile uint32_t *xhci_get_output_ep_ctx_dw(unsigned hc, uint8_t slot, uint8_t dci)
{
    volatile uint8_t *out = xhci_get_output_ctx(hc, slot);
    if (!out)
        return NULL;

    uint32_t ctx_size = xhci_get_ctx_size(hc);
    return (volatile uint32_t *)(out + (uint64_t)ctx_size * (uint64_t)dci);
}

/* Kept for the frozen xHCI fence inventory used by the diagnostic dump. */
static void __attribute__((unused))
xhci_dump_kbd_endpoint_state(unsigned hc, uint8_t slot)
{

    if (!xhci_dbg_on(XHCI_DBG_DUMP))
        return;

    uint8_t dci = xhci_driver[hc].slot_kbd_dci[slot];
    if (!dci)
        return;

    console_write_debug("\n==================== [XHCI DUMP] Slot ");
    console_print_dec_debug(slot);
    console_write_debug(" dci=");
    console_print_dec_debug(dci);
    console_write_debug(" ====================\n");

    console_write_debug("USBSTS=0x");
    console_print_hex_debug(xhci_read32(XHCI_OP_REG(UsbSts)));
    console_write_debug(" USBCMD=0x");
    console_print_hex_debug(xhci_read32(XHCI_OP_REG(UsbCmd)));
    console_write_debug("\n");

    if (xhci_driver[hc].run_regs)
    {
        volatile xhci_interrupter_regs_t *intr = &xhci_driver[hc].run_regs->Interrupters[0];

        console_write_debug("IMAN=0x");
        console_print_hex_debug(intr->Iman);
        console_write_debug(" IMOD=0x");
        console_print_hex_debug(intr->Imod);
        console_write_debug(" ERDP=0x");
        console_print_hex_debug((uint32_t)(intr->Erdp >> 32));
        console_write_debug("_");
        console_print_hex_debug((uint32_t)(intr->Erdp & 0xFFFFFFFFu));
        console_write_debug(" ERSTBA=0x");
        console_print_hex_debug((uint32_t)(intr->Erstba >> 32));
        console_write_debug("_");
        console_print_hex_debug((uint32_t)(intr->Erstba & 0xFFFFFFFFu));
        console_write_debug(" ERSTSZ=0x");
        console_print_hex_debug(intr->Erstsz);
        console_write_debug("\n");
    }

    console_write_debug("SW: enq=");
    console_print_dec_debug(xhci_driver[hc].slot_kbd_enqueue[slot]);
    console_write_debug(" cyc=");
    console_print_dec_debug(xhci_driver[hc].slot_kbd_cycle[slot] & 1u);
    console_write_debug(" ring_phys=0x");
    console_print_hex_debug((uint32_t)(xhci_driver[hc].slot_kbd_ring_phys[slot] >> 32));
    console_write_debug("_");
    console_print_hex_debug((uint32_t)(xhci_driver[hc].slot_kbd_ring_phys[slot] & 0xFFFFFFFFu));
    console_write_debug("\n");

    volatile uint32_t *ep = xhci_get_output_ep_ctx_dw(hc, slot, dci);
    if (!ep)
    {
        console_write_debug("EPCTX: <NULL>\n");
        console_write_debug("===============================================================\n");
        return;
    }

    xhci_dma_read_barrier();

    uint32_t dw0 = ep[0];
    uint32_t dw1 = ep[1];
    uint32_t dw2 = ep[2];
    uint32_t dw3 = ep[3];

    uint8_t ep_state = (uint8_t)(dw0 & 0x7u);
    uint8_t dcs = (uint8_t)(dw2 & 1u);
    uint64_t deq_raw = ((uint64_t)dw3 << 32) | (uint64_t)dw2;
    uint64_t deq_ptr = deq_raw & ~0xFULL;

    console_write_debug("EPCTX: DW0=0x");
    console_print_hex_debug(dw0);
    console_write_debug(" DW1=0x");
    console_print_hex_debug(dw1);
    console_write_debug(" DW2=0x");
    console_print_hex_debug(dw2);
    console_write_debug(" DW3=0x");
    console_print_hex_debug(dw3);
    console_write_debug("\n");

    console_write_debug("HW: ep_state=");
    console_print_dec_debug(ep_state);
    console_write_debug(" DCS=");
    console_print_dec_debug(dcs);
    console_write_debug(" TR_deq=0x");
    console_print_hex_debug((uint32_t)(deq_ptr >> 32));
    console_write_debug("_");
    console_print_hex_debug((uint32_t)(deq_ptr & 0xFFFFFFFFu));
    console_write_debug("\n");

    volatile xhci_trb_t *ring = xhci_driver[hc].slot_kbd_rings[slot];
    if (!ring)
    {
        console_write_debug("TRBs: <NULL>\n");
        console_write_debug("===============================================================\n");
        return;
    }

    console_write_debug("TRBs (wrap):\n");
    for (uint32_t i = 252; i <= 255; i++)
        xhci_dump_trb_line(i, &ring[i]);
    for (uint32_t i = 0; i <= 3; i++)
        xhci_dump_trb_line(i, &ring[i]);

    console_write_debug("===============================================================\n\n");
}

static void xhci_kbd_repeat_poll_active(unsigned hc);
static void xhci_kbd_repeat_poll_on(unsigned hc)
{
    driver_activity_t token = {0};
    uint64_t generation = driver_lifecycle_generation(&controller_life[hc]);
    if (!generation || !driver_activity_enter(&controller_life[hc], generation, DRIVER_ACTIVITY_IRQ, &token))
        return;
    xhci_kbd_repeat_poll_active(hc);
    driver_activity_leave(&token);
}

static void xhci_kbd_repeat_poll_active(unsigned hc)
{
    if (!xhci_interrupt_state_ready_on(hc) || !spin_trylock(&g_xhci_event_lock[hc]))
        return;
    keyboard_usb_repeat(hc, timer_get_uptime_ms());
    spin_unlock(&g_xhci_event_lock[hc]);
}

static void xhci_poll_events_active(unsigned hc);
static void xhci_poll_events_on(unsigned hc)
{
    driver_activity_t token = {0};
    uint64_t generation = driver_lifecycle_generation(&controller_life[hc]);
    if (!generation || !driver_activity_enter(&controller_life[hc], generation, DRIVER_ACTIVITY_IRQ, &token))
        return;
    xhci_poll_events_active(hc);
    driver_activity_leave(&token);
}

static void xhci_poll_events_active(unsigned hc)
{
#ifdef HOBBYOS_INPUT_TIMING
    input_stamp_t poll = input_timing_now();
#endif
    if (!xhci_interrupt_state_ready_on(hc))
        return;
    if (!xhci_driver[hc].op_regs || !xhci_driver[hc].run_regs)
        return;
    if (!xhci_driver[hc].event_ring)
        return;

    if (!spin_trylock(&g_xhci_event_lock[hc]))
        return;

    volatile xhci_trb_t *evt = &xhci_driver[hc].event_ring[xhci_driver[hc].event_ring_dequeue_idx];
    uint32_t ctrl = evt->Control;
    uint8_t evt_cycle = (uint8_t)(ctrl & 1u);

    bool work = evt_cycle == xhci_driver[hc].event_ring_cycle_bit;
    spin_unlock(&g_xhci_event_lock[hc]);
    if (work || usb_hotplug_has_pending(hc)) {
#ifdef HOBBYOS_INPUT_TIMING
        controller_schedule(hc, INPUT_USB_POLL, poll);
#else
        controller_schedule(hc);
#endif
    }
}

enum controller_step {
    HC_MAP = 1, HC_HANDOFF, HC_REGISTERS, HC_RESET, HC_RESTORE, HC_COHERENCE,
    HC_DMA, HC_CONTEXT_ARRAY, HC_COMMAND_RING, HC_EVENT_RING, HC_RUN, HC_PROBE, HC_READY, HC_MSI
};

#ifdef HOBBYOS_SELFTEST
enum { HC_HALT_PROOF = HC_MSI + 1, HC_UNMAP };
/* Only the exclusive transition owner injects a single failure.
 * Rollback retries the real acquisition path. */
static uint32_t refused_step[XHCI_CONTROLLER_LIMIT];
static bool controller_refused(unsigned hc, uint32_t step)
{
    if (step != refused_step[hc]) return false;
    refused_step[hc] = 0;
    return true;
}
#else
#define controller_refused(hc, step) false
#endif

static const char *controller_step_name(uint32_t stage)
{
    static const char *const names[] = {
        "none", "map", "handoff", "registers", "reset", "restore", "coherence",
        "dma", "context_array", "command_ring", "event_ring", "run", "probe", "ready", "msi"
    };
    return stage < sizeof(names)/sizeof(names[0]) ? names[stage] : "unknown";
}

/* Register polling is bounded even if the clock is not advancing. Reads of
 * all ones indicate a lost register view, never a successful halt. */
static bool controller_wait(volatile uint32_t *reg, uint32_t mask, uint32_t expected,
                            unsigned attempts, uint64_t deadline)
{
    for (unsigned i = 0; i < attempts && clock_monotonic_ns() < deadline; ++i) {
        uint32_t value = xhci_read32(reg);
        if (value == UINT32_MAX) return false;
        if ((value & mask) == expected) return true;
        timer_sleep(1);
    }
    return false;
}

/* HCHalted can remain set throughout a reset. Do not acknowledge IMAN,
 * reissue a command or certify a halt while the register file is busy. */
static bool controller_writable(unsigned hc, uint32_t command)
{
    return !(command & USBCMD_HC_RESET) && !(xhci_read32(XHCI_OP_REG(UsbSts)) & USBSTS_NOT_READY);
}

static bool controller_halt(unsigned hc, uint64_t deadline)
{
    uint32_t command = xhci_read32(XHCI_OP_REG(UsbCmd));
    if (!controller_writable(hc, command)) return false;
    xhci_write32(XHCI_OP_REG(UsbCmd), command & ~(USBCMD_RUN_STOP | USBCMD_INTE));
    if (!controller_wait(XHCI_OP_REG(UsbSts), USBSTS_HC_HALTED,
                         USBSTS_HC_HALTED, 1000, deadline)) return false;
    command = xhci_read32(XHCI_OP_REG(UsbCmd));
    return controller_writable(hc, command) && !(command & (USBCMD_RUN_STOP | USBCMD_INTE));
}

#ifdef HOBBYOS_SELFTEST
static bool hold_reset[XHCI_CONTROLLER_LIMIT];
#endif

static bool xhci_reset_controller(unsigned hc)
{
    if (!controller_halt(hc, controller_deadline[hc])) return false;
    uint32_t command = xhci_read32(XHCI_OP_REG(UsbCmd));
    if (!controller_writable(hc, command)) return false;
    xhci_write32(XHCI_OP_REG(UsbCmd), command | USBCMD_HC_RESET);
    timer_sleep(1);
#ifdef HOBBYOS_SELFTEST
    if (hold_reset[hc]) {
        /* Only the reset-completion observation is forced to remain busy.
         * Reuse the production wait, then recheck the real HC during stop. */
        volatile uint32_t busy = USBCMD_HC_RESET;
        return controller_wait(&busy, USBCMD_HC_RESET, 0, 1000, controller_deadline[hc]);
    }
#endif
    return controller_wait(XHCI_OP_REG(UsbCmd), USBCMD_HC_RESET, 0, 1000, controller_deadline[hc]) &&
           controller_wait(XHCI_OP_REG(UsbSts), USBSTS_NOT_READY | USBSTS_HC_HALTED,
                           USBSTS_HC_HALTED, 1000, controller_deadline[hc]);
}

#ifdef HOBBYOS_SELFTEST
/* A row describes one observed attachment. Never hold a controller lock
 * while printing or trust a slot number after disconnect and reuse. */
static void report_attachment(unsigned hc, unsigned slot, unsigned root, uint64_t generation,
                              const usb_hub_info_t *hub, unsigned index, unsigned port)
{
    if (!slot || slot >= 64 || !root || root > USB_ROOT_PORT_LIMIT) return;
    xhci_controller_t *d = &xhci_driver[hc];
    irq_flags_t flags = spin_lock_irqsave(&g_ep0_lock[hc]);
    uint64_t life = d->slot_lifecycle[slot];
    if (!life || d->slot_retiring[slot] != XHCI_SLOT_ACTIVE ||
        slot_pages[hc][slot].configuring || slot_pages[hc][slot].disconnected) {
        spin_unlock_irqrestore(&g_ep0_lock[hc], flags);
        return;
    }
    usb_device_descriptor_t desc = d->slot_descriptor[slot];
    unsigned speed = d->slot_speed[slot], dci = d->slot_kbd_dci[slot];
    unsigned tt_slot = d->slot_tt_hub[slot], tt_port = d->slot_tt_port[slot];
    unsigned protocol = d->root_protocol[root];
    unsigned blocked = slot_pages[hc][slot].control_blocked;
    uint64_t reports = keyboard_reports[hc][slot];
    spin_unlock_irqrestore(&g_ep0_lock[hc], flags);

    usb_root_owner_t current;
    if (!usb_hotplug_owner_snapshot(hc, root, &current) ||
        current.phase != USB_ROOT_CONFIGURED || current.generation != generation) return;
    if (!hub) {
        if (current.slot != slot) return;
    } else {
        usb_hub_info_t check;
        if (!usb_hub_snapshot(hc, index, &check) || check.slot_id != hub->slot_id ||
            check.slot_generation != hub->slot_generation || check.root_port != root ||
            check.root_generation != generation || !port || port > check.num_ports ||
            check.child_slot[port] != slot) return;
    }

    flags = spin_lock_irqsave(&g_ep0_lock[hc]);
    bool attached = d->slot_lifecycle[slot] == life && d->slot_retiring[slot] == XHCI_SLOT_ACTIVE &&
                    blocked == slot_pages[hc][slot].control_blocked &&
                    !slot_pages[hc][slot].disconnected && !slot_pages[hc][slot].configuring;
    spin_unlock_irqrestore(&g_ep0_lock[hc], flags);
    if (!attached) return;

    const char *driver = desc.DeviceClass == USB_CLASS_HUB ? "hub" : dci ? "keyboard" : "unsupported";
    char line[320];
    ksnprintf(line, sizeof(line),
              "[USB_DEVICE] hc=%u root=%u generation=%llu parent=%u port=%u slot=%u life=%llu "
              "vid=%04x pid=%04x speed=%u tt_slot=%u tt_port=%u driver=%s reports=%llu "
              "protocol=%u device_class=%u control_blocked=%u\n",
              hc, root, (unsigned long long)generation, hub ? hub->slot_id : 0, port, slot,
              (unsigned long long)life, desc.VendorID, desc.ProductID, speed, tt_slot, tt_port,
              driver, (unsigned long long)reports, protocol, (unsigned)desc.DeviceClass, blocked);
    serial_write_all(line);
    ksnprintf(line, sizeof(line), "  USB%u root %u parent %u port %u slot %u  %04x:%04x  %s\n",
              hc, root, hub ? hub->slot_id : 0, port, slot, desc.VendorID, desc.ProductID, driver);
    console_write(line);
}
#endif

static void report_controller(unsigned hc, xhci_report_mode_t mode)
{
    bool visible = mode != XHCI_REPORT_SERIAL;
    driver_snapshot_t s;
    if (!controller_owner[hc] || !driver_lifecycle_snapshot(&controller_life[hc], &s))
        return;
    xhci_dma_snapshot_t dma = {0};
    bool known = xhci_dma_session_snapshot(hc, s.owner_id, s.generation, &dma);
    bool isolated = s.proof.dma_quarantined || dma.isolated;
    char line[512];
    if (visible) {
        /* Each populated root gets a record. A stopped or empty HC still
         * exposes its vector and an empty first port for diagnostics. */
        unsigned paths = 0;
        unsigned ports = s.state == DRIVER_READY && xhci_interrupt_state_ready_on(hc)
                         ? xhci_driver[hc].max_ports : 0;
        for (unsigned port = 1; port <= ports + 1; ++port) {
            unsigned slot = 0, dci = 0;
            uint64_t reports = 0;
            usb_root_owner_t root = {0};
            if (port <= ports) {
                if (!usb_hotplug_owner_snapshot(hc, port, &root) ||
                    root.phase != USB_ROOT_CONFIGURED || !root.slot || root.slot >= 64)
                    continue;
                irq_flags_t flags = spin_lock_irqsave(&g_ep0_lock[hc]);
                slot = root.slot;
                dci = xhci_driver[hc].slot_kbd_dci[slot];
                reports = keyboard_reports[hc][slot];
                spin_unlock_irqrestore(&g_ep0_lock[hc], flags);
#ifdef HOBBYOS_SELFTEST
                if (mode == XHCI_REPORT_DEVICES)
                    report_attachment(hc, slot, port, root.generation, NULL, 0, 0);
#endif
                ++paths;
            } else if (paths) break;
            ksnprintf(line, sizeof(line),
                      "[USB_INSTANCE] hc=%u owner=%u vector=%u port=%u slot=%u dci=%u reports=%llu\n",
                      hc, s.owner_id, INT_VECTOR_XHCI + hc, port <= ports ? port : 1, slot, dci,
                      (unsigned long long)reports);
            serial_write_all(line);
        }
#ifdef HOBBYOS_SELFTEST
        for (unsigned i = 0; mode == XHCI_REPORT_DEVICES && ports && i < USB_HUB_MAX_HUBS; ++i) {
            usb_hub_info_t hub;
            if (!usb_hub_snapshot(hc, i, &hub)) continue;
            for (unsigned port = 1; port <= hub.num_ports; ++port)
                if (hub.child_slot[port])
                    report_attachment(hc, hub.child_slot[port], hub.root_port, hub.root_generation, &hub, i, port);
        }
#endif
    }
    ksnprintf(line, sizeof(line),
              "[USB_DRIVER] owner=%u reservation=%llu generation=%llu state=%s "
              "failure=%s step=%s error=%u failed_generation=%llu irq=%u work=%u "
              "masked=%u drained=%u halted=%u master_off=%u released=%u quarantined=%u "
              "dma_known=%u buffers=%u bytes=%llu persistent=%u inflight=%u uncertain=%u users=%u\n",
              s.owner_id, (unsigned long long)controller_reservation[hc],
              (unsigned long long)s.generation, driver_state_name(s.state),
              driver_failure_name(s.failure), controller_step_name(s.stage), s.error,
              (unsigned long long)s.failure_generation, s.irq_active, s.work_active,
              s.proof.irq_masked, s.proof.irq_drained && s.proof.workers_drained,
              s.proof.controller_halted, s.proof.bus_master_off, s.proof.dma_released,
              isolated, known, dma.buffers, (unsigned long long)dma.bytes,
              dma.persistent, dma.in_flight, dma.uncertain, dma.users);
    serial_write_all(line);
    if (visible) {
        ksnprintf(line, sizeof(line),
                  "USB owner %u generation %llu %s, DMA %u buffers (%llu bytes), isolated %u\n"
                  "Last failure %s at %s, generation %llu\n",
                  s.owner_id, (unsigned long long)s.generation, driver_state_name(s.state),
                  dma.buffers, (unsigned long long)dma.bytes, isolated,
                  driver_failure_name(s.failure), controller_step_name(s.stage),
                  (unsigned long long)s.failure_generation);
        console_write(line);
    }
}

bool xhci_diagnostic_snapshot(unsigned hc, xhci_diagnostic_t *out)
{
    if (!out || hc >= XHCI_CONTROLLER_LIMIT || !controller_enter(hc)) return false;
    *out = (xhci_diagnostic_t){0};
    bool ok = true;
    if (controller_owner[hc]) {
        driver_snapshot_t s;
        ok = driver_lifecycle_snapshot(&controller_life[hc], &s);
        if (ok) {
            *out = (xhci_diagnostic_t){
                .owner = s.owner_id, .generation = s.generation, .error = s.error,
                .failure_generation = s.failure_generation, .failure_ns = s.failure_ns,
                .state = driver_state_name(s.state), .failure = driver_failure_name(s.failure),
                .step = controller_step_name(s.stage),
                .available = s.state == DRIVER_READY && xhci_interrupt_state_ready_on(hc)
            };
        }
    }
    controller_leave(hc);
    return ok;
}

static void xhci_report_state_on(unsigned hc, xhci_report_mode_t mode)
{
    if (!controller_enter(hc)) {
        if (mode != XHCI_REPORT_SERIAL) console_write("USB controller transition in progress.\n");
        return;
    }
    report_controller(hc, mode);
    controller_leave(hc);
}

static bool controller_silence(unsigned hc)
{
    if (!controller_registers[hc]) return false;
    volatile uint32_t *iman = xhci_mmio32_at(xhci_driver[hc].run_regs, 0x20);
    uint32_t command = xhci_read32(XHCI_OP_REG(UsbCmd));
    if (!controller_writable(hc, command)) return false;
    uint32_t value = xhci_read32(iman);
    if (value == UINT32_MAX) return false;
    xhci_write32(XHCI_OP_REG(UsbCmd), command & ~USBCMD_INTE);
    xhci_write32(iman, (value & ~XHCI_IMAN_IE) | XHCI_IMAN_IP);
    return !(xhci_read32(iman) & XHCI_IMAN_IE) &&
           !(xhci_read32(XHCI_OP_REG(UsbCmd)) & USBCMD_INTE);
}

static bool controller_stop_owned(unsigned hc)
{
    driver_snapshot_t s;
    if (!controller_owner[hc]) return true;
    if (!driver_lifecycle_snapshot(&controller_life[hc], &s)) return false;
    if (s.state == DRIVER_STOPPED || s.state == DRIVER_REMOVED) return true;
    uint64_t generation = s.generation;
    uint64_t now = clock_monotonic_ns();
    uint64_t deadline = now + CONTROLLER_STOP_NS;
    uint64_t deadline_ms = timer_get_uptime_ms() + 5000u;
    if (!driver_lifecycle_stop(&controller_life[hc], generation, now, deadline)) return false;
    usb_hotplug_close_admission(hc);
    __atomic_store_n(&irq_binding[hc], 0, __ATOMIC_RELEASE);
    driver_stop_proof_t proof = {0};
    bool masked = pci_xhci_mask_irq(controller_pci[hc], controller_owner[hc], controller_reservation[hc]);
    /* A transient initial mapping failure does not imply the device
     * halted. Retry discovery only after proving the same PCI function. */
    uint32_t stage = HC_MAP;
    if (masked && !controller_registers[hc] && !controller_dma[hc])
        (void)controller_prepare_registers(hc, &stage);
    bool quiet = masked && controller_silence(hc);
    for (unsigned waits = 0; waits < 5000 && clock_monotonic_ns() < deadline; ++waits) {
        if (driver_lifecycle_drained(&controller_life[hc], generation) && usb_hotplug_quiesce(hc)) {
            proof.irq_drained = proof.workers_drained = true;
            break;
        }
        timer_sleep(1);
    }

    /* Input lifetime ends even when halt proof later fails and the
     * hardware must retain its DMA session. */
    if (proof.workers_drained) {
        irq_flags_t flags = spin_lock_irqsave(&g_ep0_lock[hc]);
        for (uint8_t slot = 1; slot < 64; ++slot) xhci_keyboard_unbind_locked(hc, slot);
        spin_unlock_irqrestore(&g_ep0_lock[hc], flags);
    }

    /* Recheck after the last admitted callback. An IRQ that entered before
     * the mask may have acknowledged an older copy of IMAN. */
    proof.irq_masked = masked && quiet && proof.irq_drained && controller_silence(hc);
    if (masked && controller_registers[hc] && proof.workers_drained && !controller_refused(hc, HC_HALT_PROOF))
        proof.controller_halted = controller_halt(hc, deadline);
    if (masked && proof.controller_halted)
        proof.bus_master_off = pci_xhci_stop_dma(controller_pci[hc], controller_owner[hc],
                                                controller_reservation[hc], deadline_ms);

    bool stopped = proof.controller_halted && proof.irq_masked && proof.bus_master_off &&
                   clock_monotonic_ns() < deadline;
    proof.dma_released = !controller_dma[hc];
    if (controller_dma[hc]) {
        bool closed = xhci_dma_session_close(hc, controller_owner[hc], generation);
        proof.dma_released = closed && xhci_dma_session_retire(hc, controller_owner[hc], generation,
                                                               stopped, proof.workers_drained);
        proof.dma_quarantined = !proof.dma_released;
        if (proof.dma_released)
            controller_dma[hc] = false;
    }
    bool done = driver_lifecycle_finish(&controller_life[hc], generation, clock_monotonic_ns(), &proof);
    if (done) {
        __atomic_store_n(&controller_deadline[hc], 0, __ATOMIC_RELEASE);
        /* The immutable PCI reservation remains the owner of the BAR until
         * permanent removal. A retry must reset the halted HC before BME. */
        __atomic_store_n(&command_uncertain[hc], 0u, __ATOMIC_RELEASE);
        g_ep0_owner[hc] = (usb_ep0_owner_t){0};
        command_binding[hc] = (xhci_command_t){0};
        __atomic_store_n(&g_cmd_state[hc], 0, __ATOMIC_RELEASE);
        memset(&xhci_driver[hc], 0, sizeof(xhci_driver[hc]));
        memset(keyboard_reports[hc], 0, sizeof(keyboard_reports[hc]));
        memset(slot_pages[hc], 0, sizeof(slot_pages[hc]));
        *xhci_kbd_recover_pending_ptr(hc) = 0;
        *xhci_kbd_led_pending_ptr(hc) = 0;
        controller_registers[hc] = false;
        usb_hub_init(hc);
    }
    report_controller(hc, XHCI_REPORT_SERIAL);
    return done;
}

static bool xhci_stop_on(unsigned hc)
{
    if (!controller_enter(hc)) return false;
    bool ok = controller_stop_owned(hc);
    controller_leave(hc);
    return ok;
}

/* Power owns the nonblocking control gate across the terminal transition.
 * IRQ/DPC completion never waits on this gate. Only a cancelled transition
 * may restart the previously live instance. An absent device stays absent. */
enum { USB_POWER_IDLE = 2, USB_POWER_RESTART };
static bool xhci_power_stop_on(unsigned hc)
{
    if (!controller_enter(hc)) return false;
    bool running = xhci_interrupt_state_ready_on(hc);
    if (!controller_stop_owned(hc)) {
        controller_leave(hc);
        return false;
    }
    __atomic_store_n(&controller_control[hc], running ? USB_POWER_RESTART : USB_POWER_IDLE,
                     __ATOMIC_RELEASE);
    return true;
}

static bool xhci_power_restore_on(unsigned hc)
{
    unsigned state = __atomic_load_n(&controller_control[hc], __ATOMIC_ACQUIRE);
    if ((state != USB_POWER_RESTART && state != USB_POWER_IDLE) ||
        !__atomic_compare_exchange_n(&controller_control[hc], &state, 1u, false,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return false;
    bool ok = state == USB_POWER_IDLE || controller_start_owned(hc);
    controller_leave(hc);
    return ok;
}

static bool controller_unmap(unsigned hc)
{
    if (!controller_mapped[hc]) return true;
    if (controller_refused(hc, HC_UNMAP) || owned_mapping_release(g_xhci_mapping[hc].handle) != MAPPING_OK)
        return false;
    controller_mapped[hc] = false;
    g_xhci_mapping[hc] = (mapping_view_t){0};
    return true;
}

static bool controller_remove_owned(unsigned hc)
{
    if (!controller_owner[hc]) return true;
    if (!controller_stop_owned(hc)) return false;
    bool ok = controller_unmap(hc) && driver_lifecycle_remove(&controller_life[hc],
                  driver_lifecycle_generation(&controller_life[hc]), clock_monotonic_ns());
    report_controller(hc, XHCI_REPORT_SERIAL);
    return ok;
}

bool xhci_remove(void)
{
    const unsigned hc = 0;
    if (!controller_enter(hc)) return false;
    bool ok = controller_remove_owned(hc);
    controller_leave(hc);
    return ok;
}

static bool controller_prepare_registers(unsigned hc, uint32_t *stage)
{
    uint64_t base = controller_base[hc];
    xhci_driver[hc].pci_base_address = base;
    if (!controller_mapped[hc]) {
        mmio_origin_t origin;
        if (controller_refused(hc, HC_MAP) || !mmio_origin_resolve(MMIO_PCI_BAR, controller_pci[hc], &origin) ||
            origin.physical != base ||
            mmio_mapping_acquire(&origin, CACHE_UNCACHEABLE, &g_xhci_mapping[hc]) != MAPPING_OK)
            return false;
        controller_mapped[hc] = true;
    }
    xhci_driver[hc].virtual_base_address = (uintptr_t)xhci_register_pointer(hc, base, sizeof(xhci_cap_regs_t));
    xhci_driver[hc].cap_regs = xhci_register_pointer(hc, base, sizeof(xhci_cap_regs_t));
    if (!xhci_driver[hc].virtual_base_address || !xhci_driver[hc].cap_regs) return false;

    *stage = HC_REGISTERS;
    if (controller_refused(hc, HC_REGISTERS)) return false;
    uint32_t cap_size = xhci_driver[hc].cap_regs->CapLength;
    uint32_t runtime = xhci_driver[hc].cap_regs->RtsOff & ~0x1fu;
    uint32_t bells = xhci_driver[hc].cap_regs->DbOff & ~3u;
    uint32_t params = xhci_driver[hc].cap_regs->HcsParams1;
    if (cap_size < sizeof(xhci_cap_regs_t) || (cap_size & 3u) ||
        !runtime || !bells || params == UINT32_MAX ||
        !XHCI_MAX_SLOTS(params) || !XHCI_MAX_PORTS(params)) return false;
    xhci_driver[hc].max_slots = XHCI_MAX_SLOTS(params) > 63 ? 63 : XHCI_MAX_SLOTS(params);
    xhci_driver[hc].max_ports = XHCI_MAX_PORTS(params);
    uint64_t ports_end = cap_size + 0x400u + xhci_driver[hc].max_ports * sizeof(xhci_port_regs_t);
    uint64_t runtime_end = (uint64_t)runtime + sizeof(xhci_runtime_regs_t) + sizeof(xhci_interrupter_regs_t);
    uint64_t bells_end = (uint64_t)bells + (1u + xhci_driver[hc].max_slots) * sizeof(xhci_doorbell_regs_t);
    if (runtime < ports_end || bells < ports_end ||
        (bells < runtime_end && runtime < bells_end)) return false;
    xhci_driver[hc].op_regs = xhci_register_pointer(hc, base + cap_size,
        0x400u + xhci_driver[hc].max_ports * sizeof(xhci_port_regs_t));
    xhci_driver[hc].run_regs = xhci_register_pointer(hc, base + runtime,
        sizeof(xhci_runtime_regs_t) + sizeof(xhci_interrupter_regs_t));
    xhci_driver[hc].db_regs = xhci_register_pointer(hc, base + bells,
        (1u + xhci_driver[hc].max_slots) * sizeof(xhci_doorbell_regs_t));
    if (!xhci_driver[hc].op_regs || !xhci_driver[hc].run_regs || !xhci_driver[hc].db_regs) return false;
    xhci_driver[hc].port_regs = (void *)((uint8_t *)xhci_driver[hc].op_regs + 0x400);
    *stage = HC_HANDOFF;
    if (controller_refused(hc, HC_HANDOFF) || !xhci_bios_handoff(hc, base)) return false;

    controller_registers[hc] = true;

    return true;
}

static bool controller_abort_start(unsigned hc, uint64_t generation, uint32_t stage)
{
    driver_lifecycle_fail(&controller_life[hc], generation, clock_monotonic_ns(), stage, 1);
    report_controller(hc, XHCI_REPORT_SERIAL);
    controller_stop_owned(hc);
    return false;
}

static bool controller_publish(unsigned hc, uint64_t generation)
{
    if (controller_refused(hc, HC_READY) || !controller_reserve_worker(hc) ||
        (xhci_read32(XHCI_OP_REG(UsbSts)) & USBSTS_HC_HALTED) ||
        !driver_lifecycle_ready(&controller_life[hc], generation, clock_monotonic_ns()))
        return controller_abort_start(hc, generation, HC_READY);

    /* The handler must be callable before the PCI enable write. Public
     * confirmation waits for readback and for the HC to still be running. */
    __atomic_store_n(&irq_binding[hc], generation, __ATOMIC_RELEASE);
    if (controller_refused(hc, HC_MSI) || !pci_msi_enable_prepared_on(controller_pci[hc]) ||
        (xhci_read32(XHCI_OP_REG(UsbSts)) & USBSTS_HC_HALTED))
        return controller_abort_start(hc, generation, HC_MSI);
    console_write_debug("[SUCCESS] XHCI Init Done.\n");
    report_controller(hc, XHCI_REPORT_SERIAL);
    return true;
}

static bool controller_start_bounded(unsigned hc, uint64_t probe_ns)
{
    if (driver_lifecycle_generation(&controller_life[hc]) &&
        !pci_xhci_verify_stopped(controller_pci[hc], controller_owner[hc], controller_reservation[hc]))
        return false;
    uint64_t now = clock_monotonic_ns();
    if (!probe_ns || probe_ns > CONTROLLER_START_NS || now > UINT64_MAX - CONTROLLER_START_NS)
        return false;
    uint64_t generation = driver_lifecycle_start(&controller_life[hc], now, now + CONTROLLER_START_NS);
    if (!generation) return false;
    __atomic_store_n(&controller_deadline[hc], now + probe_ns, __ATOMIC_RELEASE);
    uint32_t stage = HC_MAP;
    if (!controller_prepare_registers(hc, &stage)) goto fail;
    stage = HC_RESET;
    if (controller_refused(hc, stage)) goto fail;
    if (!xhci_reset_controller(hc)) goto fail;
    stage = HC_RESTORE;
    if (controller_refused(hc, stage)) goto fail;
    if (generation > 1 && !pci_xhci_restore_master(controller_pci[hc], controller_owner[hc],
                                                    controller_reservation[hc])) goto fail;
    stage = HC_COHERENCE;
    if (controller_refused(hc, stage)) goto fail;
    if (!pci_dma_prepare_coherent(controller_pci[hc])) goto fail;
    stage = HC_DMA;
    if (controller_refused(hc, stage)) goto fail;
    xhci_driver[hc].dma_capabilities = xhci_driver[hc].cap_regs->HccParams1;
    xhci_driver[hc].dma_maximum = xhci_dma_capability_limit(xhci_driver[hc].dma_capabilities);
    if (!(xhci_read32(XHCI_OP_REG(PageSize)) & 1u) ||
        !xhci_dma_session_open(hc, controller_owner[hc], generation, xhci_driver[hc].dma_capabilities))
        goto fail;
    controller_dma[hc] = true;
    xhci_write32(XHCI_OP_REG(UsbSts), 0xFFFFFFFFu);
    xhci_write32(XHCI_OP_REG(Config), xhci_driver[hc].max_slots);
    stage = HC_CONTEXT_ARRAY;
    if (controller_refused(hc, stage)) goto fail;
    if (!xhci_alloc_dcbaa(hc)) goto fail;
    stage = HC_COMMAND_RING;
    if (controller_refused(hc, stage)) goto fail;
    if (!xhci_init_command_ring(hc)) goto fail;
    stage = HC_EVENT_RING;
    if (controller_refused(hc, stage)) goto fail;
    if (!xhci_init_event_ring(hc)) goto fail;
    stage = HC_RUN;
    uint32_t cmd = xhci_read32(XHCI_OP_REG(UsbCmd));
    if (cmd == UINT32_MAX) goto fail;
    cmd |= USBCMD_INTE | USBCMD_RUN_STOP;
    if (controller_refused(hc, HC_RUN)) cmd &= ~USBCMD_RUN_STOP;
    xhci_write32(XHCI_OP_REG(UsbCmd), cmd);
    if (!controller_wait(XHCI_OP_REG(UsbSts), USBSTS_HC_HALTED, 0, 100, controller_deadline[hc]))
        goto fail;

    stage = HC_PROBE;
    if (controller_refused(hc, stage) || !xhci_classify_root_ports(hc)) goto fail;
    usb_hub_init(hc);
    usb_hotplug_init(hc);
    if (!xhci_probe_ports(hc) || !xhci_enumeration_allowed(hc)) goto fail;
    xhci_dma_snapshot_t dma;
    usb_hotplug_readiness_snapshot_t ports;
    if (!xhci_dma_session_snapshot(hc, controller_owner[hc], generation, &dma) ||
        !dma.accepting || dma.isolated || __atomic_load_n(&command_uncertain[hc], __ATOMIC_ACQUIRE) ||
        !usb_hotplug_controller_readiness(hc, &ports) || !ports.initialized || ports.failed)
        goto fail;
    usb_hub_print_tree(hc);
    __atomic_store_n(&controller_deadline[hc], 0, __ATOMIC_RELEASE);
    /* Boot defers the first interrupt binding until the BSP has released
     * external services. A recovered controller can publish immediately. */
    return generation == 1 || controller_publish(hc, generation);

fail:
    return controller_abort_start(hc, generation, stage);
}

static bool controller_start_owned(unsigned hc)
{
    return controller_start_bounded(hc, CONTROLLER_START_NS);
}

static bool xhci_release_services_on(unsigned hc, bool retry)
{
    if (!controller_enter(hc)) return false;
    driver_snapshot_t s;
    bool ok = !controller_owner[hc];
    if (!ok && driver_lifecycle_snapshot(&controller_life[hc], &s) && s.generation == 1) {
        if (!retry && s.state == DRIVER_STARTING)
            ok = controller_publish(hc, s.generation);
        /* One bounded retry for a failed initial acquisition or MSI readback.
         * A failed halt, live DMA or a changed PCI identity prevents reuse. */
        if (retry && s.state == DRIVER_STOPPED) {
            serial_write_all("[USB_DRIVER_RETRY] source=boot previous=1\n");
            ok = controller_start_bounded(hc, boot_probe_budget(pci_xhci_planned_count()));
        }
    }
    controller_leave(hc);
    return ok;
}

bool xhci_init(unsigned hc, uint64_t base, uint64_t pci_function, uint32_t owner, uint64_t generation)
{
    if (hc >= XHCI_CONTROLLER_LIMIT || !owner || !generation || !base || !pci_function ||
        !pci_xhci_activation_matches(hc, base, pci_function, owner, generation) || !controller_enter(hc))
        return false;
    if (controller_owner[hc] || !driver_lifecycle_init(&controller_life[hc], owner, clock_monotonic_ns())) {
        controller_leave(hc);
        return false;
    }
    controller_pci[hc] = pci_function;
    controller_owner[hc] = owner;
    controller_reservation[hc] = generation;
    controller_base[hc] = base;
    sem_init(&g_xhci_command_owner[hc], 1);
    bool ok = controller_start_bounded(hc, boot_probe_budget(pci_xhci_planned_count()));
    controller_leave(hc);
    return ok;
}

bool xhci_recover(void)
{
    const unsigned hc = 0;
    if (!controller_enter(hc)) return false;
    bool ok = controller_owner[hc] && controller_stop_owned(hc) && controller_start_owned(hc);
    controller_leave(hc);
    return ok;
}

#ifdef HOBBYOS_SELFTEST
static bool controller_rejects_stale(unsigned hc, uint64_t old)
{
    return !controller_interrupt(hc, old) && !controller_work(hc, old);
}

static bool controller_test_refusal(unsigned hc, uint32_t step)
{
    driver_snapshot_t s;
    refused_step[hc] = step;
    bool started = controller_start_owned(hc);
    bool injected = !refused_step[hc];
    refused_step[hc] = 0;
    return injected && !started && !xhci_interrupt_state_ready_on(hc) &&
           driver_lifecycle_snapshot(&controller_life[hc], &s) &&
           s.state == DRIVER_STOPPED && s.stage == step && s.failure_generation == s.generation &&
           s.proof.dma_released && !controller_dma[hc] && controller_rejects_stale(hc, s.generation);
}

bool xhci_test_recovery(bool refuse_start)
{
    const unsigned hc = 0;
    if (!controller_enter(hc)) return false;
    uint64_t old = driver_lifecycle_generation(&controller_life[hc]);
    bool ok = old && controller_stop_owned(hc) && controller_stop_owned(hc) &&
              controller_rejects_stale(hc, old);
    if (ok && refuse_start)
        ok = controller_test_refusal(hc, HC_RUN);
    controller_leave(hc);
    ok = ok && xhci_recover() && controller_rejects_stale(hc, old);
    if (ok) serial_write_all("[USB_TEST] late_irq=rejected stale_work=rejected\n");
    return ok;
}

bool xhci_test_isolate(void)
{
    if (!xhci_interrupt_state_ready_on(1) || !controller_enter(0)) return false;
    uint64_t old = driver_lifecycle_generation(&controller_life[0]);
    bool ok = old && xhci_interrupt_state_ready_on(0) && controller_stop_owned(0);
    if (ok) {
        driver_snapshot_t s;
        hold_reset[0] = true;
        ok = !controller_start_owned(0) && driver_lifecycle_snapshot(&controller_life[0], &s) &&
             s.state == DRIVER_STOPPED && s.stage == HC_RESET && s.generation == old + 1 &&
             s.failure_generation == s.generation && s.proof.dma_released &&
             controller_rejects_stale(0, old) && xhci_interrupt_state_ready_on(1);
        hold_reset[0] = false;
    }
    controller_leave(0);
    return ok;
}

bool xhci_test_faults(void)
{
    const unsigned hc = 0;
    if (!controller_enter(hc)) return false;
    bool ok = controller_owner[hc] && controller_stop_owned(hc) && controller_unmap(hc);
    for (uint32_t step = HC_MAP; ok && step <= HC_MSI; ++step)
        ok = controller_test_refusal(hc, step);
    ok = ok && controller_start_owned(hc);
    controller_leave(hc);
    return ok;
}

bool xhci_test_quarantine(void)
{
    const unsigned hc = 0;
    if (!controller_enter(hc)) return false;
    uint64_t old = driver_lifecycle_generation(&controller_life[hc]);
    xhci_dma_snapshot_t before, after;
    bool ok = old && xhci_interrupt_state_ready_on(hc) &&
              xhci_dma_session_snapshot(hc, controller_owner[hc], old, &before) && before.buffers;
    if (ok) {
        refused_step[hc] = HC_HALT_PROOF;
        ok = !controller_stop_owned(hc) && !refused_step[hc] && controller_dma[hc] &&
             !xhci_interrupt_state_ready_on(hc) && controller_rejects_stale(hc, old) &&
             !controller_start_owned(hc) && !xhci_dma_allocate(hc, 4096, 4096) &&
             xhci_dma_session_snapshot(hc, controller_owner[hc], old, &after) &&
             after.isolated && !after.accepting && after.buffers == before.buffers &&
             after.bytes == before.bytes;
        refused_step[hc] = 0;
    }
    ok = ok && controller_stop_owned(hc) && controller_start_owned(hc) && controller_rejects_stale(hc, old);
    controller_leave(hc);
    return ok;
}

bool xhci_test_removal(void)
{
    const unsigned hc = 0;
    if (!controller_enter(hc)) return false;
    uint64_t old = driver_lifecycle_generation(&controller_life[hc]);
    refused_step[hc] = HC_UNMAP;
    bool ok = old && !controller_remove_owned(hc) && !refused_step[hc] && controller_mapped[hc] &&
              !controller_dma[hc] && controller_rejects_stale(hc, old);
    refused_step[hc] = 0;
    ok = ok && controller_remove_owned(hc) && !controller_mapped[hc] && controller_remove_owned(hc) &&
         !controller_start_owned(hc) && controller_rejects_stale(hc, old);
    controller_leave(hc);
    return ok;
}
#endif

void xhci_ring_ep_doorbell(unsigned hc, uint8_t slot_id, uint8_t endpoint_id)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return;
    volatile uint32_t *db = xhci_doorbell_reg(hc, slot_id);

    __asm__ volatile("sfence" ::: "memory");

    *db = (uint32_t)endpoint_id;
}

static uint64_t xhci_hub_connection(unsigned hc, uint8_t slot, uint64_t activation)
{
    irq_flags_t flags = spin_lock_irqsave(&g_ep0_lock[hc]);
    const xhci_slot_pages_t *pages = &slot_pages[hc][slot];
    bool valid = activation && activation == driver_lifecycle_generation(&controller_life[hc]) &&
                 xhci_driver[hc].slot_retiring[slot] == XHCI_SLOT_ACTIVE &&
                 pages->configuring && !pages->disconnected && !keyboard_binding[hc][slot];
    uint64_t connection = valid ? xhci_driver[hc].slot_lifecycle[slot] : 0;
    spin_unlock_irqrestore(&g_ep0_lock[hc], flags);
    return connection;
}

bool xhci_configure_hub(unsigned hc, uint8_t slot_id, uint8_t ports, uint8_t tt_think_time)
{
    if (hc >= XHCI_CONTROLLER_LIMIT || !slot_id || slot_id >= 64 || !ports ||
        tt_think_time > 3 || !irq_is_enabled() || !xhci_enumeration_allowed(hc)) return false;
    xhci_controller_t *d = &xhci_driver[hc];
    if (slot_id > d->max_slots || !d->cap_regs || !d->dcbaa) return false;

    uint64_t activation = driver_lifecycle_generation(&controller_life[hc]);
    uint64_t connection = xhci_hub_connection(hc, slot_id, activation);
    if (!connection) return false;

    uint8_t speed = d->slot_speed[slot_id];
    if ((speed != USB_SPEED_FULL && speed != USB_SPEED_HIGH &&
         speed != USB_SPEED_SUPER && speed != USB_SPEED_SUPER_PLUS) ||
        (speed != USB_SPEED_HIGH && tt_think_time) ||
        ports > (speed >= USB_SPEED_SUPER ? USB_SS_HUB_MAX_PORTS : USB_HUB_MAX_PORTS))
        return false;
    /* Read the complete capability register. An implementation supporting
     * only aligned DWORD accesses can return zero for the upper halfword. */
    uint16_t version = d->cap_regs->CapLengthVersion >> 16;
    uint32_t caps = d->cap_regs->HccParams1;
    if (!version || version == UINT16_MAX || caps == UINT32_MAX) return false;

    /* The setup claim pins this bank until the enumerator returns. The
     * hub and keyboard paths are exclusive and each issues this page once.
     * A command timeout leaves the page owned by the controller session. */
    const xhci_slot_pages_t *pages = &slot_pages[hc][slot_id];
    const uint32_t *device = pages->pages[pages->bank][SLOT_DEVICE_CONTEXT];
    if (!device || !(pages->issued & (1u << SLOT_DEVICE_CONTEXT)) ||
        !d->dcbaa[slot_id] || d->dcbaa[slot_id] != xhci_dma_address(hc, device, 4096)) return false;
    uint32_t *input = xhci_slot_page(hc, slot_id, SLOT_INTERRUPT_CONTEXT);
    if (!input) return false;
    uint64_t address = xhci_dma_address(hc, input, 4096);
    if (!address || (address & 63u)) return false;

    /* Add only the slot. Preserve its route, speed, context count, root
     * port, exit latency, upstream TT and interrupt target. Alternate
     * setting zero keeps high-speed hubs in single-TT mode. Output state,
     * device address and reserved fields stay zero in the input page. */
    input[1] = 1u;
    uint32_t *slot = input + ((caps & 4u) ? 16 : 8);
    xhci_dma_read_barrier();
    slot[0] = (device[0] & 0xf8ffffffu) | (1u << 26);
    slot[1] = device[1] & 0x00ffffffu;
    slot[2] = device[2] & 0xffc0ffffu;
    uint32_t command = TRB_TYPE_EVALUATE_CONTEXT;
    if (version > 0x0095u) {
        command = TRB_TYPE_CONFIG_EP;
        slot[1] |= (uint32_t)ports << 24;
        slot[2] |= (uint32_t)tt_think_time << 16;
    }
    if (xhci_hub_connection(hc, slot_id, activation) != connection) return false;
    xhci_dma_write_barrier();
    return xhci_send_command_wait(hc, command, address, (uint32_t)slot_id << 24) == slot_id &&
           xhci_hub_connection(hc, slot_id, activation) == connection;
}

int xhci_evaluate_context(unsigned hc, uint8_t slot_id, uint16_t new_mps, int port_id, int speed_id)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return 0;
    (void)port_id;
    (void)speed_id;

    uint32_t ctx_size = 32;
    if ((xhci_driver[hc].cap_regs->HccParams1 & 0x4) != 0)
        ctx_size = 64;

    uint64_t out_phys = xhci_driver[hc].dcbaa[slot_id];
    if (out_phys == 0)
    {
        console_write_debug(" -> Eval Ctx: No OUT ctx.\n");
        return 0;
    }

    uint64_t out_bytes = ctx_size * 32;
    if (out_bytes < 4096)
        out_bytes = 4096;


    uint8_t *out_ctx = xhci_dma_cpu(hc, out_phys, out_bytes);

    void *input_ctx = xhci_slot_page(hc, slot_id, SLOT_EVALUATE_CONTEXT);
    if (!input_ctx)
        return 0;

    uint64_t inp_phys = xhci_dma_address(hc, (const void *)input_ctx, 4096);

    memset(input_ctx, 0, 4096);

    uint32_t *icc_drop = (uint32_t *)((uint8_t *)input_ctx + 0);
    uint32_t *icc_add = (uint32_t *)((uint8_t *)input_ctx + 4);
    *icc_drop = 0;
    *icc_add = (1u << 1);

    uint8_t *in_slot = (uint8_t *)input_ctx + ctx_size;
    uint8_t *in_ep0 = (uint8_t *)input_ctx + (ctx_size * 2);

    uint8_t *out_slot = out_ctx + (ctx_size * 0);
    uint8_t *out_ep0 = out_ctx + (ctx_size * 1);

    memcpy(in_slot, out_slot, ctx_size);
    memcpy(in_ep0, out_ep0, ctx_size);

    if (ctx_size == 64)
    {
        memset(in_slot + 32, 0, 32);
        memset(in_ep0 + 32, 0, 32);
    }

    ((xhci_slot_context_t *)in_slot)->SlotState = 0;

    ((xhci_endpoint_context_t *)in_ep0)->EpState = 0;

    ((xhci_endpoint_context_t *)in_ep0)->MaxPacketSize = new_mps;

    __asm__ volatile("mfence" ::: "memory");

    timer_sleep(1);

    console_write_debug(" -> Eval Ctx (MPS=");
    console_print_dec_debug(new_mps);
    console_write_debug(")... ");

    uint8_t res = xhci_send_command_wait(hc, TRB_TYPE_EVALUATE_CONTEXT, inp_phys, (slot_id << 24));
    if (res == slot_id)
    {
        console_write_debug("OK.\n");
        return 1;
    }
    else
    {
        console_write_debug("Fail.\n");
        return 0;
    }
}

static uint64_t xhci_queue_trb(unsigned hc, uint8_t slot_id, uint32_t p_low,
                           uint32_t p_high, uint32_t status,
                           uint32_t control)
{
    xhci_trb_t *ring = xhci_driver[hc].slot_ep0_rings[slot_id];
    uint16_t idx = xhci_driver[hc].slot_ep0_enqueue[slot_id];
    uint8_t cycle = xhci_driver[hc].slot_ep0_cycle[slot_id];
    uint64_t submitted = xhci_dma_address(hc, &ring[idx], sizeof(ring[idx]));

    ring[idx].Parameter = ((uint64_t)p_high << 32) | p_low;
    ring[idx].Status = status;

    xhci_dma_write_barrier();
    ring[idx].Control = control | cycle;


    idx++;

    if (idx >= 255)
    {

        xhci_trb_t *link = &ring[255];
        xhci_dma_write_barrier();
        link->Control = (TRB_TYPE_LINK << 10) | (1 << 1) | cycle;

        idx = 0;
        xhci_driver[hc].slot_ep0_cycle[slot_id] ^= 1;
    }

    xhci_driver[hc].slot_ep0_enqueue[slot_id] = idx;
    return submitted;
}

void xhci_ring_command_doorbell(unsigned hc)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return;

    volatile uint32_t *db = xhci_doorbell_reg(hc, 0);

    __asm__ volatile("mfence" ::: "memory");
    *db = 0;
    __asm__ volatile("mfence" ::: "memory");
}

static uint8_t xhci_send_command_result(unsigned hc, uint32_t type, uint64_t param,
                                        uint32_t control_bits, uint8_t *completion)
{
    if (completion) *completion = 0;
    if (!xhci_enumeration_allowed(hc)) return 0;
    if (xhci_read32(XHCI_OP_REG(UsbSts)) & USBSTS_HC_HALTED)
    {
        console_write_debug("[XHCI] HC Halted before cmd.\n");
        return 0;
    }

    sem_wait(&g_xhci_command_owner[hc]);
    if (__atomic_load_n(&command_uncertain[hc], __ATOMIC_ACQUIRE)) {
        (void)sem_signal(&g_xhci_command_owner[hc]);
        return 0;
    }

    uint8_t ret = 0;

    const uint32_t TRB_CTRL_IOC = (1u << 5);
    uint64_t idx = xhci_driver[hc].cmd_ring_enqueue_idx;
    uint8_t cycle = xhci_driver[hc].cmd_ring_cycle_bit & 1;

    volatile xhci_trb_t *cmd = &xhci_driver[hc].cmd_ring_base[idx];
    uint64_t cmd_phys = xhci_dma_address(hc, (const void *)cmd, sizeof(*cmd));
    if (!cmd_phys || (cmd_phys & 15u)) {
        __atomic_store_n(&command_uncertain[hc], 1u, __ATOMIC_RELEASE);
        goto out;
    }

    cmd->Parameter = param;
    cmd->Status = 0;
    xhci_bind_command(hc, cmd_phys, type, control_bits);
    __atomic_store_n(&g_cmd_state[hc], cmd_phys, __ATOMIC_RELEASE);
    __asm__ volatile("" ::: "memory");
    xhci_dma_write_barrier();
    cmd->Control = (type << 10) | control_bits | TRB_CTRL_IOC | cycle;

    __asm__ volatile("mfence" ::: "memory");

    idx++;
    if (idx >= (xhci_driver[hc].cmd_ring_size - 1))
    {
        volatile xhci_trb_t *link = &xhci_driver[hc].cmd_ring_base[idx];

        xhci_dma_write_barrier();
        link->Control = (TRB_TYPE_LINK << 10) | (1u << 1) | cycle;

        __asm__ volatile("mfence" ::: "memory");

        xhci_driver[hc].cmd_ring_enqueue_idx = 0;
        xhci_driver[hc].cmd_ring_cycle_bit ^= 1;
    }
    else
    {
        xhci_driver[hc].cmd_ring_enqueue_idx = idx;
    }

    xhci_ring_command_doorbell(hc);

    int timeout_ms = 3000;
    while (timeout_ms-- > 0 && xhci_enumeration_allowed(hc))
    {
        timer_sleep(1);

        xhci_process_events(hc);

        uint64_t response = __atomic_load_n(&g_cmd_state[hc], __ATOMIC_ACQUIRE);
        if (response & 1u)
        {
            uint8_t cc = (uint8_t)(response >> 8);
            __atomic_store_n(&g_cmd_state[hc], 0, __ATOMIC_RELEASE);

            /* Copy the matched result before releasing command ownership.
             * A later Disable Slot completion must not replace this cause. */
            if (completion && type == TRB_TYPE_ADDRESS_DEVICE &&
                (uint8_t)(response >> 16) == (uint8_t)(control_bits >> 24))
                *completion = cc;

            if (cc != 1)
            {
                console_write_debug("[XHCI] CMD FAILED. CC=");
                console_print_dec_debug(cc);
                console_write_debug("\n");
                ret = 0;
                goto out;
            }

            if (type == TRB_TYPE_ENABLE_SLOT || type == TRB_TYPE_DISABLE_SLOT ||
                type == TRB_TYPE_ADDRESS_DEVICE ||
                type == TRB_TYPE_CONFIG_EP || type == TRB_TYPE_EVALUATE_CONTEXT)
            {
                ret = (uint8_t)(response >> 16);
                goto out;
            }

            ret = 1;
            goto out;
        }
    }

    __atomic_store_n(&g_cmd_state[hc], 0, __ATOMIC_RELEASE);
    console_write_debug("[XHCI] CMD TIMEOUT! Phys=0x");
    console_print_hex_debug((uint32_t)cmd_phys);
    console_write_debug("\n");

    __atomic_store_n(&command_uncertain[hc], 1u, __ATOMIC_RELEASE);
    /* A timeout proves neither command retirement nor ring ownership. */
    ret = 0;

out:
    (void)sem_signal(&g_xhci_command_owner[hc]);
    return ret;
}

uint8_t xhci_send_command_wait(unsigned hc, uint32_t type, uint64_t param, uint32_t control_bits)
{
    return xhci_send_command_result(hc, type, param, control_bits, NULL);
}

int xhci_get_descriptor_device(unsigned hc, uint8_t slot_id, usb_device_descriptor_t *out_desc, uint16_t len)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return 0;
    if (!out_desc || !len || len > 64) return 0;
    void *buffer = xhci_transfer_allocate(hc, 64);
    if (!buffer) return 0;
    usb_setup_packet_t setup;
    setup.RequestType = 0x80;
    setup.Request = 0x06;
    setup.Value = (1 << 8) | 0;
    setup.Index = 0;
    setup.Length = len;
    int success = xhci_control_transfer(hc, slot_id, &setup, buffer);
    if (success) {
        uint16_t copy_len = len > sizeof(usb_device_descriptor_t) ? sizeof(usb_device_descriptor_t) : len;
        memcpy(out_desc, buffer, copy_len);
    }
    /* Release succeeds only after a recorded device completion. Timeout
     * storage remains quarantined in the DMA registry. */
    (void)xhci_transfer_release(hc, buffer);
    return success;
}

void *xhci_get_config_descriptor(unsigned hc, uint8_t slot_id, uint16_t *out_len)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return NULL;
    if (!out_len) return NULL;
    usb_config_descriptor_t head;
    void *buf_head = xhci_transfer_allocate(hc, 64);
    if (!buf_head) return NULL;
    usb_setup_packet_t setup;
    setup.RequestType = 0x80;
    setup.Request = 0x06;
    setup.Value = (2 << 8) | 0;
    setup.Index = 0;
    setup.Length = 9;
    if (!xhci_control_transfer(hc, slot_id, &setup, buf_head)) {
        (void)xhci_transfer_release(hc, buf_head);
        console_write_debug(" -> GetConfig(Head) Failed.\n");
        return NULL;
    }
    memcpy(&head, buf_head, 9);
    (void)xhci_transfer_release(hc, buf_head);
    uint16_t total_len = head.wTotalLength;
    if (total_len < 9) return NULL;
    uint64_t alloc_len = (total_len + 63) & ~63;
    void *buf_full = xhci_transfer_allocate(hc, alloc_len);
    if (!buf_full) return NULL;
    setup.Length = total_len;
    if (!xhci_control_transfer(hc, slot_id, &setup, buf_full)) {
        (void)xhci_transfer_release(hc, buf_full);
        console_write_debug(" -> GetConfig(Full) Failed.\n");
        return NULL;
    }
    /* The returned descriptor is CPU-only parser storage. The data-stage
     * allocation itself was owned from submission through completion. */
    void *copy = kmalloc(alloc_len);
    if (copy) { memcpy(copy, buf_full, alloc_len); *out_len = total_len; }
    (void)xhci_transfer_release(hc, buf_full);
    return copy;
}

void xhci_parse_config(void *config_buffer, uint16_t total_len, usb_device_info_t *info)
{
    if (!info) return;
    *info = (usb_device_info_t){0};
    if (!config_buffer || total_len < sizeof(usb_config_descriptor_t)) return;

    const uint8_t *bytes = config_buffer;
    const usb_config_descriptor_t *header = config_buffer;
    if (header->bDescriptorType != USB_DESC_CONFIGURATION ||
        header->bLength < sizeof(*header) || header->wTotalLength != total_len ||
        !header->bConfigurationValue) return;
    /* Unsupported interfaces are attached devices only after a complete,
     * bounded descriptor walk. A malformed keyboard must remain a failure. */
    for (uint32_t cursor = 0; cursor < total_len; )
    {
        if (total_len - cursor < 2) return;
        uint8_t length = bytes[cursor], type = bytes[cursor + 1];
        if (length < 2 || length > total_len - cursor) return;
        if (type == USB_DESC_INTERFACE)
        {
            if (length < sizeof(usb_interface_descriptor_t)) return;
            const usb_interface_descriptor_t *iface = (const void *)(bytes + cursor);
            if (iface->bInterfaceClass == 3 && iface->bInterfaceSubClass == 1 &&
                iface->bInterfaceProtocol == 1) info->keyboard_interface = 1;
        }
        if (type == USB_DESC_ENDPOINT && length < sizeof(usb_endpoint_descriptor_t)) return;
        cursor += length;
    }
    info->descriptor_valid = 1;

    usb_config_descriptor_t *cfg = (usb_config_descriptor_t *)config_buffer;
    info->config_value = cfg->bConfigurationValue;

    uint8_t *ptr = (uint8_t *)config_buffer;
    uint16_t offset = 0;

    uint8_t cur_iface = 0xFF;
    uint8_t cur_alt = 0;
    int in_kbd_iface = 0;

    int best_idx = -1;

    while (offset + 2 <= total_len)
    {
        uint8_t len = ptr[offset + 0];
        uint8_t type = ptr[offset + 1];
        if (len < 2)
            break;
        if (offset + len > total_len)
            break;

        if (type == USB_DESC_INTERFACE)
        {
            usb_interface_descriptor_t *iface = (usb_interface_descriptor_t *)(ptr + offset);

            cur_iface = iface->bInterfaceNumber;
            cur_alt = iface->bAlternateSetting;

            if (iface->bInterfaceClass == 3 && iface->bInterfaceSubClass == 1 && iface->bInterfaceProtocol == 1)
            {
                in_kbd_iface = 1;

                console_write_debug("[XHCI][CFG] HID Boot Keyboard IF=");
                console_print_dec_debug(cur_iface);
                console_write_debug(" ALT=");
                console_print_dec_debug(cur_alt);
                console_write_debug("\n");
            }
            else
            {
                in_kbd_iface = 0;
            }
        }
        else if (type == USB_DESC_ENDPOINT)
        {
            if (in_kbd_iface)
            {
                usb_endpoint_descriptor_t *ep = (usb_endpoint_descriptor_t *)(ptr + offset);

                uint8_t ep_addr = ep->bEndpointAddress;
                uint8_t attr = ep->bmAttributes;
                uint8_t ep_type = (attr & 0x3);
                uint16_t mps = ep->wMaxPacketSize & 0x7FF;
                uint8_t interval = ep->bInterval;

                int is_in = (ep_addr & 0x80) != 0;
                int is_intr = (ep_type == 3);

                if (is_in && is_intr)
                {
                    if (info->cand_count < XHCI_KBD_EP_CANDIDATES)
                    {
                        int i = info->cand_count++;

                        info->cand_iface[i] = cur_iface;
                        info->cand_alt[i] = cur_alt;
                        info->cand_epaddr[i] = ep_addr;
                        info->cand_mps[i] = mps;
                        info->cand_interval[i] = interval;

                        console_write_debug("[XHCI][CFG]  EP cand: IF=");
                        console_print_dec_debug(cur_iface);
                        console_write_debug(" ALT=");
                        console_print_dec_debug(cur_alt);
                        console_write_debug(" EP=0x");
                        console_print_hex_debug(ep_addr);
                        console_write_debug(" MPS=");
                        console_print_dec_debug(mps);
                        console_write_debug(" INT=");
                        console_print_dec_debug(interval);
                        console_write_debug("\n");

                        if (best_idx < 0 || (info->cand_alt[i] == 0 && info->cand_alt[best_idx] != 0))
                        {
                            best_idx = i;
                        }
                    }
                }
            }
        }

        offset += len;
    }

    if (info->cand_count > 0)
    {
        if (best_idx < 0)
            best_idx = 0;

        info->interface_num = info->cand_iface[best_idx];
        info->interface_alt = info->cand_alt[best_idx];
        info->endpoint_addr = info->cand_epaddr[best_idx];
        info->endpoint_mps = info->cand_mps[best_idx];
        info->endpoint_interval = info->cand_interval[best_idx];

        info->found = 1;
    }
}

int xhci_set_interface(unsigned hc, uint8_t slot_id, uint8_t interface_num, uint8_t alt_setting)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return 0;
    usb_setup_packet_t setup;
    setup.RequestType = 0x01;
    setup.Request = USB_REQ_SET_INTERFACE;
    setup.Value = alt_setting;
    setup.Index = interface_num;
    setup.Length = 0;

    if (xhci_control_transfer(hc, slot_id, &setup, 0))
    {
        console_write_debug("[XHCI][IFACE] SET_INTERFACE OK if=");
        console_print_dec_debug(interface_num);
        console_write_debug(" alt=");
        console_print_dec_debug(alt_setting);
        console_write_debug("\n");
        return 1;
    }

    console_write_debug("[XHCI][IFACE] SET_INTERFACE FAIL if=");
    console_print_dec_debug(interface_num);
    console_write_debug(" alt=");
    console_print_dec_debug(alt_setting);
    console_write_debug("\n");
    return 0;
}

int xhci_get_endpoint_status(unsigned hc, uint8_t slot_id, uint8_t ep_addr, uint16_t *out_status)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return 0;
    uint8_t *buf = xhci_transfer_allocate(hc, 2);
    if (!buf) return 0;

    usb_setup_packet_t setup;
    setup.RequestType = 0x82;
    setup.Request = USB_REQ_GET_STATUS;
    setup.Value = 0;
    setup.Index = ep_addr;
    setup.Length = 2;

    if (!xhci_control_transfer(hc, slot_id, &setup, buf))
    {
        console_write_debug("[XHCI][EP] GET_STATUS FAIL ep=0x");
        console_print_hex_debug(ep_addr);
        console_write_debug("\n");
        (void)xhci_transfer_release(hc, buf);
        return 0;
    }

    uint16_t st = (uint16_t)buf[0] | ((uint16_t)buf[1] << 8);
    if (out_status)
        *out_status = st;

    console_write_debug("[XHCI][EP] GET_STATUS OK ep=0x");
    console_print_hex_debug(ep_addr);
    console_write_debug(" status=0x");
    console_print_hex_debug(st);
    console_write_debug("\n");

    (void)xhci_transfer_release(hc, buf);
    return 1;
}

int xhci_set_idle(unsigned hc, uint8_t slot_id, uint8_t interface_num, uint8_t duration, uint8_t report_id)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return 0;
    usb_setup_packet_t setup;
    setup.RequestType = 0x21;
    setup.Request = 0x0A;
    setup.Value = ((uint16_t)duration << 8) | report_id;
    setup.Index = interface_num;
    setup.Length = 0;

    if (xhci_control_transfer(hc, slot_id, &setup, 0))
    {
        console_write_debug("[XHCI][HID] SET_IDLE OK if=");
        console_print_dec_debug(interface_num);
        console_write_debug("\n");
        return 1;
    }

    console_write_debug("[XHCI][HID] SET_IDLE FAIL if=");
    console_print_dec_debug(interface_num);
    console_write_debug("\n");
    return 0;
}

static void control_poll_events(unsigned hc)
{
#ifdef HOBBYOS_USB_HOST
    /* Hosted tests replace event delivery, retaining real TD publication,
     * completion matching, DMA ownership and the controller-owned lane. */
    (void)hc;
    extern void usb_host_control_events(void);
    usb_host_control_events();
#else
    xhci_process_events(hc);
#endif
}

bool xhci_control_blocked(unsigned hc, uint8_t slot_id)
{
    if (hc >= XHCI_CONTROLLER_LIMIT || !slot_id || slot_id >= 64) return true;
    irq_flags_t flags = spin_lock_irqsave(&g_ep0_lock[hc]);
    bool blocked = slot_pages[hc][slot_id].control_blocked ||
                   g_ep0_owner[hc].phase == USB_EP0_QUARANTINED;
    spin_unlock_irqrestore(&g_ep0_lock[hc], flags);
    return blocked;
}

/* Transfer the rejected request to a bounded per-slot quarantine. The
 * event consumer has crossed ERDP. Keep exclusive EP0 ownership until
 * the DMA lock has made the page inaccessible, without nesting locks.
 * A second retained page for this slot, or a race with teardown, takes
 * the ordinary controller-wide failure path. */
static void xhci_reject_port_status(unsigned hc, uint8_t slot, const dma_buffer_t *buffer,
                                    unsigned port, unsigned first, unsigned cycle)
{
    usb_ep0_owner_t *owner = &g_ep0_owner[hc];
    xhci_slot_pages_t *pages = &slot_pages[hc][slot];
    irq_flags_t flags = spin_lock_irqsave(&g_ep0_lock[hc]);
    uint64_t generation = owner->generation;
    uint64_t life = owner->lifecycle;
    unsigned stage = owner->matched_stage, length = owner->event_length;
    bool local = owner->phase == USB_EP0_REJECTED && owner->result == 4 &&
        owner->hub_status && owner->slot == slot && owner->count == 3 &&
        owner->lifecycle == xhci_driver[hc].slot_lifecycle[slot] &&
        xhci_driver[hc].slot_retiring[slot] == XHCI_SLOT_ACTIVE &&
        !pages->control_blocked && !pages->retained_control.generation;
    if (local) pages->control_blocked = true;
    spin_unlock_irqrestore(&g_ep0_lock[hc], flags);

    bool held = local && xhci_retain_port_status(hc, buffer);
    if (!held) xhci_transfer_finish(hc, buffer, false);
    flags = spin_lock_irqsave(&g_ep0_lock[hc]);
    if (held) pages->retained_control = buffer->handle;
    bool handoff = held && owner->phase == USB_EP0_REJECTED &&
        owner->generation == generation && owner->slot == slot &&
        owner->lifecycle == xhci_driver[hc].slot_lifecycle[slot] &&
        xhci_driver[hc].slot_retiring[slot] == XHCI_SLOT_ACTIVE && pages->control_blocked;
    if (handoff) owner->phase = USB_EP0_IDLE;
    else usb_ep0_timeout(owner);
    spin_unlock_irqrestore(&g_ep0_lock[hc], flags);
    if (held && !handoff)
        (void)xhci_isolate_retained_status(hc, buffer);

    char notice[240];
    ksnprintf(notice, sizeof(notice),
              "[USB_CONTROL] hc=%u slot=%u request=port_status cc=4 scope=%s storage=retained "
              "life=%llu port=%u stage=%s setup_index=%u cycle=%u event_length=%u\n",
              hc, (unsigned)slot, handoff ? "slot" : "controller", (unsigned long long)life,
              port, stage == 0 ? "setup" : stage == 1 ? "data" : "status", first, cycle, length);
    serial_write_all(notice);
}

int xhci_control_transfer(unsigned hc, uint8_t slot_id, usb_setup_packet_t *setup, void *data)
{
    dma_buffer_t transfer = {0};
    uint64_t data_phys = 0;
    if (!setup || !slot_id || slot_id >= 64 || !irq_is_enabled() || !xhci_enumeration_allowed(hc)) return 0;
    if (xhci_driver[hc].slot_ep0_rings[slot_id] == 0)
    {
        console_write_debug("[XHCI] Erro: Ring EP0 not initialized for slot ");
        console_print_dec_debug(slot_id);
        console_write_debug("\n");
        return 0;
    }

    bool admitted = false;
    for (unsigned wait = 0; wait < 3000 && xhci_enumeration_allowed(hc); ++wait) {
        irq_flags_t flags = spin_lock_irqsave(&g_ep0_lock[hc]);
        bool poisoned = g_ep0_owner[hc].phase == USB_EP0_QUARANTINED;
        poisoned |= xhci_driver[hc].slot_retiring[slot_id] != XHCI_SLOT_ACTIVE ||
                    slot_pages[hc][slot_id].disconnected || slot_pages[hc][slot_id].control_blocked;
        admitted = !poisoned && usb_ep0_claim(&g_ep0_owner[hc], slot_id, xhci_driver[hc].slot_lifecycle[slot_id]);
        spin_unlock_irqrestore(&g_ep0_lock[hc], flags);
        if (admitted || poisoned) break;
        timer_sleep(1);
        control_poll_events(hc);
    }
    if (!admitted) return 0;
    if (setup->Length && !xhci_transfer_begin(hc, data, setup->Length, &transfer, &data_phys)) {
        irq_flags_t flags = spin_lock_irqsave(&g_ep0_lock[hc]);
        /* No ring write or doorbell has occurred. */
        if (g_ep0_owner[hc].phase == USB_EP0_PREPARING) g_ep0_owner[hc].phase = USB_EP0_IDLE;
        spin_unlock_irqrestore(&g_ep0_lock[hc], flags); return 0;
    }
    irq_flags_t publish_flags = spin_lock_irqsave(&g_ep0_lock[hc]);
    /* Unplug can race the unlocked DMA claim. Before writing the first
     * TRB the host still exclusively owns this buffer. A cancelled claim
     * is safe to finish without poisoning transfers on sibling ports. */
    if (g_ep0_owner[hc].phase == USB_EP0_PREPARING && slot_pages[hc][slot_id].disconnected) {
        g_ep0_owner[hc].phase = USB_EP0_IDLE;
        spin_unlock_irqrestore(&g_ep0_lock[hc], publish_flags);
        if (setup->Length) xhci_transfer_finish(hc, &transfer, true);
        return 0;
    }
    if (g_ep0_owner[hc].phase != USB_EP0_PREPARING || xhci_driver[hc].slot_retiring[slot_id]) {
        spin_unlock_irqrestore(&g_ep0_lock[hc], publish_flags);
        if (setup->Length) xhci_transfer_finish(hc, &transfer, false);
        return 0;
    }
    uint64_t submitted[3];
    uint8_t count = 0;

    uint8_t is_in = (setup->RequestType & USB_DIR_IN) ? 1 : 0;
    unsigned first = xhci_driver[hc].slot_ep0_enqueue[slot_id];
    unsigned cycle = xhci_driver[hc].slot_ep0_cycle[slot_id];
    bool hub_status = setup->RequestType == 0xa3 &&
        setup->Request == HUB_REQUEST_GET_STATUS && !setup->Value &&
        setup->Index && setup->Index <= USB_HUB_MAX_PORTS && setup->Length == 4 &&
        transfer.cpu == data && transfer.requested_bytes == 4;
    uint32_t trt = 0;

    if (setup->Length > 0)
    {
        trt = is_in ? 3 : 2;
    }

    uint32_t setup_param_low = *(uint32_t *)setup;
    uint32_t setup_param_high = *(((uint32_t *)setup) + 1);

    submitted[count++] = xhci_queue_trb(hc, slot_id,
                   setup_param_low,
                   setup_param_high,
                   8,
                   (TRB_TYPE_SETUP_STAGE << 10) | (1u << 6) | (trt << 16));

    if (setup->Length > 0 && data != 0)
    {
        uint32_t dir_bit = is_in ? (1u << 16) : 0u;
        /* Interrupt on short packet so a truncated status cannot look like
         * a successful, disconnected port after the status stage. */
        uint32_t isp = hub_status ? (1u << 2) : 0u;

        submitted[count++] = xhci_queue_trb(hc, slot_id,
                       (uint32_t)data_phys,
                       (uint32_t)(data_phys >> 32),
                       setup->Length,
                       (TRB_TYPE_DATA_STAGE << 10) | dir_bit | isp);
    }

    uint32_t status_dir = 1;
    if (setup->Length > 0 && is_in)
    {
        status_dir = 0;
    }

    submitted[count++] = xhci_queue_trb(hc, slot_id,
                   0, 0, 0,
                   (TRB_TYPE_STATUS_STAGE << 10) | (1u << 5) | (status_dir << 16));

    g_ep0_owner[hc].hub_status = hub_status;
    bool published = usb_ep0_publish(&g_ep0_owner[hc], submitted, count);
    if (published) xhci_ring_ep_doorbell(hc, slot_id, 1);
    else usb_ep0_timeout(&g_ep0_owner[hc]);
    spin_unlock_irqrestore(&g_ep0_lock[hc], publish_flags);
    if (!published) {
        if (setup->Length) xhci_transfer_finish(hc, &transfer, false);
        return 0;
    }
    int timeout = 3000;
    while (timeout-- > 0 && xhci_enumeration_allowed(hc))
    {
        timer_sleep(1);

        control_poll_events(hc);

        irq_flags_t flags = spin_lock_irqsave(&g_ep0_lock[hc]);
        usb_ep0_phase_t phase = g_ep0_owner[hc].phase;
        uint8_t result = g_ep0_owner[hc].result;
        bool short_data = g_ep0_owner[hc].short_data;
        spin_unlock_irqrestore(&g_ep0_lock[hc], flags);
        if (phase == USB_EP0_REJECTED) {
            xhci_reject_port_status(hc, slot_id, &transfer, setup->Index, first, cycle);
            return 0;
        }
        if (phase == USB_EP0_COMPLETE || phase == USB_EP0_QUARANTINED) {
            if (setup->Length) xhci_transfer_finish(hc, &transfer, phase == USB_EP0_COMPLETE);
            flags = spin_lock_irqsave(&g_ep0_lock[hc]);
            bool retired = usb_ep0_retire(&g_ep0_owner[hc]);
            spin_unlock_irqrestore(&g_ep0_lock[hc], flags);
            if (retired) return !short_data;
            console_write_debug("[USB] Control transfer retained. CC=");
            console_print_dec_debug(result);
            console_write_debug("\n");
            return 0;
        }
    }
    irq_flags_t flags = spin_lock_irqsave(&g_ep0_lock[hc]);
    /* Resolve a completion racing the deadline while retaining exclusive lane ownership. */
    bool completed = g_ep0_owner[hc].phase == USB_EP0_COMPLETE;
    bool short_data = g_ep0_owner[hc].short_data;
    if (g_ep0_owner[hc].phase == USB_EP0_REJECTED) {
        spin_unlock_irqrestore(&g_ep0_lock[hc], flags);
        xhci_reject_port_status(hc, slot_id, &transfer, setup->Index, first, cycle);
        return 0;
    }
    if (!completed) usb_ep0_timeout(&g_ep0_owner[hc]);
    spin_unlock_irqrestore(&g_ep0_lock[hc], flags);
    if (setup->Length) xhci_transfer_finish(hc, &transfer, completed);
    if (completed) {
        flags = spin_lock_irqsave(&g_ep0_lock[hc]);
        bool retired = usb_ep0_retire(&g_ep0_owner[hc]);
        spin_unlock_irqrestore(&g_ep0_lock[hc], flags); return retired && !short_data;
    }
    console_write_debug("[USB] Control Transfer Timeout (storage and lane retained).\n");
    return 0;
}

int xhci_configure_device_with_context(unsigned hc, int port_id, int speed_id, usb_device_context_t *ctx)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return 0;

    if (ctx == NULL)
    {
        return xhci_configure_device(hc, port_id, speed_id);
    }

    if (!xhci_driver[hc].dcbaa || port_id < 0 || port_id >= xhci_driver[hc].max_ports ||
        !usb_hub_context_current(hc, ctx) || port_id + 1 != ctx->root_port || speed_id != ctx->speed) return 0;
    if (xhci_send_command_wait(hc, TRB_TYPE_NOOP, 0, 0) == 0)
        return 0;

    uint8_t slot_id = xhci_send_command_wait(hc, TRB_TYPE_ENABLE_SLOT, 0, 0);
    if (!slot_id || slot_id >= 64 || slot_id > xhci_driver[hc].max_slots)
        return 0;

    irq_flags_t lifecycle_flags = spin_lock_irqsave(&g_ep0_lock[hc]);
    if (xhci_driver[hc].slot_lifecycle[slot_id] &&
        xhci_driver[hc].slot_retiring[slot_id] != XHCI_SLOT_DISABLED) {
        spin_unlock_irqrestore(&g_ep0_lock[hc], lifecycle_flags);
        return 0;
    }
    slot_pages[hc][slot_id].configuring = true;
    slot_pages[hc][slot_id].disconnected = false;
    xhci_driver[hc].slot_retiring[slot_id] = XHCI_SLOT_ACTIVE;
    bool exhausted = xhci_driver[hc].slot_lifecycle[slot_id] == UINT64_MAX;
    if (!exhausted) ++xhci_driver[hc].slot_lifecycle[slot_id];
    spin_unlock_irqrestore(&g_ep0_lock[hc], lifecycle_flags);
    if (exhausted || !usb_hub_context_current(hc, ctx)) goto disable_unpublished;

    console_write_debug(" [XHCI] Device (via hub) at Slot ");
    console_print_dec_debug(slot_id);
    console_write_debug("\n");

    ctx->slot_id = slot_id;

    uint32_t hcc1 = xhci_driver[hc].cap_regs->HccParams1;
    uint32_t ctx_size = ((hcc1 >> 2) & 1) ? 64 : 32;

    uint64_t out_bytes = ctx_size * 32;
    if (out_bytes < 4096)
        out_bytes = 4096;
    void *dev_ctx = xhci_slot_page(hc, slot_id, SLOT_DEVICE_CONTEXT);
    if (!dev_ctx) goto disable_unpublished;
    uint64_t dev_phys = xhci_dma_address(hc, (const void *)dev_ctx, out_bytes);
    memset(dev_ctx, 0, out_bytes);
    xhci_driver[hc].dcbaa[slot_id] = dev_phys;
    __asm__ volatile("mfence" ::: "memory");

    uint64_t in_bytes = ctx_size * 33;
    if (in_bytes < 4096)
        in_bytes = 4096;
    void *input_ctx = xhci_slot_page(hc, slot_id, SLOT_ADDRESS_CONTEXT);
    if (!input_ctx) goto disable_unpublished;
    uint64_t inp_phys = xhci_dma_address(hc, (const void *)input_ctx, 4096);
    memset(input_ctx, 0, in_bytes);

    uint32_t *icc_add = (uint32_t *)((uint8_t *)input_ctx + 4);
    *icc_add = (1u << 0) | (1u << 1);

    uint32_t *slot_dw = (uint32_t *)((uint8_t *)input_ctx + ctx_size);

    slot_dw[0] = ((1u & 0x1Fu) << 27) |
                 (((uint32_t)speed_id & 0xFu) << 20) |
                 (ctx->route_string & 0xFFFFF);

    slot_dw[1] = ((uint32_t)ctx->root_port << 16);

    if (ctx->tt_hub_slot_id != 0)
    {
        slot_dw[2] = ((uint32_t)ctx->tt_hub_slot_id) |
                     ((uint32_t)ctx->tt_port_num << 8);

        console_write_debug("[XHCI] TT configured: hub_slot=");
        console_print_dec_debug(ctx->tt_hub_slot_id);
        console_write_debug(" port=");
        console_print_dec_debug(ctx->tt_port_num);
        console_write_debug("\n");
    }

    uint32_t *ep0_dw = (uint32_t *)((uint8_t *)input_ctx + (ctx_size * 2));

    void *tr_ring = xhci_slot_page(hc, slot_id, SLOT_CONTROL_RING);
    if (!tr_ring) goto disable_unpublished;
    uint64_t tr_phys = xhci_dma_address(hc, (const void *)tr_ring, 4096);
    memset(tr_ring, 0, 4096);

    xhci_trb_t *ring = (xhci_trb_t *)tr_ring;
    ring[255].Parameter = tr_phys;
    ring[255].Status = 0;
    xhci_dma_write_barrier();
    ring[255].Control = (TRB_TYPE_LINK << 10) | (1 << 1) | 1;

    uint16_t initial_mps;
    switch (speed_id)
    {
    case 1:
        initial_mps = 8;
        break;
    case 2:
        initial_mps = 8;
        break;
    case 3:
        initial_mps = 64;
        break;
    case 4:
        initial_mps = 512;
        break;
    case 5:
        initial_mps = 512;
        break;
    default:
        initial_mps = 8;
        break;
    }

    ep0_dw[1] = (initial_mps << 16) | (4u << 3) | (3u << 1);
    ep0_dw[2] = (uint32_t)tr_phys | 1u;
    ep0_dw[3] = (uint32_t)(tr_phys >> 32);
    ep0_dw[4] = 8;

    __asm__ volatile("mfence" ::: "memory");

    if (speed_id <= 3)
        timer_sleep(20);

    uint8_t res = xhci_send_command_wait(hc, TRB_TYPE_ADDRESS_DEVICE, inp_phys, (slot_id << 24));
    if (res != slot_id)
    {
        console_write_debug("-> Address Device Failed.\n");
        goto disable_unpublished;
    }

    xhci_driver[hc].slot_ep0_rings[slot_id] = (xhci_trb_t *)tr_ring;
    xhci_driver[hc].slot_ep0_enqueue[slot_id] = 0;
    xhci_driver[hc].slot_ep0_cycle[slot_id] = 1;

    if (!usb_hub_context_current(hc, ctx)) goto disable_unpublished;
    xhci_driver[hc].slot_speed[slot_id] = speed_id;
    xhci_driver[hc].slot_tt_hub[slot_id] = ctx->tt_hub_slot_id;
    xhci_driver[hc].slot_tt_port[slot_id] = ctx->tt_port_num;

    if (speed_id < 3)
    {
        usb_device_descriptor_t desc_short;
        if (xhci_get_descriptor_device(hc, slot_id, &desc_short, 8))
        {
            int real_mps = desc_short.MaxPacketSize0;
            if (real_mps > 0 && real_mps != initial_mps)
            {
                xhci_evaluate_context(hc, slot_id, (uint16_t)real_mps, port_id, speed_id);
            }
        }
    }

    usb_device_descriptor_t desc;
    if (!xhci_get_descriptor_device(hc, slot_id, &desc, 18))
    {
        console_write_debug(" -> Device Descriptor Failed.\n");
        goto disable_unpublished;
    }

    xhci_driver[hc].slot_descriptor[slot_id] = desc;
    console_write_debug(" (VID=");
    console_print_hex_debug(desc.VendorID);
    console_write_debug(" PID=");
    console_print_hex_debug(desc.ProductID);
    console_write_debug(" Class=");
    console_print_hex_debug(desc.DeviceClass);
    console_write_debug(")\n");

    if (desc.DeviceClass == USB_CLASS_HUB)
    {
        console_set_color_debug(CONSOLE_COLOR_YELLOW, CONSOLE_COLOR_BLACK);
        console_write_debug("[XHCI] USB HUB detected! Enumerating...\n");
        console_set_color_debug(CONSOLE_COLOR_WHITE, CONSOLE_COLOR_BLACK);

        int is_usb3 = (desc.DeviceProtocol >= 3) || (speed_id >= 4);

        int hub_result = usb_hub_enumerate(hc,
            slot_id,
            ctx->root_port,
            ctx->route_string,
            ctx->hub_depth,
            ctx->parent_hub_slot,
            ctx->port_on_parent,
            is_usb3);

        if (hub_result >= 0 && usb_hub_context_current(hc, ctx)) return xhci_slot_setup_finish(hc, slot_id, slot_id);
        goto disable_unpublished;
    }

    uint16_t conf_len = 0;
    void *conf_buf = xhci_get_config_descriptor(hc, slot_id, &conf_len);

    if (conf_buf)
    {
        usb_device_info_t info;
        memset(&info, 0, sizeof(info));
        xhci_parse_config(conf_buf, conf_len, &info);
        kfree(conf_buf);
        if (!usb_hub_context_current(hc, ctx)) goto disable_unpublished;

        if (info.found)
        {
            console_set_color_debug(CONSOLE_COLOR_GREEN, CONSOLE_COLOR_BLACK);
            console_write_debug(" -> KEYBOARD DETECTED (via Hub).\n");
            console_set_color_debug(CONSOLE_COLOR_WHITE, CONSOLE_COLOR_BLACK);

            if (xhci_set_configuration(hc, slot_id, info.config_value))
            {
                console_write_debug("[XHCI][KBD] Using parsed endpoint: IF=");
                console_print_dec_debug(info.interface_num);
                console_write_debug(" EP=0x");
                console_print_hex_debug(info.endpoint_addr);
                console_write_debug(" MPS=");
                console_print_dec_debug(info.endpoint_mps);
                console_write_debug(" INT=");
                console_print_dec_debug(info.endpoint_interval);
                console_write_debug("\n");

                xhci_set_protocol(hc, slot_id, info.interface_num, 0);
                xhci_set_idle(hc, slot_id, info.interface_num, 0, 0);

                int result = xhci_configure_endpoint_irq(hc,
                    slot_id,
                    port_id,
                    speed_id,
                    info.endpoint_addr,
                    info.endpoint_mps,
                    info.endpoint_interval);

                if (result == 0)
                {
                    if (!usb_hub_context_current(hc, ctx)) goto disable_unpublished;
                    console_write_debug("[XHCI] Endpoint configured successfully!\n");

                    if (!xhci_start_keyboard(hc, slot_id)) goto disable_unpublished;

                    console_set_color_debug(CONSOLE_COLOR_GREEN, CONSOLE_COLOR_BLACK);
                    if (!usb_hub_context_current(hc, ctx)) goto disable_unpublished;
                    console_write_debug("[XHCI] Keyboard ready (via Hub)!\n");
                    console_set_color_debug(CONSOLE_COLOR_WHITE, CONSOLE_COLOR_BLACK);
                    return xhci_slot_setup_finish(hc, slot_id, slot_id);
                }
            }
        }
        else
        {
            console_write_debug(" -> Not a boot keyboard.\n");
            if (info.descriptor_valid && !info.keyboard_interface && usb_hub_context_current(hc, ctx))
            {
                console_write_debug("[USB][ATTACHED] driver=unsupported state=addressed\n");
                return xhci_slot_setup_finish(hc, slot_id, slot_id);
            }
        }
    }

disable_unpublished:
    (void)xhci_slot_setup_finish(hc, slot_id, 0);
    /* The parent hub publishes its child only after a successful return. */
    (void)xhci_disable_slot(hc, slot_id);
    ctx->slot_id = 0;
    return 0;
}

static void xhci_diag_latency_on(unsigned hc)
{
    if (!controller_enter(hc)) return;
    if (!xhci_interrupt_state_ready_on(hc)) {
        controller_leave(hc);
        return;
    }
    console_write_debug("\n========== XHCI LATENCY DIAGNOSTIC ==========\n");

    uint32_t usbsts = xhci_read32(XHCI_OP_REG(UsbSts));
    uint32_t usbcmd = xhci_read32(XHCI_OP_REG(UsbCmd));

    console_write_debug("UsbCmd = 0x");
    console_print_hex_debug(usbcmd);
    console_write_debug(" (RS=");
    console_print_dec_debug((usbcmd >> 0) & 1);
    console_write_debug(" INTE=");
    console_print_dec_debug((usbcmd >> 2) & 1);
    console_write_debug(")\n");

    console_write_debug("UsbSts = 0x");
    console_print_hex_debug(usbsts);
    console_write_debug(" (HCH=");
    console_print_dec_debug((usbsts >> 0) & 1);
    console_write_debug(" EINT=");
    console_print_dec_debug((usbsts >> 3) & 1);
    console_write_debug(")\n");

    volatile xhci_interrupter_regs_t *intr = &xhci_driver[hc].run_regs->Interrupters[0];

    console_write_debug("IMAN  = 0x");
    console_print_hex_debug(intr->Iman);
    console_write_debug(" (IP=");
    console_print_dec_debug((intr->Iman >> 0) & 1);
    console_write_debug(" IE=");
    console_print_dec_debug((intr->Iman >> 1) & 1);
    console_write_debug(")\n");

    console_write_debug("IMOD  = 0x");
    console_print_hex_debug(intr->Imod);
    if (intr->Imod != 0)
    {
        console_write_debug(" !!! IMOD should be 0 for minimum latency !!!\n");
    }
    else
    {
        console_write_debug(" (OK)\n");
    }

    console_write_debug("\n--- Event Processing Stats ---\n");
    console_write_debug("ISR count:        ");
    console_print_dec_debug(xhci_dbg_isr_count[hc]);
    console_write_debug("\n");
    console_write_debug("Total events:     ");
    console_print_dec_debug(xhci_total_events_processed[hc]);
    console_write_debug("\n");
    console_write_debug("Total kbd events: ");
    console_print_dec_debug(xhci_total_kbd_events[hc]);
    console_write_debug("\n");

    static uint64_t last_diag_isr[XHCI_CONTROLLER_LIMIT];
    static uint64_t last_diag_kbd[XHCI_CONTROLLER_LIMIT];
    static uint64_t last_diag_ms[XHCI_CONTROLLER_LIMIT];

    uint64_t now = timer_get_uptime_ms();
    if (last_diag_ms[hc] > 0 && (now - last_diag_ms[hc]) > 0)
    {
        uint64_t delta_ms = now - last_diag_ms[hc];
        uint64_t delta_isr = xhci_dbg_isr_count[hc] - last_diag_isr[hc];
        uint64_t delta_kbd = xhci_total_kbd_events[hc] - last_diag_kbd[hc];

        uint64_t isr_per_sec = (delta_isr * 1000) / delta_ms;
        uint64_t kbd_per_sec = (delta_kbd * 1000) / delta_ms;

        console_write_debug("ISR/sec (recent): ");
        console_print_dec_debug(isr_per_sec);
        console_write_debug("\n");

        console_write_debug("KBD/sec (recent): ");
        console_print_dec_debug(kbd_per_sec);
        console_write_debug("\n");

        if (isr_per_sec < 50 && xhci_total_kbd_events[hc] > 0)
        {
            console_write_debug("!!! WARNING: Low ISR rate - MSI may not be working!\n");
        }
    }

    last_diag_isr[hc] = xhci_dbg_isr_count[hc];
    last_diag_kbd[hc] = xhci_total_kbd_events[hc];
    last_diag_ms[hc] = now;

    console_write_debug("\n--- Keyboard Slots ---\n");
    for (int slot = 1; slot < 16; slot++)
    {
        if (xhci_driver[hc].slot_kbd_dci[slot] == 0)
            continue;

        console_write_debug("Slot ");
        console_print_dec_debug(slot);
        console_write_debug(": DCI=");
        console_print_dec_debug(xhci_driver[hc].slot_kbd_dci[slot]);
        console_write_debug(" enq=");
        console_print_dec_debug(xhci_driver[hc].slot_kbd_enqueue[slot]);
        console_write_debug(" cyc=");
        console_print_dec_debug(xhci_driver[hc].slot_kbd_cycle[slot]);
        console_write_debug(" pending=");
        console_print_dec_debug(xhci_driver[hc].slot_kbd_pending[slot]);
        console_write_debug("\n");
    }

    console_write_debug("\n--- Event Ring ---\n");
    console_write_debug("Dequeue idx: ");
    console_print_dec_debug(xhci_driver[hc].event_ring_dequeue_idx);
    console_write_debug(" / ");
    console_print_dec_debug(xhci_driver[hc].event_ring_size);
    console_write_debug("\n");
    console_write_debug("Cycle bit:   ");
    console_print_dec_debug(xhci_driver[hc].event_ring_cycle_bit);
    console_write_debug("\n");

    uint64_t erdp = intr->Erdp;
    console_write_debug("ERDP = 0x");
    console_print_hex_debug((uint32_t)(erdp >> 32));
    console_print_hex_debug((uint32_t)(erdp & 0xFFFFFFFF));
    console_write_debug("\n");

    volatile xhci_trb_t *evt = &xhci_driver[hc].event_ring[xhci_driver[hc].event_ring_dequeue_idx];
    __asm__ volatile("mfence" ::: "memory");

    uint8_t evt_cycle = evt->Control & 1;
    uint32_t evt_type = (evt->Control >> 10) & 0x3F;

    console_write_debug("Next event: cycle=");
    console_print_dec_debug(evt_cycle);
    console_write_debug(" type=");
    console_print_dec_debug(evt_type);

    if (evt_cycle == xhci_driver[hc].event_ring_cycle_bit)
    {
        console_write_debug(" [PENDING!]\n");
    }
    else
    {
        console_write_debug(" [none]\n");
    }

    console_write_debug("==========================================\n");
    controller_leave(hc);
}

/* Indices are immutable PCI reservations. A refused reservation may leave
 * a hole. A failure must not short-circuit service of later controllers. */
bool xhci_release_services(void)
{
    bool retry[XHCI_CONTROLLER_LIMIT];
    bool ok = true;
    for (unsigned hc = 0; hc < XHCI_CONTROLLER_LIMIT; ++hc)
        retry[hc] = !xhci_release_services_on(hc, false);
    for (unsigned hc = 0; hc < XHCI_CONTROLLER_LIMIT; ++hc)
        if (retry[hc] && !xhci_release_services_on(hc, true)) ok = false;
    return ok;
}

bool xhci_stop(void)
{
    bool ok = true;
    for (unsigned hc = 0; hc < XHCI_CONTROLLER_LIMIT; ++hc)
        if (!xhci_stop_on(hc)) ok = false;
    return ok;
}

bool xhci_power_stop(void)
{
    for (unsigned hc = 0; hc < XHCI_CONTROLLER_LIMIT; ++hc) {
        if (xhci_power_stop_on(hc)) continue;
        while (hc) {
            if (!xhci_power_restore_on(--hc))
                serial_write_all("[USB_POWER] partial rollback failed\n");
        }
        return false;
    }
    return true;
}

bool xhci_power_restore(void)
{
    bool ok = true;
    for (unsigned i = XHCI_CONTROLLER_LIMIT; i; --i)
        if (!xhci_power_restore_on(i - 1)) ok = false;
    return ok;
}

void xhci_report_state(xhci_report_mode_t mode)
{
    for (unsigned hc = 0; hc < XHCI_CONTROLLER_LIMIT; ++hc)
        xhci_report_state_on(hc, mode);
}

bool xhci_interrupt_state_ready(void)
{
    for (unsigned hc = 0; hc < XHCI_CONTROLLER_LIMIT; ++hc)
        if (xhci_interrupt_state_ready_on(hc)) return true;
    return false;
}

void xhci_diag_latency(void)
{
    for (unsigned hc = 0; hc < XHCI_CONTROLLER_LIMIT; ++hc)
        if (xhci_interrupt_state_ready_on(hc)) xhci_diag_latency_on(hc);
}

void xhci_poll_events(void)
{
    for (unsigned hc = 0; hc < XHCI_CONTROLLER_LIMIT; ++hc)
        if (xhci_interrupt_state_ready_on(hc)) xhci_poll_events_on(hc);
}

void xhci_kbd_repeat_poll(void)
{
    for (unsigned hc = 0; hc < XHCI_CONTROLLER_LIMIT; ++hc)
        if (xhci_interrupt_state_ready_on(hc)) xhci_kbd_repeat_poll_on(hc);
}
