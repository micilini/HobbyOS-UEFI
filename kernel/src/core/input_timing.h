#ifndef HOBBYOS_INPUT_TIMING_H
#define HOBBYOS_INPUT_TIMING_H

#ifdef HOBBYOS_INPUT_TIMING
#include <stdint.h>
#include <stdbool.h>
#include "input_event.h"

typedef struct { uint64_t ns, cpu; } input_stamp_t;
enum { INPUT_PS2_IRQ = 1, INPUT_USB_IRQ, INPUT_USB_POLL, INPUT_USB_REPEAT };
enum { INPUT_ADMIT, INPUT_WAKE, INPUT_TAKE };

input_stamp_t input_timing_now(void);
bool input_timing_poll_only(void);
bool input_timing_post(uint64_t *pending, uint64_t binding, unsigned cause, input_stamp_t start);
void input_timing_deferred(unsigned hc, uint64_t ticket);
void input_timing_key(input_event_t *key, input_stamp_t decoded, input_stamp_t irq);
void input_timing_queue(input_event_t key, unsigned destination, unsigned action,
                        uint64_t sequence, bool woke);
void input_timing_begin_draw(input_event_t key);
void input_timing_glyph(void);
void input_timing_present(input_event_t key);
void input_timing_finish(void);
int input_timing_command(int argc, char **argv);
#endif

#endif
