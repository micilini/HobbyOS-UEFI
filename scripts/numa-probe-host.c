/* Use the production plan readers, distance index and cache line walk.
 * Substitute RAM, scheduler boundaries, CPU identity and the cache instructions.
 * The guest separately exercises real page ownership and hardware dispatch. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr,"REFUSED %s\n", #condition); exit(41); \
} } while (0)
#define HOBBYOS_SELFTEST 1
#define HOBBYOS_SCALING_PROBE 1
#define HOBBYOS_CACHE_HOST_TEST 1
#include "../kernel/src/cpu/cache_maintenance.c"
#include "../kernel/src/memory/numa_alloc.h"
static bool host_flush(uint64_t, uint64_t, const cpu_cache_capability_t *, const cpu_cache_capability_t *);
#ifdef NUMA_TRACE_READS
static uint64_t region_read(const volatile uint64_t *);
static uint64_t sweep_read(const volatile uint64_t *);
#endif
#define cpu_cache_execute host_flush
#ifndef NUMA_PROBE_UNIT
#define NUMA_PROBE_UNIT "../kernel/src/shell/commands/numa_probe.c"
#endif
#include NUMA_PROBE_UNIT
#undef cpu_cache_execute

enum Fault {
    OK, NO_SLIT, NO_CACHE, MISSING_CAPABILITY, NO_CENSUS, NO_RANGE, NO_MAP, WRONG_NODE,
    FREE_PAGE, COUNT_MISMATCH, NO_THREAD, TIMEOUT, STALE_HANDLE, WIDE_MASK, DISTANT_MASK,
    MISROUTED, MIGRATED, BAD_APIC, BAD_CACHE, DATA_CHANGED, ACTIVE_EXIT, LEAK, INTEGRITY
};
static numa_plan_t plan;
static numa_alloc_t index_table;
static numa_range_t spans[MAX_NODES];
static numa_node_t domains[MAX_NODES];
static uint32_t assignment[CLIENTS];
static uint8_t distances[MAX_NODES*MAX_NODES];
static uint64_t memory[MAX_NODES][BYTES/8] __attribute__((aligned(PAGE_SIZE)));
static struct {
    enum Fault fault;
    unsigned slot, created, released, passes, lines, fences, census;
    unsigned region_reads, sweep_reads;
    bool allocated[MAX_NODES][PAGES], pending, success;
    uint64_t now, address;
    task_handle_t current;
} host;
#define HIGH UINT64_C(0xffff800000000000)

static bool apic(void *ctx, uint32_t slot, uint32_t *id)
{
    (void)ctx;
    if (slot >= CLIENTS) return false;
    *id = 16+slot;
    return true;
}
static void *metadata(void *ctx, size_t size) { (void)ctx; return malloc(size); }
static void release(void *ctx, void *data) { (void)ctx; free(data); }

static void topology(unsigned nodes, bool reversed)
{
    static const uint8_t pair[4] = {10,21,37,10};
    static const uint8_t quad[16] = {10,21,37,50,31,10,45,28,37,26,10,49,40,35,27,10};
    memcpy(distances, nodes == 2 ? pair : quad, nodes*nodes);
    if (reversed) { distances[1] = 37; distances[2] = 21; }
    for (unsigned s = 0; s < CLIENTS; ++s) assignment[s] = nodes == 2 ? s/2 : s;
    for (unsigned n = 0; n < nodes; ++n) {
        uint64_t base = (n+1)*UINT64_C(0x200000);
        spans[n] = (numa_range_t){base,base+2*BYTES,n};
        domains[n] = (numa_node_t){n,CLIENTS/nodes,2*BYTES};
    }
    plan = (numa_plan_t){.source=NUMA_SRAT, .distance_source=NUMA_DISTANCE_SLIT,
        .inputs={.cpus=CLIENTS,.cpu_apic=apic,.allocate=metadata,.release=release,.ceiling=1u<<30},
        .node_count=nodes, .range_count=nodes, .managed_bytes=nodes*2*BYTES,
        .nodes=domains, .ranges=spans, .cpu_nodes=assignment, .distances=distances};
    CHECK(numa_alloc_build(&index_table,&plan,NUMA_ALLOC_BYTES) == NUMA_REASON_OK);
    CHECK(index_table.order[0] == 0 && index_table.order[1] == (nodes == 4 && reversed ? 2u : 1u));
    for (unsigned i = 0; i < nodes; ++i) {
        CHECK(index_table.order[i*nodes] == i);
        for (unsigned j = 1; j < nodes; ++j) {
            unsigned previous = index_table.order[i*nodes+j-1], current = index_table.order[i*nodes+j];
            CHECK(current < nodes && distances[i*nodes+previous] < distances[i*nodes+current]);
        }
    }
}

const numa_plan_t *numa_topology_view(void) { return &plan; }
PmmNumaInfo pmm_numa_info(void) { return (PmmNumaInfo){.nodes=plan.node_count, .cpus=CLIENTS}; }
bool pmm_numa_origin(uint64_t physical, uint32_t *node)
{
    *node = numa_alloc_origin(&index_table, physical);
    if (host.fault == WRONG_NODE && physical == spans[1].first+PAGE_SIZE) *node = 0;
    return *node < plan.node_count;
}
bool pmm_test_alloc_range(size_t count, size_t align, uint64_t first, uint64_t end, uint64_t *out)
{
    unsigned n = numa_alloc_origin(&index_table, first);
    CHECK(n < plan.node_count && first == spans[n].first && end == spans[n].end);
    CHECK(count == PAGES && align == 1);
    if (host.fault == NO_RANGE && n == 1) return false;
    for (unsigned i = 0; i < PAGES; ++i) {
        CHECK(!host.allocated[n][i]);
        host.allocated[n][i] = true;
    }
    *out = first;
    return true;
}
static bool *flag(uint64_t physical)
{
    unsigned n = numa_alloc_origin(&index_table, physical);
    CHECK(n < plan.node_count && physical < spans[n].first+BYTES && !(physical % PAGE_SIZE));
    return &host.allocated[n][(physical-spans[n].first)/PAGE_SIZE];
}
void pmm_free_frame(void *p)
{
    bool *f = flag((uintptr_t)p);
    CHECK(*f && !host.pending);
    if (host.fault != LEAK) *f = false;
    ++host.released;
}
bool pmm_is_frame_free(uint64_t p) { return !*flag(p) || host.fault == FREE_PAGE; }
bool physical_pointer_range(uint64_t first, size_t bytes, physical_kind_t kind, void **out)
{
    unsigned n = numa_alloc_origin(&index_table, first);
    CHECK(n < plan.node_count && first == spans[n].first && bytes == BYTES && kind == PHYSICAL_RAM);
    if (host.fault == NO_MAP && n == 1) return false;
    *out = memory[n];
    return true;
}
bool pmm_numa_census(PmmNumaNode *rows, size_t count, PmmReachability *global)
{
    if (host.fault == NO_CENSUS) return false;
    CHECK(count >= plan.node_count);
    ++host.census;
    *global = (PmmReachability){0};
    for (unsigned n = 0; n < plan.node_count; ++n) {
        unsigned owned = 0;
        for (unsigned page = 0; page < PAGES; ++page) owned += host.allocated[n][page];
        if (host.fault == COUNT_MISMATCH && host.census == 2) --owned;
        rows[n] = (PmmNumaNode){PAGES*2,PAGES*2-owned-1,1,owned};
        global->eligible_frames += PAGES*2;
        global->eligible_free_frames += PAGES*2-owned-1;
        ++global->cached_frames;
        global->client_frames += owned;
    }
    return true;
}
bool pmm_validate_integrity(void) { return host.fault != INTEGRITY; }

cpu_cache_capability_t cpu_cache_common(void)
{
    return (cpu_cache_capability_t){LINE,host.fault == NO_CACHE ? CPU_CACHE_NO_LINES : CPU_CACHE_CLFLUSH};
}
bool cpu_cache_snapshot(uint32_t slot, cpu_cache_snapshot_t *out)
{
    CHECK(slot == host.slot);
    out->apic = slot+16;
    out->capability = cpu_cache_common();
    if (host.fault == BAD_CACHE) out->capability.line_bytes = LINE*2;
    return host.fault != MISSING_CAPABILITY;
}
void cpu_cache_test_line(uint64_t addr, cpu_cache_method_t method)
{
    CHECK(host.fences == 1 && method == CPU_CACHE_CLFLUSH && addr == host.address+host.lines*LINE);
    ++host.lines;
}
void cpu_cache_test_fence(bool complete)
{
    if (complete) CHECK(host.lines == PAGE_SIZE/LINE && host.fences == 1);
    else CHECK(!host.lines && !host.fences);
    ++host.fences;
}

/* Derive each destination from the event ordinal. The observer's node
 * labels and buffer pointers cannot establish which identical copy it read. */
static unsigned target(unsigned visit)
{
    unsigned nodes = plan.node_count;
    unsigned slot = visit/(ROUNDS*nodes);
    unsigned round = visit/nodes % ROUNDS;
    CHECK(slot < CLIENTS && slot == host.slot && host.pending);
    return (slot+round+visit%nodes)%nodes;
}

#ifdef NUMA_TRACE_READS
enum { READS_PER_VISIT = (PRIME+2)*LINES };

static uint64_t region_read(const volatile uint64_t *address)
{
    unsigned words = BYTES/8;
    unsigned node = host.region_reads/words % plan.node_count;
    unsigned word = host.region_reads%words;
    CHECK(host.region_reads < 2*plan.node_count*words && !host.pending);
    CHECK(address == &memory[node][word]);
    ++host.region_reads;
    return *address;
}

static uint64_t sweep_read(const volatile uint64_t *address)
{
    unsigned visit = host.sweep_reads/READS_PER_VISIT;
    unsigned node = target(visit);
    unsigned line = (host.sweep_reads%LINES)*STRIDE % LINES;
    CHECK(host.passes == (visit+1)*PAGES);
    CHECK(address == &memory[node][line*(LINE/8)]);
    ++host.sweep_reads;
    return *address;
}
#endif

static bool host_flush(uint64_t first, uint64_t bytes, const cpu_cache_capability_t *common,
                       const cpu_cache_capability_t *local)
{
    CHECK(first >= (uintptr_t)memory && first+bytes <= (uintptr_t)memory+sizeof(memory));
    CHECK(bytes == PAGE_SIZE && first % PAGE_SIZE == 0);
    unsigned visit = host.passes/PAGES;
    unsigned node = target(visit), page = host.passes%PAGES;
    CHECK(first == (uintptr_t)&memory[node][page*(PAGE_SIZE/8)]);
#ifdef NUMA_TRACE_READS
    CHECK(host.sweep_reads == visit*READS_PER_VISIT);
#endif
    host.address = HIGH+first-(uintptr_t)memory;
    host.lines = host.fences = 0;
    if (!cpu_cache_execute(host.address,bytes,common,local)) return false;
    CHECK(host.fences == 2);
    ++host.passes;
    return true;
}

irq_flags_t irq_save(void) { return 1; }
void irq_restore(irq_flags_t flags) { CHECK(flags == 1); }
uint32_t lapic_get_id(void) { return host.slot+16+(host.fault == BAD_APIC); }
bool cpu_local_current_slot(cpu_slot_t *slot)
{
    *slot = host.slot+(host.fault == MISROUTED || (host.fault == MIGRATED &&
        host.passes == CLIENTS*plan.node_count*ROUNDS*PAGES));
    return true;
}
uint64_t clock_monotonic_ns(void) { return ++host.now; }
void timer_sleep(uint64_t ms) { CHECK(ms == 1 && host.fault == TIMEOUT); host.now += LIMIT_NS; }
bool scheduler_current_task_handle(task_handle_t *out) { *out = host.current; return true; }
bool scheduler_snapshot_affinity(task_handle_t handle, task_affinity_t *out)
{
    CHECK(handle.id == host.current.id && handle.lifecycle_generation == host.current.lifecycle_generation);
    *out = (task_affinity_t){.restricted=true};
    CHECK(task_mask_add(&out->allowed, host.slot));
    if (host.fault == WIDE_MASK) CHECK(task_mask_add(&out->allowed, host.slot+1));
    if (host.fault == DISTANT_MASK) CHECK(task_mask_add(&out->allowed, 129));
    return true;
}
bool thread_create_ex_handle(void (*fn)(void *), void *arg, const task_create_options_t *opts, task_handle_t *out)
{
    CHECK(host.created < CLIENTS && opts->affinity->words[0] == (UINT64_C(1)<<host.created));
    if (host.fault == NO_THREAD && host.created == 1) return false;
    host.slot = host.created++;
    *out = host.current = (task_handle_t){host.slot+10,host.slot+100};
    host.pending = true;
    if (host.fault != TIMEOUT) fn(arg);
    if (host.fault == STALE_HANDLE) ++out->lifecycle_generation;
    return true;
}
bool accounttest_wait_workers_reaped(const task_handle_t *h, uint32_t n, uint64_t ms,
                                     accounttest_worker_quiescence_t *q)
{
    CHECK(n == host.created && h[0].id == 10 && ms == 30000);
    *q = (accounttest_worker_quiescence_t){.handles_gone=n, .free_inflight=host.fault == ACTIVE_EXIT};
    host.pending = !!q->free_inflight;
    if (host.fault == DATA_CHANGED) memory[0][3] ^= 1;
    return true;
}
int ksnprintf(char *out, size_t cap, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out,cap,fmt,ap);
    va_end(ap);
    return n;
}
void serial_write_all(const char *line)
{
    host.success = !strcmp(line,"[NUMA_PROBE] PASS\n");
    CHECK(host.success || strstr(line,"[NUMA_PROBE] FAIL reason=") == line);
}

static void exercise(enum Fault fault, unsigned code, const char *filename)
{
    memset(&host,0,sizeof(host));
    memset(&run,0,sizeof(run));
    memset(&g_numa_probe,0,sizeof(g_numa_probe));
    host.fault = fault;
    plan.distance_source = fault == NO_SLIT ? NUMA_DISTANCE_DEFAULT : NUMA_DISTANCE_SLIT;
    char *argv[] = {"taskmantest","numa"};
    CHECK(numa_probe_command(1,argv) == 64);
    int status = numa_probe_command(2,argv);
    CHECK(numa_probe_command(2,argv) == 1 && g_numa_probe.error == code);
    CHECK(host.success == !code && g_numa_probe.complete == !code && status == !!code);
    if (fault == TIMEOUT || fault == ACTIVE_EXIT) {
        CHECK(host.pending && !host.released);
        return;
    }
    for (unsigned n = 0; n < plan.node_count; ++n)
        for (unsigned i = 0; i < PAGES; ++i) CHECK(host.allocated[n][i] == (fault == LEAK));
    if (code) return;
    CHECK(host.passes == CLIENTS*plan.node_count*ROUNDS*PAGES && host.released == plan.node_count*PAGES);
#ifdef NUMA_TRACE_READS
    CHECK(host.sweep_reads == CLIENTS*plan.node_count*ROUNDS*READS_PER_VISIT);
    CHECK(host.region_reads == 2*plan.node_count*(BYTES/8));
#endif
    CHECK(host.created == CLIENTS && host.census == 3);
    FILE *f = fopen(filename,"wb");
    CHECK(f && fwrite(&g_numa_probe,sizeof(g_numa_probe),1,f) == 1 && !fclose(f));
}

int main(int argc, char **argv)
{
    CHECK(argc == 4);
    unsigned nodes = atoi(argv[1]);
    CHECK(nodes == 2 || nodes == 4);
    topology(nodes,atoi(argv[2]) != 0);
    static const unsigned errors[] = {
        [OK]=0, [NO_SLIT]=1, [NO_CACHE]=1, [MISSING_CAPABILITY]=13, [NO_CENSUS]=2,
        [NO_RANGE]=3, [NO_MAP]=3, [WRONG_NODE]=3, [FREE_PAGE]=3, [COUNT_MISMATCH]=4,
        [NO_THREAD]=11, [TIMEOUT]=12, [STALE_HANDLE]=13, [WIDE_MASK]=13, [DISTANT_MASK]=13,
        [MISROUTED]=13, [MIGRATED]=13, [BAD_APIC]=13, [BAD_CACHE]=13, [DATA_CHANGED]=5,
        [ACTIVE_EXIT]=14, [LEAK]=6, [INTEGRITY]=7
    };
    for (unsigned i = 0; i <= INTEGRITY; ++i) exercise(i,errors[i],argv[3]);
    printf("PASS_NUMA_HOST fallback=%u refusals=%u\n",index_table.order[1],INTEGRITY);
    free(index_table.storage);
    return 0;
}
