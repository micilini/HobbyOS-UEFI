#ifndef CACHE_OBSERVATION_H
#define CACHE_OBSERVATION_H
#include "cache_alias_history.h"
#include "owned_mapping.h"
#ifdef HOBBYOS_SELFTEST
#define CACHE_OBSERVATION_CAPACITY 2048u
typedef struct {
    mapping_view_t view;
    cache_alias_plan_t plan;
    uint64_t virtual_first, physical_first, pages;
    uint64_t retired_generation, installed_generation, cache_first, cache_last;
    uint32_t origin, selection, status, cache_requests;
    bool sealed;
} cache_observation_t;
bool owned_cache_observation_count(uint32_t *count);
bool owned_cache_observation_copy(uint32_t index, cache_observation_t *out);
#endif
#endif
