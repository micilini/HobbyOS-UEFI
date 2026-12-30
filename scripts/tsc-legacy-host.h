#ifndef HOBBYOS_TSC_LEGACY_HOST_H
#define HOBBYOS_TSC_LEGACY_HOST_H
/* Legacy HPET/KVM suites retain their oracles and execute the new controller
 * with their original unsupported CPUID domain. No native algorithm is mocked. */
#define HOBBYOS_TSC_HOSTED 1
#include "../kernel/src/core/tsc_clocksource.c"
#include "../kernel/src/core/tsc_qualification.c"

void boot_activity_progress(void) {}

uint64_t tsc_hosted_counter(void) {return irq_latency_host_read_tsc();}
bool cpu_local_arch_id(uint32_t *out)
{
    cpu_slot_t slot;
    if (!out || !cpu_local_current_slot(&slot) || slot>=g_cpu_count) return false;
    *out=g_cpus[slot].apic_id;return true;
}
bool hpet_read_counter_sample(hpet_counter_sample_t *out)
{
    hpet_clock_sample_t sample;
    bool valid=hpet_read_clock_sample(&sample);
    *out=(hpet_counter_sample_t){.ticks=sample.ticks,.retries=sample.retries,
        .mode=sample.mode,.valid=valid && sample.valid};
    return valid;
}
uint64_t hpet_counter_to_ns(uint64_t ticks) {return ticks*10;}
bool hpet_read_counter_tsc_bracket(hpet_counter_sample_t *out,uint64_t *before,uint64_t *after)
{
    *before=tsc_hosted_counter();bool valid=hpet_read_counter_sample(out);
    *after=tsc_hosted_counter();return valid;
}
void hpet_counter_stats_snapshot(hpet_counter_stats_t *out)
{
    *out=(hpet_counter_stats_t){.counter_width_bits=64,.read_mode=HPET_COUNTER_READ_SPLIT64_STABLE};
}
#endif
