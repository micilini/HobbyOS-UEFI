/* Real bounded parser/builder; fixture bitfield and set oracles are independent. */
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../kernel/src/smp/cpu_topology_internal.h"

typedef struct {
    uint32_t count, maximum, vendor, zero_1f, zero_b, fail_leaf;
    cpu_topology_identity_t ids[HOBBYOS_MAX_CPUS];
    cpu_topology_registers_t levels[HOBBYOS_MAX_CPUS][CPU_TOPOLOGY_LEVELS];
    cpu_topology_registers_t caches[HOBBYOS_MAX_CPUS][CPU_TOPOLOGY_CACHES + 1];
    uint32_t hybrid[HOBBYOS_MAX_CPUS], types[HOBBYOS_MAX_CPUS];
    uint32_t calls[HOBBYOS_MAX_CPUS];
} fixture_t;

typedef struct { fixture_t *fixture; uint32_t slot; } query_context_t;
static fixture_t fixture;
static cpu_topology_store_t store;
static unsigned cases;

static cpu_topology_registers_t cache_row(uint32_t type, uint32_t level,
    uint32_t sharing, uint32_t sets, uint32_t ways)
{
    return (cpu_topology_registers_t){.eax = type | (level << 5) | ((sharing - 1) << 14),
        .ebx = 63u | ((ways - 1) << 22), .ecx = sets - 1};
}

static void setup(uint32_t count, uint32_t smt, uint32_t package)
{
    memset(&fixture, 0, sizeof(fixture));
    memset(&store, 0, sizeof(store));
    fixture.count = count; fixture.maximum = 0x1f; fixture.vendor = 1;
    fixture.fail_leaf = UINT32_MAX;
    for (uint32_t i = 0; i < count; ++i) {
        fixture.ids[i] = (cpu_topology_identity_t){i, i, 100u + i, i == count - 1};
        fixture.levels[i][0] = (cpu_topology_registers_t){smt, 1u << smt, 1u << 8, i};
        fixture.levels[i][1] = (cpu_topology_registers_t){package,
            package < 16 ? 1u << package : 1u, (2u << 8) | 1u, i};
        fixture.levels[i][2] = (cpu_topology_registers_t){0, 0, 2, i};
        fixture.caches[i][0] = cache_row(1, 1, 1u << smt, 64, 8);
        fixture.caches[i][1] = cache_row(2, 1, 1u << smt, 64, 8);
        fixture.caches[i][2] = cache_row(3, 2, 1u << smt, 1024, 4);
        fixture.caches[i][3] = cache_row(3, 3, package < 12 ? 1u << package : 1u, 2048, 8);
    }
}

static void apic(uint32_t slot, uint32_t value)
{
    fixture.ids[slot].apic_id = value;
    for (uint32_t i = 0; i < CPU_TOPOLOGY_LEVELS; ++i)
        fixture.levels[slot][i].edx = value;
}

static bool query(void *arg, uint32_t leaf, uint32_t subleaf, cpu_topology_registers_t *out)
{
    query_context_t *context = arg;
    fixture_t *f = context->fixture;
    uint32_t slot = context->slot;
    ++f->calls[slot];
    *out = (cpu_topology_registers_t){0};
    if (leaf == f->fail_leaf) return false;
    if (leaf == 0) {
        *out = (cpu_topology_registers_t){f->maximum,
            f->vendor ? 0x756e6547u : 0x68747541u,
            f->vendor ? 0x6c65746eu : 0x444d4163u,
            f->vendor ? 0x49656e69u : 0x69746e65u};
    } else if (leaf == 1) {
        out->ebx = (f->ids[slot].apic_id & 255u) << 24;
    } else if (leaf == 7) {
        out->edx = f->hybrid[slot] ? 1u << 15 : 0;
    } else if (leaf == 0x1a) {
        out->eax = f->types[slot];
    } else if (leaf == 0x1f || leaf == 0xb) {
        assert(subleaf < CPU_TOPOLOGY_LEVELS);
        if (!(leaf == 0x1f ? f->zero_1f : f->zero_b)) *out = f->levels[slot][subleaf];
    } else if (leaf == 4) {
        assert(subleaf <= CPU_TOPOLOGY_CACHES);
        *out = f->caches[slot][subleaf];
    } else assert(!"unexpected CPUID query");
    return true;
}

static void collect(void)
{
    assert(cpu_topology_store_prepare(&store, fixture.ids, fixture.count) == CPU_TOPOLOGY_OK);
    for (uint32_t i = 0; i < fixture.count; ++i) {
        query_context_t context = {&fixture, i};
        assert(cpu_topology_store_collect(&store, i, query, &context) == CPU_TOPOLOGY_OK);
        assert(fixture.calls[i] <= CPU_TOPOLOGY_QUERIES);
    }
}

static cpu_topology_mask_t oracle_set(uint32_t slot, uint32_t width)
{
    /* Division by the architectural field span, independently from decoder
     * shifts, equality helpers, grouping code and stored masks. */
    uint64_t span = UINT64_C(1) << width;
    cpu_topology_mask_t expected = {0};
    uint64_t key = fixture.ids[slot].apic_id / span;
    for (uint32_t i = 0; i < fixture.count; ++i)
        if (fixture.ids[i].apic_id / span == key) expected.words[i/64] += UINT64_C(1) << (i%64);
    return expected;
}

static void check_sets(uint32_t smt, uint32_t package)
{
    uint32_t cores = 0, packages = 0;
    for (uint32_t i = 0; i < fixture.count; ++i) {
        cpu_topology_cpu_t cpu;
        assert(cpu_topology_store_cpu(&store, i, &cpu) == CPU_TOPOLOGY_OK);
        cpu_topology_mask_t smt_set = oracle_set(i, smt), package_set = oracle_set(i, package);
        assert(cpu.apic_id == fixture.ids[i].apic_id && cpu.slot == i);
        assert(cpu.acpi_id == 100 + i && cpu.is_bsp == fixture.ids[i].is_bsp);
        assert(cpu.core_key == fixture.ids[i].apic_id / (UINT64_C(1) << smt));
        assert(cpu.package_key == fixture.ids[i].apic_id / (UINT64_C(1) << package));
        assert(!memcmp(&cpu.domains[CPU_TOPOLOGY_SMT], &smt_set, sizeof(smt_set)));
        assert(!memcmp(&cpu.domains[CPU_TOPOLOGY_PACKAGE], &package_set, sizeof(package_set)));
        bool core=true, package_first=true;
        for (unsigned prior=0;prior<i;++prior) {
            uint64_t bit=UINT64_C(1)<<(prior%64);
            if (smt_set.words[prior/64]&bit) core=false;
            if (package_set.words[prior/64]&bit) package_first=false;
        }
        cores += core;
        packages += package_first;
        for (uint32_t d = 0; d < CPU_TOPOLOGY_DOMAIN_COUNT; ++d)
            assert(smp_within(&cpu.domains[d],fixture.count));
    }
    assert(store.summary.cpus == fixture.count && store.summary.cores == cores);
    for (unsigned i=0;i<HOBBYOS_MAX_CPUS;++i)
        assert(smp_has(&store.summary.online,i)==(i<fixture.count));
    assert(store.summary.packages == packages);
}

static void passed(const char *name)
{
    ++cases;
    printf("CPU_TOPOLOGY_CASE %s PASS\n", name);
}

static void physical(const char *name, uint32_t smt, uint32_t package)
{
    collect();
    assert(cpu_topology_store_publish(&store) == CPU_TOPOLOGY_OK);
    check_sets(smt, package);
    passed(name);
}

static void fallback(const char *name, cpu_topology_reason_t reason)
{
    collect();
    assert(cpu_topology_store_publish(&store) == CPU_TOPOLOGY_FALLBACK);
    assert(store.summary.source == CPU_TOPOLOGY_SOURCE_FALLBACK);
    assert(store.summary.reason == (uint32_t)reason);
    assert(store.summary.cpus == fixture.count && store.summary.cores == fixture.count);
    assert(store.summary.packages == 1 && store.summary.l2_domains == 0 && store.summary.llc_domains == 0);
    for (uint32_t i = 0; i < fixture.count; ++i) {
        cpu_topology_cpu_t cpu;
        assert(cpu_topology_store_cpu(&store, i, &cpu) == CPU_TOPOLOGY_FALLBACK);
        assert(cpu.domains[CPU_TOPOLOGY_SMT].words[0] == (UINT64_C(1) << i));
        assert(cpu.domains[CPU_TOPOLOGY_PACKAGE].words[0] == (UINT64_C(1) << fixture.count) - 1u);
        cpu_topology_mask_t mask; memset(&mask, 0xa5, sizeof(mask));
        cpu_topology_mask_t before = mask;
        assert(cpu_topology_store_domain(&store, i, CPU_TOPOLOGY_LLC, &mask) == CPU_TOPOLOGY_UNAVAILABLE);
        assert(memcmp(&mask, &before, sizeof(mask)) == 0);
    }
    passed(name);
}

static void decoder_cases(void)
{
    setup(8, 1, 3); physical("intel-1f-smt", 1, 3);
    assert(store.summary.source == CPU_TOPOLOGY_SOURCE_INTEL_1F && store.summary.cores == 4);
    assert(store.summary.l2_domains == 4 && store.summary.llc_domains == 1);
    assert(store.decoded[0].caches[2].bytes == 262144);
    setup(8, 1, 3); fixture.zero_1f = 1; physical("zero-1f-intel-b", 1, 3);
    assert(store.summary.source == CPU_TOPOLOGY_SOURCE_INTEL_B);
    setup(8, 1, 3); fixture.maximum = 0xb; physical("absent-1f-intel-b", 1, 3);
    setup(1, 0, 0); physical("single-equal-zero-width", 0, 0);
    setup(4, 0, 2); physical("no-smt", 0, 2);
    setup(8, 1, 2); physical("two-packages", 1, 2);
    setup(6, 1, 3); physical("nonpower-population", 1, 3);
    setup(6, 1, 4);
    const uint32_t sparse[] = {257, 1, 256, 0, 18, 16};
    for (uint32_t i = 0; i < 6; ++i) apic(i, sparse[i]);
    physical("sparse-high-apic-permuted-nonzero-bsp", 1, 4);
    setup(2, 0, 31); apic(0, 0x80000000u); apic(1, UINT32_MAX);
    physical("unsigned-extreme-shift", 0, 31);
    setup(8, 1, 5);
    for (uint32_t i = 0; i < fixture.count; ++i) {
        const uint32_t widths[] = {1, 2, 3, 3, 4, 5};
        for (uint32_t j = 0; j < 6; ++j)
            fixture.levels[i][j] = (cpu_topology_registers_t){widths[j], 1u << widths[j],
                ((j + 1) << 8) | j, i};
        fixture.levels[i][6] = (cpu_topology_registers_t){0, 0, 6, i};
    }
    physical("module-tile-die-diegroup-equal-width", 1, 5);
    assert(store.decoded[0].cpu.level_count == 6);
    setup(4, 0, 3);
    for (uint32_t i = 0; i < fixture.count; ++i) {
        fixture.levels[i][1] = (cpu_topology_registers_t){1, 2, (2u << 8) | 1, i};
        fixture.levels[i][2] = (cpu_topology_registers_t){3, 8, (5u << 8) | 2, i};
        fixture.levels[i][3] = (cpu_topology_registers_t){0, 0, 3, i};
    }
    fixture.levels[0][1].eax = 2;
    fallback("inconsistent-extra-level-partition", CPU_TOPOLOGY_REASON_HIERARCHY);
    setup(4, 0, 2); fixture.maximum = 7; fallback("both-leaves-absent", CPU_TOPOLOGY_REASON_ABSENT);
    setup(4, 0, 2); fixture.zero_1f = fixture.zero_b = 1;
    fallback("both-leaves-zero", CPU_TOPOLOGY_REASON_ABSENT);
    setup(4, 0, 2); fixture.vendor = 0; fallback("unsupported-vendor", CPU_TOPOLOGY_REASON_VENDOR);
    setup(4, 0, 2); fixture.fail_leaf = 0x1f; fallback("query-refused", CPU_TOPOLOGY_REASON_QUERY);
    setup(4, 0, 2); fixture.levels[0][0].ecx = 7u << 8;
    fallback("unknown-domain-type", CPU_TOPOLOGY_REASON_LEVEL_TYPE);
    setup(4, 0, 2); fixture.levels[0][1].ecx = (1u << 8) | 1;
    fallback("repeated-domain", CPU_TOPOLOGY_REASON_LEVEL_ORDER);
    setup(4, 0, 2); fixture.levels[0][1].ecx = 2u << 8;
    fallback("repeated-subleaf-number", CPU_TOPOLOGY_REASON_LEVEL_ORDER);
    setup(4, 1, 2); fixture.levels[0][1].eax = 0;
    fallback("decreasing-width", CPU_TOPOLOGY_REASON_SHIFT);
    setup(4, 1, 2); fixture.levels[0][1].eax = 32;
    fallback("reserved-shift-bits", CPU_TOPOLOGY_REASON_RESERVED);
    setup(4, 0, 2); fixture.levels[0][2].eax = 1;
    fallback("malformed-terminator", CPU_TOPOLOGY_REASON_TERMINATOR);
    setup(4, 0, 2); fixture.levels[0][2].ecx = 1;
    fallback("malformed-terminator-index", CPU_TOPOLOGY_REASON_TERMINATOR);
    setup(4, 0, 2);
    for (uint32_t n = 1; n < CPU_TOPOLOGY_LEVELS; ++n)
        fixture.levels[0][n] = fixture.levels[0][0];
    fallback("repeating-hypervisor-bounded", CPU_TOPOLOGY_REASON_LEVEL_ORDER);
    assert(fixture.calls[0] <= CPU_TOPOLOGY_QUERIES);
    setup(4, 0, 2); fixture.levels[0][0].ecx = 2u << 8;
    fallback("missing-logical-processor-level", CPU_TOPOLOGY_REASON_LEVEL_ORDER);
    setup(4, 0, 2); fixture.levels[0][1].eax = 3;
    fallback("asymmetric-package-description", CPU_TOPOLOGY_REASON_HIERARCHY);
    setup(3, 0, 2);
    for (uint32_t i = 0; i < fixture.count; ++i) fixture.caches[i][2] = cache_row(3, 2, 3, 1024, 4);
    physical("nonpower-cache-capacity", 0, 2);
    assert(store.decoded[0].caches[2].shift == 2 && store.summary.l2_domains == 1);
    assert(store.decoded[0].cpu.domains[CPU_TOPOLOGY_L2].words[0] == 7);
    setup(4, 0, 2);
    for (uint32_t i = 0; i < fixture.count; ++i) fixture.caches[i][2] = cache_row(3, 2, 3, 1024, 4);
    physical("cache-exceeds-announced-capacity", 0, 2);
    assert(store.summary.cache_reason == CPU_TOPOLOGY_REASON_CACHE_ASYMMETRY);
    setup(3, 0, 3); apic(1, 2); apic(2, 4);
    for (uint32_t i = 0; i < fixture.count; ++i) fixture.caches[i][2] = cache_row(3, 2, 3, 1024, 4);
    physical("cache-absent-addressable-cpus", 0, 3);
    assert(store.decoded[0].cpu.domains[CPU_TOPOLOGY_L2].words[0] == 3);
    assert(store.decoded[2].cpu.domains[CPU_TOPOLOGY_L2].words[0] == 4);
    setup(4, 1, 2);
    for (uint32_t i = 0; i < fixture.count; ++i) fixture.caches[i][3] = (cpu_topology_registers_t){0};
    physical("last-level-is-l2", 1, 2);
    assert(store.summary.llc_domains == 2 && store.decoded[0].cpu.llc_index == 2);
    setup(4, 1, 2);
    for (uint32_t i = 0; i < fixture.count; ++i) fixture.caches[i][2] = (cpu_topology_registers_t){0};
    physical("last-level-is-l1", 1, 2);
    assert(store.summary.l2_domains == 0 && store.summary.llc_domains == 2);
    setup(4, 0, 2); fixture.caches[0][2].ebx = UINT32_MAX; fixture.caches[0][2].ecx = UINT32_MAX;
    physical("cache-size-overflow", 0, 2);
    assert(store.summary.cache_reason == CPU_TOPOLOGY_REASON_CACHE_OVERFLOW);
    setup(4, 0, 2); fixture.caches[0][3].ecx++;
    physical("cache-geometry-conflict", 0, 2);
    assert(store.summary.cache_reason == CPU_TOPOLOGY_REASON_CACHE_ASYMMETRY);
    setup(4, 0, 2); fixture.caches[0][0] = (cpu_topology_registers_t){0};
    physical("partial-cache-absence", 0, 2);
    assert(store.summary.cache_status == CPU_TOPOLOGY_UNAVAILABLE);
    setup(4, 0, 2);
    for (uint32_t i = 0; i < fixture.count; ++i) fixture.caches[i][0] = (cpu_topology_registers_t){0};
    physical("all-caches-absent", 0, 2);
    assert(store.summary.l2_domains == 0 && store.summary.llc_domains == 0);
    setup(4, 0, 2); fixture.caches[0][2].eax |= 1u << 31;
    physical("cache-package-capacity-is-not-enumeration", 0, 2);
    setup(4, 0, 2); fixture.caches[0][2] = fixture.caches[0][0];
    physical("duplicate-cache-level-type", 0, 2);
    assert(store.summary.cache_reason == CPU_TOPOLOGY_REASON_CACHE_DUPLICATE);
    setup(4, 0, 2); fixture.caches[0][2].eax = 5u | (2u << 5);
    physical("reserved-cache-type", 0, 2);
    assert(store.summary.cache_reason == CPU_TOPOLOGY_REASON_CACHE_TYPE);
    setup(4, 0, 2); fixture.caches[0][2] = cache_row(3, 2, 16, 1024, 4);
    physical("cache-crosses-package", 0, 2);
    assert(store.summary.cache_reason == CPU_TOPOLOGY_REASON_CACHE_PACKAGE);
    setup(6, 1, 4);
    for (uint32_t i = 0; i < fixture.count; ++i) {
        apic(i, i < 2 ? i : 8 + 2 * (i - 2));
        fixture.hybrid[i] = 1; fixture.types[i] = i < 2 ? 0x40000011u : 0x20000022u;
        if (i >= 2) {
            fixture.levels[i][0].ebx = 1;
            fixture.caches[i][2] = cache_row(3, 2, 8, 1024, 4);
        }
    }
    physical("local-hybrid-four-efficiency-cores", 1, 4);
    assert(store.summary.cores == 5 && store.summary.hybrid_cpus == 6);
    assert(store.decoded[2].cpu.domains[CPU_TOPOLOGY_L2].words[0] == 60);
    assert(store.decoded[0].cpu.domains[CPU_TOPOLOGY_L2].words[0] == 3);
    setup(4, 0, 2); fixture.hybrid[2] = 1; fixture.types[2] = 0x77000031;
    physical("unknown-core-type", 0, 2);
    assert(!store.decoded[2].cpu.core_type_known && store.decoded[2].cpu.core_type_raw == 0x77);
    setup(4, 1, 2); fixture.types[1] = 0x20000011;
    fallback("smt-core-type-contradiction", CPU_TOPOLOGY_REASON_HIERARCHY);
}

static void api_cases(void)
{
    setup(4, 0, 2);
    cpu_topology_cpu_t cpu; memset(&cpu, 0xa5, sizeof(cpu));
    cpu_topology_cpu_t before = cpu;
    assert(cpu_topology_store_cpu(&store, 0, &cpu) == CPU_TOPOLOGY_NOT_READY);
    assert(!memcmp(&cpu, &before, sizeof(cpu)));
    assert(cpu_topology_store_prepare(&store, fixture.ids, 0) == CPU_TOPOLOGY_INVALID);
    assert(cpu_topology_store_prepare(&store, fixture.ids, HOBBYOS_MAX_CPUS + 1) == CPU_TOPOLOGY_CAPACITY);
    assert(!store.prepared);
    assert(cpu_topology_store_prepare(&store, fixture.ids, 4) == CPU_TOPOLOGY_OK);
    for (uint32_t i = 0; i < 3; ++i) {
        query_context_t context = {&fixture, i};
        assert(cpu_topology_store_collect(&store, i, query, &context) == CPU_TOPOLOGY_OK);
    }
    assert(cpu_topology_store_publish(&store) == CPU_TOPOLOGY_NOT_READY);
    assert(cpu_topology_store_cpu(&store, 0, &cpu) == CPU_TOPOLOGY_NOT_READY);
    assert(!memcmp(&cpu, &before, sizeof(cpu)));
    query_context_t context = {&fixture, 3};
    assert(cpu_topology_store_collect(&store, 3, query, &context) == CPU_TOPOLOGY_OK);
    store.raw[3].generation = 2;
    assert(cpu_topology_store_publish(&store) == CPU_TOPOLOGY_IDENTITY);
    assert(!store.published);
    store.raw[3].generation = 1;
    assert(cpu_topology_store_publish(&store) == CPU_TOPOLOGY_OK);
    assert(cpu_topology_store_cpu(&store, 4, &cpu) == CPU_TOPOLOGY_INVALID);
    assert(!memcmp(&cpu, &before, sizeof(cpu)));
    cpu_topology_mask_t mask = {{0xabcdef}};
    assert(cpu_topology_store_domain(&store, 0, (cpu_topology_domain_t)-1, &mask) == CPU_TOPOLOGY_INVALID);
    assert(mask.words[0] == 0xabcdef);
    cpu_topology_store_t *copy = malloc(sizeof(store)); assert(copy); *copy = store;
    assert(cpu_topology_store_publish(&store) == CPU_TOPOLOGY_SEALED);
    assert(cpu_topology_store_collect(&store, 0, query, &context) == CPU_TOPOLOGY_SEALED);
    assert(cpu_topology_store_prepare(&store, fixture.ids, 4) == CPU_TOPOLOGY_SEALED);
    assert(!memcmp(copy, &store, sizeof(store))); free(copy);
    passed("partial-publication-generation-api-and-sealing");
    setup(4, 0, 2); fixture.levels[1][0].edx = 0; collect();
    assert(cpu_topology_store_publish(&store) == CPU_TOPOLOGY_IDENTITY && !store.published);
    passed("cloned-bsp-identity-rejected");
    setup(4, 0, 2); fixture.ids[1].apic_id = 0;
    assert(cpu_topology_store_prepare(&store, fixture.ids, 4) == CPU_TOPOLOGY_IDENTITY);
    passed("duplicate-architectural-identity");
    setup(HOBBYOS_MAX_CPUS, 0, 5); physical("central-capacity-all-cpus-retained", 0, 5);
}

static uint32_t arrived, release_writers, thread_done, reader_samples;
static query_context_t contexts[HOBBYOS_MAX_CPUS];

static bool concurrent_query(void *arg, uint32_t leaf, uint32_t subleaf,
                             cpu_topology_registers_t *out)
{
    if (leaf == 0) {
        __atomic_add_fetch(&arrived, 1, __ATOMIC_RELEASE);
        while (!__atomic_load_n(&release_writers, __ATOMIC_ACQUIRE)) sched_yield();
    }
    return query(arg, leaf, subleaf, out);
}

static void *writer(void *arg)
{
    query_context_t *context = arg;
    assert(cpu_topology_store_collect(&store, context->slot, concurrent_query, context) == CPU_TOPOLOGY_OK);
    return NULL;
}

static void *reader(void *arg)
{
    (void)arg;
    do {
        cpu_topology_summary_t summary; memset(&summary, 0xa5, sizeof(summary));
        cpu_topology_summary_t before = summary;
        cpu_topology_result_t result = cpu_topology_store_summary(&store, &summary);
        if (result == CPU_TOPOLOGY_NOT_READY) assert(!memcmp(&summary, &before, sizeof(summary)));
        else {
            assert(result == CPU_TOPOLOGY_OK && summary.cpus == 8 && summary.cores == 4);
            assert(summary.packages == 1 && summary.online.words[0] == 255);
            check_sets(1, 3);
        }
        __atomic_add_fetch(&reader_samples, 1, __ATOMIC_RELAXED);
    } while (!__atomic_load_n(&thread_done, __ATOMIC_ACQUIRE));
    return NULL;
}

static void concurrent_case(void)
{
    setup(8, 1, 3);
    assert(cpu_topology_store_prepare(&store, fixture.ids, 8) == CPU_TOPOLOGY_OK);
    pthread_t writers[8], observer;
    assert(pthread_create(&observer, NULL, reader, NULL) == 0);
    for (uint32_t i = 0; i < 8; ++i) {
        contexts[i] = (query_context_t){&fixture, i};
        assert(pthread_create(&writers[i], NULL, writer, &contexts[i]) == 0);
    }
    while (__atomic_load_n(&arrived, __ATOMIC_ACQUIRE) != 8) sched_yield();
    assert(cpu_topology_store_publish(&store) == CPU_TOPOLOGY_NOT_READY);
    __atomic_store_n(&release_writers, 1, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < 8; ++i) assert(pthread_join(writers[i], NULL) == 0);
    assert(cpu_topology_store_publish(&store) == CPU_TOPOLOGY_OK);
    while (__atomic_load_n(&reader_samples, __ATOMIC_RELAXED) < 16) sched_yield();
    __atomic_store_n(&thread_done, 1, __ATOMIC_RELEASE);
    assert(pthread_join(observer, NULL) == 0);
    assert(arrived == 8 && reader_samples >= 16);
    passed("eight-concurrent-writers-acquire-release-reader");
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    decoder_cases(); api_cases(); concurrent_case();
    printf("CPU_TOPOLOGY_HOST PASS cases=%u concurrent_writers=%u\n", cases, arrived);
    return 0;
}
