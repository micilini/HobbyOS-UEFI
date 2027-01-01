/* Exercise the real observer and its read-only clock path. Only CPU binding,
 * IF, the host-provided KVM pages and the ordered cycle read are simulated. */
#include <stdio.h>
#include <stdlib.h>
#ifndef OBSERVER_SOURCE
#define OBSERVER_SOURCE "input_intervals.c"
#endif
#ifndef READER_SOURCE
#define READER_SOURCE "clocksource.c"
#endif
#include READER_SOURCE
#include OBSERVER_SOURCE

#define CHECK(condition, reason) do { if (!(condition)) { \
    fprintf(stderr, "INPUT_INTERVALS_FAIL %s\n", reason); exit(1); } } while (0)

uint32_t g_cpu_count = 2;
static uint32_t here;
static uint64_t now = 10000, step = 11, flags = 512;
static bool started = true, peer = true, perturb;
static char calibration_case;
static unsigned identities, gaps;


bool irq_is_enabled(void) { return !!(flags & 512); }
bool cpu_local_runtime_ready(void) { return started; }
uint32_t input_host_slot(void)
{
    CHECK(!irq_is_enabled(), "identity_guard");
    if (mode == PREPARE && calibration_case) {
        ++identities;
        if (identities == 2 && calibration_case == 'j') return here ^ 1;
        if (identities == 2 && calibration_case == 'k') step = 0;
    }
    return here;
}
uint64_t input_host_save(void)
{
    uint64_t saved = flags;
    flags = 0;
    return saved;
}
void input_host_restore(uint64_t previous)
{
    CHECK(!irq_is_enabled(), "restore_guard");
    if (mode == DRAIN && here == 0 && peer && g_cpu_count == 2) {
        here = 1;
        input_intervals_mask(512u, 34);
        here = 0;
    }
    if (mode == PREPARE && calibration_case && (previous & 512u) && identities <= 256) {
        ++gaps;
        if (calibration_case == 'i') here ^= 1;
        if (calibration_case == 'm' && gaps == 128) g_source_pages[0].page.flags = 3;
    }
    flags = previous;
}
uint64_t irq_latency_host_read_tsc(void)
{
    CHECK(!irq_is_enabled(), "sample_guard");
    if (perturb) {
        g_source_pages[here].page.version += 2;
        perturb = false;
    }
    now += step;
    step = 11;
    return 2 * now;
}

static void setup(void)
{
    g_source = CLOCKSOURCE_KVM;
    g_source_epoch = 2;
    g_source_offset = -100;
    for (unsigned cpu = 0; cpu < g_cpu_count; ++cpu) {
        g_source_cpu[cpu].status = SOURCE_QUALIFIED;
        g_source_cpu[cpu].anchor = g_source_pages[cpu].page = (pvclock_page_t){
            .version=2, .ns_anchor=100, .multiplier=1u << 31, .flags=1
        };
    }
}

static void invalid_stamp(const char *message)
{
    uint64_t t = 99;
    uint32_t slot = 11;
    CHECK(!input_intervals_stamp(&t, &slot) && t == 99 && slot == 11 &&
          irq_is_enabled(), message);
}

static void clock_test(void)
{
    uint64_t t;
    uint32_t slot;
    CHECK(!input_intervals_stamp(NULL, &slot) && !input_intervals_stamp(&t, NULL), "null");
    started = false;
    invalid_stamp("early");
    started = true;
    g_source_epoch = 3;
    invalid_stamp("epoch");
    g_source_epoch = 2;
    g_source = CLOCKSOURCE_HPET;
    invalid_stamp("provider");
    g_source = CLOCKSOURCE_KVM;
    g_source_cpu[0].status = SOURCE_QUARANTINED;
    invalid_stamp("qualified");
    g_source_cpu[0].status = SOURCE_QUALIFIED;
    pvclock_page_t *p = &g_source_pages[0].page;
    p->version = 1;
    invalid_stamp("writer");
    p->version = 2;
    p->flags |= PVCLOCK_FLAG_STOPPED;
    invalid_stamp("paused");
    CHECK(p->flags == 3, "consumed_pause");
    p->flags = 1;
    p->ns_anchor += 4000;
    invalid_stamp("anchor");
    p->ns_anchor -= 4000;
    ++p->multiplier;
    invalid_stamp("scale");
    --p->multiplier;
    here = 2;
    invalid_stamp("slot");
    here = 0;
    uint64_t prior = now;
    perturb = true;
    CHECK(input_intervals_stamp(&t, &slot) && slot == 0 && t == prior + 22 &&
          t == now && irq_is_enabled(), "version");
    flags = 0;
    CHECK(input_intervals_stamp(&t, &slot) && !irq_is_enabled() && t == now, "masked");
    CHECK(!input_intervals_start(), "masked_start");
    flags = 512;
    g_cpu_count = MAX_SLOTS + 1;
    CHECK(!input_intervals_start(), "geometry");
    g_cpu_count = 2;
    CHECK(g_source_cpu[0].reads == 0 && !g_source_cpu[0].busy, "clock_side_effect");
}

static void irq(uint32_t vector, uint64_t length)
{
    flags = 0;
    input_intervals_mask(512u, vector);
    input_intervals_mask(0, 0);
    input_intervals_restore(0);
    step = length;
    input_intervals_restore(512u);
    flags = 512;
}

static void request(uint32_t op, uint64_t generation)
{
    uint64_t start = now;
    for (here = 0; here < 2; ++here) {
        flags = 0;
        input_intervals_mask(512u, here ? INT_VECTOR_CPU_REQUEST : 0);
        uint64_t before = input_intervals_before();
        step = 127;
        input_intervals_target(before, op, generation, here, true);
        input_intervals_restore(512u);
        flags = 512;
    }
    here = 0;
    input_intervals_request(op, generation, start, now, 3, 2, true);
}

static void positive(const char *path)
{
    capture_t *c = &g_input_intervals;
    lane_t *zero = &c->cpu[0];
    CHECK(!input_intervals_stop(), "stop_without_start");
    irq(33, 271);
    CHECK(!zero->reads && input_intervals_start() && !input_intervals_start(), "admission");
    CHECK(c->calibration[0] == 11 && c->calibration[127] == 11, "calibration");
    irq(33, DETAIL_NS-1);
    irq(34, DETAIL_NS);
    irq(0, 50000);
    irq(0, 50001);
    CHECK(!zero->invalid && zero->rows == 3 && zero->short_ns[MASKED][DETAIL_NS-1] == 1 &&
          zero->count[MASKED] == 4 && zero->maximum[MASKED] == 50001, "mask");
    uint64_t before = input_intervals_before();
    step = 13000;
    input_intervals_acquire(before, 0x2000, true);
    before = input_intervals_before();
    step = 951;
    input_intervals_acquire(before, 0x3000, true);
    irq(34, 8701);
    input_intervals_release(0x2000);
    input_intervals_release(0x3000);
    before = input_intervals_before();
    input_intervals_acquire(before, 0x1000, false);
    CHECK(zero->count[TRY_MISS] == 1 && zero->count[ACQUIRE] == 2 &&
          zero->maximum[ACQUIRE] == 13000 && zero->count[HOLD] == 2 &&
          zero->details[5].identity == 0x2000 && zero->details[6].identity == 0x3000 &&
          !state[0].held && irq_is_enabled(), "locks");
    request(CPU_REQUEST_INVALIDATE, 1);
    request(CPU_REQUEST_CACHE_RANGE, UINT64_C(1) << 32);
    request(CPU_REQUEST_CACHE_WRITEBACK, (UINT64_C(1) << 32) + 1);
    CHECK(zero->count[TLB_LOCAL] == 1 && zero->count[CACHE_LOCAL] == 2 &&
          c->cpu[1].count[TLB_LOCAL] == 1 && c->cpu[1].count[CACHE_LOCAL] == 2 &&
          zero->count[TLB_REQUEST] == 1 && zero->count[CACHE_REQUEST] == 2, "requests");
    CHECK(input_intervals_stop() && !input_intervals_stop() && !input_intervals_start() &&
          c->complete && c->end >= zero->last && c->cpu[1].ready, "sealed");
    uint64_t old = zero->reads;
    irq(0, 991);
    CHECK(old == zero->reads && !input_intervals_before(), "late_write");
    FILE *stream = fopen(path, "wb");
    CHECK(stream && fwrite(c, sizeof(*c), 1, stream) == 1 && fclose(stream) == 0, "export");
}

static void boundaries(void)
{
    CHECK(input_intervals_start(), "start");
    flags = 0;
    input_intervals_restore(512);
    flags = 512;
    input_intervals_release(0x1000);
    input_intervals_acquire(0, 0x2000, true);
    input_intervals_release(0x2000);
    here = 1;
    flags = 0;
    input_intervals_mask(512, 33);
    input_intervals_acquire(input_intervals_before(), 0x3000, true);
    (void)input_intervals_before();
    flags = 512;
    here = 0;
    CHECK(input_intervals_stop(), "edge_seal");
    lane_t *a = &g_input_intervals.cpu[0], *b = &g_input_intervals.cpu[1];
    CHECK(a->masked_left == 1 && a->held_left == 1 && a->pair_left == 1 &&
          a->count[HOLD] == 1 && !a->count[ACQUIRE] && b->masked_right == 1 &&
          b->held_right == 1 && b->pair_right == 1 && !b->count[HOLD], "edges");
}

static bool reason_is(const char *expected)
{
    const char *s = input_intervals_start_error();
    while (*s && *s == *expected) { ++s; ++expected; }
    return *s == *expected;
}

static void calibration(char which)
{
    calibration_case = which;
    if (which == 'i') {
        CHECK(input_intervals_start() && reason_is("none"), "paired");
        CHECK(gaps == 128 && identities == 257 && irq_is_enabled(), "preemption_gaps");
        for (unsigned i = 0; i < 128; ++i)
            CHECK(g_input_intervals.calibration[i] == 11, "interrupted_pair");
        return;
    }
    if (which == 'l') g_source_pages[0].page.flags = 3;
    CHECK(!input_intervals_start() && irq_is_enabled() && !g_input_intervals.complete &&
          mode != ACTIVE, "calibration_refusal");
    const char *reason = which == 'j' ? "calibration-cpu" :
                         which == 'k' ? "calibration-order" :
                         which == 'l' ? "calibration-source" : "opening-source";
    CHECK(reason_is(reason), "calibration_reason");
}

static void refusal(char which)
{
    CHECK(input_intervals_start(), "start");
    irq(34, 1025);
    here = 1;
    irq(34, 31);
    here = 0;
    lane_t *l = &g_input_intervals.cpu[0];
    switch (which) {
    case 'a':
        for (unsigned i = 0; i <= ROWS; ++i) irq(33, 18000);
        CHECK(l->lost == 1 && l->rows == ROWS, "overflow");
        break;
    case 'b':
        now -= 500;
        irq(0, 20);
        CHECK(l->invalid, "backward");
        break;
    case 'c':
        g_source_pages[0].page.flags = 3;
        irq(34, 35);
        CHECK(l->invalid && g_source_pages[0].page.flags == 3, "stopped");
        g_source_pages[0].page.flags = 1;
        break;
    case 'd':
        flags = 0;
        input_intervals_mask(512, 33);
        input_intervals_mask(512, 34);
        flags = 512;
        CHECK(l->invalid, "overlap");
        break;
    case 'e':
        flags = 0;
        input_intervals_target(input_intervals_before(), CPU_REQUEST_INVALIDATE, 17, 1, true);
        flags = 512;
        CHECK(l->invalid, "wrong_target");
        break;
    case 'f':
        input_intervals_request(CPU_REQUEST_CACHE_RANGE, 17, now-40, now, 1, 2, true);
        CHECK(l->invalid, "wrong_mask");
        break;
    case 'g':
        for (unsigned i = 0; i <= HELD_LIMIT; ++i)
            input_intervals_acquire(input_intervals_before(), 1000+i, true);
        CHECK(l->invalid && state[0].held == HELD_LIMIT, "hold_limit");
        break;
    case 'h':
        peer = false;
        break;
    default:
        CHECK(false, "unknown");
    }
    CHECK(!input_intervals_stop() && !g_input_intervals.complete, "refuse_seal");
}

int main(int argc, char **argv)
{
    CHECK(argc == 3, "argc");
    setup();
    if (argv[1][0] == 'p') positive(argv[2]);
    else if (argv[1][0] == 't') clock_test();
    else if (argv[1][0] == 'z') boundaries();
    else if (argv[1][0] >= 'i' && argv[1][0] <= 'm') calibration(argv[1][0]);
    else refusal(argv[1][0]);
    puts("PASS input intervals");
    return 0;
}
