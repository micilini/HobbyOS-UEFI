#include "cache_alias_history.h"
#include "physical_layout.h"

static bool extent(uint64_t first, uint64_t bytes)
{
    return bytes && !((first | bytes) & 4095) &&
        first < PHYSICAL_ADDRESS_LIMIT && bytes <= PHYSICAL_ADDRESS_LIMIT - first;
}

bool cache_alias_mark(cache_alias_history_t *h, uint64_t first, uint64_t bytes)
{
    if (!h || !extent(first, bytes) || h->count > CACHE_ALIAS_CAPACITY ||
        h->revision == UINT64_MAX) return false;
    uint64_t end = first + bytes;
    uint32_t begin = 0, stop;
    while (begin < h->count && h->extents[begin].end < first) ++begin;
    stop = begin;
    while (stop < h->count && h->extents[stop].first <= end) {
        if (h->extents[stop].first < first) first = h->extents[stop].first;
        if (h->extents[stop].end > end) end = h->extents[stop].end;
        ++stop;
    }
    if (begin == stop && h->count == CACHE_ALIAS_CAPACITY) return false;
    if (begin == stop) {
        for (uint32_t i = h->count; i > begin; --i) h->extents[i] = h->extents[i-1];
        ++h->count;
    } else {
        uint32_t removed = stop - begin - 1;
        for (uint32_t i = stop; i < h->count; ++i) h->extents[i-removed] = h->extents[i];
        h->count -= removed;
    }
    h->extents[begin] = (cache_alias_extent_t){first, end};
    ++h->revision;
    return true;
}

bool cache_alias_seal(cache_alias_history_t *h, bool retired, bool direct,
                      bool flushed, bool ready)
{
    if (!h || h->sealed || !retired || !direct || !flushed || !ready) return false;
    /* A global flush does not erase accessible WB aliases: they can refill. */
    h->sealed = true;
    return true;
}

bool cache_alias_next(const cache_alias_history_t *h, uint64_t first,
    uint64_t bytes, uint32_t *cursor, cache_alias_extent_t *out)
{
    if (!h || !cursor || !out || !extent(first, bytes) || h->count > CACHE_ALIAS_CAPACITY)
        return false;
    uint64_t end = first + bytes;
    while (*cursor < h->count) {
        cache_alias_extent_t r = h->extents[(*cursor)++];
        if (r.first >= end) return false;
        if (r.end <= first) continue;
        *out = (cache_alias_extent_t){r.first > first ? r.first : first,
                                      r.end < end ? r.end : end};
        return true;
    }
    return false;
}

bool cache_alias_plan(const cache_alias_history_t *h, uint64_t first,
    uint64_t bytes, const cpu_cache_capability_t *cap, cache_alias_plan_t *out)
{
    if (!h || !cap || !out || !extent(first, bytes) || h->count > CACHE_ALIAS_CAPACITY)
        return false;
    cache_alias_plan_t p = {.history_revision=h->revision, .capability=*cap};
    if (!h->sealed) {
        p.bytes = bytes;
        p.method = CACHE_PLAN_GLOBAL_BOOTSTRAP;
    } else {
        uint32_t cursor = 0;
        cache_alias_extent_t r;
        while (cache_alias_next(h, first, bytes, &cursor, &r)) p.bytes += r.end - r.first;
        if (p.bytes) {
            if (!cpu_cache_capability_valid(cap)) p.method = CACHE_PLAN_GLOBAL_CAPABILITY;
            else {
                p.lines = p.bytes / cap->line_bytes;
                p.method = p.lines > CPU_CACHE_RANGE_LINES ? CACHE_PLAN_GLOBAL_SIZE : CACHE_PLAN_RANGE;
            }
        }
    }
    *out = p;
    return true;
}

bool cache_alias_clean(cache_alias_history_t *h, uint64_t first,
    uint64_t bytes, uint64_t generation, bool *conservative)
{
    if (!h || !conservative || !extent(first, bytes) || !generation ||
        h->revision == UINT64_MAX || h->count > CACHE_ALIAS_CAPACITY) return false;
    uint64_t end = first + bytes;
    /* Subtracting one interval can add at most one record. Check that case
     * before mutation. Retaining an overestimate cannot admit a dirty range. */
    if (h->count == CACHE_ALIAS_CAPACITY)
        for (uint32_t i = 0; i < h->count; ++i)
            if (h->extents[i].first < first && end < h->extents[i].end) {
                h->last_clean = (cache_alias_extent_t){first, end};
                h->clean_generation = generation;
                *conservative = true;
                return true;
            }
    for (uint32_t i = 0; i < h->count;) {
        cache_alias_extent_t r = h->extents[i];
        if (r.first >= end) break;
        if (r.end <= first) { ++i; continue; }
        if (r.first < first && end < r.end) {
            for (uint32_t j = h->count; j > i+1; --j) h->extents[j] = h->extents[j-1];
            h->extents[i].end = first;
            h->extents[i+1] = (cache_alias_extent_t){end, r.end};
            ++h->count;
            break;
        }
        if (r.first < first) { h->extents[i++].end = first; continue; }
        if (end < r.end) { h->extents[i].first = end; break; }
        for (uint32_t j = i+1; j < h->count; ++j) h->extents[j-1] = h->extents[j];
        --h->count;
    }
    ++h->revision;
    h->last_clean = (cache_alias_extent_t){first, end};
    h->clean_generation = generation;
    *conservative = false;
    return true;
}
