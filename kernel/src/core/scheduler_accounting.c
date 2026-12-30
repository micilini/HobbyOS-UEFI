#include "scheduler_accounting.h"
#include "../smp/cpu_limits.h"

_Static_assert(__atomic_always_lock_free(sizeof(uint64_t), 0),
               "Accounting publication needs native scalar atomics");
_Static_assert(__atomic_always_lock_free(sizeof(uint32_t), 0),
               "Accounting buffer transfer needs native scalar atomics");

#define ACCOUNT_BUFFER_MASK 3u
#define ACCOUNT_BUFFER_DIRTY 4u

static bool identity_equal(task_handle_t a, task_handle_t b)
{
    return a.id && a.lifecycle_generation && a.id == b.id &&
        a.lifecycle_generation == b.lifecycle_generation;
}

static bool valid_front(uint32_t front)
{
    return !(front & ~(ACCOUNT_BUFFER_MASK | ACCOUNT_BUFFER_DIRTY)) &&
        (front & ACCOUNT_BUFFER_MASK) < 3;
}

/* One producer owns write_index/live. An exchange releases its completed
 * buffer and acquires the previously unowned front buffer. A serialized reader
 * exchanges its previous buffer only after finishing the preceding copy.
 * Thus no writer can touch a buffer while a reader is copying it. */
static scheduler_accounting_result_t publish(scheduler_accounting_t *state)
{
    if (state->write_index >= 3) return SCHED_ACCOUNT_INVALID;
    state->buffers[state->write_index] = state->live;
    uint32_t previous = __atomic_exchange_n(&state->front,
        state->write_index | ACCOUNT_BUFFER_DIRTY, __ATOMIC_ACQ_REL);
    if (!valid_front(previous)) return SCHED_ACCOUNT_INVALID;
    state->write_index = previous & ACCOUNT_BUFFER_MASK;
    return SCHED_ACCOUNT_OK;
}

static scheduler_accounting_result_t fail(scheduler_accounting_t *state,
                                           scheduler_accounting_result_t reason)
{
    if (!state->live.first_error) {
        state->live.first_error = (uint32_t)reason;
        __atomic_store_n(&state->first_error, (uint32_t)reason, __ATOMIC_RELEASE);
    }
    if (reason == SCHED_ACCOUNT_REGRESSION && state->live.clock_regressions != UINT64_MAX)
        ++state->live.clock_regressions;
    if (reason == SCHED_ACCOUNT_OVERFLOW && state->live.overflows != UINT64_MAX)
        ++state->live.overflows;
    (void)publish(state);
    return (scheduler_accounting_result_t)state->live.first_error;
}

scheduler_accounting_result_t scheduler_accounting_initialize(
    scheduler_accounting_t *state, uint32_t slot, task_handle_t owner,
    uint64_t task_base_ns, uint64_t now_ns)
{
    if (!state || slot >= HOBBYOS_MAX_CPUS || !owner.id ||
        !owner.lifecycle_generation || !now_ns || now_ns == UINT64_MAX ||
        __atomic_load_n(&state->ready, __ATOMIC_ACQUIRE))
        return SCHED_ACCOUNT_INVALID;
    state->interval = (scheduler_accounting_interval_t){
        .owner=owner, .generation=1, .start_ns=now_ns,
        .task_base_ns=task_base_ns, .slot=slot, .active=1};
    state->live = (scheduler_accounting_sample_t){.generation=1, .task_id=owner.id,
        .lifecycle=owner.lifecycle_generation, .start_ns=now_ns, .last_ns=now_ns,
        .task_base_ns=task_base_ns, .task_total_ns=task_base_ns, .slot=slot, .active=1};
    for (uint32_t i=0; i<3; ++i) state->buffers[i] = state->live;
    state->write_index = 2;
    state->reader_index = 0;
    __atomic_store_n(&state->reader_gate, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&state->first_error, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&state->front, 1u | ACCOUNT_BUFFER_DIRTY, __ATOMIC_RELAXED);
    __atomic_store_n(&state->ready, 1, __ATOMIC_RELEASE);
    return SCHED_ACCOUNT_OK;
}

/* Prepare one transaction without changing its total. Owner transitions and
 * a tick use the same arithmetic, so switch cannot publish an intermediate
 * charged record with an unrelated incoming identity. */
static scheduler_accounting_result_t prepare_charge(
    scheduler_accounting_t *state, task_handle_t owner,
    const uint64_t *task_total, uint64_t now_ns,
    scheduler_accounting_sample_t *value)
{
    if (!state || !task_total || !now_ns || now_ns == UINT64_MAX)
        return SCHED_ACCOUNT_INVALID;
    if (!__atomic_load_n(&state->ready, __ATOMIC_ACQUIRE))
        return SCHED_ACCOUNT_NOT_READY;
    if (state->live.first_error)
        return (scheduler_accounting_result_t)state->live.first_error;
    if (!identity_equal(owner, state->interval.owner))
        return fail(state, SCHED_ACCOUNT_IDENTITY);
    *value = state->live;
    if (value->task_id != owner.id || value->lifecycle != owner.lifecycle_generation ||
        value->generation != state->interval.generation ||
        value->slot != state->interval.slot || value->active != state->interval.active ||
        __atomic_load_n(task_total, __ATOMIC_RELAXED) != value->task_total_ns ||
        state->write_index >= 3 ||
        !valid_front(__atomic_load_n(&state->front, __ATOMIC_ACQUIRE)))
        return fail(state, SCHED_ACCOUNT_IDENTITY);
    if (now_ns < value->last_ns) return fail(state, SCHED_ACCOUNT_REGRESSION);
    uint64_t delta = value->active ? now_ns-value->last_ns : 0;
#ifdef HOBBYOS_ACCOUNT_NEGATIVE_IRQ_TICKS
    if (value->active) delta = 1000000ULL;
#endif
    if (value->events == UINT64_MAX || UINT64_MAX-value->task_total_ns < delta ||
        UINT64_MAX-value->cpu_total_ns < delta)
        return fail(state, SCHED_ACCOUNT_OVERFLOW);
    value->task_total_ns += delta;
    value->cpu_total_ns += delta;
    value->last_ns = now_ns;
    ++value->events;
    return SCHED_ACCOUNT_OK;
}

scheduler_accounting_result_t scheduler_accounting_charge(
    scheduler_accounting_t *state, task_handle_t owner,
    uint64_t *task_total, uint64_t now_ns)
{
    scheduler_accounting_sample_t value;
    scheduler_accounting_result_t result = prepare_charge(state, owner, task_total, now_ns, &value);
    if (result != SCHED_ACCOUNT_OK) return result;
    __atomic_store_n(task_total, value.task_total_ns, __ATOMIC_RELEASE);
    state->live = value;
    return publish(state);
}

scheduler_accounting_result_t scheduler_accounting_switch(
    scheduler_accounting_t *state, task_handle_t outgoing,
    uint64_t *outgoing_total, task_handle_t incoming,
    uint64_t incoming_total, uint64_t now_ns)
{
    if (!state || !incoming.id || !incoming.lifecycle_generation ||
        identity_equal(outgoing, incoming)) return SCHED_ACCOUNT_INVALID;
    scheduler_accounting_sample_t value;
    scheduler_accounting_result_t result = prepare_charge(state, outgoing, outgoing_total, now_ns, &value);
    if (result != SCHED_ACCOUNT_OK) return result;
    if (value.generation == UINT64_MAX) return fail(state, SCHED_ACCOUNT_OVERFLOW);
    __atomic_store_n(outgoing_total, value.task_total_ns, __ATOMIC_RELEASE);
    state->interval = (scheduler_accounting_interval_t){.owner=incoming,
        .generation=value.generation+1u, .start_ns=now_ns,
        .task_base_ns=incoming_total, .cpu_base_ns=value.cpu_total_ns,
        .slot=value.slot, .active=1};
    value.generation = state->interval.generation;
    value.task_id = incoming.id;
    value.lifecycle = incoming.lifecycle_generation;
    value.start_ns = value.last_ns = now_ns;
    value.end_ns = 0;
    value.task_base_ns = value.task_total_ns = incoming_total;
    value.cpu_base_ns = value.cpu_total_ns;
    value.active = 1;
    state->live = value;
    return publish(state);
}

scheduler_accounting_result_t scheduler_accounting_stop(
    scheduler_accounting_t *state, task_handle_t owner,
    uint64_t *task_total, uint64_t now_ns)
{
    if (!state || !state->interval.active) return SCHED_ACCOUNT_INVALID;
    scheduler_accounting_sample_t value;
    scheduler_accounting_result_t result = prepare_charge(state, owner, task_total, now_ns, &value);
    if (result != SCHED_ACCOUNT_OK) return result;
    __atomic_store_n(task_total, value.task_total_ns, __ATOMIC_RELEASE);
    state->interval.active = 0;
    state->interval.end_ns = now_ns;
    state->interval.closed_task_ns = value.task_total_ns;
    value.active = 0;
    value.end_ns = now_ns;
    state->live = value;
    return publish(state);
}

static scheduler_accounting_result_t validate_sample(const scheduler_accounting_sample_t *value)
{
    if (value->first_error) return (scheduler_accounting_result_t)value->first_error;
    if (!value->generation || !value->task_id || !value->lifecycle ||
        value->slot >= HOBBYOS_MAX_CPUS || !value->start_ns ||
        value->last_ns < value->start_ns || value->active > 1 ||
        (value->active ? value->end_ns != 0 :
         value->end_ns < value->start_ns || value->end_ns > value->last_ns) ||
        value->task_total_ns < value->task_base_ns ||
        value->cpu_total_ns < value->cpu_base_ns)
        return SCHED_ACCOUNT_INVALID;
    return SCHED_ACCOUNT_OK;
}

scheduler_accounting_result_t scheduler_accounting_read(
    scheduler_accounting_t *state, scheduler_accounting_sample_t *out)
{
    if (!state || !out) return SCHED_ACCOUNT_INVALID;
    if (!__atomic_load_n(&state->ready, __ATOMIC_ACQUIRE))
        return SCHED_ACCOUNT_NOT_READY;
    for (uint32_t attempt=0; attempt<SCHEDULER_ACCOUNTING_READ_ATTEMPTS; ++attempt) {
        uint32_t expected = 0;
        if (!__atomic_compare_exchange_n(&state->reader_gate, &expected, 1, false,
                                         __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) continue;
        uint32_t front = __atomic_load_n(&state->front, __ATOMIC_ACQUIRE);
        scheduler_accounting_result_t result = SCHED_ACCOUNT_INVALID;
        scheduler_accounting_sample_t value;
        if (state->reader_index < 3 && valid_front(front)) {
            /* Only a new publication causes exchange: consuming an old clean
             * front again would regress to a previously returned buffer. */
            if (front & ACCOUNT_BUFFER_DIRTY) {
                front = __atomic_exchange_n(&state->front, state->reader_index, __ATOMIC_ACQ_REL);
                if (valid_front(front)) state->reader_index = front & ACCOUNT_BUFFER_MASK;
            }
            if (valid_front(front)) {
                value = state->buffers[state->reader_index];
                result = validate_sample(&value);
            }
        }
        __atomic_store_n(&state->reader_gate, 0, __ATOMIC_RELEASE);
        if (result == SCHED_ACCOUNT_OK) *out = value;
        return result;
    }
    return SCHED_ACCOUNT_EXHAUSTED;
}

scheduler_accounting_result_t scheduler_accounting_project(
    const scheduler_accounting_t *state, task_handle_t owner,
    uint64_t sample_ns, uint64_t *out)
{
    if (!state || !out || !sample_ns || sample_ns == UINT64_MAX)
        return SCHED_ACCOUNT_INVALID;
    if (!__atomic_load_n(&state->ready, __ATOMIC_ACQUIRE))
        return SCHED_ACCOUNT_NOT_READY;
    uint32_t error = __atomic_load_n(&state->first_error, __ATOMIC_ACQUIRE);
    if (error) return (scheduler_accounting_result_t)error;
    return scheduler_accounting_project_interval(&state->interval, owner, sample_ns, out);
}

scheduler_accounting_result_t scheduler_accounting_project_interval(
    const scheduler_accounting_interval_t *interval, task_handle_t owner,
    uint64_t sample_ns, uint64_t *out)
{
    if (!interval || !out || !sample_ns || sample_ns == UINT64_MAX)
        return SCHED_ACCOUNT_INVALID;
    if (!identity_equal(owner, interval->owner)) return SCHED_ACCOUNT_IDENTITY;
    if (sample_ns < interval->start_ns) return SCHED_ACCOUNT_REGRESSION;
    if (!interval->active) {
        if (!interval->end_ns || sample_ns < interval->end_ns)
            return SCHED_ACCOUNT_REGRESSION;
        *out = interval->closed_task_ns;
        return SCHED_ACCOUNT_OK;
    }
    uint64_t delta = sample_ns-interval->start_ns;
    if (UINT64_MAX-interval->task_base_ns < delta) return SCHED_ACCOUNT_OVERFLOW;
    *out = interval->task_base_ns+delta;
    return SCHED_ACCOUNT_OK;
}
