#include "cpu_request_pair.h"

#define PAIR_ENTER(member) (UINT64_C(1) << (member))
#define PAIR_ACQUIRED(member) (UINT64_C(1) << (2u + (member)))
#define PAIR_FINISHING(member) (UINT64_C(1) << (4u + (member)))
#define PAIR_DONE(member) (UINT64_C(1) << (6u + (member)))
#define PAIR_OWNER(member) (UINT64_C(1) << (8u + (member)))
#define PAIR_OWNERS (PAIR_OWNER(0) | PAIR_OWNER(1))
#define PAIR_READY (UINT64_C(1) << 10)
#define PAIR_CONTENDED (UINT64_C(1) << 11)
#define PAIR_FAILED (UINT64_C(1) << 12)
#define PAIR_CLOSED (UINT64_C(1) << 13)
#define PAIR_PREPARING (UINT64_C(1) << 14)
#define PAIR_ARMED (UINT64_C(1) << 15)
#define PAIR_UPDATE_ATTEMPTS 16u

static bool active(uint64_t state, uint32_t epoch)
{
    return epoch && (state >> 32) == epoch && (state & PAIR_ARMED) &&
        !(state & (PAIR_CLOSED | PAIR_PREPARING));
}

static bool update(cpu_request_pair_t *pair, uint64_t *state, uint64_t next)
{
    return __atomic_compare_exchange_n(&pair->state, state, next, false,
        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

bool cpu_request_pair_prepare(cpu_request_pair_t *pair, uint32_t epoch)
{
    if (!pair || !epoch) return false;
    uint64_t state = __atomic_load_n(&pair->state, __ATOMIC_ACQUIRE);
    if (state && (!(state & PAIR_CLOSED) || epoch <= (state >> 32))) return false;
    uint64_t next = ((uint64_t)epoch << 32) | PAIR_PREPARING;
    if (!update(pair, &state, next)) return false;
    __atomic_store_n(&pair->owner_generation, 0, __ATOMIC_RELAXED);
    for (unsigned member = 0; member < 2; ++member) {
        __atomic_store_n(&pair->completed_generation[member], 0, __ATOMIC_RELAXED);
        __atomic_store_n(&pair->completed_spins[member], 0, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&pair->state, ((uint64_t)epoch << 32) | PAIR_ARMED, __ATOMIC_RELEASE);
    return true;
}

bool cpu_request_pair_enter(cpu_request_pair_t *pair, uint32_t epoch, unsigned member)
{
    if (!pair || member >= 2) return false;
    uint64_t state = __atomic_load_n(&pair->state, __ATOMIC_ACQUIRE);
    for (unsigned attempt = 0; attempt < PAIR_UPDATE_ATTEMPTS; ++attempt) {
        if (!active(state, epoch) || (state & PAIR_ENTER(member))) return false;
        if (update(pair, &state, state | PAIR_ENTER(member))) return true;
    }
    return false;
}

cpu_request_pair_role_t cpu_request_pair_acquired(cpu_request_pair_t *pair,
    uint32_t epoch, unsigned member, uint64_t generation)
{
    if (!pair || member >= 2 || !generation) return CPU_REQUEST_PAIR_INVALID;
    uint64_t state = __atomic_load_n(&pair->state, __ATOMIC_ACQUIRE);
    for (unsigned attempt = 0; attempt < PAIR_UPDATE_ATTEMPTS; ++attempt) {
        if (!active(state, epoch) || !(state & PAIR_ENTER(member)) ||
            (state & (PAIR_ACQUIRED(member) | PAIR_FAILED))) return CPU_REQUEST_PAIR_INVALID;
        if (!(state & PAIR_OWNERS)) {
            if (!update(pair, &state, state | PAIR_OWNER(member) | PAIR_ACQUIRED(member))) continue;
            __atomic_store_n(&pair->owner_generation, generation, __ATOMIC_RELAXED);
            __atomic_fetch_or(&pair->state, PAIR_READY, __ATOMIC_RELEASE);
            return CPU_REQUEST_PAIR_OWNER;
        }
        if ((state & PAIR_OWNERS) != PAIR_OWNER(member ^ 1u) ||
            !(state & PAIR_CONTENDED) || !(state & PAIR_DONE(member ^ 1u)) ||
            generation <= __atomic_load_n(&pair->owner_generation, __ATOMIC_ACQUIRE))
            return CPU_REQUEST_PAIR_INVALID;
        if (update(pair, &state, state | PAIR_ACQUIRED(member))) return CPU_REQUEST_PAIR_FOLLOWER;
    }
    return CPU_REQUEST_PAIR_INVALID;
}

bool cpu_request_pair_busy(cpu_request_pair_t *pair, uint32_t epoch,
    unsigned member, uint64_t active_generation, uint32_t admission_spins)
{
    if (!pair || member >= 2 || !active_generation || !admission_spins) return false;
    uint64_t state = __atomic_load_n(&pair->state, __ATOMIC_ACQUIRE);
    for (unsigned attempt = 0; attempt < PAIR_UPDATE_ATTEMPTS; ++attempt) {
        if (!active(state, epoch) || !(state & PAIR_ENTER(member)) ||
            (state & (PAIR_ACQUIRED(member) | PAIR_FAILED)) || !(state & PAIR_READY) ||
            (state & PAIR_OWNERS) != PAIR_OWNER(member ^ 1u) ||
            active_generation != __atomic_load_n(&pair->owner_generation, __ATOMIC_ACQUIRE)) return false;
        if (state & PAIR_CONTENDED) return true;
        if (update(pair, &state, state | PAIR_CONTENDED)) return true;
    }
    return false;
}

cpu_request_pair_wait_t cpu_request_pair_wait(const cpu_request_pair_t *pair,
    uint32_t epoch, unsigned member)
{
    if (!pair || member >= 2) return CPU_REQUEST_PAIR_REFUSED;
    uint64_t state = __atomic_load_n(&pair->state, __ATOMIC_ACQUIRE);
    if (!active(state, epoch) || (state & PAIR_OWNERS) != PAIR_OWNER(member) ||
        !(state & PAIR_READY) || (state & (PAIR_FAILED | PAIR_DONE(member))))
        return CPU_REQUEST_PAIR_REFUSED;
    return state & PAIR_CONTENDED ? CPU_REQUEST_PAIR_READY : CPU_REQUEST_PAIR_WAIT;
}

bool cpu_request_pair_complete(cpu_request_pair_t *pair, uint32_t epoch,
    unsigned member, uint64_t generation, uint32_t admission_spins, bool success)
{
    if (!pair || member >= 2 || !generation) return false;
    uint64_t state = __atomic_load_n(&pair->state, __ATOMIC_ACQUIRE);
    for (unsigned attempt = 0; attempt < PAIR_UPDATE_ATTEMPTS; ++attempt) {
        if (!active(state, epoch) || !(state & PAIR_ACQUIRED(member)) ||
            !(state & PAIR_READY) || (state & PAIR_FINISHING(member))) return false;
        bool owner = (state & PAIR_OWNERS) == PAIR_OWNER(member);
        uint64_t first = __atomic_load_n(&pair->owner_generation, __ATOMIC_ACQUIRE);
        if ((owner && generation != first) || (!owner && (generation <= first || !admission_spins)))
            return false;
        if (success && !(state & PAIR_CONTENDED)) return false;
        if (!update(pair, &state, state | PAIR_FINISHING(member))) continue;
        __atomic_store_n(&pair->completed_generation[member], generation, __ATOMIC_RELAXED);
        __atomic_store_n(&pair->completed_spins[member], admission_spins, __ATOMIC_RELAXED);
        __atomic_fetch_or(&pair->state, PAIR_DONE(member) | (success ? 0 : PAIR_FAILED), __ATOMIC_RELEASE);
        return true;
    }
    return false;
}

bool cpu_request_pair_close(cpu_request_pair_t *pair, uint32_t epoch,
    cpu_request_pair_snapshot_t *out)
{
    if (!pair || !out) return false;
    uint64_t state = __atomic_load_n(&pair->state, __ATOMIC_ACQUIRE);
    uint64_t required = PAIR_ENTER(0) | PAIR_ENTER(1) | PAIR_ACQUIRED(0) |
        PAIR_ACQUIRED(1) | PAIR_DONE(0) | PAIR_DONE(1) | PAIR_READY | PAIR_CONTENDED;
    if (!active(state, epoch) || (state & required) != required || (state & PAIR_FAILED) ||
        ((state & PAIR_OWNERS) != PAIR_OWNER(0) && (state & PAIR_OWNERS) != PAIR_OWNER(1))) return false;
    cpu_request_pair_snapshot_t value = {.epoch = epoch,
        .owner = (state & PAIR_OWNER(1)) ? 1u : 0u};
    value.contender = value.owner ^ 1u;
    value.owner_generation = __atomic_load_n(&pair->owner_generation, __ATOMIC_ACQUIRE);
    for (unsigned member = 0; member < 2; ++member) {
        value.completed_generation[member] = __atomic_load_n(&pair->completed_generation[member], __ATOMIC_ACQUIRE);
        value.completed_spins[member] = __atomic_load_n(&pair->completed_spins[member], __ATOMIC_ACQUIRE);
    }
    if (value.completed_generation[value.owner] != value.owner_generation ||
        value.completed_generation[value.contender] <= value.owner_generation ||
        !value.completed_spins[value.contender] || !update(pair, &state, state | PAIR_CLOSED)) return false;
    *out = value;
    return true;
}
