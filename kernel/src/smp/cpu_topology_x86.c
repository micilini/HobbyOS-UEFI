#include "cpu_topology_internal.h"

bool cpu_topology_x86_query(void *context, uint32_t leaf, uint32_t subleaf,
                           cpu_topology_registers_t *out)
{
    (void)context;
    if (!out) return false;
    bool allowed = (subleaf == 0 && (leaf == 0 || leaf == 1 || leaf == 7 || leaf == 0x1a)) ||
        ((leaf == 0xb || leaf == 0x1f) && subleaf < CPU_TOPOLOGY_LEVELS) ||
        (leaf == 4 && subleaf <= CPU_TOPOLOGY_CACHES);
    if (!allowed) return false;
    /* The collector has checked the basic maximum. Keep the actual terminator
     * and malformed registers; cpu_get_cpuid_count deliberately hides these. */
    cpu_topology_registers_t r;
    __asm__ volatile("cpuid" : "=a"(r.eax), "=b"(r.ebx), "=c"(r.ecx), "=d"(r.edx)
                     : "a"(leaf), "c"(subleaf) : "memory");
    *out = r;
    return true;
}
