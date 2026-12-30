#include "tsc_clocksource.h"
#include "../graphics/boot_activity.h"
#include "idt.h"
#include "../cpu/cpu.h"
#include "../cpu/tsc_ordered.h"
#include "../smp/cpu_local.h"
#include "../timer/hpet.h"
#include "../drivers/serial.h"
#include "../libc/string.h"
#include "../libc/memory.h"
#include "concurrency_measurement.h"

#define TSC_ADJUST_MSR UINT32_C(0x3b)
#define TSC_NATIVE_EPOCH UINT64_C(4)
#ifndef HOBBYOS_TSC_CLOCK_TEST
#define HOBBYOS_TSC_CLOCK_TEST 0
#endif
#if HOBBYOS_TSC_CLOCK_TEST && !defined(HOBBYOS_SELFTEST)
#error Native clock qualification injection requires SELFTEST
#endif

typedef enum {
    TSC_UNPREPARED, TSC_UNSUPPORTED, TSC_PREPARED, TSC_QUALIFIED, TSC_REJECTED
} tsc_cpu_status_t;

typedef enum {
    TSC_REASON_NONE, TSC_REASON_CAPABILITY, TSC_REASON_CONTEXT,
    TSC_REASON_IDENTITY, TSC_REASON_REFERENCE, TSC_REASON_RATE,
    TSC_REASON_OFFSET, TSC_REASON_TIMEOUT, TSC_REASON_MSR,
    TSC_REASON_STATE, TSC_REASON_COUNTER, TSC_REASON_REENTRY,
    TSC_REASON_OVERFLOW, TSC_REASON_RUNTIME_REFERENCE
} tsc_reason_t;

typedef struct {
    uint32_t maximum, vendor_b, vendor_c, vendor_d;
    uint32_t basic_c, basic_d, extended_maximum, extended_d, invariant_d;
    uint32_t structured_b, denominator, numerator, crystal, base_mhz;
    uint32_t apic, adjust_available, adjust_read;
    uint64_t adjust_before, adjust_after;
} tsc_capability_t;

typedef struct {
    uint32_t status, reason, busy, prepared_points, rounds, request, acknowledged;
    tsc_capability_t capability;
    tsc_reference_t points[TSC_CALIBRATION_POINTS];
    tsc_exchange_t exchange[TSC_SYNC_ROUNDS];
    uint64_t frequency_lower, frequency_upper, announced_lower, announced_upper;
    int64_t offset_lower, offset_upper;
    uint64_t last_counter, last_ns, last_reference_ns, reads, references;
    uint32_t reference_count, reference_result[TSC_REFERENCE_ATTEMPTS];
    tsc_reference_t previous_reference, reference[TSC_REFERENCE_ATTEMPTS];
#if defined(HOBBYOS_SELFTEST)
    tsc_reference_t diagnostic_previous;
#endif
#if defined(HOBBYOS_IRQ_LATENCY) && HOBBYOS_IRQ_LATENCY
    uint64_t maximum_reference_ns;
    tsc_reference_t maximum_reference, maximum_previous;
    uint32_t maximum_result;
#endif
} __attribute__((aligned(128))) tsc_cpu_t;

static tsc_cpu_t g_tsc_cpu[HOBBYOS_MAX_CPUS];
static tsc_conversion_t g_tsc_conversion;
static tsc_conversion_t g_tsc_conversion_guard;
static uint32_t g_tsc_decided, g_tsc_qualified, g_tsc_reason;
static uint64_t g_tsc_sync_reference;

static void reject(tsc_cpu_t *cpu, tsc_reason_t reason)
{
    cpu->reason = reason;
    __atomic_store_n(&cpu->status, TSC_REJECTED, __ATOMIC_RELEASE);
}

static bool capability(tsc_capability_t *c)
{
    uint32_t a = 0, b = 0, d = 0, unused = 0;
    bool root = cpu_get_cpuid_count(0, 0, &c->maximum, &c->vendor_b,
                                  &c->vendor_c, &c->vendor_d);
    if (!root || c->maximum < 1 || c->vendor_b != 0x756e6547 ||
        c->vendor_c != 0x6c65746e || c->vendor_d != 0x49656e69) return false;
    if (!cpu_get_cpuid_count(1, 0, &a, &b, &c->basic_c, &c->basic_d)) return false;
    if (!cpu_get_cpuid_count(0x80000000u, 0, &c->extended_maximum, &b, &unused, &d))
        return false;
    if (c->extended_maximum >= 0x80000001u)
        (void)cpu_get_cpuid_count(0x80000001u, 0, &a, &b, &unused, &c->extended_d);
    if (c->extended_maximum >= 0x80000007u)
        (void)cpu_get_cpuid_count(0x80000007u, 0, &a, &b, &unused, &c->invariant_d);
    if (c->maximum >= 7)
        (void)cpu_get_cpuid_count(7, 0, &a, &c->structured_b, &unused, &d);
    if (c->maximum >= 0x15)
        (void)cpu_get_cpuid_count(0x15, 0, &c->denominator, &c->numerator, &c->crystal, &d);
    if (c->maximum >= 0x16)
        (void)cpu_get_cpuid_count(0x16, 0, &c->base_mhz, &b, &unused, &d);
    c->adjust_available = (c->structured_b & 2u) != 0;
    const uint32_t required = (1u << 4) | (1u << 5) | (1u << 26);
    return (c->basic_d & required) == required && (c->invariant_d & (1u << 8));
}

static bool reference(tsc_reference_t *out)
{
    hpet_counter_sample_t sample = {0};
    uint64_t before = 0, after = 0;
    bool valid = hpet_read_counter_tsc_bracket(&sample, &before, &after);
    *out = (tsc_reference_t){.before = before, .after = after, .ticks = sample.ticks,
        .ns = hpet_counter_to_ns(sample.ticks), .period_fs = hpet_period_fs(),
        .mode = sample.mode, .retries = sample.retries, .valid = valid && sample.valid};
    return out->valid && out->ns && out->ns != UINT64_MAX;
}

static bool reference_wait(uint64_t start)
{
    for (unsigned poll = 0; poll < TSC_POLL_LIMIT; ++poll) {
        hpet_clock_sample_t now;
        if (!hpet_read_clock_sample(&now) || !now.valid || now.ns < start ||
            now.ns - start > TSC_POLL_TIMEOUT_NS) return false;
        if (now.ns - start >= TSC_CALIBRATION_NS) return true;
        __asm__ volatile("pause" ::: "memory");
    }
    return false;
}

/* Intersect admissible centers as well as measured frequency intervals.
 * A midpoint of the latter alone need not satisfy every retained bracket.
 * The original containment checks still independently validate the choice. */
static bool candidate_interval(const tsc_cpu_t *cpu, uint64_t *lower, uint64_t *upper)
{
    if (cpu->prepared_points != TSC_CALIBRATION_POINTS) return false;
    uint64_t lo = *lower, hi = *upper;
    for (unsigned i = 1; i < TSC_CALIBRATION_POINTS; ++i) {
        uint64_t measured_lower, measured_upper, a, b;
        if (!tsc_frequency_interval(&cpu->points[i - 1], &cpu->points[i],
                                     &measured_lower, &measured_upper) ||
            !tsc_rate_candidate_interval(measured_lower, measured_upper, &a, &b))
            return false;
        if (a > lo) lo = a;
        if (b < hi) hi = b;
        if (lo > hi) return false;
    }
    *lower = lo; *upper = hi;
    return true;
}

void tsc_clocksource_prepare_local(cpu_slot_t slot)
{
    cpu_slot_t actual;
    if (slot >= g_cpu_count || slot >= HOBBYOS_MAX_CPUS || irq_is_enabled() ||
        !cpu_local_current_slot(&actual) || actual != slot) return;
    tsc_cpu_t *cpu = &g_tsc_cpu[slot];
    if (__atomic_load_n(&g_tsc_decided, __ATOMIC_ACQUIRE)) return;
    if (__atomic_load_n(&cpu->status, __ATOMIC_ACQUIRE) != TSC_UNPREPARED) {
        reject(cpu, TSC_REASON_STATE); return;
    }
    if (!cpu_local_arch_id(&cpu->capability.apic) ||
        cpu->capability.apic != g_cpus[slot].apic_id) {
        reject(cpu, TSC_REASON_IDENTITY); return;
    }
    if (!capability(&cpu->capability)) {
        cpu->reason = TSC_REASON_CAPABILITY;
        __atomic_store_n(&cpu->status, TSC_UNSUPPORTED, __ATOMIC_RELEASE); return;
    }
    if (cpu->capability.adjust_available) {
        if (!cpu_read_msr_safe(TSC_ADJUST_MSR, &cpu->capability.adjust_before)) {
            reject(cpu, TSC_REASON_MSR); return;
        }
        cpu->capability.adjust_read = 1;
    }
    hpet_counter_stats_t geometry;
    hpet_counter_stats_snapshot(&geometry);
    if (geometry.counter_width_bits != 64 ||
        geometry.read_mode != HPET_COUNTER_READ_SPLIT64_STABLE) {
        reject(cpu, TSC_REASON_REFERENCE); return;
    }
    bool announced = tsc_announced_rate(cpu->capability.denominator,
        cpu->capability.numerator, cpu->capability.crystal,
        &cpu->announced_lower, &cpu->announced_upper);
    /* A fully populated but invalid architectural ratio is not "missing". */
    if (!announced && cpu->capability.denominator && cpu->capability.numerator &&
        cpu->capability.crystal) { reject(cpu, TSC_REASON_RATE); return; }
    uint64_t lower = TSC_MIN_HZ, upper = TSC_MAX_HZ;
    for (unsigned i = 0; i < TSC_CALIBRATION_POINTS; ++i) {
        if (i && !reference_wait(cpu->points[i - 1].ns)) {
            reject(cpu, TSC_REASON_TIMEOUT); return;
        }
        bool valid = reference(&cpu->points[i]);
        ++cpu->prepared_points;
#if HOBBYOS_TSC_CLOCK_TEST == 1
        /* One retained contradictory reference, never a modified public clock. */
        if (i == TSC_CALIBRATION_POINTS - 1 && slot == smp_bsp_cpu_slot())
            cpu->points[i].ns += TSC_CALIBRATION_NS;
#endif
        if (!valid) { reject(cpu, TSC_REASON_REFERENCE); return; }
        if (!i) continue;
        uint64_t lo, hi, delta = cpu->points[i].ns - cpu->points[i - 1].ns;
        if (!tsc_frequency_interval(&cpu->points[i - 1], &cpu->points[i], &lo, &hi) ||
            delta < UINT64_C(10000000) || delta > TSC_POLL_TIMEOUT_NS) {
            reject(cpu, TSC_REASON_RATE); return;
        }
        if (lo > lower) lower = lo;
        if (hi < upper) upper = hi;
        if (lower > upper) { reject(cpu, TSC_REASON_RATE); return; }
    }
    uint64_t candidate_lower = lower, candidate_upper = upper;
    if (!candidate_interval(cpu, &candidate_lower, &candidate_upper)) {
        reject(cpu, TSC_REASON_RATE); return;
    }
    uint64_t frequency = announced ? cpu->announced_lower +
        (cpu->announced_upper - cpu->announced_lower) / 2 :
        candidate_lower + (candidate_upper - candidate_lower) / 2;
    if (frequency < candidate_lower || frequency > candidate_upper) {
        reject(cpu, TSC_REASON_RATE); return;
    }
    if (announced && (cpu->announced_upper < lower || cpu->announced_lower > upper)) {
        reject(cpu, TSC_REASON_RATE); return;
    }
    for (unsigned i = 1; i < TSC_CALIBRATION_POINTS; ++i) {
        uint64_t lo, hi;
        if (!tsc_frequency_interval(&cpu->points[i - 1], &cpu->points[i], &lo, &hi) ||
            !tsc_rate_contains(lo, hi, frequency)) {
            reject(cpu, TSC_REASON_RATE); return;
        }
    }
    for (unsigned i = 0; i < TSC_CALIBRATION_POINTS; ++i)
        if (!tsc_reference_valid(&cpu->points[i], frequency)) {
            reject(cpu, TSC_REASON_REFERENCE); return;
        }
    if (cpu->capability.adjust_read &&
        (!cpu_read_msr_safe(TSC_ADJUST_MSR, &cpu->capability.adjust_after) ||
         cpu->capability.adjust_after != cpu->capability.adjust_before)) {
        reject(cpu, TSC_REASON_MSR); return;
    }
    cpu->frequency_lower = lower; cpu->frequency_upper = upper;
    cpu->previous_reference = cpu->points[TSC_CALIBRATION_POINTS - 1];
    __atomic_store_n(&cpu->status, TSC_PREPARED, __ATOMIC_RELEASE);
}

void tsc_clocksource_boot_poll(cpu_slot_t slot)
{
    if (slot >= g_cpu_count || slot >= HOBBYOS_MAX_CPUS || irq_is_enabled()) return;
    tsc_cpu_t *cpu = &g_tsc_cpu[slot];
    uint32_t generation = __atomic_load_n(&cpu->request, __ATOMIC_ACQUIRE);
    uint32_t acknowledged = __atomic_load_n(&cpu->acknowledged, __ATOMIC_RELAXED);
    if (!generation || generation == acknowledged) return;
    if (acknowledged != cpu->rounds || acknowledged > generation) {
        reject(cpu,TSC_REASON_STATE); return;
    }
    if (generation > TSC_SYNC_ROUNDS || generation != cpu->rounds + 1u ||
        __atomic_load_n(&cpu->status, __ATOMIC_ACQUIRE) != TSC_PREPARED) return;
    tsc_exchange_t *x = &cpu->exchange[generation - 1u];
    x->ap_receive = tsc_ordered();
    cpu_slot_t actual = CPU_SLOT_INVALID;
    uint32_t apic = UINT32_MAX;
    bool identity = cpu_local_current_slot(&actual) && cpu_local_arch_id(&apic);
    x->slot = actual; x->apic = apic;
    if (!identity || actual != slot || apic != g_cpus[slot].apic_id) {
        reject(cpu, TSC_REASON_IDENTITY); return;
    }
    x->ap_send = tsc_ordered(); x->ack = generation;
#if HOBBYOS_TSC_CLOCK_TEST == 2
    /* Simulated AP divergence; the raw event explicitly retains these operands. */
    x->ap_receive += UINT64_C(1000000000);
    x->ap_send += UINT64_C(1000000000);
#endif
    cpu->rounds = generation;
    __atomic_store_n(&cpu->acknowledged, generation, __ATOMIC_RELEASE);
}

static bool exchange(cpu_slot_t slot, uint32_t generation)
{
    tsc_cpu_t *cpu = &g_tsc_cpu[slot];
    tsc_exchange_t *x = &cpu->exchange[generation - 1u];
    hpet_clock_sample_t start;
    if (!hpet_read_clock_sample(&start) || !start.valid) return false;
    x->generation = generation;
    x->bsp_send = tsc_ordered();
    __atomic_store_n(&cpu->request, generation, __ATOMIC_RELEASE);
    for (unsigned poll = 0; poll < TSC_POLL_LIMIT; ++poll) {
        uint32_t ack = __atomic_load_n(&cpu->acknowledged, __ATOMIC_ACQUIRE);
        if (ack == generation) {
            x->bsp_receive = tsc_ordered();
            return x->ack == generation;
        }
        if (ack > generation || __atomic_load_n(&cpu->status, __ATOMIC_ACQUIRE) != TSC_PREPARED)
            return false;
        hpet_clock_sample_t now;
        if (!hpet_read_clock_sample(&now) || !now.valid || now.ns < start.ns ||
            now.ns - start.ns > TSC_POLL_TIMEOUT_NS) return false;
        __asm__ volatile("pause" ::: "memory");
    }
    return false;
}

bool tsc_clocksource_select(void)
{
    cpu_slot_t actual, bsp = smp_bsp_cpu_slot();
    if (irq_is_enabled() || !cpu_local_current_slot(&actual) || actual != bsp ||
        !g_cpu_count || g_cpu_count > HOBBYOS_MAX_CPUS || bsp >= g_cpu_count ||
        __atomic_exchange_n(&g_tsc_decided, 1, __ATOMIC_ACQ_REL)) return false;
    uint64_t lower = TSC_MIN_HZ, upper = TSC_MAX_HZ, announced = 0;
    for (cpu_slot_t slot = 0; slot < g_cpu_count; ++slot) {
        const tsc_cpu_t *cpu = &g_tsc_cpu[slot];
        if (__atomic_load_n(&cpu->status, __ATOMIC_ACQUIRE) != TSC_PREPARED) {
            g_tsc_reason = TSC_REASON_CAPABILITY; return false;
        }
        if (cpu->frequency_lower > lower) lower = cpu->frequency_lower;
        if (cpu->frequency_upper < upper) upper = cpu->frequency_upper;
        if (cpu->announced_lower) {
            uint64_t rate = cpu->announced_lower + (cpu->announced_upper - cpu->announced_lower) / 2;
            if (announced && announced != rate) { g_tsc_reason = TSC_REASON_RATE; return false; }
            announced = rate;
        }
    }
    if (lower > upper) { g_tsc_reason = TSC_REASON_RATE; return false; }
    for (cpu_slot_t slot = 0; slot < g_cpu_count; ++slot)
        if (!candidate_interval(&g_tsc_cpu[slot], &lower, &upper)) {
            g_tsc_reason = TSC_REASON_RATE; return false;
        }
    uint64_t frequency = announced ? announced : lower + (upper - lower) / 2;
    if (frequency < lower || frequency > upper) {
        g_tsc_reason = TSC_REASON_RATE; return false;
    }
    for (cpu_slot_t slot = 0; slot < g_cpu_count; ++slot) {
        tsc_cpu_t *cpu = &g_tsc_cpu[slot];
        for (unsigned i = 1; i < TSC_CALIBRATION_POINTS; ++i) {
            uint64_t lo, hi;
            if (!tsc_frequency_interval(&cpu->points[i - 1], &cpu->points[i], &lo, &hi) ||
                !tsc_rate_contains(lo, hi, frequency)) {
                g_tsc_reason = TSC_REASON_RATE; return false;
            }
        }
    }
    /* Visit every AP in each round. Batching all rounds of one AP ages its
     * newest observation through every later AP before the common epoch.
     * Interleaving keeps the same population and uncertainty proof while
     * reducing that avoidable age; every raw round remains part of the proof. */
    for (uint32_t round = 1; round <= TSC_SYNC_ROUNDS; ++round)
        for (cpu_slot_t slot = 0; slot < g_cpu_count; ++slot)
            if (slot != bsp && !exchange(slot, round)) {
                g_tsc_reason = TSC_REASON_TIMEOUT; return false;
            }
    g_tsc_sync_reference = tsc_ordered();
    for (cpu_slot_t slot = 0; slot < g_cpu_count; ++slot) {
        tsc_cpu_t *cpu = &g_tsc_cpu[slot];
        int64_t lo = slot == bsp ? 0 : INT64_MIN, hi = slot == bsp ? 0 : INT64_MAX;
        for (unsigned i = 0; slot != bsp && i < TSC_SYNC_ROUNDS; ++i) {
            int64_t a, b;
            if (!tsc_exchange_bounds(&cpu->exchange[i], i + 1u, slot, g_cpus[slot].apic_id,
                                     g_tsc_sync_reference, &a, &b)) {
                g_tsc_reason = TSC_REASON_IDENTITY; return false;
            }
            if (a > lo) lo = a;
            if (b < hi) hi = b;
        }
        cpu->offset_lower = lo; cpu->offset_upper = hi;
        if (!tsc_pair_qualified(lo, hi, frequency)) { g_tsc_reason = TSC_REASON_OFFSET; return false; }
    }
    /* The origin is one retained BSP HPET bracket, never a fitted host time. */
    const tsc_reference_t *origin = &g_tsc_cpu[bsp].points[TSC_CALIBRATION_POINTS - 1];
    if (!tsc_conversion_prepare(frequency, origin->before + (origin->after - origin->before) / 2,
                                origin->ns, &g_tsc_conversion)) {
        g_tsc_reason = TSC_REASON_OVERFLOW; return false;
    }
    g_tsc_conversion_guard=(tsc_conversion_t){~g_tsc_conversion.frequency,
        ~g_tsc_conversion.multiplier,~g_tsc_conversion.origin_counter,~g_tsc_conversion.origin_ns};
    for (cpu_slot_t slot = 0; slot < g_cpu_count; ++slot) {
        tsc_cpu_t *cpu = &g_tsc_cpu[slot];
        cpu->last_counter = cpu->points[TSC_CALIBRATION_POINTS - 1].after;
        if (!tsc_convert(&g_tsc_conversion, cpu->last_counter, &cpu->last_ns)) {
            g_tsc_reason = TSC_REASON_OVERFLOW; return false;
        }
        cpu->last_reference_ns = cpu->last_ns;
        __atomic_store_n(&cpu->status, TSC_QUALIFIED, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_tsc_qualified, 1, __ATOMIC_RELEASE);
    return true;
}

static bool failed(tsc_cpu_t *cpu, tsc_reason_t reason)
{
    cpu->reason = reason;
    clocksource_invalidate();
    return false;
}

static tsc_reason_t repeated_counter(uint64_t last, uint64_t *counter)
{
    /* A low-rate architectural counter may repeat across two short calls.
     * Confirm progress against elapsed HPET time, never a read-count guess.
     * Read TSC after the reference so host descheduling cannot manufacture a
     * stale counter paired with a later reference timestamp. */
    uint64_t allowance, period=hpet_period_fs();
    hpet_clock_sample_t start;
    if (!period || period>UINT64_C(100000000) ||
        !tsc_muldiv(2,UINT64_C(1000000000),g_tsc_conversion.frequency,true,&allowance) ||
        !hpet_read_clock_sample(&start) || !start.valid || start.mode!=HPET_COUNTER_READ_SPLIT64_STABLE ||
        !start.ns || start.ns==UINT64_MAX) return TSC_REASON_REFERENCE;
    allowance+=2*((period+UINT64_C(999999))/UINT64_C(1000000));
    *counter=tsc_ordered();
    for (unsigned poll=0;poll<TSC_POLL_LIMIT;++poll) {
        if (*counter<last) return TSC_REASON_COUNTER;
        if (*counter>last) return TSC_REASON_NONE;
        hpet_clock_sample_t now;
        if (!hpet_read_clock_sample(&now) || !now.valid || now.mode!=start.mode ||
            now.ns<start.ns || now.ns==UINT64_MAX || hpet_period_fs()!=period)
            return TSC_REASON_REFERENCE;
        *counter=tsc_ordered();
        if (*counter<last) return TSC_REASON_COUNTER;
        if (*counter>last) return TSC_REASON_NONE;
        if (now.ns-start.ns>=allowance) return TSC_REASON_COUNTER;
        __asm__ volatile("pause" ::: "memory");
    }
    return TSC_REASON_REFERENCE;
}

bool tsc_clocksource_read_local(cpu_slot_t slot, clocksource_sample_t *out)
{
    if (!out || slot >= g_cpu_count || slot >= HOBBYOS_MAX_CPUS || irq_is_enabled() ||
        clocksource_current() != CLOCKSOURCE_TSC ||
        !__atomic_load_n(&g_tsc_qualified, __ATOMIC_ACQUIRE)) return false;
    tsc_cpu_t *cpu = &g_tsc_cpu[slot];
    if (__atomic_load_n(&cpu->status, __ATOMIC_ACQUIRE) != TSC_QUALIFIED)
        return failed(cpu, TSC_REASON_STATE);
    cpu_slot_t actual;
    if (!cpu_local_current_slot(&actual) || actual!=slot)
        return failed(cpu,TSC_REASON_IDENTITY);
    if ((g_tsc_conversion.frequency^g_tsc_conversion_guard.frequency)!=UINT64_MAX ||
        (g_tsc_conversion.multiplier^g_tsc_conversion_guard.multiplier)!=UINT64_MAX ||
        (g_tsc_conversion.origin_counter^g_tsc_conversion_guard.origin_counter)!=UINT64_MAX ||
        (g_tsc_conversion.origin_ns^g_tsc_conversion_guard.origin_ns)!=UINT64_MAX)
        return failed(cpu,TSC_REASON_STATE);
    if (__atomic_exchange_n(&cpu->busy, 1, __ATOMIC_ACQUIRE))
        return failed(cpu, TSC_REASON_REENTRY);
    tsc_reason_t reason = TSC_REASON_NONE;
    uint64_t counter = tsc_ordered(), ns = 0;
    if (counter < cpu->last_counter) reason = TSC_REASON_COUNTER;
    else if (counter == cpu->last_counter) reason = repeated_counter(cpu->last_counter,&counter);
    if (!reason && (!tsc_convert(&g_tsc_conversion, counter, &ns) || ns < cpu->last_ns ||
                   cpu->reads == UINT64_MAX)) reason = TSC_REASON_OVERFLOW;
    if (!reason && ns - cpu->last_reference_ns >= TSC_REFERENCE_NS) {
        if (cpu->references == UINT64_MAX) reason = TSC_REASON_OVERFLOW;
        else {
            ++cpu->references; cpu->reference_count = 0;
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
            uint64_t token=concurrency_measurement_reference_begin(slot);
#endif
#if defined(HOBBYOS_SELFTEST)
            cpu->diagnostic_previous = cpu->previous_reference;
#endif
            for (unsigned i = 0; i < TSC_REFERENCE_ATTEMPTS; ++i) {
                bool valid = reference(&cpu->reference[i]);
                ++cpu->reference_count;
                tsc_reference_result_t result = valid ? tsc_reference_classify(
                    &cpu->previous_reference, &cpu->reference[i], g_tsc_conversion.frequency) :
                    TSC_REFERENCE_INVALID;
                cpu->reference_result[i] = result;
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
                concurrency_measurement_native_reference_record(token,i+1,result,
                    g_tsc_conversion.frequency,&cpu->previous_reference,&cpu->reference[i]);
#endif
#if defined(HOBBYOS_IRQ_LATENCY) && HOBBYOS_IRQ_LATENCY
                uint64_t span=0;
                const tsc_reference_t *observed=&cpu->reference[i];
                if (observed->after>=observed->before &&
                    tsc_muldiv(observed->after-observed->before,UINT64_C(1000000000),
                               g_tsc_conversion.frequency,true,&span) &&
                    span>cpu->maximum_reference_ns) {
                    cpu->maximum_reference_ns=span;cpu->maximum_reference=*observed;
                    cpu->maximum_previous=cpu->previous_reference;cpu->maximum_result=result;
                }
#endif
                if (result == TSC_REFERENCE_ACCEPTED) {
                    cpu->previous_reference = cpu->reference[i];
                    cpu->last_reference_ns = ns;
                    break;
                }
                if (result != TSC_REFERENCE_UNCERTAIN || i + 1u == TSC_REFERENCE_ATTEMPTS) {
                    reason = TSC_REASON_RUNTIME_REFERENCE; break;
                }
            }
#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
            concurrency_measurement_reference_end(token);
#endif
        }
    }
    if (reason) failed(cpu, reason);
    bool valid = !reason && clocksource_current() == CLOCKSOURCE_TSC &&
                 clocksource_epoch() == TSC_NATIVE_EPOCH;
    if (valid) {
        cpu->last_counter = counter; cpu->last_ns = ns; ++cpu->reads;
        *out = (clocksource_sample_t){.counter = counter, .ns = ns,
            .epoch = TSC_NATIVE_EPOCH, .cpu = slot, .source = CLOCKSOURCE_TSC};
    }
    __atomic_store_n(&cpu->busy, 0, __ATOMIC_RELEASE);
    return valid;
}

bool tsc_clocksource_global_floor(uint64_t local_ns, uint64_t global_before)
{
    return local_ns >= global_before || global_before - local_ns <= TSC_PAIR_NS;
}

void tsc_clocksource_report(void)
{
    char line[1536];
    int n = ksnprintf(line, sizeof(line),
        "[TSC_SOURCE] version=1 calibration=2 qualified=%u reason=%u frequency=%llu multiplier=%llu shift=%u origin_counter=%llu origin_ns=%llu sync_reference=%llu rate_ppm=%u relative_ppm=%u offset_ns=%llu pair_ns=%llu rounds=%u adjustment=0 fixture=%u\n",
        g_tsc_qualified, g_tsc_reason, (unsigned long long)g_tsc_conversion.frequency,
        (unsigned long long)g_tsc_conversion.multiplier, TSC_SCALE_SHIFT,
        (unsigned long long)g_tsc_conversion.origin_counter, (unsigned long long)g_tsc_conversion.origin_ns,
        (unsigned long long)g_tsc_sync_reference, TSC_RATE_PPM, TSC_RELATIVE_PPM,
        (unsigned long long)TSC_OFFSET_NS, (unsigned long long)TSC_PAIR_NS, TSC_SYNC_ROUNDS,
        HOBBYOS_TSC_CLOCK_TEST);
    if (n > 0 && (unsigned)n < sizeof(line)) serial_write_all(line);
    for (cpu_slot_t slot = 0; slot < g_cpu_count && slot < HOBBYOS_MAX_CPUS; ++slot) {
        const tsc_cpu_t *cpu = &g_tsc_cpu[slot];
        const tsc_capability_t *c = &cpu->capability;
        n = ksnprintf(line, sizeof(line),
            "[TSC_CPU] version=1 cpu=%u apic=%u status=%u reason=%u max=%u vendor_b=%u vendor_c=%u vendor_d=%u basic_c=%u basic_d=%u extmax=%u extended_d=%u invariant_d=%u structured_b=%u denominator=%u numerator=%u crystal=%u base_mhz=%u adjust_available=%u adjust_read=%u adjust_before=%llu adjust_after=%llu points=%u rounds=%u lower_hz=%llu upper_hz=%llu announced_lower=%llu announced_upper=%llu offset_lower=%lld offset_upper=%lld\n",
            slot, c->apic, cpu->status, cpu->reason, c->maximum, c->vendor_b, c->vendor_c, c->vendor_d,
            c->basic_c, c->basic_d, c->extended_maximum, c->extended_d, c->invariant_d, c->structured_b,
            c->denominator, c->numerator, c->crystal, c->base_mhz, c->adjust_available, c->adjust_read,
            (unsigned long long)c->adjust_before, (unsigned long long)c->adjust_after,
            cpu->prepared_points, __atomic_load_n(&cpu->acknowledged,__ATOMIC_ACQUIRE), (unsigned long long)cpu->frequency_lower,
            (unsigned long long)cpu->frequency_upper, (unsigned long long)cpu->announced_lower,
            (unsigned long long)cpu->announced_upper, (long long)cpu->offset_lower, (long long)cpu->offset_upper);
        if (n > 0 && (unsigned)n < sizeof(line)) serial_write_all(line);
        for (unsigned i = 0; i < cpu->prepared_points; ++i) {
            boot_activity_progress();
            const tsc_reference_t *p = &cpu->points[i];
            n = ksnprintf(line, sizeof(line),
                "[TSC_POINT] version=1 cpu=%u index=%u before=%llu after=%llu ticks=%llu ns=%llu period=%llu mode=%u retries=%u valid=%u\n",
                slot, i, (unsigned long long)p->before, (unsigned long long)p->after,
                (unsigned long long)p->ticks, (unsigned long long)p->ns,
                (unsigned long long)p->period_fs, p->mode, p->retries, p->valid);
            if (n > 0 && (unsigned)n < sizeof(line)) serial_write_all(line);
        }
        for (unsigned i = 0; i < cpu->request; ++i) {
            boot_activity_progress();
            /* A timed-out responder may still own its result fields. Only a
             * completed release/acquire ACK permits reading them for export. */
            tsc_exchange_t retained = {.generation=i+1u,.bsp_send=cpu->exchange[i].bsp_send};
            if (__atomic_load_n(&cpu->acknowledged,__ATOMIC_ACQUIRE) >= i+1u)
                retained=cpu->exchange[i];
            const tsc_exchange_t *x = &retained;
            n = ksnprintf(line, sizeof(line),
                "[TSC_EXCHANGE] version=1 cpu=%u index=%u generation=%u ack=%u slot=%u apic=%u bsp_send=%llu ap_receive=%llu ap_send=%llu bsp_receive=%llu\n",
                slot, i, x->generation, x->ack, x->slot, x->apic,
                (unsigned long long)x->bsp_send, (unsigned long long)x->ap_receive,
                (unsigned long long)x->ap_send, (unsigned long long)x->bsp_receive);
            if (n > 0 && (unsigned)n < sizeof(line)) serial_write_all(line);
        }
    }
}

uint64_t tsc_clocksource_origin_ns(void)
{
    return __atomic_load_n(&g_tsc_qualified,__ATOMIC_ACQUIRE) ? g_tsc_conversion.origin_ns : 0;
}

#if defined(HOBBYOS_SELFTEST)
tsc_fault_record_t g_tsc_fault_record;

bool tsc_clocksource_diagnostic(cpu_slot_t slot, tsc_diagnostic_t *out)
{
    clocksource_sample_t sample;
    if (!out || !tsc_clocksource_read_local(slot, &sample)) return false;
    const tsc_cpu_t *cpu=&g_tsc_cpu[slot];
    *out=(tsc_diagnostic_t){.sample=sample,.conversion=g_tsc_conversion,
        .previous=cpu->diagnostic_previous,.reads=cpu->reads,.windows=cpu->references,
        .last_reference_ns=cpu->last_reference_ns,.apic=cpu->capability.apic,
        .count=cpu->reference_count};
    for (unsigned i=0;i<cpu->reference_count;++i) {
        out->references[i]=cpu->reference[i];out->result[i]=cpu->reference_result[i];
    }
    return true;
}

bool tsc_clocksource_fault(cpu_slot_t slot, uint32_t kind, uint32_t *reason,
                          tsc_diagnostic_t *snapshot)
{
    cpu_slot_t actual;
    if (!reason || !snapshot || irq_is_enabled() || !cpu_local_current_slot(&actual) || actual!=slot ||
        clocksource_current()!=CLOCKSOURCE_TSC || kind<1 || kind>4 ||
        g_tsc_fault_record.state) return false;
    tsc_cpu_t *cpu=&g_tsc_cpu[slot];
    clocksource_sample_t original={.counter=17,.ns=19,.epoch=23,.cpu=slot,.retries=29,.source=CLOCKSOURCE_TSC};
    g_tsc_fault_record=(tsc_fault_record_t){.kind=kind,.slot=slot,.apic=cpu->capability.apic,
        .first=UINT32_MAX,.second=UINT32_MAX,.before_source=CLOCKSOURCE_TSC,.before_epoch=clocksource_epoch(),
        .original=original,.sample=original};
    __atomic_store_n(&g_tsc_fault_record.state,1,__ATOMIC_RELEASE);
    if (kind==1) cpu->last_counter=UINT64_MAX;
    if (kind==2) g_tsc_conversion.multiplier^=1;
    if (kind==3) cpu->busy=1;
    if (kind==4) {
        /* Move only the retained test reference by a quarter second. The
         * architectural TSC, HPET and public conversion remain untouched. */
        uint64_t delta=g_tsc_conversion.frequency/4;
        if (cpu->last_ns<TSC_REFERENCE_NS || cpu->previous_reference.before<=delta)
            return false;
        cpu->previous_reference.before-=delta;
        cpu->previous_reference.after-=delta;
        cpu->last_reference_ns=cpu->last_ns-TSC_REFERENCE_NS;
    }
    __atomic_store_n(&g_tsc_fault_record.state,2,__ATOMIC_RELEASE);
    bool first=clocksource_read_local(slot,&g_tsc_fault_record.sample);
    g_tsc_fault_record.first=first;
    __atomic_store_n(&g_tsc_fault_record.state,3,__ATOMIC_RELEASE);
    bool second=clocksource_read_local(slot,&g_tsc_fault_record.sample);
    g_tsc_fault_record.second=second;
    __atomic_store_n(&g_tsc_fault_record.state,4,__ATOMIC_RELEASE);
    *reason=cpu->reason;
    *snapshot=(tsc_diagnostic_t){.conversion=g_tsc_conversion,
        .previous=cpu->diagnostic_previous,.count=kind==4 ? cpu->reference_count : 0};
    for (unsigned i=0;i<snapshot->count;++i) {
        snapshot->references[i]=cpu->reference[i];snapshot->result[i]=cpu->reference_result[i];
    }
    g_tsc_fault_record.reason=cpu->reason;g_tsc_fault_record.diagnostic=*snapshot;
    __atomic_store_n(&g_tsc_fault_record.state,5,__ATOMIC_RELEASE);
    return !first && !second && !memcmp(&g_tsc_fault_record.sample,&original,sizeof(original)) &&
        clocksource_current()==CLOCKSOURCE_FAILED && clocksource_epoch()==5;
}
#endif

#if defined(HOBBYOS_IRQ_LATENCY) && HOBBYOS_IRQ_LATENCY
bool tsc_clocksource_terminal(cpu_slot_t slot, clocksource_terminal_t *out)
{
    if (!out || irq_is_enabled() || slot>=g_cpu_count || slot>=HOBBYOS_MAX_CPUS) return false;
    const tsc_cpu_t *cpu=&g_tsc_cpu[slot];
    if (__atomic_load_n(&cpu->busy,__ATOMIC_ACQUIRE)) return false;
    *out=(clocksource_terminal_t){.reads=cpu->reads,.references=cpu->references,
        .maximum_reference_ns=cpu->maximum_reference_ns,.last_tsc=cpu->last_counter,
        .last_ns=cpu->last_ns,.epoch=clocksource_epoch(),.source=clocksource_current(),
        .reason=cpu->reason,.native_maximum=cpu->maximum_reference,
        .native_previous=cpu->maximum_previous,.native_conversion=g_tsc_conversion,
        .native_result=cpu->maximum_result};
    return true;
}
#endif
