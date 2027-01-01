/* Execute the real scheduler helper with explicit emergency boundary events. */
#include <assert.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "smp/smp_topology.h"

volatile int g_panic_in_progress;
static jmp_buf terminal;
static bool interrupts_enabled, known, publish_on_lookup;
static cpu_slot_t configured_slot, returned_slot;
static unsigned lookups, serial_calls, apic_reads, decimal_calls;

static bool irq_is_enabled(void) { return interrupts_enabled; }
static bool cpu_local_current_slot(cpu_slot_t *slot)
{
    ++lookups;
    if (publish_on_lookup) g_panic_in_progress = 1;
    *slot = CPU_SLOT_INVALID;
    if (g_panic_in_progress || !known) return false;
    *slot = configured_slot;
    return true;
}
static uint32_t lapic_get_id(void) { ++apic_reads; return 2; }
static void serial_write_all(const char *text) { assert(text); ++serial_calls; }
static void sched_serial_dec(uint64_t number) { assert(number == 2); ++decimal_calls; }
static void __attribute__((noreturn)) kpanic(const char *text)
{ assert(text); longjmp(terminal, 1); }
static void __attribute__((noreturn, unused)) panic_halt_secondary(void)
{ longjmp(terminal, 2); }

#include SCHEDULER_IDENTITY_SOURCE

static void reset(void)
{
    g_panic_in_progress = 0;
    interrupts_enabled = publish_on_lookup = false;
    known = true; configured_slot = 3; returned_slot = CPU_SLOT_INVALID;
    lookups = serial_calls = apic_reads = decimal_calls = 0;
}
static int invoke(void)
{
    int outcome = setjmp(terminal);
    if (!outcome) returned_slot = current_cpu_slot_pinned_or_panic();
    return outcome;
}
static void expect_secondary(void)
{
    int outcome = invoke();
    assert(outcome == 2);
    assert(lookups == 1 && serial_calls == 0 && apic_reads == 0 && decimal_calls == 0);
}
int main(void)
{
    reset();
    assert(invoke() == 0 && returned_slot == 3 && lookups == 1 && !serial_calls && !apic_reads);
    reset(); known = false;
    assert(invoke() == 1 && serial_calls == 2 && apic_reads == 1 && decimal_calls == 1);
    reset(); configured_slot = HOBBYOS_MAX_CPUS;
    assert(invoke() == 1 && serial_calls == 2 && apic_reads == 1);
    reset(); interrupts_enabled = true;
    assert(invoke() == 1 && lookups == 0 && !serial_calls && !apic_reads);
    reset(); g_panic_in_progress = 1;
    expect_secondary();
    reset(); publish_on_lookup = true;
    expect_secondary();
    puts("SCHEDULER_PANIC_IDENTITY: PASS cases=6 peer=QUIET late_publication=HALTED unknown=REJECTED pin=REQUIRED");
    return 0;
}
