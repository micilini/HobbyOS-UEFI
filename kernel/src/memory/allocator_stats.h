#ifndef HOBBYOS_ALLOCATOR_STATS_H
#define HOBBYOS_ALLOCATOR_STATS_H
#include <stdint.h>
#define ALLOCATOR_EVENT_FIELDS(X) \
    X(allocations) X(eligible) X(hits) X(refills) X(refilled) X(failures) \
    X(releases) X(local) X(remote) X(drained) X(pressure) X(backend)
typedef struct {
#define ALLOCATOR_FIELD(name) uint64_t name;
    ALLOCATOR_EVENT_FIELDS(ALLOCATOR_FIELD)
#undef ALLOCATOR_FIELD
} AllocatorEvents;
#endif
