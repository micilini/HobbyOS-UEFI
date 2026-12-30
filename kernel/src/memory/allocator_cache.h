#ifndef HOBBYOS_ALLOCATOR_CACHE_H
#define HOBBYOS_ALLOCATOR_CACHE_H

#include "../core/spinlock.h"
#include "../smp/cpu_local.h"
#include "allocator_stats.h"

/*
 * Only the backend registers or erases a key. Local ownership changes need
 * one CAS on the complete key, including its address. No client bytes serve
 * as links. Capacity is immutable from registration until backend erasure.
 */
enum { CACHE_WIDTH = 8, CACHE_BATCH = 4, CACHE_HIGH = 6 };
enum { CACHE_LIVE = 1, CACHE_RETIRED = 2, CACHE_RETURNING = 3, CACHE_TAG = 15 };
typedef struct {
    uintptr_t key;
    size_t capacity;
} CacheEntry;

typedef struct {
    unsigned active;
    AllocatorEvents events;
} __attribute__((aligned(128))) CacheOwner;

typedef struct {
    unsigned paused;
    CacheOwner owners[HOBBYOS_MAX_CPUS];
} CacheDomain;

typedef struct {
    CacheEntry entries[CACHE_WIDTH];
} __attribute__((aligned(128))) CacheLane;

static inline uintptr_t entry_load(const CacheEntry *entry)
{
    return __atomic_load_n(&entry->key, __ATOMIC_ACQUIRE);
}

static inline void entry_publish(CacheEntry *entry, uintptr_t key)
{
    __atomic_store_n(&entry->key, key, __ATOMIC_RELEASE);
}

static inline bool entry_claim(CacheEntry *entry, uintptr_t expected, uintptr_t next)
{
    return __atomic_compare_exchange_n(&entry->key, &expected, next, false,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

#if __STDC_HOSTED__ && !defined(ALLOCATOR_CACHE_HOST)
/* Legacy backend-only units have no bound CPU, IRQ or GS implementation. */
static inline bool cpu_cache_runtime(void) { return false; }
static inline unsigned cache_slot(void) { return CPU_SLOT_INVALID; }
static inline irq_flags_t cache_save(void) { return 0; }
static inline void cache_restore(irq_flags_t flags) { (void)flags; }
#else
static inline bool cpu_cache_runtime(void) { return cpu_local_runtime_ready(); }
static inline unsigned cache_slot(void)
{
    cpu_slot_t slot;
    return cpu_local_runtime_ready() && cpu_local_current_slot(&slot) &&
           slot < HOBBYOS_MAX_CPUS ? slot : CPU_SLOT_INVALID;
}
static inline irq_flags_t cache_save(void) { return irq_save(); }
static inline void cache_restore(irq_flags_t flags) { irq_restore(flags); }
#endif

static inline bool cache_paused(const CacheDomain *domain)
{
    return __atomic_load_n(&domain->paused, __ATOMIC_SEQ_CST) != 0;
}

/* IF is clear. Local writers do not wait for each other or acquire a
 * backend while admitted. The paired SC recheck closes admission races. */
static inline bool cache_enter(CacheDomain *domain, unsigned slot)
{
    if (slot >= HOBBYOS_MAX_CPUS || cache_paused(domain)) return false;
    CacheOwner *owner = &domain->owners[slot];
    __atomic_store_n(&owner->active, 1, __ATOMIC_SEQ_CST);
    if (!cache_paused(domain)) return true;
    __atomic_store_n(&owner->active, 0, __ATOMIC_SEQ_CST);
    return false;
}

static inline void cache_leave(CacheDomain *domain, unsigned slot)
{
    __atomic_store_n(&domain->owners[slot].active, 0, __ATOMIC_SEQ_CST);
}

/* Readers and pressure may overlap. The last participant allows refill.
 * Call only outside backend locks. A fast section cannot sleep or migrate. */
static inline void cache_close(CacheDomain *domain)
{
    __atomic_add_fetch(&domain->paused, 1, __ATOMIC_SEQ_CST);
    for (unsigned slot = 0; slot < HOBBYOS_MAX_CPUS; ++slot)
        while (__atomic_load_n(&domain->owners[slot].active, __ATOMIC_SEQ_CST))
            spin_cpu_relax();
}

static inline void cache_open(CacheDomain *domain)
{
    __atomic_sub_fetch(&domain->paused, 1, __ATOMIC_SEQ_CST);
}

static inline unsigned entry_count(const CacheLane *lane)
{
    unsigned n = 0;
    for (unsigned i = 0; i < CACHE_WIDTH; ++i)
        n += (entry_load(&lane->entries[i]) & CACHE_TAG) == CACHE_RETIRED;
    return n;
}

static inline uintptr_t cache_take(CacheLane *lane)
{
    for (unsigned i = 0; i < CACHE_WIDTH; ++i) {
        CacheEntry *entry = &lane->entries[i];
        uintptr_t key = entry_load(entry);
        if ((key & CACHE_TAG) != CACHE_RETIRED) continue;
        uintptr_t address = key & ~(uintptr_t)CACHE_TAG;
        if (entry_claim(entry, key, address | CACHE_LIVE)) return address;
    }
    return 0;
}

/* An unregistered live allocation already belongs to the global backend.
 * Called only under that backend lock on an empty slot. */
static inline void cache_register(CacheEntry *entry, uintptr_t address,
                                  size_t capacity, bool live)
{
    entry->capacity = capacity;
    entry_publish(entry, address | (live ? CACHE_LIVE : CACHE_RETIRED));
}

#define CACHE_EVENT(domain,slot,field) do { \
    unsigned event_slot_ = (slot); \
    if (event_slot_ < HOBBYOS_MAX_CPUS) \
        __atomic_add_fetch(&(domain).owners[event_slot_].events.field, 1, __ATOMIC_RELAXED); \
} while (0)

static inline void cache_events(const CacheDomain *domain, AllocatorEvents *out)
{
    *out = (AllocatorEvents){0};
    for (unsigned i = 0; i < HOBBYOS_MAX_CPUS; ++i) {
#define ADD_EVENT(name) out->name += __atomic_load_n(&domain->owners[i].events.name, __ATOMIC_RELAXED);
        ALLOCATOR_EVENT_FIELDS(ADD_EVENT)
#undef ADD_EVENT
    }
}
#endif
