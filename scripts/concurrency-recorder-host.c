/* Actual recorder/exporter; only IRQ, CPU, clock and serial boundaries differ. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel/src/core/concurrency_measurement.h"
#include "kernel/src/core/clocksource.h"
#include "kernel/src/timer/hpet.h"

#define CHECK(condition, name) do { if (!(condition)) { \
    fprintf(stderr, "RECORDER_CAPACITY_ASSERT: %s\n", name); exit(42); \
} } while (0)

static bool interrupts_enabled = true;
static uint32_t current_slot;
static uint64_t synthetic_ns;
static clocksource_id_t provider = CLOCKSOURCE_HPET;
static uint32_t exported[HOBBYOS_MAX_CPUS];
static uint64_t first_ns[HOBBYOS_MAX_CPUS];
static unsigned session_lines;
static int queue_identity;
uint32_t g_cpu_count = 24;

irq_flags_t irq_save(void)
{
    irq_flags_t previous = interrupts_enabled ? 512u : 0u;
    interrupts_enabled = false;
    return previous;
}
void irq_restore(irq_flags_t flags) { interrupts_enabled = (flags & 512u) != 0; }
bool irq_is_enabled(void) { return interrupts_enabled; }
bool cpu_local_current_slot(cpu_slot_t *out) { *out = current_slot; return true; }
clocksource_id_t clocksource_current(void) { return provider; }
uint64_t clocksource_epoch(void) { return 1; }
uint64_t hpet_period_fs(void) { return 10000000; }
bool hpet_read_clock_sample(hpet_clock_sample_t *out)
{
    synthetic_ns += 10;
    *out = (hpet_clock_sample_t){.ns=synthetic_ns, .valid=true};
    return true;
}
bool clocksource_read_local(cpu_slot_t cpu, clocksource_sample_t *out)
{
    synthetic_ns += 10;
    *out = (clocksource_sample_t){.cpu=cpu, .source=provider, .epoch=1, .ns=synthetic_ns};
    return true;
}

/* Decode the actual packed stream independently, without retaining its bytes. */
void serial_write_all(const char *line)
{
    size_t length = strlen(line);
    CHECK(length >= 2 && line[0] == '\n' && line[length-1] == '\n', "atomic export line");
    if (strstr(line, "[CONCURRENCY][SESSION] ")) ++session_lines;
    if (!strstr(line, "[CONCURRENCY][PACKED] ")) return;
    unsigned cpu, first, count;
    unsigned long long base;
    char data[896];
    CHECK(sscanf(line, "\n[CONCURRENCY][PACKED] cpu=%u first=%u count=%u base_ns=%llu samples=%895s",
                 &cpu, &first, &count, &base, data) == 5, "packed header");
    CHECK(cpu < g_cpu_count && first == exported[cpu] && count && count <= 16, "packed population");
    char *cursor = data;
    uint64_t previous = base;
    for (unsigned i=0; i<count; ++i) {
        uint64_t fields[4];
        for (unsigned j=0; j<4; ++j) {
            char *end;
            fields[j] = strtoull(cursor, &end, 16);
            CHECK(end != cursor && *end == (j < 3 ? ',' : i+1 < count ? ';' : '\0'), "packed delimiters");
            cursor = end + (*end != '\0');
        }
        uint64_t before = previous + fields[0];
        CHECK(before == first_ns[cpu] + UINT64_C(30) * (first+i) &&
              fields[1] == 10 && fields[2] == 10 && fields[3] == 1, "packed exact interval");
        previous = before;
    }
    CHECK(!*cursor, "packed trailing data");
    exported[cpu] += count;
}

#include "kernel/src/shell/commands/cmd_concurrency.c"

static void run_case(const char *name, const uint32_t *counts, bool require_complete)
{
    task_handle_t handle = {.id=11, .lifecycle_generation=7};
    uint64_t generation = 1;
    memset(exported, 0, sizeof(exported));
    memset(first_ns, 0, sizeof(first_ns));
    session_lines = 0;
    current_slot = 0;
    CHECK(concurrency_measurement_prepare(&handle, &generation, 1), "prepare");
    irq_flags_t flags = irq_save();
    CHECK(concurrency_measurement_activate(&queue_identity), "activate");
    uint64_t expected_dropped = 0, requested = 0;
    for (current_slot=0; current_slot<g_cpu_count; ++current_slot) {
        first_ns[current_slot] = synthetic_ns + 10;
        for (uint32_t i=0; i<counts[current_slot]; ++i) {
            uint64_t token = concurrency_measurement_tick_begin(current_slot);
            CHECK(token, "tick admission");
            concurrency_measurement_account_end(concurrency_measurement_account_begin(token));
            concurrency_measurement_tick_complete(token);
        }
        requested += counts[current_slot];
        if (counts[current_slot] > CONCURRENCY_ACCOUNT_CAPACITY)
            expected_dropped += counts[current_slot] - CONCURRENCY_ACCOUNT_CAPACITY;
    }
    current_slot = 0;
    concurrency_measurement_close();
    irq_restore(flags);
    const concurrency_snapshot_t *snapshot = concurrency_measurement_snapshot();
    CHECK(snapshot && snapshot->begin_valid && snapshot->end_valid && !snapshot->invalid, "closed snapshot");
    CHECK(snapshot->dropped == expected_dropped, "exact overflow count");
    if (require_complete) CHECK(!snapshot->dropped, "budget has complete intervals");
    for (unsigned cpu=0; cpu<g_cpu_count; ++cpu) {
        const concurrency_cpu_t *recorded = &snapshot->cpu[cpu];
        CHECK(recorded->accounting_calls == counts[cpu] && recorded->intervals == counts[cpu] &&
              recorded->eligible_ticks == counts[cpu] && recorded->decision_ticks == counts[cpu], "tick conservation");
        uint32_t kept = counts[cpu] < CONCURRENCY_ACCOUNT_CAPACITY ? counts[cpu] : CONCURRENCY_ACCOUNT_CAPACITY;
        for (uint32_t i=0; i<kept; ++i)
            CHECK(recorded->account[i].before_ns == first_ns[cpu] + UINT64_C(30)*i &&
                  recorded->account[i].after_ns == recorded->account[i].before_ns+10 &&
                  recorded->account[i].empty_after_ns == recorded->account[i].after_ns+10 &&
                  recorded->account[i].valid == 1, "stored exact interval");
    }
    bool accepted = export_measurement();
    CHECK(accepted == (expected_dropped == 0), "overflow exporter refusal");
    CHECK(session_lines == 1 && !g_record_errors, "complete export framing");
    for (unsigned cpu=0; cpu<g_cpu_count; ++cpu)
        CHECK(exported[cpu] == (counts[cpu] < CONCURRENCY_ACCOUNT_CAPACITY ? counts[cpu] : CONCURRENCY_ACCOUNT_CAPACITY), "exported sample conservation");
    CHECK(concurrency_measurement_release(), "release");
    printf("RECORDER_CAPACITY_CASE name=%s source=%u requested=%llu dropped=%llu accepted=%u capacity=%u\n",
           name, (unsigned)provider, (unsigned long long)requested,
           (unsigned long long)expected_dropped, accepted, CONCURRENCY_ACCOUNT_CAPACITY);
}

int main(int argc, char **argv)
{
    bool historical = argc == 2 && !strcmp(argv[1], "--historical-capacity");
    CHECK(argc == 1 || historical, "arguments");
    if (historical) CHECK(CONCURRENCY_ACCOUNT_CAPACITY == 8192, "historical input capacity");
    const uint32_t observed[24] = {6237,8435,8474,8417,8472,8516,8498,8409,
        8499,8461,8517,8466,8484,8450,8395,8425,8430,8458,8487,8462,8397,8436,8435,8435};
    /* Independent workload budgets: 30,000 ms completion plus 3,000 ms window,
     * at the unchanged nominal 1,000 us clockevent period. */
    uint32_t budget[24] = {0}; budget[0] = budget[23] = 33000;
    uint32_t exact[24] = {0}; exact[1] = CONCURRENCY_ACCOUNT_CAPACITY;
    uint32_t overflow[24] = {0};
    overflow[1] = overflow[23] = CONCURRENCY_ACCOUNT_CAPACITY + 1u;
    const clocksource_id_t providers[] = {CLOCKSOURCE_HPET, CLOCKSOURCE_KVM, CLOCKSOURCE_TSC};
    for (unsigned i=0; i<3; ++i) {
        provider = providers[i];
        run_case("observed-counts", observed, !historical);
        run_case("existing-budget", budget, !historical);
        run_case("exact-capacity", exact, true);
        run_case("overflow", overflow, false);
    }
    puts(historical ? "RECORDER_CAPACITY_HISTORICAL_REJECTION: PASS" : "RECORDER_CAPACITY_BUDGET_AND_OVERFLOW: PASS");
    return 0;
}
