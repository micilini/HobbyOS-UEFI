#ifndef HOBBYOS_SMP_BOOT_STORAGE_H
#define HOBBYOS_SMP_BOOT_STORAGE_H
#include "smp_topology.h"
#include "../memory/pmem.h"
#include "../memory/physical_translation.h"
#include "../libc/memory.h"

/* BSP only, after PMM and direct-map activation, before AP release.
 * Lifelong, page-aligned storage. Never return a physical address as a pointer. */
static inline void *smp_boot_array(size_t stride)
{
    if (!g_cpu_count || g_cpu_count > HOBBYOS_MAX_CPUS || !stride ||
        stride > (SIZE_MAX - 4095) / g_cpu_count) return NULL;
    size_t size = stride * g_cpu_count;
    void *raw = pmm_alloc_contiguous_frames((size + 4095) / 4096);
    void *ptr = NULL;
    if (!raw || !physical_pointer_range((uintptr_t)raw,size,PHYSICAL_RAM,&ptr))
        return NULL;
    memset(ptr,0,size);
    return ptr;
}
#endif
