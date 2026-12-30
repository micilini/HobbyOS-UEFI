#include "cpu_topology_internal.h"
#include "../drivers/serial.h"
#include "../graphics/console.h"
#include "../libc/string.h"

static __attribute__((noinline)) bool emit_summary(const cpu_topology_summary_t *s)
{
    char line[384];
    int n = ksnprintf(line, sizeof(line),
        "\n[CPU_TOPOLOGY][SUMMARY] schema=%u generation=%u source=%u cpus=%u cores=%u "
        "packages=%u reason=%u reason_slot=%u cache_status=%u cache_reason=%u "
        "l2_domains=%u llc_domains=%u hybrid_cpus=%u known_core_types=%u\n",
        s->schema, s->generation, s->source, s->cpus, s->cores, s->packages,
        s->reason, s->reason_slot, s->cache_status, s->cache_reason,
        s->l2_domains, s->llc_domains, s->hybrid_cpus, s->known_core_types);
    if (n < 0 || (size_t)n >= sizeof(line)) return false;
    serial_write_all(line);
    console_write("Topology: ");
    console_print_dec(s->cpus); console_write(" CPUs, ");
    console_print_dec(s->cores); console_write(" cores, ");
    console_print_dec(s->packages); console_write(" packages (");
    console_write(s->source ? "CPUID" : "FALLBACK synthetic");
    console_write(")\nCache domains: ");
    if (s->cache_status == CPU_TOPOLOGY_OK) {
        console_print_dec(s->l2_domains); console_write(" L2, ");
        console_print_dec(s->llc_domains); console_write(" last-level\n");
    } else console_write("UNKNOWN\n");
    return true;
}

static __attribute__((noinline)) bool emit_cpu(const cpu_topology_cpu_t *c)
{
    char line[640];
    int n = ksnprintf(line, sizeof(line),
        "\n[CPU_TOPOLOGY][CPU] schema=1 generation=%u slot=%u apic=%u acpi=%u bsp=%u "
        "source=%u parser=%u reason=%u reason_leaf=%u reason_subleaf=%u smt_shift=%u "
        "package_shift=%u thread_id=%u core_id=%u core_key=%u package_key=%u "
        "levels=%u caches=%u cache_status=%u cache_reason=%u hybrid=%u core_type=%u "
        "core_type_known=%u native_model=%u l2_index=%u llc_index=%u\n",
        c->generation, c->slot, c->apic_id, c->acpi_id, c->is_bsp, c->source,
        c->parser_leaf, c->reason, c->reason_leaf, c->reason_subleaf, c->smt_shift,
        c->package_shift, c->thread_id, c->core_id, c->core_key, c->package_key,
        c->level_count, c->cache_count, c->cache_status, c->cache_reason, c->hybrid,
        c->core_type_raw, c->core_type_known, c->native_model_id, c->l2_index, c->llc_index);
    if (n < 0 || (size_t)n >= sizeof(line)) return false;
    serial_write_all(line);
    return true;
}

#if defined(HOBBYOS_SELFTEST) && HOBBYOS_SELFTEST
static __attribute__((noinline)) bool emit_raw(const cpu_topology_cpu_t *c, uint32_t words)
{
    char line[384];
    for (uint32_t domain = 0; domain < CPU_TOPOLOGY_DOMAIN_COUNT; ++domain) {
        for (uint32_t word = 0; word < words; ++word) {
            int n = ksnprintf(line, sizeof(line),
                "\n[CPU_TOPOLOGY][DOMAIN] schema=1 slot=%u domain=%u word=%u bits=0x%llx\n",
                c->slot, domain, word, (unsigned long long)c->domains[domain].words[word]);
            if (n < 0 || (size_t)n >= sizeof(line)) return false;
            serial_write_all(line);
        }
    }
    for (uint32_t i = 0; i < CPU_TOPOLOGY_QUERIES; ++i) {
        cpu_topology_query_t q;
        if (cpu_topology_query(c->slot, i, &q) != CPU_TOPOLOGY_OK) return false;
        int n = ksnprintf(line, sizeof(line),
            "\n[CPU_TOPOLOGY][RAW] schema=1 slot=%u index=%u leaf=%u subleaf=%u queried=%u "
            "eax=0x%x ebx=0x%x ecx=0x%x edx=0x%x\n",
            c->slot, i, q.leaf, q.subleaf, q.queried, q.regs.eax, q.regs.ebx, q.regs.ecx, q.regs.edx);
        if (n < 0 || (size_t)n >= sizeof(line)) return false;
        serial_write_all(line);
    }
    for (uint32_t i = 0; i < c->level_count; ++i) {
        cpu_topology_level_t level;
        if (cpu_topology_level(c->slot, i, &level) != CPU_TOPOLOGY_OK) return false;
        int n = ksnprintf(line, sizeof(line),
            "\n[CPU_TOPOLOGY][LEVEL] schema=1 slot=%u index=%u type=%u shift=%u "
            "advertised=%u local_id=%u\n",
            c->slot, i, level.type, level.shift, level.advertised, level.local_id);
        if (n < 0 || (size_t)n >= sizeof(line)) return false;
        serial_write_all(line);
    }
    for (uint32_t i = 0; i < c->cache_count; ++i) {
        cpu_topology_cache_t cache;
        if (cpu_topology_cache(c->slot, i, &cache) != CPU_TOPOLOGY_OK) return false;
        int n = ksnprintf(line, sizeof(line),
            "\n[CPU_TOPOLOGY][CACHE] schema=1 slot=%u index=%u type=%u level=%u "
            "capacity=%u shift=%u key=%u line=%u partitions=%u ways=%u sets=%llu "
            "bytes=%llu flags=%u\n", c->slot, i, cache.type, cache.level, cache.capacity,
            cache.shift, cache.key, cache.line_bytes, cache.partitions, cache.ways,
            (unsigned long long)cache.sets, (unsigned long long)cache.bytes, cache.flags);
        if (n < 0 || (size_t)n >= sizeof(line)) return false;
        serial_write_all(line);
        for (uint32_t word = 0; word < words; ++word) {
            n = ksnprintf(line, sizeof(line),
                "\n[CPU_TOPOLOGY][CACHE_MEMBERS] schema=1 slot=%u index=%u word=%u bits=0x%llx\n",
                c->slot, i, word, (unsigned long long)cache.members.words[word]);
            if (n < 0 || (size_t)n >= sizeof(line)) return false;
            serial_write_all(line);
        }
    }
    return true;
}
#endif

bool cpu_topology_report(bool raw)
{
    cpu_topology_summary_t summary;
    cpu_topology_result_t result = cpu_topology_summary(&summary);
    if (result != CPU_TOPOLOGY_OK && result != CPU_TOPOLOGY_FALLBACK) return false;
    if (!emit_summary(&summary)) return false;
    for (uint32_t slot = 0; slot < summary.cpus; ++slot) {
        cpu_topology_cpu_t cpu;
        result = cpu_topology_cpu(slot, &cpu);
        if ((result != CPU_TOPOLOGY_OK && result != CPU_TOPOLOGY_FALLBACK) || !emit_cpu(&cpu))
            return false;
#if defined(HOBBYOS_SELFTEST) && HOBBYOS_SELFTEST
        if (raw && !emit_raw(&cpu, smp_words(summary.cpus))) return false;
#else
        (void)raw;
#endif
    }
    return true;
}
