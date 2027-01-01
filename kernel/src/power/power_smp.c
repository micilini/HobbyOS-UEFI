#include "power_smp.h"
#include "../core/idt.h"
#include "../core/interrupt_context.h"
#include "../core/irq_bootstrap.h"
#include "../core/preempt.h"
#include "../smp/cpu_local.h"
#include "../smp/cpu_request.h"
#include "../timer/hpet.h"

/* Bits 63:32 identify a non-repeating attempt, 31:2 the initiating slot,
 * 1:0 the decision. Only the initiator can release the reservation to zero.
 * A late tick can cancel only the exact attempt it joined. */
enum { POWER_CANCEL = 0, POWER_COMMIT = 2, POWER_RESERVED = 3 };
enum { PROBE_LIMIT = 128, STALLED_LIMIT = 2048, POLL_LIMIT = 4194304,
       SECONDARY_LIMIT = 67108864 };

uint64_t g_power_smp_request;
static uint32_t last_generation;
static uint64_t confirmation[HOBBYOS_MAX_CPUS];
extern volatile int g_panic_in_progress;

static inline void pause_cpu(void)
{
    __asm__ volatile("pause" ::: "memory");
}

static inline uint64_t current_request(void)
{
    return __atomic_load_n(&g_power_smp_request, __ATOMIC_ACQUIRE);
}

bool power_smp_committed_on_bsp(void)
{
    cpu_slot_t owner;
    if (irq_is_enabled() || !cpu_local_runtime_ready() || !cpu_local_current_slot(&owner) ||
        owner >= g_cpu_count || owner >= HOBBYOS_MAX_CPUS || !g_cpus[owner].is_bsp)
        return false;
    uint64_t request = current_request();
    return (request >> 32) && (request & 3u) == POWER_COMMIT &&
           ((uint32_t)request >> 2) == owner;
}

static bool safe_context(bool tick, cpu_slot_t *slot)
{
    if (irq_is_enabled() || !cpu_local_runtime_ready() || preempt_count())
        return false;
    const cpu_local_t *cpu = cpu_local_current();
    interrupt_cpu_snapshot_t journal;
    if (!cpu || cpu != cpu->self || cpu->slot >= g_cpu_count ||
        cpu->slot >= HOBBYOS_MAX_CPUS || cpu != cpu_local_remote(cpu->slot) ||
        cpu->exception_depth || !cpu->preempt_active ||
        !interrupt_context_snapshot(cpu->slot, &journal) || !journal.initialized ||
        journal.depth || journal.imbalance || journal.mismatch || journal.underflow ||
        journal.preempt_epilogue != tick ||
        (tick && journal.last_vector != INT_VECTOR_LAPIC_TIMER))
        return false;
    *slot = cpu->slot;
    return true;
}

static bool services_idle(void)
{
    return !__atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE) &&
           cpu_request_quiescent();
}

typedef struct {
    cpu_slot_t owner;
    uint32_t start, ticks;
} park_plan_t;

static bool prepare(park_plan_t *plan, uint32_t *online)
{
    if (!safe_context(false, &plan->owner) || !services_idle() ||
        !irq_bootstrap_services_are_ready() || g_cpu_count > HOBBYOS_MAX_CPUS ||
        __atomic_load_n(&last_generation, __ATOMIC_RELAXED) == UINT32_MAX)
        return false;
    *online = smp_online_cpu_count();
    if (!*online || *online != g_cpu_count) return false;
    for (cpu_slot_t slot = 0; slot < *online; ++slot) {
        const cpu_local_t *cpu = cpu_local_remote(slot);
        if (!cpu || cpu->self != cpu || cpu->slot != slot ||
            g_cpus[slot].slot != slot || g_cpus[slot].apic_id != cpu->apic_id ||
            !__atomic_load_n(&cpu->bound, __ATOMIC_ACQUIRE) ||
            !__atomic_load_n(&cpu->preempt_active, __ATOMIC_ACQUIRE) ||
            !irq_bootstrap_cpu_irq_ready(slot)) return false;
    }

    /* Probe the same independent clock used while all LAPIC ticks are
     * suspended. The low word works even with a 32-bit HPET and no lock. */
    uint64_t ticks;
    if (!hpet_duration_ms_to_ticks(POWER_SMP_TIMEOUT_MS, &ticks) ||
        !ticks || ticks > INT32_MAX || !hpet_counter_low32(&plan->start))
        return false;
    plan->ticks = (uint32_t)ticks;
    for (unsigned n = 0; n < PROBE_LIMIT; ++n) {
        uint32_t now;
        if (!hpet_counter_low32(&now) || now - plan->start >= plan->ticks)
            return false;
        if (now != plan->start) {
            plan->start = now;
            return services_idle();
        }
        pause_cpu();
    }
    return false;
}

bool power_smp_ready(uint32_t *online)
{
    if (!online) return false;
    *online = 0;
    if (!irq_is_enabled()) return false;
    irq_flags_t flags = irq_save();
    park_plan_t plan;
    bool ok = (flags & 512u) && !current_request() &&
              prepare(&plan, online) && !current_request();
    irq_restore(flags);
    return ok;
}

static uint64_t decide(uint64_t request, unsigned decision)
{
    uint64_t value = (request & ~UINT64_C(3)) | decision;
    if (__atomic_compare_exchange_n(&g_power_smp_request, &request, value,
                                    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return value;
    return request;
}

void power_smp_respond(uint64_t request, uint64_t interrupted_flags)
{
    cpu_slot_t slot;
    if (!(interrupted_flags & 512u) || (request & 3u) != POWER_SMP_GATHER ||
        current_request() != request || !safe_context(true, &slot) ||
        slot == ((uint32_t)request >> 2)) return;
    if (!services_idle()) {
        (void)decide(request, POWER_CANCEL);
        return;
    }

    /* IF remains clear. From the release onward only the decision word is
     * needed. A cancelled participant resumes the ordinary timer epilogue. */
    __atomic_store_n(&confirmation[slot], request, __ATOMIC_RELEASE);
    uint64_t state = request;
    for (unsigned n = 0; n < SECONDARY_LIMIT; ++n) {
        state = current_request();
        if (state != request) break;
        pause_cpu();
    }
    /* Even a stalled initiator cannot strand a waiting CPU. A timeout races
     * the commit with one CAS, so no committed CPU can escape on this path. */
    if (state == request) state = decide(request, POWER_CANCEL);
    if (state == ((request & ~UINT64_C(3)) | POWER_COMMIT)) {
#ifdef HOBBYOS_POWER_SMP_HOST_TEST
        extern __attribute__((noreturn)) void power_smp_host_halt(void);
        power_smp_host_halt();
#else
        for (;;) __asm__ volatile("hlt" ::: "memory");
#endif
    }
}

static bool gather(const park_plan_t *plan, uint32_t online, uint32_t *parked)
{
    uint32_t generation = __atomic_add_fetch(&last_generation, 1u, __ATOMIC_RELAXED);
    uint64_t request = ((uint64_t)generation << 32) |
                       ((uint64_t)plan->owner << 2) | POWER_SMP_GATHER;
    __atomic_store_n(&g_power_smp_request, request, __ATOMIC_RELEASE);
    uint32_t previous = 0, stalled = 0;
    for (unsigned poll = 0; poll < POLL_LIMIT; ++poll) {
        uint32_t count = 0;
        for (cpu_slot_t slot = 0; slot < online; ++slot)
            if (slot != plan->owner &&
                __atomic_load_n(&confirmation[slot], __ATOMIC_ACQUIRE) == request)
                ++count;
        *parked = count;
        uint32_t now;
        if (current_request() != request || !hpet_counter_low32(&now)) return false;
        uint32_t elapsed = now - plan->start;
        stalled = elapsed == previous ? stalled + 1u : 0u;
        if (elapsed < previous || elapsed >= plan->ticks || stalled >= STALLED_LIMIT)
            return false;
        previous = elapsed;
        /* Check after the acquire scan: once every other CPU has confirmed,
         * no sender can enter a new synchronous CPU request before commit. */
        if (!services_idle()) return false;
        if (count == online - 1u)
            return (decide(request, POWER_COMMIT) & 3u) == POWER_COMMIT;
        pause_cpu();
    }
    return false;
}

bool power_smp_park(uint32_t *online, uint32_t *parked)
{
    if (!online || !parked || online == parked) return false;
    *online = *parked = 0;
    if (!irq_is_enabled()) return false;
    irq_flags_t flags = irq_save();
    uint64_t expected = 0;
    if ((flags & 512u) &&
        __atomic_compare_exchange_n(&g_power_smp_request, &expected, POWER_RESERVED,
                                    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        park_plan_t plan;
        if (prepare(&plan, online) && gather(&plan, *online, parked))
            return true;
        __atomic_store_n(&g_power_smp_request, 0, __ATOMIC_RELEASE);
    }
    irq_restore(flags);
    return false;
}
