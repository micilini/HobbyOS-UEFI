/* Actual event recorder and exporter. IRQ/clock/serial are controlled seams. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel/src/core/concurrency_measurement.h"
#include "kernel/src/core/clocksource.h"
#include "kernel/src/timer/hpet.h"

#define CHECK(value, name) do { if (!(value)) { \
    fprintf(stderr, "EVENT_CAPACITY_ASSERT: %s\n", name); exit(42); \
} } while (0)

static bool enabled = true;
static uint64_t now, first_event_ns;
static unsigned exported, sessions;
static uint32_t current_slot;
static int queue;
static clocksource_id_t provider;
uint32_t g_cpu_count = 24;
irq_flags_t irq_save(void) { irq_flags_t f = enabled ? 512 : 0; enabled = false; return f; }
void irq_restore(irq_flags_t f) { enabled = (f & 512) != 0; }
bool irq_is_enabled(void) { return enabled; }
bool cpu_local_current_slot(cpu_slot_t *out) { *out = current_slot; return true; }
clocksource_id_t clocksource_current(void) { return provider; }
uint64_t clocksource_epoch(void) { return 1; }
uint64_t hpet_period_fs(void) { return 10000000; }
bool hpet_read_clock_sample(hpet_clock_sample_t *out)
{ now += 10; *out = (hpet_clock_sample_t){.ns=now, .valid=true}; return true; }
bool clocksource_read_local(cpu_slot_t slot, clocksource_sample_t *out)
{
    now += 10;
    *out = (clocksource_sample_t){.cpu=slot, .source=provider, .epoch=1, .ns=now};
    return true;
}
void serial_write_all(const char *line)
{
    size_t length = strlen(line);
    CHECK(length > 1 && line[0] == '\n' && line[length-1] == '\n', "atomic export");
    if (strstr(line, "[CONCURRENCY][SESSION] ")) ++sessions;
    if (!strstr(line, "[CONCURRENCY][EVENT] ")) return;
    unsigned sequence, kind, slot, aux, valid;
    unsigned long long id, life, wait, wake, ns;
    CHECK(sscanf(line, "\n[CONCURRENCY][EVENT] sequence=%u kind=%u task_id=%llu "
        "lifecycle=%llu wait_generation=%llu wake_sequence=%llu slot=%u ns=%llu aux=%u valid=%u",
        &sequence, &kind, &id, &life, &wait, &wake, &slot, &ns, &aux, &valid) == 10,
        "event export fields");
    CHECK(sequence == exported && kind == CONCURRENCY_HANDOFF && id == 11 && life == 7 &&
        wait == 2 && wake == (uint64_t)exported + 1 && slot == exported % 24 &&
        ns == first_event_ns + (uint64_t)exported * 10 && aux == exported && valid == 1,
        "exact event export");
    ++exported;
}
#include "kernel/src/shell/commands/cmd_concurrency.c"

static void exercise(unsigned count, bool complete)
{
    task_handle_t handle = {.id=11, .lifecycle_generation=7};
    uint64_t initial_wait = 1;
    exported = sessions = 0;
    current_slot = 0;
    CHECK(concurrency_measurement_prepare(&handle, &initial_wait, 1), "prepare");
    irq_flags_t flags = irq_save();
    CHECK(concurrency_measurement_activate(&queue), "activate");
    first_event_ns = now + 10;
    for (unsigned i = 0; i < count; ++i) {
        current_slot = i % 24;
        concurrency_measurement_event(CONCURRENCY_HANDOFF, 11, 7, 2,
                                      (uint64_t)i + 1, i % 24, i);
    }
    current_slot = 0;
    concurrency_measurement_close();
    irq_restore(flags);
    const concurrency_snapshot_t *s = concurrency_measurement_snapshot();
    unsigned kept = count < CONCURRENCY_EVENT_CAPACITY ? count : CONCURRENCY_EVENT_CAPACITY;
    CHECK(s && s->begin_valid && s->end_valid && !s->invalid, "closed valid snapshot");
    CHECK(s->events == count && s->dropped == count - kept, "exact event overflow");
    if (complete) CHECK(s->dropped == 0, "observed population fits");
    for (unsigned i = 0; i < kept; ++i) {
        const concurrency_event_t *e = &s->event[i];
        CHECK(e->id == 11 && e->lifecycle == 7 && e->wait_generation == 2 &&
            e->wake_sequence == (uint64_t)i + 1 && e->slot == i % 24 &&
            e->kind == CONCURRENCY_HANDOFF && e->aux == i && e->valid == 1 &&
            e->ns == first_event_ns + (uint64_t)i * 10, "exact stored event");
    }
    CHECK(export_measurement() == (count == kept), "overflow export refusal");
    CHECK(exported == kept && sessions == 1 && !g_record_errors, "export conservation");
    CHECK(concurrency_measurement_release(), "release");
    printf("EVENT_CAPACITY source=%u requested=%u stored=%u dropped=%u capacity=%u PASS\n",
           provider, count, kept, count-kept, CONCURRENCY_EVENT_CAPACITY);
}
int main(int argc, char **argv)
{
    bool historical = argc == 2 && !strcmp(argv[1], "--historical");
    CHECK(argc == 1 || historical, "arguments");
    if (historical) CHECK(CONCURRENCY_EVENT_CAPACITY == 32768, "legacy capacity");
    for (unsigned i = 0; i < 3; ++i) {
        provider = (clocksource_id_t[]){CLOCKSOURCE_HPET, CLOCKSOURCE_KVM, CLOCKSOURCE_TSC}[i];
        exercise(33031, !historical);
        exercise(historical ? 32768 : 65536, true);
        exercise(historical ? 32769 : 65537, false);
    }
    return 0;
}
