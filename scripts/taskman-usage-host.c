/* Link the production monitor with a deterministic source keyed by lifetime.
 * The shuffled oracle stores only its generator's indexes, never sorted rows. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../kernel/src/shell/commands/taskman_view.h"

#define REQUIRE(ok, reason) do { \
    if (!(ok)) { fprintf(stderr, "TASKMAN_USAGE_FAIL %s\n", reason); exit(1); } \
} while (0)

enum { LIMIT = TASK_CPU_BASELINE_MAX, ROWS = LIMIT + 7, KIB = 1024, MIB = 1024 * KIB };
static task_usage_sampler_t sampler;
static task_snapshot_t tasks[ROWS];
static task_cpu_sample_t samples[ROWS + 1];
static unsigned reads;
static bool missing;
static HeapTaskUsage value;

/* Only the two unrelated scheduler labels are supplied by the host. */
const char *scheduler_task_state_to_string(task_state_t state)
{
    REQUIRE(state == TASK_READY, "row_state");
    return "READY";
}

const char *scheduler_task_kill_state_to_string(const task_snapshot_t *task)
{
    REQUIRE(task == tasks, "row_task");
    return "NO";
}

static bool read_one(uint64_t id, uint64_t gen, HeapTaskUsage *out)
{
    REQUIRE(id == tasks[0].id && gen == tasks[0].lifecycle_generation, "reader_key");
    reads++;
    *out = value; /* Bytes written by a failed reader must be ignored. */
    return !missing;
}

static task_cpu_sample_t take(uint64_t now, uint64_t live, uint64_t peak)
{
    value = (HeapTaskUsage){.live_bytes = live, .peak_bytes = peak};
    memset(samples, 0xa5, sizeof(*samples));
    REQUIRE(task_usage_sample(&sampler, tasks, 1, now, samples, 1, read_one), "sample");
    return samples[0];
}

static void identity(void)
{
    tasks[0] = (task_snapshot_t){.id = 7, .lifecycle_generation = 9, .state = TASK_RUNNING};
    static const int64_t kib[] = {0, 64, 192, 128, 0};
    for (unsigned i = 0; i < 5; i++) {
        int64_t live = kib[i]*KIB, delta = i ? live-kib[i-1]*KIB : 0;
        uint64_t peak = (uint64_t)kib[i < 2 ? i : 2]*KIB;
        task_cpu_sample_t s = take(i+1, live, peak);
        REQUIRE(s.memory_valid && s.live_bytes == (uint64_t)live, "live");
        REQUIRE(s.peak_bytes == peak, "peak");
        REQUIRE(s.delta_valid == (i != 0) && s.delta_bytes == delta, "delta");
    }
    tasks[0].lifecycle_generation += UINT64_C(1) << 32;
    task_cpu_sample_t s = take(6, 5, 7);
    REQUIRE(s.memory_valid && !s.delta_valid && s.peak_bytes == 7, "generation");
    tasks[0].id += UINT64_C(1) << 32;
    s = take(7, 0, 0);
    REQUIRE(s.memory_valid && !s.delta_valid && s.peak_bytes == 0, "pid");
    s = take(8, INT64_MAX, INT64_MAX);
    REQUIRE(s.delta_valid && s.delta_bytes == INT64_MAX, "max_positive");
    tasks[0].state = TASK_ZOMBIE;
    s = take(9, 0, INT64_MAX);
    REQUIRE(s.valid && s.delta_valid && s.delta_bytes == -INT64_MAX, "max_negative");
    REQUIRE(task_usage_sample(&sampler, tasks, 0, 10, samples, 0, read_one), "empty");
    REQUIRE(!take(11, 37, 41).delta_valid, "absent");
}

static void gaps(void)
{
    tasks[0] = (task_snapshot_t){.id = UINT64_MAX, .lifecycle_generation = UINT64_MAX};
    REQUIRE(!task_usage_sample(NULL, tasks, 1, 1, samples, 1, read_one) &&
            !task_usage_sample(&sampler, tasks, 1, 1, samples, 0, read_one) &&
            !task_usage_sample(&sampler, tasks, 1, 1, samples, 1, NULL) &&
            !task_usage_sample(&sampler, tasks, 1, 0, samples, 1, read_one) &&
            !reads && !sampler.cpu.initialized, "arguments");
    REQUIRE(take(100, 1, 3).memory_valid, "initial");
    missing = true;
    task_cpu_sample_t s = take(101, 7, 7);
    REQUIRE(!s.memory_valid && !s.delta_valid && !s.live_bytes && !s.peak_bytes, "missing");
    missing = false;
    s = take(102, 0, 7);
    REQUIRE(s.memory_valid && !s.delta_valid, "unknown_baseline");
    s = take(103, 3, 7);
    REQUIRE(s.delta_valid && s.delta_bytes == 3, "zero_baseline");
    s = take(103, 4, 7);
    REQUIRE(s.memory_valid && !s.delta_valid && s.anomalous, "same_clock");
    s = take(100, 5, 7);
    REQUIRE(s.memory_valid && !s.delta_valid && s.anomalous, "lag");
    REQUIRE(!take(104, 9, 8).memory_valid, "bad_peak");
    REQUIRE(!take(105, 9, UINT64_MAX).memory_valid, "signed_range");
    reads = 0;
    tasks[0].id = 0;
    REQUIRE(!take(106, 5, 5).memory_valid, "invalid_id");
    tasks[0].id = 5;
    tasks[0].lifecycle_generation = 0;
    REQUIRE(!take(107, 5, 5).memory_valid && !reads, "invalid_generation");
    tasks[0].lifecycle_generation = 3;
    tasks[0].is_idle = 1;
    s = take(108, 8, 9);
    REQUIRE(!reads && s.memory_valid && !s.live_bytes && !s.peak_bytes && !s.delta_valid, "idle");
    s = take(109, 8, 9);
    REQUIRE(!reads && s.delta_valid && !s.delta_bytes, "idle_delta");
}

static uint64_t current[ROWS], previous[ROWS];
static bool retained[ROWS], available[ROWS];

static bool read_shuffled(uint64_t id, uint64_t gen, HeapTaskUsage *out)
{
    REQUIRE(id && id <= ROWS && gen == id + 30000, "shuffled_key");
    reads++;
    out->live_bytes = current[id-1];
    out->peak_bytes = (id + 1)*8192;
    return available[id-1];
}

static void shuffle(void)
{
    for (unsigned round_id = 0; round_id < 6; round_id++) {
        reads = 0;
        for (unsigned i = 0; i < ROWS; i++) {
            unsigned j = round_id == 0 ? i : (ROWS - i + 363*round_id) % ROWS;
            current[j] = 1024*j + (round_id*17 + j) % 93;
            available[j] = (j + round_id) % 13 != 0;
            tasks[i] = (task_snapshot_t){.id = j+1, .lifecycle_generation = j+30001};
        }
        memset(samples, 0x55, sizeof(samples));
        task_cpu_sample_t sentinel = samples[ROWS];
        REQUIRE(task_usage_sample(&sampler, tasks, ROWS, round_id+1, samples, ROWS, read_shuffled),
                "shuffled_capture");
        REQUIRE(reads == ROWS && !memcmp(&sentinel, &samples[ROWS], sizeof(sentinel)), "read_bound");
        REQUIRE(sampler.cpu.count == LIMIT && sampler.cpu.dropped_baselines == 7*(round_id+1),
                "retention_limit");
        for (unsigned i = 0; i < ROWS; i++) {
            unsigned j = tasks[i].id - 1;
            task_cpu_sample_t s = samples[i];
            REQUIRE(s.memory_valid == available[j] && s.live_bytes == (available[j] ? current[j] : 0),
                    "shuffled_live");
            bool known = retained[j] && available[j];
            int64_t expected = known ? (int64_t)current[j] - (int64_t)previous[j] : 0;
            REQUIRE(s.delta_valid == known && s.delta_bytes == expected, "shuffled_delta");
            retained[j] = available[j] && i < LIMIT;
            previous[j] = current[j];
        }
    }
}

static char lines[2][CONSOLE_MAX_COLS_STORAGE + 1];
static taskman_model_t model;

static void render(uint32_t selected, unsigned width)
{
    memset(lines, '#', sizeof(lines));
    REQUIRE(taskman_memory_lines(&model, selected, width, lines), "render");
    for (unsigned i = 0; i < 2; i++) {
        REQUIRE(strlen(lines[i]) == width, "width");
        for (unsigned j = width+1; j < sizeof(lines[i]); j++)
            REQUIRE(lines[i][j] == '#', "guard");
        unsigned length = width;
        while (length && lines[i][length-1] == ' ') lines[i][--length] = 0;
    }
}

static void panel(void)
{
    model = (taskman_model_t){.tasks = tasks, .samples = samples, .count = 2,
        .ram = {.used_bytes = 64*MIB, .free_bytes = 64*MIB, .reserved_bytes = 8*MIB,
                .cached_bytes = 16*KIB, .dma_bytes = 32*KIB, .total_bytes = 128*MIB},
        .heap = {.live_bytes = 192*KIB, .reserved_bytes = 32*MIB},
        .ram_valid = 1, .heap_valid = 1, .pending_bytes = 16*KIB, .interval_ns = 751900000};
    tasks[1].kernel_mem_est_bytes = 17*KIB;
    samples[1] = (task_cpu_sample_t){.memory_valid = 1, .live_bytes = 128*KIB, .peak_bytes = 192*KIB,
                                     .delta_valid = 1, .delta_bytes = -64*KIB};
    REQUIRE(!taskman_memory_lines(NULL, 0, 80, lines) && !taskman_memory_lines(&model, 0, 70, lines) &&
            !taskman_memory_lines(&model, 0, CONSOLE_MAX_COLS_STORAGE + 1, lines) &&
            !taskman_memory_lines(&model, 0, 80, NULL), "display_arguments");
    render(1, 251);
    REQUIRE(!strcmp(lines[0], "RAM used 64MiB | Free 64MiB | Reserved 8MiB | Cached 16KiB | DMA 32KiB"
                              " | Heap live/reserved 192KiB/32MiB | Reap pending 16KiB"), "summary");
    REQUIRE(!strcmp(lines[1], "Fixed 17KiB | Live 128KiB | Delta -64KiB | Peak 192KiB | Interval 751 ms"),
            "detail");
    samples[1].delta_bytes = 64*KIB;
    model.memory_partial = 1;
    render(1, 251);
    REQUIRE(strstr(lines[1], "Delta +64KiB |") && strstr(lines[1], " PARTIAL"), "partial");
    model.capture_stale = 1;
    render(1, 251);
    REQUIRE(strstr(lines[1], " STALE") && !strstr(lines[1], " PARTIAL"), "stale");
    model.capture_stale = model.memory_partial = model.ram_valid = model.heap_valid = 0;
    model.interval_ns = 0;
    render(UINT32_MAX, 251);
    REQUIRE(!strcmp(lines[0], "RAM used ? | Heap live/reserved ? | Reap pending 16KiB") &&
            !strcmp(lines[1], "Fixed ? | Live ? | Delta - | Peak ? PARTIAL"), "no_selection");
    model.ram_valid = model.heap_valid = model.truncated = 1;
    render(0, 71);
    REQUIRE(!strcmp(lines[1], "Fixed 0B | Live ? | Delta - | Peak ? PARTIAL"), "truncation");
}

static void column(const taskman_table_schema_t *schema, const char *text, const char *expected)
{
    const taskman_visual_column_t *col = &schema->columns[TASK_FORMAT_COL_MEMORY];
    unsigned n = col->content_width;
    const char *s = text + col->content_offset;
    while (n && *s == ' ') { s++; n--; }
    REQUIRE(n == strlen(expected) && !memcmp(s, expected, n), "live_column");
}

static void widths(void)
{
    tasks[0] = (task_snapshot_t){.id = 27, .lifecycle_generation = 1, .kernel_mem_est_bytes = UINT64_MAX,
                                 .task_class = TASK_CLASS_NORMAL, .name = "x"};
    samples[0] = (task_cpu_sample_t){.memory_valid = 1, .delta_valid = 1, .delta_bytes = INT64_MIN,
                                    .live_bytes = UINT64_MAX, .peak_bytes = UINT64_MAX};
    model = (taskman_model_t){.tasks = tasks, .samples = samples, .count = 1, .interval_ns = UINT64_MAX,
                              .ram_valid = 1, .heap_valid = 1, .pending_bytes = UINT64_MAX};
    model.ram.used_bytes = model.ram.free_bytes = model.ram.reserved_bytes = UINT64_MAX;
    model.heap.live_bytes = model.heap.reserved_bytes = UINT64_MAX;
    const char *large = "Fixed 15.9EiB | Live 15.9EiB | Delta -8EiB | Peak 15.9EiB | Interval 18446744073709 ms";
    const char *small = "Fix 15EiB live 15EiB d -8EiB peak 15EiB t 18446744073709ms";
    model.memory_partial = 1;
    render(0, 71);
    REQUIRE(strstr(lines[1], " t 18446744073709ms PARTIAL"), "compact_interval");
    model.memory_partial = 0;
    for (unsigned w = 71; w <= 251; w++) {
        render(0, w);
        REQUIRE(!strcmp(lines[1], w < strlen(large) ? small : large), "extremes");
        REQUIRE(strstr(lines[0], "15") && strstr(lines[0], "EiB/15"), "heap_units");
        taskman_table_schema_t schema;
        taskman_view_diagnostics_t diag;
        char text[CONSOLE_MAX_COLS_STORAGE+1];
        REQUIRE(taskman_table_schema_build(w < 118 ? TASKMAN_LAYOUT_COMPACT : TASKMAN_LAYOUT_WIDE,
                                           w, &schema), "schema");
        REQUIRE(taskman_view_build_header_text(&schema, text, sizeof(text), &diag) &&
                diag.mandatory_columns_present, "header");
        column(&schema, text, "LIVE");
        task_cpu_sample_t sample = samples[0];
        for (unsigned i = 0; i < 4; i++) {
            sample.live_bytes = (uint64_t[]){UINT64_MAX, 1023*KIB, 1536, 0}[i];
            sample.memory_valid = i != 3;
            REQUIRE(taskman_view_build_row_text(&schema, tasks, &sample, true, text, sizeof(text), &diag)
                    && diag.mandatory_columns_present && strlen(text) == w, "table_row");
            const char *wanted[] = {w < 118 ? "15EiB" : "15.9EiB", w < 118 ? "1023K" : "1023KiB",
                                    "1.5KiB", "?"};
            column(&schema, text, wanted[i]);
        }
    }
}

int main(int argc, char **argv)
{
    REQUIRE(argc == 2, "arguments");
    if (!strcmp(argv[1], "identity")) identity();
    else if (!strcmp(argv[1], "gaps")) gaps();
    else if (!strcmp(argv[1], "shuffle")) shuffle();
    else if (!strcmp(argv[1], "panel")) panel();
    else if (!strcmp(argv[1], "widths")) widths();
    else return 2;
    printf("PASS %s\n", argv[1]);
    return 0;
}
