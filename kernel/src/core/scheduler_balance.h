#ifndef HOBBYOS_SCHEDULER_BALANCE_H
#define HOBBYOS_SCHEDULER_BALANCE_H

#include "scheduler_placement.h"
#include "scheduler_selection.h"
#include "../smp/smp_topology.h"

typedef enum {
    BALANCE_QUIET, BALANCE_BUSY, BALANCE_STALE, BALANCE_MOVED
} scheduler_balance_result_t;

typedef struct {
    uint32_t load, total, capacity;
    task_handle_t handle;
    uint64_t generation, membership;
    scheduler_selection_rank_t rank;
} scheduler_load_t;

/* One scratch area per owner. Access requires local IF exclusion and no
 * handoff. Only values cross a sample boundary. */
typedef struct {
    uint64_t last, serviced[PLACEMENT_LEVELS];
    uint32_t due;
#if __STDC_HOSTED__
    scheduler_load_t sample[HOBBYOS_MAX_CPUS];
#else
    scheduler_load_t *sample;
#endif
} scheduler_balance_t;

static inline void balance_mark(scheduler_balance_t *state, uint64_t now)
{
    if (!now || now < state->last) return;
    for (uint32_t level=0;level<PLACEMENT_LEVELS;++level) {
        uint64_t interval=UINT64_C(4000000)<<level;
        if (!state->last) state->serviced[level]=now;
        if (now-state->serviced[level]>=interval) state->due|=1u<<level;
    }
    state->last=now;
}

static inline void balance_settle(scheduler_balance_t *state, scheduler_balance_result_t result)
{
    if (result==BALANCE_BUSY || result==BALANCE_STALE) return;
    for (uint32_t level=0;level<PLACEMENT_LEVELS;++level)
        if (state->due & (1u<<level)) state->serviced[level]=state->last;
    state->due=0;
}

static inline bool balance_excess(uint32_t donor, uint32_t recipient)
{
    return donor>recipient && donor-recipient>=2u;
}

static inline bool balance_better(const scheduler_load_t *a, const scheduler_load_t *ag,
                                  const scheduler_load_t *b, const scheduler_load_t *bg)
{
    uint64_t left=(uint64_t)ag->total*bg->capacity;
    uint64_t right=(uint64_t)bg->total*ag->capacity;
    return left>right || (left==right && a->load>b->load);
}

/* Iteration order breaks all remaining ties by proximity then cyclic slot. */
static inline uint32_t balance_select(const scheduler_balance_t *state,
                                      const scheduler_placement_t *map)
{
    uint32_t best=CPU_SLOT_INVALID;
    const scheduler_load_t *rows=state->sample;
    for (uint32_t i=1;i<map->count;++i) {
        uint32_t slot=map->order[i];
        if (!(state->due & (1u<<map->level[slot])) || !rows[slot].handle.id ||
            !balance_excess(rows[slot].load,rows[map->order[0]].load)) continue;
        if (best==CPU_SLOT_INVALID || balance_better(&rows[slot],&rows[map->group[slot]],
                &rows[best],&rows[map->group[best]])) best=slot;
    }
    return best;
}

#endif
