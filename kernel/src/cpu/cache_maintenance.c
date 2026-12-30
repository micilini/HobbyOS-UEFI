#include "cache_maintenance.h"

bool cpu_cache_capability_valid(const cpu_cache_capability_t *c)
{
    return c && (c->method == CPU_CACHE_CLFLUSH || c->method == CPU_CACHE_CLFLUSHOPT) &&
        c->line_bytes >= 8 && c->line_bytes <= 1024 &&
        !(c->line_bytes & (c->line_bytes - 1));
}

cpu_cache_capability_t cpu_cache_decode(bool leaf1, uint32_t ebx1,
    uint32_t edx1, bool leaf7, uint32_t ebx7)
{
    cpu_cache_capability_t c = {0};
    if (!leaf1 || !(edx1 & (1u << 19))) return c;
    c.line_bytes = ((ebx1 >> 8) & 255u) * 8u;
    c.method = leaf7 && (ebx7 & (1u << 23)) ? CPU_CACHE_CLFLUSHOPT : CPU_CACHE_CLFLUSH;
    if (!cpu_cache_capability_valid(&c)) c.method = CPU_CACHE_NO_LINES;
    return c;
}

bool cpu_cache_range_valid(uint64_t first, uint64_t bytes, const cpu_cache_capability_t *c)
{
    return cpu_cache_capability_valid(c) && bytes && !((first | bytes) & 4095u) &&
        first >= UINT64_C(0xffff800000000000) && bytes - 1 <= UINT64_MAX - first &&
        bytes / c->line_bytes <= CPU_CACHE_RANGE_LINES;
}

bool cpu_cache_execute(uint64_t first, uint64_t bytes,
    const cpu_cache_capability_t *selected, const cpu_cache_capability_t *local)
{
    if (!cpu_cache_range_valid(first, bytes, selected) || !cpu_cache_capability_valid(local) ||
        local->line_bytes != selected->line_bytes || local->method < selected->method) return false;
#ifdef HOBBYOS_CACHE_HOST_TEST
    cpu_cache_test_fence(false);
#else
    __asm__ volatile("mfence" ::: "memory");
#endif
    /* Offset arithmetic permits even the final canonical page without wrapping
     * a one-past-end pointer. Every operand lies inside the present mapping. */
    for (uint64_t offset = 0; offset < bytes; offset += selected->line_bytes) {
#ifdef HOBBYOS_CACHE_HOST_TEST
        cpu_cache_test_line(first + offset, selected->method);
#else
        if (selected->method == CPU_CACHE_CLFLUSHOPT)
            __asm__ volatile("clflushopt (%0)" :: "r"(first + offset) : "memory");
        else
            __asm__ volatile("clflush (%0)" :: "r"(first + offset) : "memory");
#endif
    }
#ifdef HOBBYOS_CACHE_HOST_TEST
    cpu_cache_test_fence(true);
#else
    /* SFENCE orders all optimized flushes before completion publication. The
     * following MFENCE also orders later loads and retains explicit WC ordering. */
    __asm__ volatile("sfence; mfence" ::: "memory");
#endif
    return true;
}

#ifndef HOBBYOS_CACHE_HOST_TEST
#include "cpu.h"
#include "../core/idt.h"
#include "../smp/smp_topology.h"
#include "../smp/smp_boot.h"

typedef struct {
    cpu_cache_capability_t capability;
    uint32_t apic, ebx1, edx1, ebx7;
    bool leaf1, leaf7;
    uint8_t ready;
} cpu_cache_descriptor_t;
static cpu_cache_descriptor_t g_cache_cpus[HOBBYOS_MAX_CPUS];
static cpu_cache_capability_t g_cache_common;
static bool g_cache_bootstrap_flushed, g_cache_sealed;

bool cpu_cache_prepare_local(void)
{
    uint32_t apic, slot, a, b1=0, c, d1=0, b7=0;
    if (irq_is_enabled() || g_cache_sealed || !cpu_local_arch_id(&apic) ||
        !smp_cpu_slot_from_apic_id(apic, &slot) || slot >= HOBBYOS_MAX_CPUS ||
        g_cache_cpus[slot].ready) return false;
    bool leaf1 = cpu_get_cpuid_count(1, 0, &a, &b1, &c, &d1);
    bool leaf7 = cpu_get_cpuid_count(7, 0, &a, &b7, &c, 0);
    g_cache_cpus[slot] = (cpu_cache_descriptor_t){
        .capability=cpu_cache_decode(leaf1, b1, d1, leaf7, b7), .apic=apic,
        .ebx1=b1, .edx1=d1, .ebx7=b7, .leaf1=leaf1, .leaf7=leaf7};
    __atomic_store_n(&g_cache_cpus[slot].ready, 1, __ATOMIC_RELEASE);
    return true;
}

void cpu_cache_mark_bootstrap_flushed(void)
{
    /* Called immediately after the BSP's actual MFENCE; WBINVD, before SIPIs
     * (or the UP return). It cannot substitute for the later all-CPU seal. */
    if (!irq_is_enabled()) g_cache_bootstrap_flushed = true;
}

bool cpu_cache_bootstrap_seal(void)
{
    if (irq_is_enabled() || g_cache_sealed || !g_cache_bootstrap_flushed ||
        !g_cpu_count || g_cpu_count > HOBBYOS_MAX_CPUS ||
        smp_online_cpu_count() != g_cpu_count || smp_failed_cpu_count()) return false;
    cpu_cache_capability_t common = {0};
    for (uint32_t i = 0; i < g_cpu_count; ++i) {
        const cpu_cache_descriptor_t *d = &g_cache_cpus[i];
        if (!__atomic_load_n(&d->ready, __ATOMIC_ACQUIRE) || d->apic != g_cpus[i].apic_id)
            return false;
        if (!i) common = d->capability;
        if (!cpu_cache_capability_valid(&d->capability) ||
            d->capability.line_bytes != common.line_bytes) common.method = CPU_CACHE_NO_LINES;
        else if (d->capability.method < common.method) common.method = d->capability.method;
    }
    g_cache_common = common;
    __atomic_store_n(&g_cache_sealed, true, __ATOMIC_RELEASE);
    return true;
}

cpu_cache_capability_t cpu_cache_common(void)
{
    return __atomic_load_n(&g_cache_sealed, __ATOMIC_ACQUIRE) ?
        g_cache_common : (cpu_cache_capability_t){0};
}

bool cpu_cache_execute_local(uint64_t first, uint64_t bytes, uint32_t slot, uint32_t apic)
{
    cpu_cache_capability_t common = cpu_cache_common();
    return !irq_is_enabled() && slot < g_cpu_count && slot < HOBBYOS_MAX_CPUS &&
        g_cache_cpus[slot].ready && g_cache_cpus[slot].apic == apic &&
        cpu_cache_execute(first, bytes, &common, &g_cache_cpus[slot].capability);
}
#ifdef HOBBYOS_SELFTEST
bool cpu_cache_snapshot(uint32_t slot, cpu_cache_snapshot_t *out)
{
    if (!out || !__atomic_load_n(&g_cache_sealed, __ATOMIC_ACQUIRE) || slot >= g_cpu_count)
        return false;
    const cpu_cache_descriptor_t *d = &g_cache_cpus[slot];
    *out = (cpu_cache_snapshot_t){d->capability, d->apic, d->ebx1, d->edx1,
                                 d->ebx7, d->leaf1, d->leaf7};
    return true;
}
#endif
#endif
