#include "../smp/cpu_local.h"
#include "concurrency_measurement.h"

#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
#include "clocksource.h"
#include "idt.h"
#include "../timer/hpet.h"
#include "../libc/memory.h"
#if __STDC_HOSTED__
#include <stdlib.h>
#else
#include "../memory/pmem.h"
#include "../memory/physical_translation.h"
#endif

#define SESSION_OPEN UINT64_C(0x80000000)
#define SESSION_REFERENCES UINT64_C(0x7fffffff)

static concurrency_snapshot_t g_concurrency;
static uint64_t g_session_word;
static uint32_t g_session_owned;
static const void *g_scheduler_target;

/* The full recording window costs 2 MiB per participant. Keep the kernel
 * image independent of the maximum slot count. Prepare storage before
 * opening admission and release it only after the last writer has left. */
#define ACCOUNT_BYTES (sizeof(concurrency_account_t) * CONCURRENCY_ACCOUNT_CAPACITY)
#if !__STDC_HOSTED__
#define ACCOUNT_PAGES ((ACCOUNT_BYTES + PAGE_SIZE - 1) / PAGE_SIZE)
#endif
static void release_accounts(void)
{
    for (uint32_t i = 0; i < g_concurrency.cpus; ++i) {
        concurrency_cpu_t *cpu = &g_concurrency.cpu[i];
#if __STDC_HOSTED__
        free(cpu->account);
#else
        if (!cpu->backing) continue;
        for (size_t page = 0; page < ACCOUNT_PAGES; ++page)
            pmm_free_frame((void *)(cpu->backing + page * PAGE_SIZE));
        cpu->backing = 0;
#endif
        cpu->account = NULL;
    }
}

static bool prepare_accounts(void)
{
    for (uint32_t i = 0; i < g_concurrency.cpus; ++i) {
        concurrency_cpu_t *cpu = &g_concurrency.cpu[i];
#if __STDC_HOSTED__
        cpu->account = calloc(1, ACCOUNT_BYTES);
        if (!cpu->account) {
            release_accounts();
            return false;
        }
#else
        cpu->backing = (uintptr_t)pmm_alloc_contiguous_frames(ACCOUNT_PAGES);
        void *view;
        if (!cpu->backing ||
            !physical_pointer_range(cpu->backing, ACCOUNT_BYTES, PHYSICAL_RAM, &view)) {
            release_accounts();
            return false;
        }
        cpu->account = view;
        memset(view, 0, ACCOUNT_BYTES);
#endif
    }
    return true;
}

/* Admission and close share a single atomic word. An entrant which races
 * close only releases its reference; it never touches frozen storage. */
static uint64_t enter(uint32_t slot)
{
    uint64_t prior = __atomic_load_n(&g_session_word, __ATOMIC_ACQUIRE);
    uint64_t generation = prior >> 32;
    for (;;) {
        if (!(prior & SESSION_OPEN) || (prior >> 32) != generation)
            return 0;
        if (__atomic_compare_exchange_n(&g_session_word, &prior, prior + 1u,
                false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            break;
    }
    if (irq_is_enabled() || slot >= g_concurrency.cpus) {
        __atomic_add_fetch(&g_concurrency.invalid, 1, __ATOMIC_RELAXED);
        __atomic_fetch_sub(&g_session_word, 1, __ATOMIC_RELEASE);
        return 0;
    }
    return (prior & ~UINT64_C(0xffffffff)) | (slot + 1u);
}

static bool token_valid(uint64_t token)
{
    uint64_t word = __atomic_load_n(&g_session_word, __ATOMIC_ACQUIRE);
    return token && (word >> 32) == (token >> 32) &&
        (word & SESSION_REFERENCES) && (uint32_t)token &&
        (uint32_t)token <= g_concurrency.cpus;
}

static void leave(uint64_t token)
{
    if (token_valid(token))
        __atomic_fetch_sub(&g_session_word, 1, __ATOMIC_RELEASE);
}

static bool stamp(uint32_t slot, uint64_t *ns)
{
    uint32_t actual_slot;
    if (irq_is_enabled() || !cpu_local_current_slot(&actual_slot) || actual_slot != slot ||
        clocksource_current() != g_concurrency.source ||
        clocksource_epoch() != g_concurrency.epoch)
        return false;
    if (g_concurrency.source == CLOCKSOURCE_KVM || g_concurrency.source == CLOCKSOURCE_TSC) {
        clocksource_sample_t sample;
        if (!clocksource_read_local(slot, &sample) || sample.cpu != slot ||
            sample.source != g_concurrency.source || sample.epoch != g_concurrency.epoch)
            return false;
        *ns = sample.ns;
        return true;
    }
    if (g_concurrency.source == CLOCKSOURCE_HPET) {
        hpet_clock_sample_t sample;
        if (!hpet_read_clock_sample(&sample) || !sample.valid)
            return false;
        *ns = sample.ns;
        return true;
    }
    return false;
}

uint64_t concurrency_measurement_reference_begin(uint32_t slot)
{
    return enter(slot);
}

void concurrency_measurement_reference_record(uint64_t token, uint32_t attempt,
    pvclock_reference_status_t outcome, const pvclock_reference_t *previous,
    const pvclock_reference_t *current)
{
    if (!token_valid(token)) return;
    if (!previous || !current || !attempt || attempt>PVCLOCK_SNAPSHOT_ATTEMPTS ||
        outcome<PVCLOCK_REFERENCE_ACCEPTED || outcome>PVCLOCK_REFERENCE_RESUMED) {
        __atomic_add_fetch(&g_concurrency.invalid,1,__ATOMIC_RELAXED);
        return;
    }
    uint32_t index=__atomic_fetch_add(&g_concurrency.references,1,__ATOMIC_RELAXED);
    if (index<CONCURRENCY_REFERENCE_CAPACITY) {
        g_concurrency.reference[index]=(concurrency_reference_t){
            .slot=(uint32_t)token-1u,.attempt=attempt,.outcome=outcome,
            .previous=*previous,.current=*current};
    } else __atomic_add_fetch(&g_concurrency.dropped,1,__ATOMIC_RELAXED);
}

void concurrency_measurement_reference_end(uint64_t token)
{
    leave(token);
}

void concurrency_measurement_native_reference_record(uint64_t token, uint32_t attempt,
    tsc_reference_result_t outcome, uint64_t frequency,
    const tsc_reference_t *previous, const tsc_reference_t *current)
{
    if (!token_valid(token)) return;
    if (g_concurrency.source!=CLOCKSOURCE_TSC || !previous || !current || !attempt ||
        attempt>TSC_REFERENCE_ATTEMPTS || outcome<TSC_REFERENCE_ACCEPTED ||
        outcome>TSC_REFERENCE_INVALID || frequency<TSC_MIN_HZ || frequency>TSC_MAX_HZ) {
        __atomic_add_fetch(&g_concurrency.invalid,1,__ATOMIC_RELAXED);return;
    }
    uint32_t index=__atomic_fetch_add(&g_concurrency.references,1,__ATOMIC_RELAXED);
    if (index<CONCURRENCY_REFERENCE_CAPACITY)
        g_concurrency.reference[index]=(concurrency_reference_t){
            .slot=(uint32_t)token-1u,.attempt=attempt,.outcome=outcome,
            .native_frequency=frequency,.native_previous=*previous,.native_current=*current};
    else __atomic_add_fetch(&g_concurrency.dropped,1,__ATOMIC_RELAXED);
}

bool concurrency_measurement_prepare(const task_handle_t *handles,
                                     const uint64_t *initial_wait,
                                     uint32_t workers)
{
    if (!handles || !initial_wait || !workers || workers > CONCURRENCY_WORKER_CAPACITY ||
        !g_cpu_count || g_cpu_count > HOBBYOS_MAX_CPUS)
        return false;
    for (uint32_t i = 0; i < workers; ++i) {
        if (!handles[i].id || !handles[i].lifecycle_generation || !initial_wait[i])
            return false;
        for (uint32_t j = 0; j < i; ++j)
            if (handles[i].id == handles[j].id)
                return false;
    }
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&g_session_owned, &expected, 1, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return false;
    uint64_t word = __atomic_load_n(&g_session_word, __ATOMIC_ACQUIRE);
    if ((word & UINT64_C(0xffffffff)) || (word >> 32) == UINT32_MAX) {
        __atomic_store_n(&g_session_owned, 0, __ATOMIC_RELEASE);
        return false;
    }
    memset(&g_concurrency, 0, sizeof(g_concurrency));
    g_concurrency.generation = (word >> 32) + 1u;
    g_concurrency.cpus = g_cpu_count;
    if (!prepare_accounts()) {
        __atomic_store_n(&g_session_owned, 0, __ATOMIC_RELEASE);
        return false;
    }
    g_concurrency.workers = workers;
    g_concurrency.source = clocksource_current();
    g_concurrency.epoch = clocksource_epoch();
    g_concurrency.hpet_period_fs = hpet_period_fs();
    for (uint32_t i = 0; i < workers; ++i) {
        g_concurrency.identities[i] = handles[i];
        g_concurrency.initial_wait[i] = initial_wait[i];
    }
    return true;
}

bool concurrency_measurement_activate(const void *scheduler_lock)
{
    uint32_t slot;
    if (!scheduler_lock || irq_is_enabled() ||
        __atomic_load_n(&g_session_owned, __ATOMIC_ACQUIRE) != 1 ||
        !cpu_local_current_slot(&slot))
        return false;
    uint64_t expected = (g_concurrency.generation - 1u) << 32;
    g_concurrency.begin_valid = stamp(slot, &g_concurrency.begin_ns);
    __atomic_store_n(&g_scheduler_target, scheduler_lock, __ATOMIC_RELAXED);
    return __atomic_compare_exchange_n(&g_session_word, &expected,
        (g_concurrency.generation << 32) | SESSION_OPEN, false,
        __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

bool concurrency_measurement_abort_prepared(void)
{
    uint64_t word = __atomic_load_n(&g_session_word, __ATOMIC_ACQUIRE);
    if (!__atomic_load_n(&g_session_owned, __ATOMIC_ACQUIRE) ||
        (word & UINT64_C(0xffffffff)) || (word >> 32) + 1u != g_concurrency.generation)
        return false;
    release_accounts();
    __atomic_store_n(&g_session_owned, 0, __ATOMIC_RELEASE);
    return true;
}

void concurrency_measurement_close(void)
{
    irq_flags_t flags = irq_save();
    uint64_t prior = __atomic_fetch_and(&g_session_word, ~SESSION_OPEN, __ATOMIC_ACQ_REL);
    uint32_t slot;
    if ((prior & SESSION_OPEN) && cpu_local_current_slot(&slot))
        g_concurrency.end_valid = stamp(slot, &g_concurrency.end_ns);
    irq_restore(flags);
}

const concurrency_snapshot_t *concurrency_measurement_snapshot(void)
{
    uint64_t word = __atomic_load_n(&g_session_word, __ATOMIC_ACQUIRE);
    if (!__atomic_load_n(&g_session_owned, __ATOMIC_ACQUIRE) ||
        (word & UINT64_C(0xffffffff)) || (word >> 32) != g_concurrency.generation)
        return NULL;
    return &g_concurrency;
}

bool concurrency_measurement_release(void)
{
    if (!concurrency_measurement_snapshot())
        return false;
    release_accounts();
    __atomic_store_n(&g_session_owned, 0, __ATOMIC_RELEASE);
    return true;
}

uint64_t concurrency_measurement_lock_begin(const void *lock, bool trylock)
{
    if (!(__atomic_load_n(&g_session_word, __ATOMIC_ACQUIRE) & SESSION_OPEN) ||
        lock != __atomic_load_n(&g_scheduler_target, __ATOMIC_RELAXED))
        return 0;
    uint32_t slot = UINT32_MAX;
    (void)cpu_local_current_slot(&slot);
    uint64_t token = enter(slot);
    if (token) {
        concurrency_cpu_t *cpu = &g_concurrency.cpu[slot];
        if (trylock) ++cpu->try_attempts;
        else ++cpu->blocking_attempts;
    }
    return token;
}

void concurrency_measurement_lock_ticket(uint64_t token, uint16_t distance)
{
    if (!token_valid(token)) return;
    concurrency_cpu_t *cpu = &g_concurrency.cpu[(uint32_t)token - 1u];
    if (distance) ++cpu->contended;
    if (distance > cpu->maximum_distance) cpu->maximum_distance = distance;
}

void concurrency_measurement_lock_end(uint64_t token, bool trylock, bool success)
{
    if (!token_valid(token)) return;
    concurrency_cpu_t *cpu = &g_concurrency.cpu[(uint32_t)token - 1u];
    if (trylock) {
        if (success) ++cpu->try_successes;
        else ++cpu->try_failures;
    } else if (success) ++cpu->blocking_completions;
    leave(token);
}

void concurrency_measurement_event(concurrency_event_kind_t kind,
    task_id_t id, uint64_t lifecycle, uint64_t wait_generation,
    uint64_t wake_sequence, uint32_t slot, uint32_t aux)
{
    uint64_t token = enter(slot);
    if (!token) return;
    uint32_t worker;
    for (worker = 0; worker < g_concurrency.workers; ++worker)
        if (g_concurrency.identities[worker].id == id &&
            g_concurrency.identities[worker].lifecycle_generation == lifecycle)
            break;
    if (worker == g_concurrency.workers ||
        ((kind == CONCURRENCY_WAKE || kind == CONCURRENCY_RESUME ||
          kind == CONCURRENCY_OBSOLETE_WAKE) &&
         wait_generation <= g_concurrency.initial_wait[worker])) {
        leave(token);
        return;
    }
    uint32_t index = __atomic_fetch_add(&g_concurrency.events, 1, __ATOMIC_RELAXED);
    if (index < CONCURRENCY_EVENT_CAPACITY) {
        concurrency_event_t *event = &g_concurrency.event[index];
        *event = (concurrency_event_t){.id=id, .lifecycle=lifecycle,
            .wait_generation=wait_generation, .wake_sequence=wake_sequence,
            .slot=slot, .kind=kind, .aux=aux};
        event->valid = stamp(slot, &event->ns);
    } else __atomic_add_fetch(&g_concurrency.dropped, 1, __ATOMIC_RELAXED);
    leave(token);
}

uint64_t concurrency_measurement_tick_begin(uint32_t slot)
{
    uint64_t token = enter(slot);
    if (token) ++g_concurrency.cpu[slot].eligible_ticks;
    return token;
}

void concurrency_measurement_tick_skip(uint64_t token, bool gate_skip, bool try_miss)
{
    if (!token_valid(token)) return;
    concurrency_cpu_t *cpu = &g_concurrency.cpu[(uint32_t)token - 1u];
    if (try_miss) ++cpu->irq_try_misses;
    else if (gate_skip) ++cpu->gate_skips;
    else ++cpu->no_request;
    leave(token);
}

void concurrency_measurement_choice(uint32_t slot, int task_class,
                                     bool interactive_pending)
{
    uint64_t token = enter(slot);
    if (!token) return;
    concurrency_cpu_t *cpu = &g_concurrency.cpu[slot];
    if (task_class == TASK_CLASS_INTERACTIVE) ++cpu->interactive_choices;
    else {
        ++cpu->normal_choices;
        if (interactive_pending) ++cpu->class_violations;
    }
    leave(token);
}

concurrency_interval_t concurrency_measurement_account_begin(uint64_t tick_token)
{
    concurrency_interval_t interval = {.token=token_valid(tick_token) ? tick_token : 0};
    if (interval.token) {
        uint32_t slot = (uint32_t)interval.token - 1u;
        ++g_concurrency.cpu[slot].accounting_calls;
        interval.valid = stamp(slot, &interval.before_ns);
    }
    return interval;
}

void concurrency_measurement_account_end(concurrency_interval_t interval)
{
    if (!token_valid(interval.token)) return;
    uint32_t slot = (uint32_t)interval.token - 1u;
    uint64_t after = 0, empty_after = 0;
    bool valid = stamp(slot, &after);
    bool empty_valid = stamp(slot, &empty_after);
    concurrency_cpu_t *cpu = &g_concurrency.cpu[slot];
    uint32_t index = cpu->intervals++;
    if (index < CONCURRENCY_ACCOUNT_CAPACITY)
        cpu->account[index] = (concurrency_account_t){interval.before_ns,
            after, empty_after, interval.valid && valid && empty_valid &&
            interval.before_ns <= after && after <= empty_after};
    else __atomic_add_fetch(&g_concurrency.dropped, 1, __ATOMIC_RELAXED);
    /* The tick token remains live until its queue decision or explicit skip.
     * Accounting now precedes that decision, including a failed trylock. */
}

void concurrency_measurement_tick_complete(uint64_t token)
{
    if (!token_valid(token)) return;
    ++g_concurrency.cpu[(uint32_t)token - 1u].decision_ticks;
    leave(token);
}
#endif
