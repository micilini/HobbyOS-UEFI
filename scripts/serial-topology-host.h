/* Feed the production topology emitter dense, deterministic providers.
 * A second pass records the source bytes without UART encoding or capture. */
#include "../kernel/src/smp/cpu_topology_internal.h"

static unsigned hosts, capacity;
static bool reference, sparse;
static void host_log(const char *text)
{
    if (reference) fputs(text,stderr);
    else serial_write_all(text);
}
#define serial_write_all host_log
#include "../kernel/src/smp/cpu_topology_report.c"
#undef serial_write_all

void console_print_dec(uint64_t n)
{
    char buf[32];
    sprintf(buf,"%llu",U64(n));
    console_write(buf);
}
cpu_topology_result_t cpu_topology_summary(cpu_topology_summary_t *s)
{
    *s=(cpu_topology_summary_t){.schema=1,.generation=1,.cpus=hosts,.cores=hosts,.packages=1};
    return CPU_TOPOLOGY_OK;
}
cpu_topology_result_t cpu_topology_cpu(uint32_t slot, cpu_topology_cpu_t *c)
{
    assert(slot<hosts);
    memset(c,sparse?0:255,sizeof(*c));
    c->generation=1; c->slot=slot; c->apic_id=c->acpi_id=slot;
    c->is_bsp=slot==0;
    c->level_count=sparse?0:CPU_TOPOLOGY_LEVELS;
    c->cache_count=sparse?0:CPU_TOPOLOGY_CACHES;
    return CPU_TOPOLOGY_OK;
}
cpu_topology_result_t cpu_topology_query(uint32_t slot,uint32_t i,cpu_topology_query_t *q)
{
    assert(slot<hosts && i<CPU_TOPOLOGY_QUERIES);
    memset(q,sparse?0:255,sizeof(*q));
    return CPU_TOPOLOGY_OK;
}
cpu_topology_result_t cpu_topology_level(uint32_t slot,uint32_t i,cpu_topology_level_t *l)
{
    assert(slot<hosts && i<CPU_TOPOLOGY_LEVELS);
    memset(l,255,sizeof(*l));
    return CPU_TOPOLOGY_OK;
}
cpu_topology_result_t cpu_topology_cache(uint32_t slot,uint32_t i,cpu_topology_cache_t *c)
{
    assert(slot<hosts && i<CPU_TOPOLOGY_CACHES);
    memset(c,255,sizeof(*c));
    return CPU_TOPOLOGY_OK;
}
