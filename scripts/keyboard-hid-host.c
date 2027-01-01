/* Hosted hardware, scheduler and IRQ adapters. Compile the unchanged keyboard
 * driver and link the production input FIFO. No kernel test switches. */
#include <assert.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define IO_H
static uint8_t inb(uint16_t port);
#ifndef KEYBOARD_SOURCE
#define KEYBOARD_SOURCE "../kernel/src/drivers/keyboard.c"
#endif
#include KEYBOARD_SOURCE
#include "../kernel/src/core/panic.h"

static _Thread_local spinlock_t *held;
static uint8_t status_byte, data_byte;
static bool injected;
static uint64_t disconnect_before_push;
static uint64_t replacement;

void spinlock_init(spinlock_t *lock) { *lock = (spinlock_t){0}; }
irq_flags_t spin_lock_irqsave(spinlock_t *lock)
{
    assert(!held);
    while (__atomic_exchange_n(&lock->word, 1, __ATOMIC_ACQUIRE)) sched_yield();
    held = lock;
    return 512;
}
void spin_unlock_irqrestore(spinlock_t *lock, irq_flags_t flags)
{
    assert(held == lock && flags == 512);
    held = NULL;
    __atomic_store_n(&lock->word, 0, __ATOMIC_RELEASE);
}
scheduler_wake_status_t scheduler_wake_one_waiter(wait_queue_t *waiters,
    task_wait_kind_t kind, uintptr_t object, task_wake_reason_t reason)
{
    assert(held == &g_keyboard_queue.lock && waiters == &g_keyboard_queue.waiters);
    assert(kind == TASK_WAIT_INPUT_QUEUE && object == (uintptr_t)&g_keyboard_queue);
    assert(reason == TASK_WAKE_SIGNAL);
    return SCHED_WAKE_NO_MATCH;
}
void kpanic(const char *message) { fprintf(stderr, "%s\n", message); abort(); }
uint32_t input_debug_get_trace_flags(void)
{
    assert(!held);
    /* Deliberately recycle a slot after translation, before FIFO admission. */
    if (disconnect_before_push) {
        assert(keyboard_usb_detach(1, 2, disconnect_before_push));
        replacement = keyboard_usb_attach(1, 2);
        assert(replacement > disconnect_before_push);
        disconnect_before_push = 0;
    }
    return 0;
}
void serial_putc_all(char c) { (void)c; abort(); }
void serial_write_all(const char *s) { (void)s; abort(); }
void serial_write_hex64_all(uint64_t v) { (void)v; abort(); }

static uint8_t inb(uint16_t port)
{
    assert(!held);
    if (port == 0x64) return injected ? status_byte : 0;
    assert(port == 0x60 && injected);
    injected = false;
    return data_byte;
}
static void send_byte(uint8_t data, uint8_t status)
{
    data_byte = data;
    status_byte = status;
    injected = true;
    keyboard_handle_interrupt();
    assert(!injected);
}
static void scan(uint8_t raw) { send_byte(raw, 1); }

static input_event_t pop(void)
{
    input_queue_entry_t record;
    assert(input_queue_try_pop_entry(&g_keyboard_queue, &record) == INPUT_QUEUE_POP_OK);
    assert(record.destination == INPUT_DEST_KEYBOARD_FIFO);
    assert(record.route_generation == 1 && record.queue_sequence);
    assert(keyboard_source_current(record.event));
    return record.event;
}
static void empty(void)
{
    input_event_t event;
    assert(input_queue_try_pop(&g_keyboard_queue, &event) == INPUT_QUEUE_POP_EMPTY);
}

static void expect(unsigned hc, uint8_t slot, uint64_t generation, uint8_t usage,
                   uint8_t modifiers, uint8_t repeated, uint8_t value)
{
    input_event_t event = pop();
    assert(event.source == (slot ? INPUT_SOURCE_USB : INPUT_SOURCE_PS2));
    assert(event.controller == hc && event.slot == slot && event.generation == generation);
    assert(event.usage == usage && event.modifiers == modifiers && event.repeated == repeated);
    assert(event.type == (value >= 0xf1 ? INPUT_EVENT_SPECIAL : INPUT_EVENT_CHAR));
    assert(event.value == value);
}

#define REPORT(hc, slot, token, ms, mods, ...) \
    keyboard_usb_report((hc), (slot), (token), (uint8_t[8]){(mods), 0, __VA_ARGS__}, (ms))

static void layout_test(void)
{
    /* Independent Set 1 positions and expected US terminal layout. */
    static const uint8_t scans[] = {
        0x1e,0x30,0x2e,0x20,0x12,0x21,0x22,0x23,0x17,0x24,0x25,0x26,0x32,
        0x31,0x18,0x19,0x10,0x13,0x1f,0x14,0x16,0x2f,0x11,0x2d,0x15,0x2c,
        2,3,4,5,6,7,8,9,10,11,0x1c,1,14,15,0x39,12,13,26,27,43,0,39,40,41,51,52,53
    };
    static const char *const expected[] = {
        "abcdefghijklmnopqrstuvwxyz1234567890\n\033\b\t -=[]\\#;'\x60,./",
        "ABCDEFGHIJKLMNOPQRSTUVWXYZ!@#$%^&*()\n\033\b\t _+{}|~:\"~<>?"
    };
    uint64_t token = keyboard_usb_attach(0, 1);
    assert(token);
    for (unsigned shift = 0; shift < 2; ++shift) {
        assert(strlen(expected[shift]) == sizeof(scans));
        if (shift) scan(0x2a);
        for (unsigned i = 0; i < sizeof(scans); ++i) {
            uint8_t key = i + 4, value = expected[shift][i], mods = shift ? 2 : 0;
            assert(REPORT(0, 1, token, 0, mods, key));
            expect(0, 1, token, key, mods, 0, value);
            assert(REPORT(0, 1, token, 1, mods, 0));
            if (scans[i]) {
                scan(scans[i]);
                expect(0, 0, 1, key, mods, 0, value);
                scan(scans[i] | 0x80);
            }
            empty();
        }
        if (shift) scan(0xaa);
    }
    /* All modifier combinations, including simultaneous left/right Shift. */
    for (unsigned m = 0; m < 256; ++m) {
        assert(REPORT(0, 1, token, 1, m, 4, 0x1e));
        expect(0, 1, token, 4, m, 0, (m & 34) ? 'A' : 'a');
        expect(0, 1, token, 0x1e, m, 0, (m & 34) ? '!' : '1');
        assert(REPORT(0, 1, token, 1, m, 0));
    }
}

static void navigation(void)
{
    static const uint8_t triplets[][3] = {
        {0x47,0x4a,0xf7}, {0x49,0x4b,0xf5}, {0x4f,0x4d,0xf8}, {0x51,0x4e,0xf6},
        {0x4d,0x4f,0xf2}, {0x4b,0x50,0xf1}, {0x50,0x51,0xf4}, {0x48,0x52,0xf3},
        {0x1c,0x58,'\n'}, {0x35,0x54,'/'}
    };
    uint64_t token = keyboard_usb_attach(3, 63);
    assert(token);
    for (unsigned i = 0; i < sizeof(triplets) / sizeof(*triplets); ++i) {
        uint8_t code = triplets[i][0], usage = triplets[i][1], value = triplets[i][2];
        for (unsigned attempt = 0; attempt < 2; ++attempt) {
            scan(0xe0); scan(code);
            expect(0, 0, 1, usage, 0, attempt, value);
        }
        scan(0xe0); scan(code | 0x80);
        assert(REPORT(3, 63, token, 0, 0, usage));
        expect(3, 63, token, usage, 0, 0, value);
        keyboard_usb_repeat(3, 500);
        expect(3, 63, token, usage, 0, 1, value);
        assert(REPORT(3, 63, token, 501, 0, 0));
        keyboard_usb_repeat(3, 900);
        empty();
    }
}

static void source_isolation(void)
{
    uint64_t first = keyboard_usb_attach(0, 1);
    uint64_t second = keyboard_usb_attach(0, 2);
    uint64_t third = keyboard_usb_attach(1, 1);
    assert(first && second && third);
    assert(REPORT(0, 1, first, 0, 2, 4));
    assert(REPORT(0, 2, second, 0, 0, 4));
    assert(REPORT(1, 1, third, 0, 0, 4));
    scan(0x1e);
    expect(0, 1, first, 4, 2, 0, 'A');
    expect(0, 2, second, 4, 0, 0, 'a');
    expect(1, 1, third, 4, 0, 0, 'a');
    expect(0, 0, 1, 4, 0, 0, 'a');
    assert(keyboard_usb_detach(0, 1, first));
    assert(!keyboard_usb_detach(0, 1, first));
    assert(!REPORT(0, 1, first, 400, 2, 5));
    keyboard_usb_repeat(0, 500);
    keyboard_usb_repeat(1, 500);
    expect(0, 2, second, 4, 0, 1, 'a');
    expect(1, 1, third, 4, 0, 1, 'a');
    uint64_t next = keyboard_usb_attach(0, 1);
    assert(next > first && !keyboard_usb_detach(0, 1, first));
    assert(REPORT(0, 1, next, 510, 0, 4));
    expect(0, 1, next, 4, 0, 0, 'a');
    assert(!REPORT(0, 1, first, 512, 2, 5));
    assert(!keyboard_usb_report(0, 1, first, NULL, 700));
    keyboard_usb_repeat(0, 1010);
    expect(0, 1, next, 4, 0, 1, 'a');
    expect(0, 2, second, 4, 0, 1, 'a');
    keyboard_diagnostics_t d;
    assert(keyboard_diagnostics_snapshot(&d));
    assert(d.usb_attaches == 4 && d.usb_detaches == 1 && d.usb_reports == 4 &&
           d.usb_stale == 3 && d.usb_events == 8 && d.usb_repeats == 4);
}

static void repetition(void)
{
    uint64_t t = keyboard_usb_attach(3, 63);
    assert(REPORT(3, 63, t, 10, 0, 4));
    expect(3, 63, t, 4, 0, 0, 'a');
    assert(REPORT(3, 63, t, 400, 32, 4, 4));
    keyboard_pressed_t p;
    assert(keyboard_usb_pressed(3, 63, t, &p));
    assert(p.modifiers == 32 && p.repeat_key == 4 && p.repeat_modifiers == 32 &&
           p.repeat_active && p.repeat_next_ms == 510);
    keyboard_usb_repeat(3, 509);
    empty();
    keyboard_usb_repeat(3, 510);
    expect(3, 63, t, 4, 32, 1, 'A');
    assert(REPORT(3, 63, t, 511, 0, 4));
    keyboard_usb_repeat(3, 539);
    empty();
    keyboard_usb_repeat(3, 540);
    expect(3, 63, t, 4, 0, 1, 'a');
    keyboard_usb_repeat(3, 4000);
    keyboard_usb_repeat(3, 4000);
    expect(3, 63, t, 4, 0, 1, 'a');
    assert(REPORT(3, 63, t, 4001, 2, 4, 5, 5));
    assert(REPORT(3, 63, t, 4300, 0, 5, 4));
    expect(3, 63, t, 5, 2, 0, 'B');
    empty();
    keyboard_usb_repeat(3, 4501);
    expect(3, 63, t, 5, 0, 1, 'b');
    assert(REPORT(3, 63, t, 4502, 2, 4));
    keyboard_usb_repeat(3, 7000);
    assert(keyboard_usb_pressed(3, 63, t, &p) && !p.repeat_active);
    assert(REPORT(3, 63, t, 7001, 0, 0));
    assert(REPORT(3, 63, t, 7002, 0, 4, 5, 6, 7, 8, 9));
    for (unsigned i = 0; i < 6; ++i) expect(3, 63, t, i + 4, 0, 0, 'a' + i);
    assert(REPORT(3, 63, t, 7003, 0, 9, 8, 7, 6, 5, 4));
    assert(REPORT(3, 63, t, 7004, 0, 0));
    keyboard_usb_repeat(3, 10000);
}

static void caps(void)
{
    uint64_t t = keyboard_usb_attach(0, 1), b = keyboard_usb_attach(0, 2);
    assert(REPORT(0, 1, t, 1, 0, 0x39));
    assert(REPORT(0, 1, t, 2, 0, 0x39, 0x39));
    assert(REPORT(0, 1, t, 3, 0, 0x39));
    keyboard_usb_repeat(0, 510);
    assert(REPORT(0, 1, t, 600, 0, 4, 0x39));
    expect(0, 1, t, 4, 0, 0, 'A');
    assert(REPORT(0, 2, b, 601, 0, 4));
    expect(0, 2, b, 4, 0, 0, 'a');
    scan(0x1e); scan(0x9e);
    expect(0, 0, 1, 4, 0, 0, 'a');
    assert(REPORT(0, 1, t, 602, 2, 4));
    keyboard_usb_repeat(0, 1100);
    expect(0, 1, t, 4, 2, 1, 'a');
    assert(REPORT(0, 1, t, 1101, 0, 0x1e));
    expect(0, 1, t, 0x1e, 0, 0, '1');
    assert(REPORT(0, 1, t, 1102, 0, 0x39, 4));
    expect(0, 1, t, 4, 0, 0, 'a');
    scan(0x3a); scan(0x3a); scan(0x1e); scan(0x9e); scan(0xba);
    expect(0, 0, 1, 4, 0, 0, 'A');
    assert(REPORT(0, 1, t, 1103, 0, 5));
    expect(0, 1, t, 5, 0, 0, 'b');
    assert(REPORT(0, 1, t, 1104, 2, 0x39));
    assert(keyboard_usb_detach(0, 1, t));
    uint64_t fresh = keyboard_usb_attach(0, 1);
    assert(REPORT(0, 1, fresh, 1105, 0, 4));
    expect(0, 1, fresh, 4, 0, 0, 'a');
}

static void invalid_reports(void)
{
    uint64_t t = keyboard_usb_attach(2, 2);
    keyboard_pressed_t p;
    for (unsigned code = 0; code < 6; ++code) {
        assert(REPORT(2, 2, t, 1, 2, 4));
        expect(2, 2, t, 4, 2, 0, 'A');
        uint8_t report[8] = {2, code == 4, 5, 6, 7, 8, 9, code == 5 ? 0xe1 : code};
        assert(!keyboard_usb_report(2, 2, t, code ? report : NULL, 499));
        keyboard_usb_repeat(2, 501);
        assert(keyboard_usb_pressed(2, 2, t, &p));
        assert(!p.modifiers && !p.repeat_active && !p.repeat_key && !p.repeat_modifiers);
        for (unsigned i = 0; i < 6; ++i) assert(!p.keys[i]);
        empty();
    }
    assert(REPORT(2, 2, t, 501, 0, 0x39));
    assert(!keyboard_usb_report(2, 2, t, NULL, 502));
    assert(REPORT(2, 2, t, 503, 0, 0x39, 0x04));
    expect(2, 2, t, 4, 0, 0, 'A');
    assert(REPORT(2, 2, t, 504, 0, 0x7f, 0x80, 0xff));
    keyboard_usb_repeat(2, 5000);
    keyboard_diagnostics_t d;
    assert(keyboard_diagnostics_snapshot(&d) && d.usb_invalid == 7 && d.usb_events == 7);
}

static void ps2_modifiers(void)
{
    scan(0x2a); scan(0x36); scan(0xaa);
    scan(0x1e);
    expect(0, 0, 1, 4, 32, 0, 'A');
    scan(0xb6);
    scan(0x1e);
    expect(0, 0, 1, 4, 0, 1, 'a');
    scan(0x2a); scan(0x1e); scan(0x9e); scan(0xaa);
    expect(0, 0, 1, 4, 2, 1, 'A');
    /* Ctrl, Alt and GUI on both sides. */
    scan(0x1d); scan(0xe0); scan(0x1d); scan(0x38); scan(0xe0); scan(0x38);
    scan(0xe0); scan(0x5b); scan(0xe0); scan(0x5c);
    scan(0x1e); scan(0x9e);
    expect(0, 0, 1, 4, 0xdd, 0, 'a');
    scan(0x9d); scan(0xb8); scan(0xe0); scan(0xdb);
    scan(0x1e); scan(0x9e);
    expect(0, 0, 1, 4, 0xd0, 0, 'a');
    scan(0xe0); scan(0x9d); scan(0xe0); scan(0xb8); scan(0xe0); scan(0xdc);
    scan(0x2a); scan(0x1d);
    static const uint8_t controls[] = {
        0xe0,0x2a,0xe0,0x37,0xe0,0xb7,0xe0,0xaa,0xe1,0x1d,0x45,0xe1,0x9d,0xc5
    };
    for (unsigned i = 0; i < sizeof(controls); ++i) scan(controls[i]);
    scan(0x1e);
    expect(0, 0, 1, 4, 3, 0, 'A');
    send_byte(0x20, 0x21);
    send_byte(0x20, 0x41);
    send_byte(0x20, 0x81);
    scan(0x1e);
    expect(0, 0, 1, 4, 0, 0, 'a');
    keyboard_diagnostics_t d;
    assert(keyboard_diagnostics_snapshot(&d) && d.ps2_invalid == 2 &&
           d.ps2_repeats == 2 && d.ps2_events == 7 && !d.ps2_drops);
}

static void stale_queue(void)
{
    uint64_t t = keyboard_usb_attach(1, 2);
    assert(REPORT(1, 2, t, 0, 0, 4));
    assert(REPORT(1, 2, t, 1, 0, 0));
    disconnect_before_push = t;
    assert(REPORT(1, 2, t, 2, 2, 5, 6));
    assert(replacement > t);
    assert(REPORT(1, 2, replacement, 3, 0, 7));
    expect(1, 2, replacement, 7, 0, 0, 'd');
    input_queue_stats_t q;
    keyboard_diagnostics_t d;
    assert(keyboard_input_queue_snapshot(&q) && keyboard_diagnostics_snapshot(&d));
    assert(q.stale_pushes == 2 && q.stale_pops == 1 && !q.drops);
    assert(d.usb_events == 2 && d.usb_drops == 2);
}

static void full_queue(void)
{
    uint64_t t = keyboard_usb_attach(0, 1);
    for (unsigned i = 0; i < 512; ++i) assert(keyboard_test_enqueue_event(input_event_char('.')));
    assert(REPORT(0, 1, t, 1, 2, 4));
    scan(0x2a); scan(0x1e); scan(0x9e); scan(0xaa);
    keyboard_usb_repeat(0, 501);
    assert(REPORT(0, 1, t, 502, 0, 0));
    assert(keyboard_usb_fifo_drops() == 3);
    for (unsigned i = 0; i < 512; ++i) {
        input_event_t event = pop();
        assert(event.source == INPUT_SOURCE_SYNTHETIC && event.value == '.');
    }
    keyboard_usb_repeat(0, 2000);
    empty();
    assert(REPORT(0, 1, t, 2001, 0, 4));
    scan(0x1e);
    expect(0, 1, t, 4, 0, 0, 'a');
    expect(0, 0, 1, 4, 0, 0, 'a');
    keyboard_diagnostics_t d;
    assert(keyboard_diagnostics_snapshot(&d) && d.usb_events == 1 && d.ps2_events == 1 &&
           d.usb_drops == 2 && d.ps2_drops == 1 && !d.usb_repeats && !d.ps2_repeats);
}

static void limits(void)
{
    assert(!keyboard_diagnostics_snapshot(NULL));
    assert(!keyboard_usb_attach(4, 1) && !keyboard_usb_attach(UINT_MAX, 1));
    assert(!keyboard_usb_attach(0, 0) && !keyboard_usb_attach(0, 64) && !keyboard_usb_attach(0, 255));
    assert(!keyboard_usb_detach(1, 2, 0) && !keyboard_usb_detach(4, 1, 1));
    assert(!keyboard_usb_report(4, 1, 1, NULL, 0) && !keyboard_usb_report(1, 64, 1, NULL, 0));
    keyboard_usb_repeat(UINT_MAX, 500);
    assert(keyboard_source_current(input_event_char('x')));
    input_event_t source = {.source=INPUT_SOURCE_PS2, .generation=1};
    assert(keyboard_source_current(source));
    source.generation = 2;
    assert(!keyboard_source_current(source));
    source.source = INPUT_SOURCE_USB;
    source.controller = 4;
    source.slot = 1;
    assert(!keyboard_source_current(source));
    source.controller = 0;
    source.slot = 64;
    assert(!keyboard_source_current(source));
    source.source = 255;
    assert(!keyboard_source_current(source));
    keyboard_pressed_t state;
    uint64_t t = keyboard_usb_attach(2, 5);
    assert(t && !keyboard_usb_attach(2, 5));
    assert(!keyboard_usb_pressed(2, 5, t, NULL));
    assert(!keyboard_usb_pressed(2, 5, t + 1, &state));
    assert(!keyboard_usb_pressed(4, 5, t, &state));
    assert(REPORT(2, 5, t, UINT64_MAX - 499, 0, 4));
    expect(2, 5, t, 4, 0, 0, 'a');
    keyboard_usb_repeat(2, UINT64_MAX);
    empty();
    assert(REPORT(2, 5, t, UINT64_MAX - 500, 0, 5));
    expect(2, 5, t, 5, 0, 0, 'b');
    keyboard_usb_repeat(2, UINT64_MAX);
    keyboard_usb_repeat(2, UINT64_MAX);
    expect(2, 5, t, 5, 0, 1, 'b');
    assert(keyboard_usb_detach(2, 5, t));
    assert(!keyboard_usb_pressed(2, 5, t, &state));
    /* Last usable generation may be issued once. Never wrap to an old token. */
    g_usb_keys[2][5].last_generation = UINT64_MAX - 1;
    assert(keyboard_usb_attach(2, 5) == UINT64_MAX);
    assert(keyboard_usb_detach(2, 5, UINT64_MAX));
    assert(!keyboard_usb_attach(2, 5));
    assert(!keyboard_usb_attach(2, 5));
}

static pthread_barrier_t barrier;
static void *producer(void *ctx)
{
    unsigned hc = (uintptr_t)ctx;
    uint64_t token = keyboard_usb_attach(hc, 1);
    assert(token);
    int r = pthread_barrier_wait(&barrier);
    assert(!r || r == PTHREAD_BARRIER_SERIAL_THREAD);
    for (unsigned i = 0; i < 100; ++i) {
        uint8_t mods = (i + hc) % 2 ? 2 : 0;
        assert(REPORT(hc, 1, token, i, mods, 4 + hc));
        assert(REPORT(hc, 1, token, i, 0, 0));
    }
    return NULL;
}
static void concurrent(void)
{
    pthread_t ids[4];
    assert(!pthread_barrier_init(&barrier, NULL, 5));
    for (unsigned i = 0; i < 4; ++i)
        assert(!pthread_create(&ids[i], NULL, producer, (void *)(uintptr_t)i));
    int r = pthread_barrier_wait(&barrier);
    assert(!r || r == PTHREAD_BARRIER_SERIAL_THREAD);
    for (unsigned i = 0; i < 100; ++i) { scan(0x1e); scan(0x9e); }
    for (unsigned i = 0; i < 4; ++i) assert(!pthread_join(ids[i], NULL));
    assert(!pthread_barrier_destroy(&barrier));
    unsigned seen[5] = {0};
    for (unsigned i = 0; i < 500; ++i) {
        input_event_t event = pop();
        if (event.source == INPUT_SOURCE_PS2) {
            assert(event.value == 'a' && !event.modifiers);
            ++seen[4];
        } else {
            unsigned hc = event.controller;
            assert(hc < 4 && event.slot == 1 && event.usage == 4 + hc);
            bool shifted = (seen[hc]++ + hc) % 2;
            assert(event.value == (shifted ? 'A' : 'a') + hc);
            assert(event.modifiers == (shifted ? 2 : 0));
        }
        assert(!event.repeated);
    }
    for (unsigned i = 0; i < 5; ++i) assert(seen[i] == 100);
    keyboard_diagnostics_t d;
    assert(keyboard_diagnostics_snapshot(&d) && d.usb_reports == 800 && d.usb_events == 400 &&
           d.ps2_events == 100 && d.ps2_bytes == 200 && !d.usb_drops && !d.ps2_drops);
}

int main(int argc, char **argv)
{
    assert(argc == 2 && !keyboard_usb_attach(0, 1));
    keyboard_init();
    const struct { const char *name; void (*test)(void); } cases[] = {
        {"layout", layout_test}, {"navigation", navigation}, {"sources", source_isolation},
        {"repeat", repetition}, {"caps", caps}, {"errors", invalid_reports},
        {"ps2", ps2_modifiers}, {"stale", stale_queue}, {"full", full_queue},
        {"bounds", limits}, {"concurrent", concurrent}
    };
    for (unsigned i = 0; i < sizeof(cases)/sizeof(*cases); ++i) {
        if (strcmp(argv[1], cases[i].name)) continue;
        cases[i].test();
        empty();
        input_queue_validation_t v;
        assert(keyboard_input_queue_validate(&v) && v.valid && !v.violations);
        assert(!held);
        printf("PASS %s\n", argv[1]);
        return 0;
    }
    return 2;
}
