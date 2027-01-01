#include "driver_lifecycle.h"
#include <stddef.h>

/* One atomic admission decision covers generation, mode and active pins.
 * Closing the mode preserves every pin admitted before the close. No
 * completion can recycle the generation while one of its pins survives. */
enum { GATE_CLOSED, GATE_START, GATE_DRAIN, GATE_READY };
#define GATE_MODE(mode) ((uint64_t)(mode) << 30)
#define GATE_MASK GATE_MODE(3)
#define GATE_WORK UINT64_C(1)
#define GATE_IRQ (UINT64_C(1) << 15)
#define GATE_PINS (GATE_MODE(1) - 1)
#define ADMISSION_TRIES 8u
_Static_assert(__atomic_always_lock_free(sizeof(uint64_t), 0), "IRQ pins require atomic words");
_Static_assert(DRIVER_ACTIVITY_LIMIT == GATE_IRQ - 1, "pin count width");

static uint64_t read_gate(const driver_lifecycle_t *life)
{
    return __atomic_load_n(&life->gate, __ATOMIC_ACQUIRE);
}

static bool claim(driver_lifecycle_t *life)
{
    unsigned free = 0;
    return life && __atomic_compare_exchange_n(&life->control, &free, 1u, false,
                                                __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static void release(driver_lifecycle_t *life)
{
    __atomic_store_n(&life->control, 0u, __ATOMIC_RELEASE);
}

static bool current(const driver_snapshot_t *s, uint64_t generation, uint64_t now)
{
    return s->owner_id && generation == s->generation && now >= s->last_ns;
}

static void transition(driver_snapshot_t *s, driver_state_t state, uint64_t now, uint64_t deadline)
{
    s->since_ns = s->last_ns = now;
    s->deadline_ns = deadline;
    s->state = state;
}

static void failure(driver_lifecycle_t *life, uint64_t now, driver_failure_t reason,
                    uint32_t stage, uint32_t error)
{
    __atomic_fetch_and(&life->gate, ~GATE_MASK, __ATOMIC_ACQ_REL);
    driver_snapshot_t *s = &life->snapshot;
    s->failure = reason;
    s->failure_generation = s->generation;
    s->failure_ns = now;
    s->failed_state = s->state;
    s->failed_deadline_ns = s->deadline_ns;
    s->stage = stage;
    s->error = error;
    transition(s, DRIVER_FAILED, now, 0);
}

static bool expired(driver_lifecycle_t *life, uint64_t now)
{
    uint64_t deadline = life->snapshot.deadline_ns;
    if (!deadline || now < deadline) return false;
    failure(life, now, DRIVER_FAILURE_TIMEOUT, 0, 0);
    return true;
}

bool driver_lifecycle_init(driver_lifecycle_t *life, uint32_t id, uint64_t now)
{
    if (!id || id == UINT32_MAX || !claim(life)) return false;
    driver_snapshot_t *s = &life->snapshot;
    bool ok = !s->owner_id;
    if (ok) {
        s->owner_id = id;
        transition(s, DRIVER_FOUND, now, 0);
    }
    release(life);
    return ok;
}

bool driver_lifecycle_wait(driver_lifecycle_t *life, uint64_t now, uint64_t deadline)
{
    if (deadline <= now || !claim(life)) return false;
    driver_snapshot_t *s = &life->snapshot;
    bool ok = current(s, 0, now) && s->state == DRIVER_FOUND;
    if (ok) transition(s, DRIVER_WAITING, now, deadline);
    release(life);
    return ok;
}

uint64_t driver_lifecycle_start(driver_lifecycle_t *life, uint64_t now, uint64_t deadline)
{
    if (deadline <= now || !claim(life)) return 0;
    driver_snapshot_t *s = &life->snapshot;
    uint64_t generation = 0;
    /* A wait can time out before the first activation. That instance has
     * never owned hardware. All activated instances require STOPPED. */
    bool initial = !s->generation && (s->state == DRIVER_FOUND || s->state == DRIVER_WAITING ||
                                      s->state == DRIVER_FAILED);
    if (s->owner_id && now >= s->last_ns && (initial || s->state == DRIVER_STOPPED) &&
        !expired(life, now) && s->generation < DRIVER_GENERATION_LIMIT &&
        !(read_gate(life) & (GATE_MASK | GATE_PINS))) {
        generation = ++s->generation;
        s->proof = (driver_stop_proof_t){0};
        transition(s, DRIVER_STARTING, now, deadline);
        __atomic_store_n(&life->gate, (generation << 32) | GATE_MODE(GATE_START), __ATOMIC_RELEASE);
    }
    release(life);
    return generation;
}

bool driver_lifecycle_ready(driver_lifecycle_t *life, uint64_t generation, uint64_t now)
{
    if (!claim(life)) return false;
    driver_snapshot_t *s = &life->snapshot;
    bool ok = current(s, generation, now) && s->state == DRIVER_STARTING && !expired(life, now);
    if (ok) {
        transition(s, DRIVER_READY, now, 0);
        __atomic_fetch_or(&life->gate, GATE_MODE(GATE_READY), __ATOMIC_RELEASE);
    }
    release(life);
    return ok;
}

bool driver_lifecycle_fail(driver_lifecycle_t *life, uint64_t generation, uint64_t now,
                           uint32_t stage, uint32_t error)
{
    if (!claim(life)) return false;
    driver_snapshot_t *s = &life->snapshot;
    bool ok = current(s, generation, now) &&
              (s->state == DRIVER_STARTING || s->state == DRIVER_READY);
    if (ok) failure(life, now, DRIVER_FAILURE_DRIVER, stage, error);
    release(life);
    return ok;
}

bool driver_lifecycle_stop(driver_lifecycle_t *life, uint64_t generation, uint64_t now,
                           uint64_t deadline)
{
    if (!generation || deadline <= now || !claim(life)) return false;
    driver_snapshot_t *s = &life->snapshot;
    bool ok = current(s, generation, now) &&
              (s->state == DRIVER_STARTING || s->state == DRIVER_READY || s->state == DRIVER_FAILED);
    if (ok) {
        (void)expired(life, now);
        __atomic_fetch_and(&life->gate, ~GATE_MASK, __ATOMIC_ACQ_REL);
        transition(s, DRIVER_STOPPING, now, deadline);
        __atomic_fetch_or(&life->gate, GATE_MODE(GATE_DRAIN), __ATOMIC_RELEASE);
    }
    release(life);
    return ok;
}

bool driver_lifecycle_expire(driver_lifecycle_t *life, uint64_t generation, uint64_t now)
{
    if (!claim(life)) return false;
    bool ok = current(&life->snapshot, generation, now) && expired(life, now);
    release(life);
    return ok;
}

bool driver_lifecycle_drained(const driver_lifecycle_t *life, uint64_t generation)
{
    if (!life || !generation || generation > DRIVER_GENERATION_LIMIT) return false;
    return read_gate(life) == ((generation << 32) | GATE_MODE(GATE_DRAIN));
}

static bool confirmed(const driver_stop_proof_t *proof)
{
    return proof->irq_masked && proof->irq_drained && proof->workers_drained &&
           proof->controller_halted && proof->bus_master_off &&
           proof->dma_released && !proof->dma_quarantined;
}

bool driver_lifecycle_finish(driver_lifecycle_t *life, uint64_t generation, uint64_t now,
                             const driver_stop_proof_t *proof)
{
    if (!proof || !claim(life)) return false;
    driver_snapshot_t *s = &life->snapshot;
    bool ok = false;
    if (current(s, generation, now) && s->state == DRIVER_STOPPING) {
        s->proof = *proof;
        uint64_t gate = read_gate(life);
        /* Hardware reports alone cannot cancel a live software pin. */
        if (gate & (GATE_IRQ * DRIVER_ACTIVITY_LIMIT)) s->proof.irq_drained = false;
        if (gate & DRIVER_ACTIVITY_LIMIT) s->proof.workers_drained = false;
        if (!expired(life, now)) {
            if (confirmed(&s->proof)) {
                __atomic_fetch_and(&life->gate, ~GATE_MASK, __ATOMIC_ACQ_REL);
                transition(s, DRIVER_STOPPED, now, 0);
                ok = true;
            } else {
                failure(life, now, s->proof.dma_quarantined ? DRIVER_FAILURE_QUARANTINE :
                        DRIVER_FAILURE_STOP_PROOF, 0, 0);
            }
        }
    }
    release(life);
    return ok;
}

bool driver_lifecycle_remove(driver_lifecycle_t *life, uint64_t generation, uint64_t now)
{
    if (!claim(life)) return false;
    driver_snapshot_t *s = &life->snapshot;
    bool ok = current(s, generation, now) &&
              (s->state == DRIVER_STOPPED || s->state == DRIVER_REMOVED);
    if (ok && s->state != DRIVER_REMOVED) transition(s, DRIVER_REMOVED, now, 0);
    release(life);
    return ok;
}

bool driver_lifecycle_snapshot(driver_lifecycle_t *life, driver_snapshot_t *out)
{
    if (!out || !claim(life)) return false;
    bool ok = life->snapshot.owner_id != 0;
    if (ok) {
        *out = life->snapshot;
        uint64_t gate = read_gate(life);
        out->irq_active = (gate >> 15) & DRIVER_ACTIVITY_LIMIT;
        out->work_active = gate & DRIVER_ACTIVITY_LIMIT;
    }
    release(life);
    return ok;
}

uint64_t driver_lifecycle_generation(const driver_lifecycle_t *life)
{
    return life ? read_gate(life) >> 32 : 0;
}

bool driver_activity_enter(driver_lifecycle_t *life, uint64_t generation,
                           driver_activity_kind_t kind, driver_activity_t *token)
{
    if (!life || !generation || !token ||
        (kind != DRIVER_ACTIVITY_IRQ && kind != DRIVER_ACTIVITY_WORK))
        return false;
    driver_activity_t *empty = NULL;
    if (!__atomic_compare_exchange_n(&token->self, &empty, token, false,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return false;

    uint64_t pin = kind == DRIVER_ACTIVITY_IRQ ? GATE_IRQ : GATE_WORK;
    uint64_t gate = read_gate(life);
    /* Bounded optimistic attempts. Never wait for a control owner, another
     * callback, an IRQ mask, a worker, a clock tick or a hardware operation. */
    for (unsigned i = 0; i < ADMISSION_TRIES; ++i) {
        uint64_t mode = gate & GATE_MASK;
        if ((gate >> 32) != generation ||
            (mode != GATE_MODE(GATE_READY) &&
             !(mode == GATE_MODE(GATE_START) && kind == DRIVER_ACTIVITY_WORK)) ||
            (gate & (pin * DRIVER_ACTIVITY_LIMIT)) == pin * DRIVER_ACTIVITY_LIMIT)
            break;
        if (__atomic_compare_exchange_n(&life->gate, &gate, gate + pin, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            token->generation = generation;
            token->kind = kind;
            __atomic_store_n(&token->instance, life, __ATOMIC_RELEASE);
            return true;
        }
    }
    __atomic_store_n(&token->self, NULL, __ATOMIC_RELEASE);
    return false;
}

bool driver_activity_leave(driver_activity_t *token)
{
    if (!token || __atomic_load_n(&token->self, __ATOMIC_ACQUIRE) != token) return false;
    driver_lifecycle_t *life = __atomic_exchange_n(&token->instance, NULL, __ATOMIC_ACQ_REL);
    if (!life) return false;
    uint64_t pin = token->kind == DRIVER_ACTIVITY_IRQ ? GATE_IRQ : GATE_WORK;
    uint64_t gate = read_gate(life);
    bool ok = (gate >> 32) == token->generation && (gate & (pin * DRIVER_ACTIVITY_LIMIT));
    if (ok) __atomic_fetch_sub(&life->gate, pin, __ATOMIC_ACQ_REL);
    __atomic_store_n(&token->self, NULL, __ATOMIC_RELEASE);
    return ok;
}

const char *driver_state_name(driver_state_t state)
{
    switch (state) {
    case DRIVER_FOUND: return "found";
    case DRIVER_WAITING: return "waiting";
    case DRIVER_STARTING: return "starting";
    case DRIVER_READY: return "ready";
    case DRIVER_STOPPING: return "stopping";
    case DRIVER_STOPPED: return "stopped";
    case DRIVER_FAILED: return "failed";
    case DRIVER_REMOVED: return "removed";
    default: return "invalid";
    }
}

const char *driver_failure_name(driver_failure_t reason)
{
    switch (reason) {
    case DRIVER_FAILURE_NONE: return "none";
    case DRIVER_FAILURE_DRIVER: return "driver";
    case DRIVER_FAILURE_TIMEOUT: return "timeout";
    case DRIVER_FAILURE_STOP_PROOF: return "stop_proof";
    case DRIVER_FAILURE_QUARANTINE: return "quarantine";
    default: return "invalid";
    }
}
