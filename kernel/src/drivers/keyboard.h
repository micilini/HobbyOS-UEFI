#ifndef KEYBOARD_H
#define KEYBOARD_H

#include <stdbool.h>
#include <stdint.h>
#include "../core/input_event.h"
#include "../core/input_queue.h"

void keyboard_init(void);
void keyboard_handle_interrupt(void);

/* The xHCI transport serializes reports and timer service per controller.
 * A failed transfer submits NULL to cancel transient state and key repeat. */
uint64_t keyboard_usb_attach(unsigned hc, uint8_t slot);
bool keyboard_usb_detach(unsigned hc, uint8_t slot, uint64_t generation);
bool keyboard_usb_report(unsigned hc, uint8_t slot, uint64_t generation,
                         const uint8_t report[8], uint64_t now_ms);
void keyboard_usb_repeat(unsigned hc, uint64_t now_ms);

typedef struct {
    uint8_t keys[6], modifiers, repeat_key, repeat_modifiers, repeat_active;
    uint64_t repeat_next_ms;
} keyboard_pressed_t;

bool keyboard_usb_pressed(unsigned hc, uint8_t slot, uint64_t generation,
                          keyboard_pressed_t *out);

/* Safe while holding an input queue lock. */
bool keyboard_source_current(input_event_t event);
unsigned keyboard_usb_connected(void);

typedef struct {
    uint64_t usb_attaches, usb_detaches, usb_reports, usb_invalid, usb_stale;
    uint64_t usb_events, usb_repeats, usb_drops;
    uint64_t ps2_bytes, ps2_invalid, ps2_events, ps2_repeats, ps2_drops;
} keyboard_diagnostics_t;

bool keyboard_diagnostics_snapshot(keyboard_diagnostics_t *out);

uint32_t keyboard_usb_fifo_drops(void);
bool keyboard_input_queue_snapshot(input_queue_stats_t *out);
bool keyboard_input_queue_validate(input_queue_validation_t *out);
bool keyboard_test_enqueue_event(input_event_t event);

void input_thread_entry(void *arg);

#endif
