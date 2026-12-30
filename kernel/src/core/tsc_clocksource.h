#ifndef HOBBYOS_TSC_CLOCKSOURCE_H
#define HOBBYOS_TSC_CLOCKSOURCE_H

#include "clocksource.h"
#include "tsc_qualification.h"

/* Owning-CPU preparation follows GS/main-root binding, with IF=0. No MSR is
 * written. Mailboxes are serviced only in the existing AP boot release wait. */
void tsc_clocksource_prepare_local(cpu_slot_t slot);
void tsc_clocksource_boot_poll(cpu_slot_t slot);
bool tsc_clocksource_select(void);
bool tsc_clocksource_read_local(cpu_slot_t slot, clocksource_sample_t *out);
void tsc_clocksource_report(void);
bool tsc_clocksource_global_floor(uint64_t local_ns, uint64_t global_before);
uint64_t tsc_clocksource_origin_ns(void);
#if defined(HOBBYOS_SELFTEST)
typedef struct {
    clocksource_sample_t sample;
    tsc_conversion_t conversion;
    tsc_reference_t previous, references[TSC_REFERENCE_ATTEMPTS];
    uint64_t reads, windows, last_reference_ns;
    uint32_t apic, count, result[TSC_REFERENCE_ATTEMPTS];
} tsc_diagnostic_t;
typedef struct {
    uint32_t state, kind, slot, apic, reason, first, second, before_source;
    uint64_t before_epoch;
    clocksource_sample_t original, sample;
    tsc_diagnostic_t diagnostic;
} tsc_fault_record_t;
extern tsc_fault_record_t g_tsc_fault_record;
/* Both interfaces require IF=0 and the current CPU. No remote writer exists. */
bool tsc_clocksource_diagnostic(cpu_slot_t slot, tsc_diagnostic_t *out);
bool tsc_clocksource_fault(cpu_slot_t slot, uint32_t kind, uint32_t *reason,
                          tsc_diagnostic_t *snapshot);
#endif
#if defined(HOBBYOS_IRQ_LATENCY) && HOBBYOS_IRQ_LATENCY
bool tsc_clocksource_terminal(cpu_slot_t slot, clocksource_terminal_t *out);
#endif

#endif
