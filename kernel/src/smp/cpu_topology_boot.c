#include "cpu_topology_internal.h"
#include "cpu_local.h"
#include "smp_boot.h"
#include "../cpu/cpu.h"
#include "../core/idt.h"
#include "../drivers/serial.h"
#include "../libc/string.h"

static cpu_topology_store_t g_cpu_topology;

bool cpu_topology_prepare_boot(void)
{
    if (irq_is_enabled() || cpu_local_runtime_ready() || !g_cpu_count ||
        g_cpu_count > HOBBYOS_MAX_CPUS) return false;
    cpu_slot_t local;
    if (!cpu_local_validate_current(&local, NULL) || local != smp_bsp_cpu_slot())
        return false;
    static cpu_topology_identity_t identities[HOBBYOS_MAX_CPUS];
    for (uint32_t i = 0; i < g_cpu_count; ++i) {
        const SmpCpuInfo *cpu = &g_cpus[i];
        identities[i] = (cpu_topology_identity_t){.slot = cpu->slot,
            .apic_id = cpu->apic_id, .acpi_id = cpu->acpi_id, .is_bsp = cpu->is_bsp};
    }
    return cpu_topology_store_prepare(&g_cpu_topology, identities, g_cpu_count) == CPU_TOPOLOGY_OK;
}

bool cpu_topology_collect_local(uint32_t slot)
{
    /* Non-switching boot scope: no runtime caller is admitted and IF remains
     * clear across every query. GS has already been bound on this processor. */
    cpu_slot_t local;
    if (irq_is_enabled() || cpu_local_runtime_ready() || slot >= g_cpu_count ||
        !cpu_local_validate_current(&local, NULL) || local != slot ||
        cpu_local_apic_raw() != g_cpus[slot].apic_id)
        return false;
    return cpu_topology_store_collect(&g_cpu_topology, slot,
                                     cpu_topology_x86_query, NULL) == CPU_TOPOLOGY_OK;
}

bool cpu_topology_publish_boot(void)
{
    cpu_slot_t local;
    if (irq_is_enabled() || !cpu_local_runtime_ready() ||
        !cpu_local_validate_current(&local, NULL) || local != smp_bsp_cpu_slot() ||
        g_cpu_count != g_cpu_topology.count || smp_online_cpu_count() != g_cpu_count ||
        smp_failed_cpu_count()) return false;
    for (uint32_t i = 0; i < g_cpu_count; ++i) {
        const cpu_topology_identity_t *identity = &g_cpu_topology.identities[i];
        if (g_cpus[i].slot != i || g_cpus[i].apic_id != identity->apic_id ||
            g_cpus[i].acpi_id != identity->acpi_id || g_cpus[i].is_bsp != identity->is_bsp ||
            __atomic_load_n(&g_cpus[i].state, __ATOMIC_ACQUIRE) != CPU_STATE_ONLINE)
            return false;
    }
    cpu_topology_result_t result = cpu_topology_store_publish(&g_cpu_topology);
    if (result != CPU_TOPOLOGY_OK && result != CPU_TOPOLOGY_FALLBACK) {
        char line[128];
        int n = ksnprintf(line, sizeof(line),
            "\n[CPU_TOPOLOGY][ERROR] schema=1 result=%u generation=%u\n",
            (unsigned)result, g_cpu_topology.generation);
        if (n >= 0 && (size_t)n < sizeof(line)) serial_write_all(line);
        return false;
    }
    char line[224];
    const cpu_topology_summary_t *summary = &g_cpu_topology.summary;
    int n = ksnprintf(line, sizeof(line),
        "\n[CPU_TOPOLOGY][READY] schema=1 generation=%u source=%u cpus=%u cores=%u "
        "packages=%u reason=%u cache_status=%u cache_reason=%u\n",
        summary->generation, summary->source, summary->cpus, summary->cores,
        summary->packages, summary->reason, summary->cache_status, summary->cache_reason);
    if (n < 0 || (size_t)n >= sizeof(line)) return false;
    serial_write_all(line);
    return true;
}

cpu_topology_result_t cpu_topology_summary(cpu_topology_summary_t *out)
{
    return cpu_topology_store_summary(&g_cpu_topology, out);
}

cpu_topology_result_t cpu_topology_cpu(uint32_t slot, cpu_topology_cpu_t *out)
{
    return cpu_topology_store_cpu(&g_cpu_topology, slot, out);
}

cpu_topology_result_t cpu_topology_domain(uint32_t slot, cpu_topology_domain_t domain,
                                        cpu_topology_mask_t *out)
{
    return cpu_topology_store_domain(&g_cpu_topology, slot, domain, out);
}

static cpu_topology_result_t readable(uint32_t slot)
{
    if (__atomic_load_n(&g_cpu_topology.published, __ATOMIC_ACQUIRE) != 1)
        return CPU_TOPOLOGY_NOT_READY;
    return slot < g_cpu_topology.count ? CPU_TOPOLOGY_OK : CPU_TOPOLOGY_INVALID;
}

cpu_topology_result_t cpu_topology_level(uint32_t slot, uint32_t index,
                                       cpu_topology_level_t *out)
{
    if (!out) return CPU_TOPOLOGY_INVALID;
    cpu_topology_result_t result = readable(slot);
    if (result != CPU_TOPOLOGY_OK) return result;
    const cpu_topology_decoded_t *d = &g_cpu_topology.decoded[slot];
    if (index >= d->cpu.level_count) return CPU_TOPOLOGY_INVALID;
    *out = d->levels[index];
    return CPU_TOPOLOGY_OK;
}

cpu_topology_result_t cpu_topology_cache(uint32_t slot, uint32_t index,
                                       cpu_topology_cache_t *out)
{
    if (!out) return CPU_TOPOLOGY_INVALID;
    cpu_topology_result_t result = readable(slot);
    if (result != CPU_TOPOLOGY_OK) return result;
    const cpu_topology_decoded_t *d = &g_cpu_topology.decoded[slot];
    if (index >= d->cpu.cache_count) return CPU_TOPOLOGY_INVALID;
    *out = d->caches[index];
    return CPU_TOPOLOGY_OK;
}

cpu_topology_result_t cpu_topology_query(uint32_t slot, uint32_t index,
                                       cpu_topology_query_t *out)
{
    if (!out) return CPU_TOPOLOGY_INVALID;
    cpu_topology_result_t result = readable(slot);
    if (result != CPU_TOPOLOGY_OK) return result;
    if (index >= CPU_TOPOLOGY_QUERIES) return CPU_TOPOLOGY_INVALID;
    *out = g_cpu_topology.raw[slot].queries[index];
    return CPU_TOPOLOGY_OK;
}
