#ifndef HOBBYOS_TSC_QUALIFICATION_H
#define HOBBYOS_TSC_QUALIFICATION_H

#include <stdbool.h>
#include <stdint.h>

#define TSC_CALIBRATION_POINTS 4u
#define TSC_SYNC_ROUNDS 8u
#define TSC_REFERENCE_ATTEMPTS 4u
#define TSC_POLL_LIMIT 1000000u
#define TSC_CALIBRATION_NS UINT64_C(20000000)
#define TSC_POLL_TIMEOUT_NS UINT64_C(100000000)
#define TSC_REFERENCE_NS UINT64_C(1000000000)
#define TSC_BRACKET_NS UINT64_C(100000)
#define TSC_OFFSET_NS UINT64_C(50000)
#define TSC_PAIR_NS UINT64_C(100000)
#define TSC_RATE_PPM 1000u
#define TSC_RELATIVE_PPM 2003u
#define TSC_ROUNDING_PPM 1u
#define TSC_MIN_HZ UINT64_C(1000000)
#define TSC_MAX_HZ UINT64_C(100000000000)
#define TSC_SCALE_SHIFT 32u

typedef struct {
    uint64_t before, after, ticks, ns, period_fs;
    uint32_t mode, retries, valid;
} tsc_reference_t;

typedef struct {
    uint64_t bsp_send, ap_receive, ap_send, bsp_receive;
    uint32_t generation, ack, slot, apic;
} tsc_exchange_t;

typedef struct {
    uint64_t frequency, multiplier, origin_counter, origin_ns;
} tsc_conversion_t;

typedef enum {
    TSC_REFERENCE_ACCEPTED = 1,
    TSC_REFERENCE_UNCERTAIN,
    TSC_REFERENCE_MISMATCH,
    TSC_REFERENCE_INVALID
} tsc_reference_result_t;

/* All failing operations leave output operands unchanged. The bounded long
 * division is qualification-only; conversion is one wide multiply/shift. */
bool tsc_muldiv(uint64_t a, uint64_t b, uint64_t divisor, bool ceiling,
                uint64_t *out);
bool tsc_announced_rate(uint32_t denominator, uint32_t numerator,
                         uint32_t crystal, uint64_t *lower, uint64_t *upper);
bool tsc_frequency_interval(const tsc_reference_t *first,
                              const tsc_reference_t *last,
                              uint64_t *lower, uint64_t *upper);
bool tsc_rate_contains(uint64_t lower, uint64_t upper, uint64_t selected);
/* Exact integer centers for the unchanged inclusive rate-error predicate. */
bool tsc_rate_candidate_interval(uint64_t measured_lower, uint64_t measured_upper,
                                 uint64_t *lower, uint64_t *upper);
bool tsc_conversion_prepare(uint64_t frequency, uint64_t counter,
                              uint64_t ns, tsc_conversion_t *out);
bool tsc_convert(const tsc_conversion_t *conversion, uint64_t counter,
                  uint64_t *out);
bool tsc_reference_valid(const tsc_reference_t *point, uint64_t frequency);
tsc_reference_result_t tsc_reference_classify(const tsc_reference_t *previous,
    const tsc_reference_t *current, uint64_t frequency);
bool tsc_signed_difference(uint64_t a, uint64_t b, int64_t *out);
bool tsc_exchange_bounds(const tsc_exchange_t *exchange, uint32_t generation,
    uint32_t slot, uint32_t apic, uint64_t reference_counter,
    int64_t *lower, int64_t *upper);
bool tsc_pair_qualified(int64_t lower, int64_t upper, uint64_t frequency);

#endif
