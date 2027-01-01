#ifdef HOBBYOS_SCALING_PROBE
#ifndef HOBBYOS_SELFTEST
#error NUMA observation requires SELFTEST
#endif
#include "numa_probe.h"
#include "cmd_accounttest.h"
#include "../../acpi/numa_topology.h"
#include "../../apic/lapic.h"
#include "../../core/clock.h"
#include "../../core/task_affinity.h"
#include "../../cpu/cache_maintenance.h"
#include "../../drivers/serial.h"
#include "../../drivers/timer.h"
#include "../../libc/string.h"
#include "../../memory/physical_translation.h"
#include "../../memory/pmem.h"
#include "../../smp/cpu_local.h"

/* A single, bounded, read-only sweep by one pinned client at a time. Each
 * node supplies the same bytes. These explicit range requests are separate
 * from the ordinary allocation and fallback exercise in alloctest numa. */
enum {
    CLIENTS = 4, MAX_NODES = 4, PAGES = 64, LINE = 64, BYTES = PAGES * PAGE_SIZE,
    LINES = BYTES / LINE, STRIDE = 2053, ROUNDS = 8, PRIME = 2
};
#define LIMIT_NS UINT64_C(60000000000)
_Static_assert((STRIDE & 1) && !(LINES & (LINES-1)), "Full permutation");
typedef struct {
    uint64_t physical, hash_before, hash_after, checked_pages, returned_pages;
} Region;
typedef struct {
    uint64_t slot, apic, node, id, generation, affinity_before, affinity_after;
    uint64_t method, line, start, end, done;
} Client;
typedef struct {
    uint64_t slot, apic, source, target, distance, round, flushed;
    uint64_t first_start, first_end, first_hash, prime[PRIME];
    uint64_t warm_start, warm_end, warm_hash, end_slot, end_apic, done;
} Reading;
typedef struct {
    uint64_t schema, cpus, nodes, pages, rounds, prime, line, method;
    uint64_t stride, begin, end, readings, released, reaped, error, complete;
    PmmNumaNode census[3][MAX_NODES];
    Region region[MAX_NODES];
    Client client[CLIENTS];
    Reading reading[CLIENTS * MAX_NODES * ROUNDS];
} Observation;
_Static_assert(sizeof(Observation) == (16+48+20+48+128*18)*8, "NUMA observation ABI");
static Observation g_numa_probe;
static struct {
    const numa_plan_t *plan;
    volatile uint64_t *buffer[MAX_NODES];
    task_handle_t handles[CLIENTS];
    cpu_cache_capability_t cache;
    unsigned claimed;
} run;

static bool timely(void)
{
    uint64_t now = clock_monotonic_ns();
    return now >= g_numa_probe.begin && now - g_numa_probe.begin < LIMIT_NS;
}

static bool census(unsigned stage)
{
    PmmReachability global;
    PmmNumaNode *rows = g_numa_probe.census[stage];
    if (!pmm_numa_census(rows, MAX_NODES, &global)) return false;
    PmmNumaNode sum = {0};
    for (unsigned i = 0; i < g_numa_probe.nodes; ++i) {
        PmmNumaNode *r = &rows[i];
        if (r->eligible != r->global_free+r->cached+r->clients ||
            r->clients != g_numa_probe.census[0][i].clients + (stage == 1 ? PAGES : 0))
            return false;
        sum.eligible += r->eligible;
        sum.global_free += r->global_free;
        sum.cached += r->cached;
        sum.clients += r->clients;
    }
    return sum.eligible == global.eligible_frames && sum.global_free == global.eligible_free_frames &&
           sum.cached == global.cached_frames && sum.clients == global.client_frames;
}

static uint64_t pattern(uint64_t index)
{
    return (index+1)*UINT64_C(0x9e3779b97f4a7c15) ^ UINT64_C(0xd33db33fdea15247);
}

static bool verify_region(unsigned node, bool initialize)
{
    Region *region = &g_numa_probe.region[node];
    uint32_t actual;
    for (unsigned page = 0; page < PAGES; ++page) {
        uint64_t frame = region->physical + page*PAGE_SIZE;
        if (!pmm_numa_origin(frame, &actual) || actual != node || pmm_is_frame_free(frame))
            return false;
        ++region->checked_pages;
    }
    uint64_t hash = UINT64_C(14695981039346656037);
    volatile uint64_t *buffer = run.buffer[node];
    for (unsigned word = 0; word < BYTES/8; ++word) {
        uint64_t expected = pattern(word);
        if (initialize) buffer[word] = expected;
        uint64_t value = buffer[word];
        if (value != expected) return false;
        hash = (hash ^ value)*UINT64_C(1099511628211);
    }
    if (initialize) region->hash_before = hash;
    else region->hash_after = hash;
    return true;
}

static bool reserve(unsigned node)
{
    Region *region = &g_numa_probe.region[node];
    for (unsigned i = 0; i < run.plan->range_count; ++i) {
        numa_range_t r;
        if (!numa_plan_range(run.plan, i, &r) || !timely()) return false;
        if (r.node != node || r.first >= r.end || r.end-r.first < BYTES) continue;
        uint64_t physical;
        if (!pmm_test_alloc_range(PAGES, 1, r.first, r.end, &physical)) continue;
        region->physical = physical;
        void *ptr;
        if (!physical || physical % PAGE_SIZE || physical < r.first || physical > r.end-BYTES ||
            !physical_pointer_range(physical, BYTES, PHYSICAL_RAM, &ptr) || !ptr) return false;
        run.buffer[node] = ptr;
        return verify_region(node, true);
    }
    return false;
}

static bool release_regions(void)
{
    bool ok = true;
    for (unsigned n = 0; n < g_numa_probe.nodes; ++n) {
        Region *r = &g_numa_probe.region[n];
        if (!r->physical) continue;
        run.buffer[n] = NULL;
        for (unsigned p = 0; p < PAGES; ++p) {
            uint64_t frame = r->physical + p*PAGE_SIZE;
            pmm_free_frame((void *)(uintptr_t)frame);
            if (!pmm_is_frame_free(frame)) ok = false;
            else { ++r->returned_pages; ++g_numa_probe.released; }
        }
    }
    return ok;
}

static bool identity(const Client *c, uint64_t *slot, uint64_t *apic)
{
    irq_flags_t flags = irq_save();
    cpu_slot_t here;
    uint32_t id = lapic_get_id();
    bool ok = cpu_local_current_slot(&here) && here == c->slot && id == c->apic;
    irq_restore(flags);
    if (!ok) return false;
    *slot = here;
    *apic = id;
    return true;
}

static bool affinity(const Client *c, uint64_t *observed)
{
    task_handle_t handle;
    task_affinity_t policy;
    if (!scheduler_current_task_handle(&handle) || handle.id != c->id ||
        handle.lifecycle_generation != c->generation ||
        !scheduler_snapshot_affinity(handle, &policy) || !policy.restricted) return false;
    for (unsigned i = 1; i < sizeof(policy.allowed.words)/sizeof(policy.allowed.words[0]); ++i)
        if (policy.allowed.words[i]) return false;
    *observed = policy.allowed.words[0];
    return *observed == (UINT64_C(1) << c->slot);
}

/* Exactly one 64-bit load per line. The permutation and checksum are the
 * same for every node, after flush and after two additional full passes. */
static uint64_t sweep(const volatile uint64_t *buffer)
{
    uint64_t hash = UINT64_C(14695981039346656037);
    for (unsigned i = 0, index = 0; i < LINES; ++i, index = (index+STRIDE) & (LINES-1))
        hash = (hash ^ buffer[index*(LINE/8)])*UINT64_C(1099511628211);
    return hash;
}

static uint64_t timed_sweep(const volatile uint64_t *buffer, uint64_t *start, uint64_t *end)
{
    *start = clock_monotonic_ns();
    __asm__ volatile("lfence" ::: "memory");
    uint64_t hash = sweep(buffer);
    __asm__ volatile("lfence" ::: "memory");
    *end = clock_monotonic_ns();
    return hash;
}

static bool measure(Client *c, unsigned round, unsigned node, const cpu_cache_snapshot_t *local)
{
    Observation *o = &g_numa_probe;
    if (!timely() || o->readings >= CLIENTS*MAX_NODES*ROUNDS) return false;
    Reading *r = &o->reading[o->readings];
    uint8_t distance;
    if (!numa_plan_distance(run.plan, c->node, node, &distance) ||
        !identity(c, &r->slot, &r->apic)) return false;
    r->source = c->node;
    r->target = node;
    r->distance = distance;
    r->round = round;
    volatile uint64_t *buffer = run.buffer[node];
    /* Use the common, boot-validated operation on our own mapping only.
     * Leave interrupts enabled. Never claim resident lines or cold DRAM. */
    for (unsigned p = 0; p < PAGES; ++p) {
        if (!cpu_cache_execute((uintptr_t)buffer+p*PAGE_SIZE, PAGE_SIZE,
                               &run.cache, &local->capability)) return false;
        r->flushed += PAGE_SIZE/LINE;
    }
    r->first_hash = timed_sweep(buffer, &r->first_start, &r->first_end);
    for (unsigned i = 0; i < PRIME; ++i) {
        r->prime[i] = sweep(buffer);
        if (r->prime[i] != r->first_hash) return false;
    }
    r->warm_hash = timed_sweep(buffer, &r->warm_start, &r->warm_end);
    if (!identity(c, &r->end_slot, &r->end_apic) || r->warm_hash != r->first_hash ||
        r->first_start >= r->first_end || r->first_end >= r->warm_start ||
        r->warm_start >= r->warm_end) return false;
    r->done = 1;
    ++o->readings;
    return true;
}

static bool visit(Client *c)
{
    task_handle_t current;
    cpu_cache_snapshot_t local;
    if (!scheduler_current_task_handle(&current) || !cpu_cache_snapshot(c->slot, &local) ||
        local.apic != c->apic) return false;
    c->id = current.id;
    c->generation = current.lifecycle_generation;
    c->method = local.capability.method;
    c->line = local.capability.line_bytes;
    if (!affinity(c, &c->affinity_before)) return false;
    c->start = clock_monotonic_ns();
    for (unsigned round = 0; round < ROUNDS; ++round)
        for (unsigned i = 0; i < g_numa_probe.nodes; ++i) {
            unsigned node = (round+c->slot+i)%g_numa_probe.nodes;
            if (!measure(c, round, node, &local)) return false;
        }
    c->end = clock_monotonic_ns();
    return affinity(c, &c->affinity_after);
}

static void worker(void *arg)
{
    Client *c = arg;
    unsigned result = visit(c) ? 1 : 2;
    __atomic_store_n(&c->done, result, __ATOMIC_RELEASE);
}

static unsigned clients(void)
{
    unsigned made = 0, error = 0;
    for (unsigned slot = 0; slot < CLIENTS; ++slot) {
        Client *c = &g_numa_probe.client[slot];
        uint32_t apic, node;
        if (!numa_plan_cpu(run.plan, slot, &apic, &node) || node >= g_numa_probe.nodes) {
            error = 10;
            break;
        }
        c->slot = slot;
        c->apic = apic;
        c->node = node;
        cpu_topology_mask_t mask = {.words={UINT64_C(1)<<slot}};
        task_create_options_t options = {.name="numa-reader", .affinity=&mask,
            .flags=TASK_FLAG_SYSTEM|TASK_FLAG_KILL_PROTECTED, .task_class=TASK_CLASS_NORMAL};
        task_handle_t *h = &run.handles[slot];
        if (!thread_create_ex_handle(worker, c, &options, h)) { error = 11; break; }
        ++made;
        while (!__atomic_load_n(&c->done, __ATOMIC_ACQUIRE)) {
            if (!timely()) return 12;
            timer_sleep(1);
        }
        if (c->done != 1 || h->id != c->id || h->lifecycle_generation != c->generation) {
            error = 13;
            break;
        }
    }
    accounttest_worker_quiescence_t q;
    if (made && (!accounttest_wait_workers_reaped(run.handles, made, 30000, &q) ||
                 q.handles_gone != made || q.free_inflight)) return 14;
    g_numa_probe.reaped = made;
    return error;
}

static unsigned observe(void)
{
    Observation *o = &g_numa_probe;
    run.plan = numa_topology_view();
    PmmNumaInfo info = pmm_numa_info();
    run.cache = cpu_cache_common();
    if (!run.plan || run.plan->source != NUMA_SRAT || run.plan->distance_source != NUMA_DISTANCE_SLIT ||
        run.plan->inputs.cpus != CLIENTS || info.cpus != CLIENTS || info.reason ||
        (info.nodes != 2 && info.nodes != MAX_NODES) || info.nodes != run.plan->node_count ||
        !cpu_cache_capability_valid(&run.cache) || run.cache.line_bytes != LINE) return 1;
    *o = (Observation){.schema=1, .cpus=CLIENTS, .nodes=info.nodes, .pages=PAGES, .rounds=ROUNDS,
        .prime=PRIME, .line=LINE, .method=run.cache.method, .stride=STRIDE, .begin=clock_monotonic_ns()};
    if (!o->begin || !census(0)) return 2;
    unsigned error = 0;
    for (unsigned node = 0; node < o->nodes; ++node)
        if (!reserve(node)) { error = 3; break; }
    if (!error && !census(1)) error = 4;
    if (!error) error = clients();
    /* A late client can still access the static report and the owned pages.
     * Abort this single-use VM without releasing backing on an uncertain exit. */
    if (error == 12 || error == 14) return error;
    for (unsigned node = 0; !error && node < o->nodes; ++node)
        if (!verify_region(node, false)) error = 5;
    if (!release_regions() && !error) error = 6;
    if (!error && (!census(2) || !pmm_validate_integrity() || !timely() ||
                   o->readings != CLIENTS*o->nodes*ROUNDS || o->released != o->nodes*PAGES)) error = 7;
    o->end = clock_monotonic_ns();
    return error;
}

int numa_probe_command(int argc, char **argv)
{
    if (argc != 2 || !argv || !argv[1] || strcmp(argv[1], "numa")) return 64;
    if (__atomic_exchange_n(&run.claimed, 1, __ATOMIC_ACQ_REL)) return 1;
    unsigned error = observe();
    g_numa_probe.error = error;
    if (error) {
        char line[64];
        ksnprintf(line, sizeof(line), "[NUMA_PROBE] FAIL reason=%u\n", error);
        serial_write_all(line);
        return 1;
    }
    g_numa_probe.complete = 1;
    serial_write_all("[NUMA_PROBE] PASS\n");
    return 0;
}
#endif
