#include "tsc_qualification.h"
#include <stddef.h>

bool tsc_muldiv(uint64_t a, uint64_t b, uint64_t divisor, bool ceiling,
                uint64_t *out)
{
    if (!divisor || !out) return false;
    __uint128_t product = (__uint128_t)a * b;
    uint64_t high = (uint64_t)(product >> 64), low = (uint64_t)product;
    if (high >= divisor) return false;
    uint64_t quotient = 0, remainder = high;
    for (int bit = 63; bit >= 0; --bit) {
        bool carry = (remainder >> 63) != 0;
        remainder = (remainder << 1) | ((low >> bit) & 1u);
        if (carry || remainder >= divisor) {
            remainder -= divisor;
            quotient |= UINT64_C(1) << bit;
        }
    }
    if (ceiling && remainder) {
        if (quotient == UINT64_MAX) return false;
        ++quotient;
    }
    *out = quotient;
    return true;
}

bool tsc_announced_rate(uint32_t denominator, uint32_t numerator,
                         uint32_t crystal, uint64_t *lower, uint64_t *upper)
{
    uint64_t lo, hi;
    if (!denominator || !numerator || !crystal || !lower || !upper ||
        !tsc_muldiv(crystal, numerator, denominator, false, &lo) ||
        !tsc_muldiv(crystal, numerator, denominator, true, &hi) ||
        lo < TSC_MIN_HZ || hi > TSC_MAX_HZ) return false;
    *lower = lo; *upper = hi;
    return true;
}

static bool point_valid(const tsc_reference_t *p, uint64_t *resolution)
{
    if (!p || !p->valid || !p->before || p->after <= p->before ||
        !p->ns || p->ns == UINT64_MAX || !p->ticks ||
        !p->period_fs || p->period_fs > UINT64_C(100000000) ||
        p->mode != 1 || p->retries > 4) return false;
    *resolution = (p->period_fs + UINT64_C(999999)) / UINT64_C(1000000);
    return true;
}

bool tsc_frequency_interval(const tsc_reference_t *first,
                              const tsc_reference_t *last,
                              uint64_t *lower, uint64_t *upper)
{
    uint64_t r0, r1, lo, hi;
    if (!lower || !upper || !point_valid(first, &r0) ||
        !point_valid(last, &r1) || first->period_fs != last->period_fs ||
        last->before <= first->after || last->ns <= first->ns ||
        last->ticks <= first->ticks) return false;
    uint64_t ns = last->ns - first->ns, error = r0 + r1;
    if (ns <= error || ns > UINT64_MAX - error ||
        !tsc_muldiv(last->before - first->after, UINT64_C(1000000000),
                    ns + error, false, &lo) ||
        !tsc_muldiv(last->after - first->before, UINT64_C(1000000000),
                    ns - error, true, &hi) || lo > hi ||
        lo < TSC_MIN_HZ || hi > TSC_MAX_HZ) return false;
    *lower = lo; *upper = hi;
    return true;
}

bool tsc_rate_contains(uint64_t lower, uint64_t upper, uint64_t selected)
{
    uint64_t tolerance;
    return selected >= TSC_MIN_HZ && selected <= TSC_MAX_HZ && lower <= upper &&
        tsc_muldiv(selected, TSC_RATE_PPM, UINT64_C(1000000), false, &tolerance) &&
        lower >= selected - tolerance && upper <= selected + tolerance;
}

bool tsc_rate_candidate_interval(uint64_t measured_lower, uint64_t measured_upper,
                                 uint64_t *lower, uint64_t *upper)
{
    const uint64_t scale = UINT64_C(1000000);
    uint64_t lo, hi;
    if (!lower || !upper || measured_lower < TSC_MIN_HZ ||
        measured_upper > TSC_MAX_HZ || measured_lower > measured_upper ||
        TSC_RATE_PPM >= scale ||
        !tsc_muldiv(measured_upper, scale, scale + TSC_RATE_PPM, true, &lo) ||
        !tsc_muldiv(measured_lower, scale, scale - TSC_RATE_PPM, false, &hi))
        return false;
    if (lo < TSC_MIN_HZ) lo = TSC_MIN_HZ;
    if (hi > TSC_MAX_HZ) hi = TSC_MAX_HZ;
    if (lo > hi) return false;
    *lower = lo; *upper = hi;
    return true;
}

bool tsc_conversion_prepare(uint64_t frequency, uint64_t counter,
                              uint64_t ns, tsc_conversion_t *out)
{
    if (!out || frequency < TSC_MIN_HZ || frequency > TSC_MAX_HZ ||
        !counter || !ns || ns == UINT64_MAX) return false;
    const uint64_t numerator = UINT64_C(1000000000) << TSC_SCALE_SHIFT;
    uint64_t multiplier = (numerator + frequency / 2) / frequency;
    __uint128_t represented = (__uint128_t)multiplier * frequency;
    __uint128_t error = represented > numerator ? represented - numerator : numerator - represented;
    if (!multiplier || error * UINT64_C(1000000) >
        (__uint128_t)numerator * TSC_ROUNDING_PPM) return false;
    *out = (tsc_conversion_t){frequency, multiplier, counter, ns};
    return true;
}

bool tsc_convert(const tsc_conversion_t *c, uint64_t counter, uint64_t *out)
{
    if (!c || !out || c->frequency<TSC_MIN_HZ || c->frequency>TSC_MAX_HZ ||
        !c->multiplier || !c->origin_counter ||
        counter < c->origin_counter || !c->origin_ns || c->origin_ns == UINT64_MAX)
        return false;
    __uint128_t elapsed = (__uint128_t)(counter - c->origin_counter) * c->multiplier;
    elapsed >>= TSC_SCALE_SHIFT;
    if (elapsed >= UINT64_MAX - c->origin_ns) return false;
    *out = c->origin_ns + (uint64_t)elapsed;
    return true;
}

bool tsc_reference_valid(const tsc_reference_t *point, uint64_t frequency)
{
    uint64_t resolution, span;
    return point_valid(point, &resolution) && frequency >= TSC_MIN_HZ &&
        frequency <= TSC_MAX_HZ &&
        tsc_muldiv(point->after - point->before, UINT64_C(1000000000),
                    frequency, true, &span) && span <= TSC_BRACKET_NS;
}

tsc_reference_result_t tsc_reference_classify(const tsc_reference_t *previous,
    const tsc_reference_t *current, uint64_t frequency)
{
    uint64_t lo, hi, tolerance;
    if (frequency < TSC_MIN_HZ || frequency > TSC_MAX_HZ ||
        !tsc_frequency_interval(previous, current, &lo, &hi) ||
        !tsc_muldiv(frequency, TSC_RATE_PPM, UINT64_C(1000000), false, &tolerance))
        return TSC_REFERENCE_INVALID;
    if (hi < frequency - tolerance || lo > frequency + tolerance)
        return TSC_REFERENCE_MISMATCH;
    if (!tsc_reference_valid(current, frequency) ||
        !tsc_rate_contains(lo, hi, frequency)) return TSC_REFERENCE_UNCERTAIN;
    return TSC_REFERENCE_ACCEPTED;
}

bool tsc_signed_difference(uint64_t a, uint64_t b, int64_t *out)
{
    if (!out) return false;
    if (a >= b) {
        if (a - b > INT64_MAX) return false;
        *out = (int64_t)(a - b);
    } else {
        if (b - a > INT64_MAX) return false;
        *out = -(int64_t)(b - a);
    }
    return true;
}

bool tsc_exchange_bounds(const tsc_exchange_t *x, uint32_t generation,
    uint32_t slot, uint32_t apic, uint64_t reference_counter,
    int64_t *lower, int64_t *upper)
{
    int64_t lo, hi;
    uint64_t reserve;
    if (!x || !lower || !upper || !generation || generation == UINT32_MAX ||
        x->generation != generation || x->ack != generation ||
        x->slot != slot || x->apic != apic || !x->bsp_send ||
        x->bsp_receive <= x->bsp_send || x->ap_send < x->ap_receive ||
        !x->ap_receive || reference_counter < x->bsp_receive ||
        !tsc_signed_difference(x->ap_send, x->bsp_receive, &lo) ||
        !tsc_signed_difference(x->ap_receive, x->bsp_send, &hi) || lo > hi ||
        !tsc_muldiv(reference_counter - x->bsp_send, TSC_RELATIVE_PPM,
                    UINT64_C(1000000), true, &reserve) || reserve > INT64_MAX ||
        lo < INT64_MIN + (int64_t)reserve || hi > INT64_MAX - (int64_t)reserve)
        return false;
    *lower = lo - (int64_t)reserve; *upper = hi + (int64_t)reserve;
    return true;
}

bool tsc_pair_qualified(int64_t lower, int64_t upper, uint64_t frequency)
{
    uint64_t limit;
    return frequency >= TSC_MIN_HZ && frequency <= TSC_MAX_HZ &&
        tsc_muldiv(frequency, TSC_OFFSET_NS, UINT64_C(1000000000), false, &limit) &&
        lower <= upper && lower >= -(int64_t)limit && upper <= (int64_t)limit;
}
