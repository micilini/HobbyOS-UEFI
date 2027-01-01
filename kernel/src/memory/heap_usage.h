#ifndef HOBBYOS_HEAP_USAGE_H
#define HOBBYOS_HEAP_USAGE_H

/* Private to heap.c. One reference for a published task and one for each
 * live allocation. A late free never follows a task pointer or a recycled PID.
 * A full probe set only loses attribution for this lifetime. */
enum { USAGE_SLOTS = 4096, USAGE_PROBES = 32, USAGE_MASK = USAGE_SLOTS - 1 };
typedef struct {
    uint64_t references, id, generation, live, peak, sequence;
} __attribute__((aligned(64))) HeapAccount;

typedef struct {
    uint64_t acquired, released;
} __attribute__((aligned(64))) HeapTraffic;

#define USAGE_READ(field) __atomic_load_n(&(field), __ATOMIC_ACQUIRE)
#define USAGE_WRITE(field, value) __atomic_store_n(&(field), (value), __ATOMIC_RELEASE)
static HeapAccount g_heap_accounts[USAGE_SLOTS];
static HeapTraffic g_heap_traffic[HOBBYOS_MAX_CPUS + 1];
static unsigned g_heap_traffic_limit;

static HeapTraffic *heap_traffic(unsigned slot)
{
    /* Bucket zero includes allocations before per-CPU state is available. */
    unsigned index = slot < HOBBYOS_MAX_CPUS ? slot + 1 : 0;
    if (index > USAGE_READ(g_heap_traffic_limit)) {
        unsigned limit = USAGE_READ(g_heap_traffic_limit);
        while (limit < index &&
               !__atomic_compare_exchange_n(&g_heap_traffic_limit, &limit, index, false,
                                            __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
    }
    return &g_heap_traffic[index];
}

static HeapTraffic heap_totals(unsigned limit)
{
    HeapTraffic result = {0};
    for (unsigned i = 0; i <= limit; ++i) {
        result.acquired += USAGE_READ(g_heap_traffic[i].acquired);
        result.released += USAGE_READ(g_heap_traffic[i].released);
    }
    return result;
}

bool heap_try_live_stats(HeapLiveStats *out)
{
    if (!out) return false;
    /* Each sum advances independently modulo 2^64. Two agreeing cuts
     * include a common instant, even with cross-CPU frees. */
    for (unsigned n = 0; n < 2; ++n) {
        unsigned limit = USAGE_READ(g_heap_traffic_limit);
        HeapTraffic a = heap_totals(limit);
        uint64_t reserved = USAGE_READ(g_heap_total_bytes);
        HeapTraffic b = heap_totals(limit);
        if (a.acquired == b.acquired && a.released == b.released &&
            limit == USAGE_READ(g_heap_traffic_limit) &&
            a.acquired - a.released <= reserved) {
            *out = (HeapLiveStats){a.acquired - a.released, reserved};
            return true;
        }
    }
    return false;
}

static inline void heap_account_put(HeapAccount *a)
{
    if (!__atomic_fetch_sub(&a->references, 1, __ATOMIC_ACQ_REL))
        kpanic("HEAP: account reference underflow");
}

#if !__STDC_HOSTED__ || defined(HEAP_OWNER_HOST)
static inline unsigned heap_bucket(uint64_t id, uint64_t generation)
{
    /* The registry commonly advances both identities together. */
    uint64_t mixed = (id + 3 * generation) * UINT64_C(11400714819323198485);
    return (unsigned)(mixed >> 52);
}

uint16_t heap_owner_token(uint64_t id, uint64_t generation)
{
    if (!id || !generation) return 0;
    unsigned first = heap_bucket(id, generation);
    for (unsigned i = 0; i < USAGE_PROBES; ++i) {
        unsigned slot = (first + i) & USAGE_MASK;
        HeapAccount *a = &g_heap_accounts[slot];
        if (slot && USAGE_READ(a->generation) == generation && USAGE_READ(a->id) == id)
            return (uint16_t)slot;
    }
    return 0;
}

void heap_owner_begin(uint64_t id, uint64_t generation)
{
    if (!id || !generation) return;
    unsigned first = heap_bucket(id, generation);
    for (unsigned i = 0; i < USAGE_PROBES; ++i) {
        unsigned slot = (first + i) & USAGE_MASK;
        HeapAccount *a = &g_heap_accounts[slot];
        uint64_t empty = 0;
        if (!slot || !__atomic_compare_exchange_n(&a->references, &empty, 1, false,
                                                 __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            continue;
        if (USAGE_READ(a->live)) kpanic("HEAP: recycled live account");
        USAGE_WRITE(a->id, id);
        USAGE_WRITE(a->peak, 0);
        USAGE_WRITE(a->generation, generation);
        return;
    }
}

void heap_owner_end(uint64_t id, uint64_t generation)
{
    uint16_t slot = heap_owner_token(id, generation);
    if (slot) {
        HeapAccount *a = &g_heap_accounts[slot];
        USAGE_WRITE(a->generation, 0);
        heap_account_put(a);
    }
}
#endif

#ifdef HOBBYOS_SELFTEST
uint64_t heap_test_charge_sequence(uint64_t id, uint64_t generation)
{
    uint16_t token = heap_owner_token(id, generation);
    return token ? USAGE_READ(g_heap_accounts[token].sequence) : UINT64_MAX;
}
#endif

bool heap_task_usage(uint64_t id, uint64_t generation, HeapTaskUsage *out)
{
    if (!out) return false;
    uint16_t slot = heap_owner_token(id, generation);
    if (!slot) return false;
    HeapAccount *a = &g_heap_accounts[slot];
    for (unsigned n = 0; n < 3; ++n) {
        uint64_t seq = USAGE_READ(a->sequence);
        if (seq & 1) continue;
        HeapTaskUsage sample = {USAGE_READ(a->live), USAGE_READ(a->peak)};
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (seq == USAGE_READ(a->sequence) && sample.live_bytes <= sample.peak_bytes &&
            USAGE_READ(a->generation) == generation && USAGE_READ(a->id) == id) {
            *out = sample;
            return true;
        }
    }
    return false;
}

/* Only the current task can increase its own usage. Concurrent releases
 * only decrease live and cannot create a new peak. The short sequence
 * protects the update of the peak, without serializing remote frees. */
static void heap_charge(HeapBlock *b, size_t requested, size_t raw,
                        uint16_t token, unsigned cpu)
{
    size_t slack = b->size - raw;
    if (slack >= 64 || token > USAGE_MASK ||
        (b->state == HEAP_BLOCK_REGISTERED && slack >= HEAP_ALIGN))
        kpanic("HEAP: invalid request accounting");
    b->charge = (uint16_t)(token | ((slack & 15u) << 12));
    if (b->state != HEAP_BLOCK_REGISTERED)
        b->extent_info = (uint8_t)(slack & ~15u);
    if (token) {
        HeapAccount *a = &g_heap_accounts[token];
        __atomic_fetch_add(&a->references, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&a->sequence, 1, __ATOMIC_ACQ_REL);
        uint64_t live = __atomic_add_fetch(&a->live, requested, __ATOMIC_ACQ_REL);
        if (live > USAGE_READ(a->peak)) USAGE_WRITE(a->peak, live);
        __atomic_fetch_add(&a->sequence, 1, __ATOMIC_RELEASE);
    }
    __atomic_fetch_add(&heap_traffic(cpu)->acquired, requested, __ATOMIC_RELEASE);
}

static void heap_uncharge(HeapBlock *b, unsigned cpu)
{
    uint16_t token = b->charge & USAGE_MASK;
    size_t extra = b->charge >> 12;
    if (b->state != HEAP_BLOCK_REGISTERED) extra += b->extent_info;
    if (b->alignment_log2) extra += (UINT64_C(1) << b->alignment_log2) + sizeof(AlignedAllocHeader);
    if (extra >= b->size) kpanic("HEAP: invalid requested size");
    uint64_t bytes = b->size - extra;
    b->charge = 0;
    if (token) {
        HeapAccount *a = &g_heap_accounts[token];
        if (__atomic_fetch_sub(&a->live, bytes, __ATOMIC_ACQ_REL) < bytes)
            kpanic("HEAP: live byte underflow");
        heap_account_put(a);
    }
    __atomic_fetch_add(&heap_traffic(cpu)->released, bytes, __ATOMIC_RELEASE);
}
#undef USAGE_WRITE
#undef USAGE_READ
#endif
