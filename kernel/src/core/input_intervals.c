#include "input_intervals.h"

#ifdef HOBBYOS_INPUT_TIMING
#include "clocksource.h"
#include "idt.h"
#include "../smp/cpu_local.h"
#include "../smp/cpu_request.h"

/* One bounded local experiment. The hot path only writes on the current CPU
 * with IF clear. No allocation, cross-CPU counter, printing or clock lock. */
enum {
    MAX_SLOTS = 4, DETAIL_NS = 8192, ROWS = 32768,
    HELD_LIMIT = 32, CALIBRATION = 128
};
enum {
    MASKED, ACQUIRE, HOLD, TRY_MISS, TLB_LOCAL, CACHE_LOCAL, TLB_REQUEST,
    CACHE_REQUEST, KINDS
};
enum { OFF, PREPARE, ACTIVE, DRAIN, SEALED };

typedef struct {
    uint64_t start, end, identity;
    uint32_t kind, info;
} interval_t;

typedef struct {
    uint64_t ready, reads, first, last, first_version, last_version;
    uint64_t invalid, lost, rows, masked_left, masked_right, held_left;
    uint64_t held_right, pair_left, pair_right, request_left;
    uint64_t count[KINDS], maximum[KINDS], total[KINDS];
    uint64_t reserved[8];
    /* Aggregate short spans at one nanosecond resolution. Keep every longer
     * span and every TLB/cache operation with both endpoints and identity. */
    uint32_t short_ns[TLB_LOCAL][DETAIL_NS];
    interval_t details[ROWS];
} lane_t;

typedef struct {
    uint64_t magic, schema, bytes, slots, source, epoch, threshold, capacity;
    uint64_t begin, end, first_cpu, last_cpu, complete, fault, reserved[2];
    uint64_t calibration[CALIBRATION];
    lane_t cpu[MAX_SLOTS];
} capture_t;

_Static_assert(sizeof(interval_t) == 32 && sizeof(lane_t) ==
    48 * 8 + 4 * DETAIL_NS * 4 + ROWS * 32, "input interval layout");
_Static_assert(sizeof(capture_t) == (16 + CALIBRATION) * 8 + MAX_SLOTS * sizeof(lane_t),
               "input interval capture layout");

capture_t g_input_intervals __attribute__((aligned(128)));
static uint32_t mode;
typedef struct { uintptr_t lock; uint64_t start; } hold_t;
typedef struct {
    uint64_t masked;
    uint32_t vector, held, pairs;
    hold_t owner[HELD_LIMIT];
} __attribute__((aligned(128))) local_t;
static local_t state[MAX_SLOTS];

#ifdef INPUT_INTERVALS_HOST
#if !__STDC_HOSTED__
#error "input interval host controls cannot run in the kernel"
#endif
extern uint64_t input_host_save(void);
extern void input_host_restore(uint64_t flags);
extern uint32_t input_host_slot(void);
#define local_save input_host_save
#define local_restore input_host_restore
#define local_slot input_host_slot
#else
/* Only the probe's own snapshot uses these primitives. Never re-enter
 * irq_save, preemption checks or clock accounting from an observer. */
static inline uint64_t local_save(void)
{
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    return flags;
}
static inline void local_restore(uint64_t flags)
{
    if (flags & 512u)
        __asm__ volatile("pushq %0; popfq" :: "r"(flags) : "memory", "cc");
}
#define local_slot cpu_local_slot_raw
#endif

bool input_intervals_stamp(uint64_t *ns, uint32_t *slot)
{
    if (!ns || !slot || !cpu_local_runtime_ready()) return false;
    uint64_t flags = local_save();
    uint32_t cpu = local_slot(), version;
    uint64_t now;
    bool ok = input_intervals_clock_local(cpu, &now, &version) && now;
    local_restore(flags);
    if (ok) {
        *ns = now;
        *slot = cpu;
    }
    return ok;
}

static inline bool enabled(void)
{
    unsigned m = __atomic_load_n(&mode, __ATOMIC_ACQUIRE);
    return m == ACTIVE || m == DRAIN;
}

static void close_lane(lane_t *l, const local_t *s)
{
    if (__atomic_load_n(&l->ready, __ATOMIC_RELAXED)) return;
    l->masked_right = !!s->masked;
    l->held_right = s->held;
    l->pair_right = s->pairs;
    __atomic_store_n(&l->ready, 1, __ATOMIC_RELEASE);
}

/* Double-check after establishing the local exclusion. A remote stop takes
 * effect only when this CPU observes DRAIN here, after its last complete write.
 * An interrupted caller which has not yet acquired exclusion holds no pointer. */
static inline lane_t *sample(uint64_t *ns, local_t **state_out)
{
    unsigned m = __atomic_load_n(&mode, __ATOMIC_ACQUIRE);
    if (m != ACTIVE && m != DRAIN) return NULL;
    uint32_t cpu = local_slot();
    if (cpu >= g_input_intervals.slots) {
        __atomic_store_n(&g_input_intervals.fault, 1, __ATOMIC_RELEASE);
        return NULL;
    }
    lane_t *l = &g_input_intervals.cpu[cpu];
    local_t *s = &state[cpu];
    if (m == DRAIN) {
        close_lane(l, s);
        return NULL;
    }
    uint32_t v;
    if (!input_intervals_clock_local(cpu, ns, &v) || *ns < g_input_intervals.begin ||
        *ns < l->last || !v || (v & 1u)) {
        ++l->invalid;
        return NULL;
    }
    if (!l->reads++) {
        l->first = *ns;
        l->first_version = v;
    }
    l->last = *ns;
    l->last_version = v;
    *state_out = s;
    return l;
}

static void record(lane_t *l, unsigned kind, uint64_t start, uint64_t end,
                   uint64_t identity, uint32_t info)
{
    if (end < start || !start || end > l->last) {
        ++l->invalid;
        return;
    }
    uint64_t ns = end - start;
    ++l->count[kind];
    l->total[kind] += ns;
    if (ns > l->maximum[kind]) l->maximum[kind] = ns;
    if (kind < TLB_LOCAL && ns < DETAIL_NS) {
        if (l->short_ns[kind][ns] == UINT32_MAX) ++l->lost;
        else ++l->short_ns[kind][ns];
    } else if (l->rows < ROWS) {
        l->details[l->rows++] = (interval_t){start, end, identity, kind, info};
    } else ++l->lost;
}

void input_intervals_mask(uint64_t flags, uint32_t vector)
{
    if (!(flags & 512u) || !enabled()) return;
    uint64_t now;
    local_t *s;
    lane_t *l = sample(&now, &s);
    if (!l) return;
    if (s->masked) ++l->invalid;
    s->masked = now;
    s->vector = vector;
}

void input_intervals_restore(uint64_t flags)
{
    if (!(flags & 512u) || !enabled() || irq_is_enabled()) return;
    uint64_t now;
    local_t *s;
    lane_t *l = sample(&now, &s);
    if (!l) return;
    if (s->masked) record(l, MASKED, s->masked, now, s->vector, 0);
    else if (!l->count[MASKED] && !l->masked_left) ++l->masked_left;
    else ++l->invalid;
    s->masked = 0;
    s->vector = 0;
}

/* A spinlock pins the calling CPU. The IRQ-excluded access also permits a
 * lock in an interrupt to complete before an interrupted acquisition. */
uint64_t input_intervals_before(void)
{
    if (!enabled()) return 0;
    uint64_t flags = local_save(), now = 0;
    local_t *s;
    if (sample(&now, &s)) ++s->pairs;
    else now = 0;
    local_restore(flags);
    return now;
}

static bool paired(lane_t *l, local_t *s, uint64_t start)
{
    if (!start) { ++l->pair_left; return false; }
    if (!s->pairs) { ++l->invalid; return false; }
    --s->pairs;
    return true;
}

void input_intervals_acquire(uint64_t start, uintptr_t lock, bool success)
{
    if (!enabled()) return;
    uint64_t flags = local_save(), now;
    local_t *s;
    lane_t *l = sample(&now, &s);
    if (l) {
        if (paired(l, s, start))
            record(l, success ? ACQUIRE : TRY_MISS, start, now, lock, 0);
        if (success) {
            if (!lock || s->held == HELD_LIMIT) ++l->invalid;
            else s->owner[s->held++] = (hold_t){lock, now};
        }
    }
    local_restore(flags);
}

void input_intervals_release(uintptr_t lock)
{
    if (!enabled()) return;
    uint64_t flags = local_save(), now;
    local_t *s;
    lane_t *l = sample(&now, &s);
    if (l) {
        unsigned i = s->held;
        while (i && s->owner[i-1].lock != lock) --i;
        if (!i) ++l->held_left;
        else {
            record(l, HOLD, s->owner[i-1].start, now, lock, 0);
            s->owner[i-1] = s->owner[--s->held];
        }
    }
    local_restore(flags);
}

static bool tracked(uint32_t operation)
{
    return operation == CPU_REQUEST_INVALIDATE ||
           operation == CPU_REQUEST_CACHE_WRITEBACK || operation == CPU_REQUEST_CACHE_RANGE;
}

void input_intervals_target(uint64_t start, uint32_t operation,
                            uint64_t generation, uint32_t slot, bool success)
{
    if (!enabled()) return;
    /* The request handler runs under IF=0 on local and remote targets. */
    uint64_t now;
    local_t *s;
    lane_t *l = sample(&now, &s);
    if (!l || !paired(l, s, start) || !tracked(operation)) return;
    if (slot != local_slot() || !generation || !success) ++l->invalid;
    else record(l, operation == CPU_REQUEST_INVALIDATE ? TLB_LOCAL : CACHE_LOCAL,
                start, now, generation, operation | (s->vector << 8));
}

void input_intervals_request(uint32_t operation, uint64_t generation,
                             uint64_t start, uint64_t end, uint32_t targets,
                             uint32_t sent, bool success)
{
    if (!tracked(operation) || !enabled()) return;
    uint64_t flags = local_save(), now;
    local_t *s;
    lane_t *l = sample(&now, &s);
    if (l) {
        if (!success || !generation || !targets || (sent & ~targets) ||
            targets >= (1u << g_input_intervals.slots)) ++l->invalid;
        else if (start < g_input_intervals.begin) ++l->request_left;
        else record(l, operation == CPU_REQUEST_INVALIDATE ? TLB_REQUEST : CACHE_REQUEST,
                    start, end, generation, operation | (targets << 8) | (sent << 16));
    }
    local_restore(flags);
}

static const char *start_error = "none";

const char *input_intervals_start_error(void)
{
    return __atomic_load_n(&start_error, __ATOMIC_ACQUIRE);
}

static bool refuse_start(const char *reason)
{
    __atomic_store_n(&start_error, reason, __ATOMIC_RELEASE);
    return false;
}

bool input_intervals_start(void)
{
    uint32_t expected = OFF;
    if (!irq_is_enabled() || !cpu_local_runtime_ready())
        return refuse_start("context");
    if (!g_cpu_count || g_cpu_count > MAX_SLOTS)
        return refuse_start("geometry");
    if (clocksource_current() != CLOCKSOURCE_KVM || clocksource_epoch() != 2)
        return refuse_start("provider");
    if (!__atomic_compare_exchange_n(&mode, &expected, PREPARE, false,
            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return refuse_start("already-used");
    __atomic_store_n(&start_error, "none", __ATOMIC_RELEASE);
    capture_t *c = &g_input_intervals;
    c->magic = UINT64_C(0x494e54564c4e5331);
    c->schema = 1;
    c->bytes = sizeof(*c);
    c->slots = g_cpu_count;
    c->source = clocksource_current();
    c->epoch = clocksource_epoch();
    c->threshold = DETAIL_NS;
    c->capacity = ROWS;
    for (unsigned i = 0; i < CALIBRATION; ++i) {
        uint64_t a, b;
        uint32_t one, two;
        /* A pair estimates the cost of a masked stamp on one CPU. Restore
         * IF between pairs so a pending interrupt or migration can proceed. */
        uint64_t flags = local_save();
        bool valid = input_intervals_stamp(&a, &one) && input_intervals_stamp(&b, &two);
        local_restore(flags);
        if (!valid) return refuse_start("calibration-source");
        if (one != two) return refuse_start("calibration-cpu");
        if (b <= a) return refuse_start("calibration-order");
        c->calibration[i] = b - a;
    }
    uint32_t cpu;
    if (!input_intervals_stamp(&c->begin, &cpu)) return refuse_start("opening-source");
    c->first_cpu = cpu;
    __atomic_store_n(&mode, ACTIVE, __ATOMIC_RELEASE);
    return true;
}

bool input_intervals_stop(void)
{
    uint64_t begun;
    uint32_t cpu, expected = ACTIVE;
    if (!irq_is_enabled() || !input_intervals_stamp(&begun, &cpu) ||
        !__atomic_compare_exchange_n(&mode, &expected, DRAIN, false,
            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return false;
    capture_t *c = &g_input_intervals;
    uint64_t flags = local_save();
    cpu = local_slot();
    if (cpu < c->slots) close_lane(&c->cpu[cpu], &state[cpu]);
    local_restore(flags);
    /* Wait with interrupts enabled. The other CPUs observe DRAIN by the next
     * timer dispatch even if there are no ordinary threads to wake. */
    unsigned slot = 0;
    for (unsigned n = 0; n < 10000000u; ++n) {
        while (slot < c->slots &&
               __atomic_load_n(&c->cpu[slot].ready, __ATOMIC_ACQUIRE)) ++slot;
        uint64_t now;
        if (!input_intervals_stamp(&now, &cpu) || now < begun ||
            now - begun > UINT64_C(250000000)) break;
        if (slot == c->slots) {
            c->end = now;
            c->last_cpu = cpu;
            break;
        }
        __asm__ volatile("pause" ::: "memory");
    }
    __atomic_store_n(&mode, SEALED, __ATOMIC_RELEASE);
    if (!c->end || __atomic_load_n(&c->fault, __ATOMIC_ACQUIRE) ||
        clocksource_current() != c->source || clocksource_epoch() != c->epoch) return false;
    for (slot = 0; slot < c->slots; ++slot)
        if (!c->cpu[slot].reads || c->cpu[slot].lost || c->cpu[slot].invalid ||
            c->cpu[slot].last > c->end) return false;
    __atomic_store_n(&c->complete, 1, __ATOMIC_RELEASE);
    return true;
}
#endif
