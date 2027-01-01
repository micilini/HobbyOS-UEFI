#ifdef HOBBYOS_INPUT_TIMING
#include "../core/input_timing.h"
#endif
#include "keyboard.h"
#include "ps2.h"
#include "../core/interrupt_vectors.h"
#include "../core/io.h"
#include "../core/input_queue.h"
#include "../core/input_router.h"
#include "../core/scheduler.h"
#include "../graphics/console.h"
#include "serial.h"

#define USB_KBD_FIFO_SIZE 512

static input_queue_entry_t g_keyboard_storage[USB_KBD_FIFO_SIZE];
static input_queue_t g_keyboard_queue;

static void kbd_trace_char_event(const char *stage, uint8_t raw, uint8_t ascii, uint8_t is_special)
{
    if (!(input_debug_get_trace_flags() & INPUT_TRACE_KEYBOARD))
        return;
    serial_write_all("[INPUT-TRACE][KBD]");
    serial_write_all(stage ? stage : "");
    serial_write_all(" raw=0x");
    serial_write_hex64_all((uint64_t)raw);

    serial_write_all(" type=");
    serial_write_all(is_special ? "SPECIAL" : "CHAR");

    serial_write_all(" val=");
    if (!is_special)
    {
        if (ascii == '\n')
            serial_write_all("<ENTER>");
        else if (ascii == '\r')
            serial_write_all("<CR>");
        else if (ascii == '\b')
            serial_write_all("<BKSP>");
        else if (ascii == '\t')
            serial_write_all("<TAB>");
        else if (ascii == 27)
            serial_write_all("<ESC>");
        else if (ascii < 32 || ascii > 126)
        {
            serial_write_all("0x");
            serial_write_hex64_all((uint64_t)ascii);
        }
        else
        {
            serial_putc_all('\'');
            serial_putc_all((char)ascii);
            serial_putc_all('\'');
        }
    }
    else
    {
        serial_write_all("0x");
        serial_write_hex64_all((uint64_t)ascii);
    }

    serial_write_all("\n");
}

void input_thread_entry(void *arg)
{
    (void)arg;
    console_write_debug("[INPUT] Input Thread Started (Waiting for keys).\n");

    while (1)
    {
        input_event_t event;
        input_queue_pop_result_t result = input_queue_wait_pop(&g_keyboard_queue,
                                                               &event);
        if (result == INPUT_QUEUE_POP_CANCELLED)
            task_cancel_point();
        if (result != INPUT_QUEUE_POP_OK)
            continue;
        input_router_dispatch_event(event);
        while (input_queue_try_pop(&g_keyboard_queue, &event) == INPUT_QUEUE_POP_OK)
            input_router_dispatch_event(event);
    }
}

uint32_t keyboard_usb_fifo_drops(void)
{
    input_queue_stats_t stats;
    return input_queue_snapshot(&g_keyboard_queue, &stats)
               ? (uint32_t)stats.drops : 0;
}

bool keyboard_input_queue_snapshot(input_queue_stats_t *out)
{
    return input_queue_snapshot(&g_keyboard_queue, out);
}

bool keyboard_input_queue_validate(input_queue_validation_t *out)
{
    return input_queue_validate(&g_keyboard_queue, out);
}

bool keyboard_test_enqueue_event(input_event_t event)
{
    return input_queue_push(&g_keyboard_queue, event, 1,
                            INPUT_DEST_KEYBOARD_FIFO, NULL) == INPUT_QUEUE_PUSH_OK;
}

enum {
    HID_CAPS_LOCK = 0x39,
    HID_SHIFT = (1u << 1) | (1u << 5),
    REPEAT_DELAY_MS = 500,
    REPEAT_RATE_MS = 30,
    USB_SLOTS = 64
};

/* One layout, indexed by HID keyboard usage. Set 1 is normalized at the
 * PS/2 boundary. Explicit indices keep the navigation block independent of
 * how many printable keys or holes precede it. */
static const uint8_t layout[128][2] = {
    [0x04] = {'a','A'}, {'b','B'}, {'c','C'}, {'d','D'}, {'e','E'}, {'f','F'},
             {'g','G'}, {'h','H'}, {'i','I'}, {'j','J'}, {'k','K'}, {'l','L'},
             {'m','M'}, {'n','N'}, {'o','O'}, {'p','P'}, {'q','Q'}, {'r','R'},
             {'s','S'}, {'t','T'}, {'u','U'}, {'v','V'}, {'w','W'}, {'x','X'},
             {'y','Y'}, {'z','Z'},
    [0x1e] = {'1','!'}, {'2','@'}, {'3','#'}, {'4','$'}, {'5','%'}, {'6','^'},
             {'7','&'}, {'8','*'}, {'9','('}, {'0',')'},
    [0x28] = {'\n','\n'}, {27,27}, {'\b','\b'}, {'\t','\t'}, {' ',' '},
             {'-','_'}, {'=','+'}, {'[','{'}, {']','}'}, {'\\','|'}, {'#','~'},
             {';',':'}, {'\'','"'}, {'`','~'}, {',','<'}, {'.','>'}, {'/','?'},
    [0x4a] = {KEY_SPECIAL_HOME, KEY_SPECIAL_HOME},
    [0x4b] = {KEY_SPECIAL_PAGE_UP, KEY_SPECIAL_PAGE_UP},
    [0x4d] = {KEY_SPECIAL_END, KEY_SPECIAL_END},
    [0x4e] = {KEY_SPECIAL_PAGE_DOWN, KEY_SPECIAL_PAGE_DOWN},
    [0x4f] = {KEY_SPECIAL_RIGHT, KEY_SPECIAL_RIGHT},
    [0x50] = {KEY_SPECIAL_LEFT, KEY_SPECIAL_LEFT},
    [0x51] = {KEY_SPECIAL_DOWN, KEY_SPECIAL_DOWN},
    [0x52] = {KEY_SPECIAL_UP, KEY_SPECIAL_UP},
    [0x54] = {'/','/'},
    [0x58] = {'\n','\n'}
};

typedef struct {
    uint64_t generation, last_generation;
    keyboard_pressed_t pressed;
    bool caps_lock, caps_held;
} usb_keyboard_t;

static usb_keyboard_t g_usb_keys[XHCI_CONTROLLER_LIMIT][USB_SLOTS];
static spinlock_t g_usb_lock[XHCI_CONTROLLER_LIMIT] = {
    [0 ... XHCI_CONTROLLER_LIMIT - 1] = SPINLOCK_INITIALIZER(LOCK_CLASS_KEYBOARD_STATE)
};
static uint64_t g_repeat_mask[XHCI_CONTROLLER_LIMIT];

/* IRQ1 owns this single physical channel. Make/break pairs track both sides
 * of each modifier. Non-modifier usages in the Set 1 table are below 128. */
typedef struct {
    uint64_t down[2];
    uint8_t modifiers, pause_index;
    bool caps_lock, extended;
} ps2_keyboard_t;
static ps2_keyboard_t g_ps2;

static keyboard_diagnostics_t g_keyboard_stats;
#define COUNT(name) ((void)__atomic_fetch_add(&g_keyboard_stats.name, 1, __ATOMIC_RELAXED))

/* Independent monotonic counters, sampled without delaying either transport. */
bool keyboard_diagnostics_snapshot(keyboard_diagnostics_t *out)
{
    if (!out) return false;
#define READ(name) out->name = __atomic_load_n(&g_keyboard_stats.name, __ATOMIC_RELAXED)
    READ(usb_attaches);
    READ(usb_detaches);
    READ(usb_reports);
    READ(usb_invalid);
    READ(usb_stale);
    READ(usb_events);
    READ(usb_repeats);
    READ(usb_drops);
    READ(ps2_bytes);
    READ(ps2_invalid);
    READ(ps2_events);
    READ(ps2_repeats);
    READ(ps2_drops);
#undef READ
    return true;
}

void keyboard_init(void)
{
    /* Bootstrap, before IRQ routes and USB discovery. Slot identities are
     * never recycled by a controller restart. */
    input_queue_init(&g_keyboard_queue, g_keyboard_storage,
                     USB_KBD_FIFO_SIZE, "keyboard-fifo");
    g_ps2 = (ps2_keyboard_t){0};
}

static bool translate(input_event_t *event, uint8_t usage, bool caps_lock)
{
    if (usage >= 128) return false;
    bool shifted = (event->modifiers & HID_SHIFT) != 0;
    if (usage >= 0x04 && usage <= 0x1d) shifted ^= caps_lock;
    uint8_t value = layout[usage][shifted];
    if (!value) return false;
    event->value = value;
    event->type = value >= KEY_SPECIAL_LEFT && value <= KEY_SPECIAL_END
                  ? INPUT_EVENT_SPECIAL : INPUT_EVENT_CHAR;
    event->usage = usage;
    return true;
}

static void emit(input_event_t event)
{
    bool usb = event.source == INPUT_SOURCE_USB;
    kbd_trace_char_event(usb ? " usb->fifo" : " ps2->fifo", event.usage,
                         event.value, event.type == INPUT_EVENT_SPECIAL);
    bool ok = input_queue_push(&g_keyboard_queue, event, 1,
                               INPUT_DEST_KEYBOARD_FIFO, NULL) == INPUT_QUEUE_PUSH_OK;
    if (usb) {
        if (!ok) { COUNT(usb_drops); return; }
        COUNT(usb_events);
        if (event.repeated) COUNT(usb_repeats);
    } else {
        if (!ok) { COUNT(ps2_drops); return; }
        COUNT(ps2_events);
        if (event.repeated) COUNT(ps2_repeats);
    }
}

static bool valid_slot(unsigned hc, uint8_t slot)
{
    return hc < XHCI_CONTROLLER_LIMIT && slot && slot < USB_SLOTS;
}

static bool current(const usb_keyboard_t *kbd, uint64_t generation)
{
    return generation && __atomic_load_n(&kbd->generation, __ATOMIC_ACQUIRE) == generation;
}

/* A bounded observation of bindings, independent of the event FIFO.
 * Connections may change while the terminal is printing the result. */
unsigned keyboard_usb_connected(void)
{
    unsigned count = 0;
    for (unsigned hc = 0; hc < XHCI_CONTROLLER_LIMIT; ++hc)
        for (unsigned slot = 1; slot < USB_SLOTS; ++slot)
            count += __atomic_load_n(&g_usb_keys[hc][slot].generation, __ATOMIC_ACQUIRE) != 0;
    return count;
}

bool keyboard_source_current(input_event_t event)
{
    if (event.source == INPUT_SOURCE_SYNTHETIC) return true;
    if (event.source == INPUT_SOURCE_PS2)
        return !event.controller && !event.slot && event.generation == 1;
    return event.source == INPUT_SOURCE_USB && valid_slot(event.controller, event.slot) &&
           current(&g_usb_keys[event.controller][event.slot], event.generation);
}

uint64_t keyboard_usb_attach(unsigned hc, uint8_t slot)
{
    if (!valid_slot(hc, slot) || !g_keyboard_queue.storage) return 0;
    usb_keyboard_t *kbd = &g_usb_keys[hc][slot];
    irq_flags_t flags = spin_lock_irqsave(&g_usb_lock[hc]);
    uint64_t generation = 0;
    if (!__atomic_load_n(&kbd->generation, __ATOMIC_RELAXED) &&
        kbd->last_generation != UINT64_MAX) {
        generation = ++kbd->last_generation;
        __atomic_store_n(&kbd->generation, generation, __ATOMIC_RELEASE);
        COUNT(usb_attaches);
    }
    spin_unlock_irqrestore(&g_usb_lock[hc], flags);
    return generation;
}

static void cancel_repeat(unsigned hc, uint8_t slot, keyboard_pressed_t *p)
{
    if (!p->repeat_active) return;
    p->repeat_active = p->repeat_key = p->repeat_modifiers = 0;
    p->repeat_next_ms = 0;
    __atomic_fetch_and(&g_repeat_mask[hc], ~(UINT64_C(1) << slot), __ATOMIC_RELEASE);
}

bool keyboard_usb_detach(unsigned hc, uint8_t slot, uint64_t generation)
{
    if (!valid_slot(hc, slot)) return false;
    usb_keyboard_t *kbd = &g_usb_keys[hc][slot];
    irq_flags_t flags = spin_lock_irqsave(&g_usb_lock[hc]);
    bool ok = current(kbd, generation);
    if (ok) {
        __atomic_store_n(&kbd->generation, 0, __ATOMIC_RELEASE);
        cancel_repeat(hc, slot, &kbd->pressed);
        kbd->pressed = (keyboard_pressed_t){0};
        kbd->caps_lock = kbd->caps_held = false;
        COUNT(usb_detaches);
    }
    spin_unlock_irqrestore(&g_usb_lock[hc], flags);
    return ok;
}

bool keyboard_usb_pressed(unsigned hc, uint8_t slot, uint64_t generation,
                          keyboard_pressed_t *out)
{
    if (!valid_slot(hc, slot) || !out) return false;
    usb_keyboard_t *kbd = &g_usb_keys[hc][slot];
    irq_flags_t flags = spin_lock_irqsave(&g_usb_lock[hc]);
    bool ok = current(kbd, generation);
    if (ok) *out = kbd->pressed;
    spin_unlock_irqrestore(&g_usb_lock[hc], flags);
    return ok;
}

static bool contains(const uint8_t keys[6], uint8_t usage)
{
    for (unsigned i = 0; i < 6; ++i)
        if (keys[i] == usage) return true;
    return false;
}

/* A boot report is a set of held keys. ErrorRollOver, POSTFail and
 * ErrorUndefined invalidate the entire set, including any plausible prefix. */
static bool decode_report(const uint8_t report[8], uint8_t keys[6])
{
    if (!report || report[1]) return false;
    for (unsigned i = 0; i < 6; ++i) {
        uint8_t key = report[i + 2];
        if (!key) continue;
        if (key <= 3 || (key >= 0xe0 && key <= 0xe7)) return false;
        if (!contains(keys, key)) keys[i] = key;
    }
    return true;
}

bool keyboard_usb_report(unsigned hc, uint8_t slot, uint64_t generation,
                         const uint8_t report[8], uint64_t now_ms)
{
    if (!valid_slot(hc, slot)) return false;
    usb_keyboard_t *kbd = &g_usb_keys[hc][slot];
    keyboard_pressed_t *p = &kbd->pressed;
#ifdef HOBBYOS_INPUT_TIMING
    input_stamp_t report_start = input_timing_now();
#endif
    input_event_t events[6];
    unsigned count = 0;
    uint8_t keys[6] = {0};
    irq_flags_t flags = spin_lock_irqsave(&g_usb_lock[hc]);
    if (!current(kbd, generation)) {
        COUNT(usb_stale);
        spin_unlock_irqrestore(&g_usb_lock[hc], flags);
        return false;
    }
    if (!decode_report(report, keys)) {
        /* Lost releases must not keep a key repeating. A bad report is
         * also insufficient evidence of a new Caps Lock press. */
        cancel_repeat(hc, slot, p);
        *p = (keyboard_pressed_t){0};
        COUNT(usb_invalid);
        spin_unlock_irqrestore(&g_usb_lock[hc], flags);
        return false;
    }

    COUNT(usb_reports);
    bool caps = contains(keys, HID_CAPS_LOCK);
    if (caps && !kbd->caps_held) kbd->caps_lock = !kbd->caps_lock;
    kbd->caps_held = caps;
    p->modifiers = report[0];
    if (p->repeat_active && !contains(keys, p->repeat_key))
        cancel_repeat(hc, slot, p);

    for (unsigned i = 0; i < 6; ++i) {
        uint8_t key = keys[i];
        if (!key || contains(p->keys, key)) continue;
        input_event_t event = {.source = INPUT_SOURCE_USB, .controller = hc,
                               .slot = slot, .generation = generation, .modifiers = p->modifiers};
        if (!translate(&event, key, kbd->caps_lock)) continue;
#ifdef HOBBYOS_INPUT_TIMING
        input_timing_key(&event, report_start, (input_stamp_t){0});
#endif
        events[count++] = event;
        if (now_ms > UINT64_MAX - REPEAT_DELAY_MS) {
            cancel_repeat(hc, slot, p);
            continue;
        }
        p->repeat_key = key;
        p->repeat_next_ms = now_ms + REPEAT_DELAY_MS;
        if (!p->repeat_active) {
            p->repeat_active = 1;
            __atomic_fetch_or(&g_repeat_mask[hc], UINT64_C(1) << slot, __ATOMIC_RELEASE);
        }
    }
    for (unsigned i = 0; i < 6; ++i) p->keys[i] = keys[i];
    if (p->repeat_active) p->repeat_modifiers = p->modifiers;
    spin_unlock_irqrestore(&g_usb_lock[hc], flags);

    /* The event-ring owner orders reports with repeat. A concurrent detach
     * invalidates in-transit records without nesting the FIFO under our lock. */
    for (unsigned i = 0; i < count; ++i) emit(events[i]);
    return true;
}

void keyboard_usb_repeat(unsigned hc, uint64_t now_ms)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return;
    uint64_t mask = __atomic_load_n(&g_repeat_mask[hc], __ATOMIC_ACQUIRE);
    while (mask) {
        uint8_t slot = __builtin_ctzll(mask);
        mask &= mask - 1;
        usb_keyboard_t *kbd = &g_usb_keys[hc][slot];
        irq_flags_t flags = spin_lock_irqsave(&g_usb_lock[hc]);
        keyboard_pressed_t *p = &kbd->pressed;
        uint64_t generation = __atomic_load_n(&kbd->generation, __ATOMIC_RELAXED);
        input_event_t event = {.source = INPUT_SOURCE_USB, .controller = hc,
                               .slot = slot, .generation = generation,
                               .modifiers = p->modifiers, .repeated = 1};
#ifdef HOBBYOS_INPUT_TIMING
        input_stamp_t repeat_start = input_timing_now();
#endif
        bool due = generation && p->repeat_active && now_ms >= p->repeat_next_ms &&
                   translate(&event, p->repeat_key, kbd->caps_lock);
        if (due) {
            /* At most one emission per poll, even after a long scheduling gap. */
            if (now_ms > UINT64_MAX - REPEAT_RATE_MS) cancel_repeat(hc, slot, p);
            else p->repeat_next_ms = now_ms + REPEAT_RATE_MS;
        }
        spin_unlock_irqrestore(&g_usb_lock[hc], flags);
#ifdef HOBBYOS_INPUT_TIMING
        if (due) input_timing_key(&event, repeat_start, repeat_start);
#endif
        if (due) emit(event);
    }
}

static const uint8_t set1[128] = {
    [0x01] = 0x29, 0x1e, 0x1f, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25,
             0x26, 0x27, 0x2d, 0x2e, 0x2a, 0x2b,
    [0x10] = 0x14, 0x1a, 0x08, 0x15, 0x17, 0x1c, 0x18, 0x0c,
             0x12, 0x13, 0x2f, 0x30, 0x28, 0xe0,
    [0x1e] = 0x04, 0x16, 0x07, 0x09, 0x0a, 0x0b, 0x0d, 0x0e, 0x0f,
             0x33, 0x34, 0x35, 0xe1, 0x31,
    [0x2c] = 0x1d, 0x1b, 0x06, 0x19, 0x05, 0x11, 0x10, 0x36, 0x37,
             0x38, 0xe5, 0, 0xe2, 0x2c, HID_CAPS_LOCK
};

static const uint8_t set1_extended[128] = {
    [0x1c] = 0x58, [0x1d] = 0xe4, [0x35] = 0x54, [0x38] = 0xe6,
    [0x47] = 0x4a, [0x48] = 0x52, [0x49] = 0x4b, [0x4b] = 0x50,
    [0x4d] = 0x4f, [0x4f] = 0x4d, [0x50] = 0x51, [0x51] = 0x4e,
    [0x5b] = 0xe3, [0x5c] = 0xe7
};

#ifdef HOBBYOS_INPUT_TIMING
/* The permanent IRQ1 channel serializes the Set 1 decoder. */
static input_stamp_t ps2_irq;
#endif
static void ps2_scancode(uint8_t raw)
{
#ifdef HOBBYOS_INPUT_TIMING
    input_stamp_t decode = input_timing_now();
#endif
    /* Pause embeds make/break codes for Ctrl and Num Lock. Print Screen
     * embeds an extended pseudo-Shift, absent from the extended table. */
    static const uint8_t pause[] = {0xe1, 0x1d, 0x45, 0xe1, 0x9d, 0xc5};
    if (g_ps2.pause_index) {
        if (raw == pause[g_ps2.pause_index]) {
            if (++g_ps2.pause_index == sizeof(pause)) g_ps2.pause_index = 0;
            return;
        }
        g_ps2.pause_index = 0;
        COUNT(ps2_invalid);
    }
    if (raw == 0xe1) {
        g_ps2.extended = false;
        g_ps2.pause_index = 1;
        return;
    }
    if (raw == 0xe0) {
        g_ps2.extended = true;
        return;
    }
    uint8_t usage = (g_ps2.extended ? set1_extended : set1)[raw & 0x7f];
    g_ps2.extended = false;
    if (!usage) return;
    bool release = (raw & 0x80) != 0;
    if (usage >= 0xe0) {
        uint8_t mask = 1u << (usage - 0xe0);
        if (release) g_ps2.modifiers &= ~mask;
        else g_ps2.modifiers |= mask;
        return;
    }
    uint64_t *down = &g_ps2.down[usage >> 6];
    uint64_t bit = UINT64_C(1) << (usage & 63u);
    if (release) {
        *down &= ~bit;
        return;
    }
    bool repeated = (*down & bit) != 0;
    *down |= bit;
    if (usage == HID_CAPS_LOCK) {
        if (!repeated) g_ps2.caps_lock = !g_ps2.caps_lock;
        return;
    }
    input_event_t event = {.source = INPUT_SOURCE_PS2, .generation = 1,
                           .modifiers = g_ps2.modifiers, .repeated = repeated};
    if (translate(&event, usage, g_ps2.caps_lock)) {
#ifdef HOBBYOS_INPUT_TIMING
        input_timing_key(&event, decode, ps2_irq);
#endif
        emit(event);
    }
}

void keyboard_handle_interrupt(void)
{
#ifdef HOBBYOS_INPUT_TIMING
    ps2_irq = input_timing_now();
#endif
    for (unsigned i = 0; i < 64; ++i) {
        uint8_t status = inb(PS2_STATUS_PORT);
        if (!(status & 1) || status == UINT8_MAX) return;
        uint8_t raw = inb(PS2_DATA_PORT);
        if (status & 0x20) continue; /* Auxiliary device. */
        COUNT(ps2_bytes);
        if ((status & 0xc0) || raw == 0 || raw == UINT8_MAX) {
            /* A lost break must not leave a modifier latched forever. */
            g_ps2 = (ps2_keyboard_t){.caps_lock = g_ps2.caps_lock};
            COUNT(ps2_invalid);
            continue;
        }
        ps2_scancode(raw);
    }
}
