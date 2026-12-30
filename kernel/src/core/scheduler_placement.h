#ifndef HOBBYOS_SCHEDULER_PLACEMENT_H
#define HOBBYOS_SCHEDULER_PLACEMENT_H

#include "task_affinity.h"

/* Built before scheduler start. Unqualified output never enters a domain. */
enum { PLACEMENT_DISTANT = CPU_TOPOLOGY_DOMAIN_COUNT, PLACEMENT_LEVELS };
typedef struct {
    cpu_topology_mask_t domains[CPU_TOPOLOGY_DOMAIN_COUNT];
    cpu_topology_result_t status[CPU_TOPOLOGY_DOMAIN_COUNT];
    uint32_t order[HOBBYOS_MAX_CPUS], group[HOBBYOS_MAX_CPUS];
    uint8_t level[HOBBYOS_MAX_CPUS];
    uint32_t count;
} scheduler_placement_t;

static inline void placement_read(scheduler_placement_t *map, uint32_t anchor)
{
    *map = (scheduler_placement_t){0};
    for (uint32_t level = 0; level < CPU_TOPOLOGY_DOMAIN_COUNT; ++level) {
        cpu_topology_mask_t copy = {0};
        map->status[level] = cpu_topology_domain(anchor, (cpu_topology_domain_t)level, &copy);
        if (map->status[level] != CPU_TOPOLOGY_OK) continue;
        if (!task_mask_has(&copy, anchor)) {
            map->status[level] = CPU_TOPOLOGY_INVALID;
            continue;
        }
        map->domains[level] = copy;
    }
}

/* The closest matching domain owns a peer even if cache domains coincide.
 * Use the first observed member as a group key, never a numeric APIC prefix. */
static __attribute__((noinline,unused)) void placement_order(scheduler_placement_t *maps, uint32_t anchor, uint32_t n)
{
    scheduler_placement_t *map = &maps[anchor];
    smp_mask_t seen[CPU_TOPOLOGY_DOMAIN_COUNT] = {0};
    map->order[0] = anchor;
    map->count = 1;
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t level = 0;
        while (level < PLACEMENT_DISTANT && !task_mask_has(&map->domains[level], i))
            ++level;
        map->level[i] = level;
        map->group[i] = i;
        if (level) {
            const cpu_topology_mask_t *group = &maps[i].domains[level - 1u];
            smp_mask_t *prior = &seen[level - 1u];
            for (uint32_t word = 0; word < smp_words(i); ++word) {
                uint64_t members = prior->words[word] & group->words[word];
                if (!members) continue;
                map->group[i] = word * 64u + (unsigned)__builtin_ctzll(members);
                break;
            }
            smp_add(prior, i);
        }
    }
    for (uint32_t level = 0; level < PLACEMENT_LEVELS; ++level)
        for (uint32_t distance = 1; distance < n; ++distance) {
            uint32_t slot = (anchor + distance) % n;
            if (map->level[slot] == level) map->order[map->count++] = slot;
        }
}

#endif
