/* The production sampler is linked separately. The oracle indexes the
 * generator's task numbers directly and uses host 128-bit arithmetic. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../kernel/src/core/task_metrics.h"

_Static_assert(TASK_CPU_BASELINE_MAX == 4096, "exercise the production bound");
_Static_assert(sizeof(task_cpu_sampler_t) == 196648, "preserve static storage");
enum { LIMIT = TASK_CPU_BASELINE_MAX, ROWS = LIMIT + 17, FRAMES = 6 };
static task_cpu_sampler_t sampler, saved;
static task_snapshot_t rows[ROWS], inputs[ROWS];
static task_cpu_sample_t samples[ROWS + 1];
static uint32_t order[ROWS];
static uint64_t runtime[ROWS], generation[ROWS], previous[ROWS], previous_life[ROWS];
static uint32_t seed = 0x95621cab;
static char trace[256];

#ifdef SAMPLER_PROBES
extern unsigned probe_max_depth, probe_queries, probe_comparisons, probe_passes;
static unsigned worst_depth, most_passes;
#endif

#define REQUIRE(predicate, reason) do { \
    if (!(predicate)) { fprintf(stderr, "TASK_SAMPLER_FAIL %s\n", reason); exit(1); } \
} while (0)

void serial_write_all(const char *s)
{
    REQUIRE(strlen(trace) + strlen(s) < sizeof(trace), "diagnostic_length");
    strcat(trace, s);
}

static uint32_t random32(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed;
}

static task_snapshot_t row(task_id_t id, uint64_t life, uint64_t ns)
{
    return (task_snapshot_t){.id = id, .lifecycle_generation = life,
        .runtime_ns_total = ns, .state = TASK_RUNNING};
}

static void take(uint32_t n, uint64_t now)
{
    REQUIRE(n <= ROWS, "fixture_capacity");
    memcpy(inputs, rows, n * sizeof(*rows));
    memset(samples, 0x5a, (n + 1) * sizeof(*samples));
    task_cpu_sample_t tail = samples[n];
    REQUIRE(task_cpu_sampler_sample(&sampler, rows, n, now, samples, n), "sample");
    REQUIRE(!memcmp(inputs, rows, n * sizeof(*rows)), "immutable_input");
    REQUIRE(samples[n].cpu_x10 == tail.cpu_x10 && samples[n].valid == tail.valid &&
            samples[n].anomalous == tail.anomalous, "output_capacity");
    REQUIRE(sampler.initialized && sampler.sample_time_ns == now, "sample_time");
}

static void expect(unsigned i, uint32_t cpu, bool valid, bool anomaly, const char *reason)
{
    REQUIRE(samples[i].valid == valid && samples[i].anomalous == anomaly &&
            samples[i].cpu_x10 == cpu, reason);
}

static void totals(uint64_t regressions, uint64_t over, uint64_t dropped)
{
    task_metrics_stats_t stats;
    task_metrics_stats_snapshot(&stats);
    REQUIRE(stats.runtime_regressions == regressions && stats.over_100_samples == over &&
            stats.dropped_baselines == dropped, "global_statistics");
}

static void identity(void)
{
    uint64_t high = 1ULL << 32;
    rows[0] = row(5, 3, 100);
    take(1, 1000);
    expect(0, 0, false, false, "first");
    rows[0] = row(5, 3 + high, 777);
    take(1, 2000);
    expect(0, 0, false, false, "reused_generation");
    rows[0].runtime_ns_total += 456;
    take(1, 3000);
    expect(0, 456, true, false, "generation_delta");
    rows[0] = row(5 + high, 3 + high, 0);
    take(1, 4000);
    expect(0, 0, false, false, "full_width_id");
    rows[0] = row(5 + high, 3, 900);
    rows[1] = row(5 + high, 3 + high, 800);
    rows[2] = row(UINT64_MAX, UINT64_MAX, 7);
    take(3, 5000);
    expect(0, 0, false, false, "generation_again");
    expect(1, 800, true, false, "same_id_different_life");
    expect(2, 0, false, false, "maximum_identity");
    rows[0] = row(UINT64_MAX, UINT64_MAX, 30);
    rows[1] = row(5 + high, 3 + high, 830);
    rows[2] = row(5 + high, 3, 931);
    take(3, 6000);
    expect(0, 23, true, false, "maximum_delta");
    expect(1, 30, true, false, "generation_order");
    expect(2, 31, true, false, "generation_order");
    rows[0] = row(5 + high, 3 + high, 7);
    rows[0].state = TASK_ZOMBIE;
    rows[1] = row(7, 9, 8);
    rows[1].state = TASK_ZOMBIE;
    take(2, 7000);
    expect(0, 0, true, false, "zombie");
    expect(1, 0, true, false, "first_zombie");
    rows[0] = row(5 + high, 3, 2);
    take(1, 8000);
    expect(0, 0, false, false, "disappeared");
    REQUIRE(!sampler.anomalies && !sampler.dropped_baselines, "generation_counters");
    totals(0, 0, 0);
}

static void guards(void)
{
    rows[0] = row(1, 2, 7);
    take(1, 1000);
    saved = sampler;
    samples[0] = (task_cpu_sample_t){.valid = 1, .cpu_x10 = 99};
    REQUIRE(!task_cpu_sampler_sample(NULL, rows, 1, 2000, samples, 1) &&
            !task_cpu_sampler_sample(&sampler, NULL, 1, 2000, samples, 1) &&
            !task_cpu_sampler_sample(&sampler, rows, 1, 2000, NULL, 1) &&
            !task_cpu_sampler_sample(&sampler, rows, 1, 0, samples, 1) &&
            !task_cpu_sampler_sample(&sampler, rows, 2, 2000, samples, 1),
            "input_guards");
    REQUIRE(!memcmp(&sampler, &saved, sizeof(saved)) && samples[0].cpu_x10 == 99,
            "guard_no_side_effects");
    sampler.count = LIMIT + 1;
    REQUIRE(!task_cpu_sampler_sample(&sampler, rows, 1, 2000, samples, 1),
            "invalid_reference_count");
    sampler = saved;
    rows[0] = row(1, 0, 500);
    rows[1] = row(0, 2, 500);
    rows[2] = row(2, 3, 50);
    take(3, 2000);
    REQUIRE(sampler.count == 1 && sampler.dropped_baselines == 2, "unknown_identity");
    for (unsigned i = 0; i < 3; ++i)
        expect(i, 0, false, false, "unavailable");
    rows[2].runtime_ns_total = 250;
    take(3, 3000);
    expect(0, 0, false, false, "unknown_generation");
    expect(1, 0, false, false, "unknown_id");
    expect(2, 200, true, false, "neighbor_identity");
    take(0, 4000);
    REQUIRE(!sampler.count, "empty_frame");
    rows[0] = row(2, 3, 450);
    take(1, 5000);
    expect(0, 0, false, false, "empty_breaks_chain");
    task_cpu_sampler_reset(&sampler);
    REQUIRE(!sampler.initialized && !sampler.count && !sampler.sample_time_ns &&
            !sampler.dropped_baselines, "reset");
    totals(0, 0, 4);
}

static void arithmetic(void)
{
    uint64_t answer = 42;
    REQUIRE(!task_metrics_muldiv_u64(9, 9, 0, &answer) && answer == 42 &&
            !task_metrics_muldiv_u64(9, 9, 1, NULL), "division_guards");
    for (unsigned i = 0; i < 10000; ++i) {
        uint64_t a = random32(), b = random32(), c = random32();
        a = (a << 32) | random32();
        b = (b << 32) | random32();
        c = (c << 32) | random32() | 1;
        __uint128_t expected = (__uint128_t)a * b / c;
        bool ok = task_metrics_muldiv_u64(a, b, c, &answer);
        REQUIRE(ok == (expected <= UINT64_MAX) && (!ok || answer == expected), "wide_oracle");
    }
    for (unsigned i = 0; i < 5; ++i)
        rows[i] = row(100 + i, 1, 0);
    rows[0].runtime_ns_total = 10;
    take(5, 1000);
    rows[0].runtime_ns_total = 9;
    rows[1].runtime_ns_total = UINT64_MAX;
    rows[2].runtime_ns_total = 5000000;
    rows[3].runtime_ns_total = 1;
    rows[4].runtime_ns_total = 2;
    take(5, 1001);
    expect(0, 0, true, true, "regression");
    expect(1, UINT32_MAX, true, true, "overflow_u64");
    expect(2, UINT32_MAX, true, true, "overflow_u32");
    expect(3, 1000, true, false, "exact_full");
    expect(4, 2000, true, true, "above_full");
    REQUIRE(sampler.anomalies == 4, "anomaly_once");
    totals(1, 3, 0);
    for (unsigned step = 0; step < 2; ++step) {
        take(5, step ? 999 : 1001);
        for (unsigned i = 0; i < 5; ++i)
            expect(i, 0, true, true, "wall_regression");
    }
    REQUIRE(sampler.anomalies == 14, "clock_counts");
    totals(11, 3, 0);
    task_metrics_ui_telemetry_set(true);
    REQUIRE(task_metrics_ui_telemetry_enabled(), "telemetry_on");
    task_metrics_ui_telemetry_set(false);
    REQUIRE(!task_metrics_ui_telemetry_enabled(), "telemetry_off");
    REQUIRE(task_metrics_sampler_selftest() && task_metrics_format_selftest() &&
            task_metrics_long_selftest(), "selftests");
    REQUIRE(!strcmp(trace, "[ACCOUNT][SELFTEST] SAMPLER_GUARDS_OK\n"
                    "[ACCOUNT][SELFTEST] FORMAT_GUARDS_OK\n"
#ifdef HOBBYOS_ACCOUNT_NEGATIVE_UNSAFE_MULDIV
                    "[ACCOUNT][NEGATIVE] UNSAFE_MULDIV_DETECTED\n"
#endif
                    "[ACCOUNT][LONG] PASS\n"), "markers");
    totals(11, 3, 0);
}

static void population(unsigned n)
{
    task_cpu_sampler_reset(&sampler);
    memset(previous_life, 0, sizeof(previous_life));
    for (unsigned k = 0; k < n; ++k) {
        runtime[k] = (uint64_t)k * 10000000;
        generation[k] = UINT64_MAX - k;
    }
    for (unsigned frame = 0; frame < FRAMES; ++frame) {
        for (unsigned i = 0; i < n; ++i)
            order[i] = frame == 1 ? n - 1 - i : i;
        if (frame >= 2) {
            for (unsigned i = n; i > 1; --i) {
                unsigned j = random32() % i, tmp = order[j];
                order[j] = order[i - 1];
                order[i - 1] = tmp;
            }
        }
        for (unsigned i = 0; i < n; ++i) {
            unsigned k = order[i];
            if (frame > 1 && (k + frame) % 19 == 0) {
                generation[k] -= 1ULL << 32;
                runtime[k] = 0;
            }
            runtime[k] += (k * 71 + frame * 83) % 1001;
            rows[i] = row(((uint64_t)(k + 1) << 32) | 7, generation[k], runtime[k]);
        }
#ifdef SAMPLER_PROBES
        probe_max_depth = probe_queries = probe_comparisons = probe_passes = 0;
#endif
        take(n, (frame + 1) * 1000);
#ifdef SAMPLER_PROBES
        REQUIRE(probe_max_depth <= 13, "binary_depth");
        REQUIRE(probe_queries == (frame ? n : 0), "lookup_population");
        REQUIRE(probe_passes <= 12 && (frame || !probe_passes), "sort_passes");
        REQUIRE(probe_comparisons <= n * (13 + 12 + 1), "comparison_budget");
        if (probe_max_depth > worst_depth) worst_depth = probe_max_depth;
        if (probe_passes > most_passes) most_passes = probe_passes;
#endif
        unsigned kept = n > LIMIT ? LIMIT : n;
        REQUIRE(sampler.count == kept, "retention_limit");
        REQUIRE(sampler.dropped_baselines == (frame + 1) * (n - kept), "pressure");
        REQUIRE(!sampler.anomalies, "false_anomaly");
        for (unsigned i = 0; i < n; ++i) {
            unsigned k = order[i];
            bool known = previous_life[k] == generation[k];
            uint32_t cpu = known ? (uint32_t)(runtime[k] - previous[k]) : 0;
            expect(i, cpu, known, false, "permutation_delta");
        }
        memset(previous_life, 0, sizeof(previous_life));
        for (unsigned i = 0; i < kept; ++i) {
            unsigned k = order[i];
            previous_life[k] = generation[k];
            previous[k] = runtime[k];
        }
        for (unsigned i = 0; i < kept; ++i) {
            task_cpu_baseline_entry_t e = sampler.entries[i];
            unsigned k = (unsigned)(e.id >> 32) - 1;
            REQUIRE(!i || e.id > sampler.entries[i - 1].id, "ordered_baseline");
            REQUIRE(k < n && e.lifecycle_generation == previous_life[k] &&
                    e.runtime_ns == previous[k], "retained_keys");
        }
    }
}

static void pressure(void)
{
    const unsigned sizes[] = {0, 1, 2, 3, 7, 15, 16, 17, 127, 128, 129, 511,
                              1023, 2049, 4095, LIMIT, ROWS};
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(*sizes); ++i)
        population(sizes[i]);
    totals(0, 0, FRAMES * (ROWS - LIMIT));
#ifdef SAMPLER_PROBES
    REQUIRE(worst_depth == 13 && most_passes == 12, "boundaries_exercised");
    printf("depth=%u passes=%u ", worst_depth, most_passes);
#endif
}

int main(int argc, char **argv)
{
    REQUIRE(argc == 2, "arguments");
    if (!strcmp(argv[1], "identity")) identity();
    else if (!strcmp(argv[1], "guards")) guards();
    else if (!strcmp(argv[1], "arithmetic")) arithmetic();
    else if (!strcmp(argv[1], "pressure")) pressure();
    else return 2;
    printf("TASK_SAMPLER PASS case=%s\n", argv[1]);
    return 0;
}
