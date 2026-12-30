#ifndef HOBBYOS_TASK_AFFINITY_H
#define HOBBYOS_TASK_AFFINITY_H

#include "../smp/cpu_topology.h"

/* Dense participant slots. The implicit policy follows boot admission. */
typedef struct {
    cpu_topology_mask_t allowed;
    bool restricted;
} task_affinity_t;

static inline bool task_mask_has(const cpu_topology_mask_t *mask, uint32_t slot)
{
    return slot < HOBBYOS_MAX_CPUS &&
        (mask->words[slot / 64u] & (UINT64_C(1) << (slot % 64u))) != 0;
}

static inline bool task_mask_add(cpu_topology_mask_t *mask, uint32_t slot)
{
    if (slot >= HOBBYOS_MAX_CPUS) return false;
    mask->words[slot / 64u] |= UINT64_C(1) << (slot % 64u);
    return true;
}

static inline bool task_affinity_copy(task_affinity_t *out, const cpu_topology_mask_t *option,
                                      uint32_t participants)
{
    task_affinity_t value = {0};
    if (option) {
        if (!participants || participants > HOBBYOS_MAX_CPUS) return false;
        value.allowed = *option;
        for (uint32_t word = 0; word < CPU_TOPOLOGY_MASK_WORDS; ++word) {
            uint32_t base = word * 64u;
            uint32_t width = participants > base ? participants - base : 0;
            uint64_t bits = value.allowed.words[word];
            if (width < 64u && (bits >> width)) return false;
            if (bits) value.restricted = true;
        }
        if (!value.restricted) return false;
    }
    *out = value;
    return true;
}

static inline bool task_affinity_allows(const task_affinity_t *policy, uint32_t slot)
{
    return slot < HOBBYOS_MAX_CPUS &&
        (!policy->restricted || task_mask_has(&policy->allowed, slot));
}

#endif
