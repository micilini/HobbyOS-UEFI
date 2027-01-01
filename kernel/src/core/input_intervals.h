#ifndef HOBBYOS_INPUT_INTERVALS_H
#define HOBBYOS_INPUT_INTERVALS_H

#ifdef HOBBYOS_INPUT_TIMING
#if !defined(HOBBYOS_SELFTEST) || (defined(HOBBYOS_IRQ_LATENCY) && HOBBYOS_IRQ_LATENCY) || (defined(HOBBYOS_LOCK_VALIDATOR) && HOBBYOS_LOCK_VALIDATOR)
#error "Input timing requires a dedicated self-test profile"
#endif
#include <stdbool.h>
#include <stdint.h>

/* One capture per boot. The caller must be in thread context with interrupts
 * enabled for start/stop. Stamps also work with the recorder disabled. */
bool input_intervals_start(void);
const char *input_intervals_start_error(void);
bool input_intervals_stop(void);
bool input_intervals_stamp(uint64_t *ns, uint32_t *slot);

/* Internal observers. The clock sample never enters irq_save or a lock. */
bool input_intervals_clock_local(uint32_t cpu, uint64_t *ns, uint32_t *version);
void input_intervals_mask(uint64_t flags, uint32_t vector);
void input_intervals_restore(uint64_t flags);
uint64_t input_intervals_before(void);
void input_intervals_acquire(uint64_t start, uintptr_t lock, bool success);
void input_intervals_release(uintptr_t lock);
void input_intervals_target(uint64_t start, uint32_t operation,
                            uint64_t generation, uint32_t slot, bool success);
void input_intervals_request(uint32_t operation, uint64_t generation,
                             uint64_t start, uint64_t end, uint32_t targets,
                             uint32_t sent, bool success);
#endif
#endif
