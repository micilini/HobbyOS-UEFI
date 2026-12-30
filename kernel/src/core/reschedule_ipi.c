#include "reschedule_ipi.h"
#include "interrupt_vectors.h"
#include "panic.h"
#include "../apic/lapic.h"

static reschedule_notice_t reschedule_publish_notice(reschedule_ipi_t *state, bool local,
                                    cpu_slot_t destination, uint32_t apic)
{
    /* The release of the descriptor precedes this increment. A delayed
     * publisher can never replace a newer serial with its older value. */
    uint64_t sequence = __atomic_add_fetch(&state->published, 1, __ATOMIC_ACQ_REL);
    if (!sequence)
        kpanic("SCHED: reschedule request sequence exhausted");
#ifdef HOBBYOS_REMOTE_WAKE_HOST_TEST
    extern void remote_wake_host_serial(uint64_t);
    remote_wake_host_serial(sequence);
#endif
    reschedule_action_t action = RESCHEDULE_SEND;
    if (local) {
        __atomic_add_fetch(&state->local_requests, 1, __ATOMIC_RELAXED);
        action = RESCHEDULE_LOCAL;
    } else if (__atomic_exchange_n(&state->outstanding, 1,
                                   __ATOMIC_ACQ_REL)) {
        __atomic_add_fetch(&state->coalesced, 1, __ATOMIC_RELAXED);
        action = RESCHEDULE_COALESCED;
    }
    return (reschedule_notice_t){sequence, destination, apic, action};
}

reschedule_notice_t reschedule_ipi_publish(reschedule_ipi_t *state,
    cpu_slot_t source, cpu_slot_t destination, uint32_t apic)
{
    return reschedule_publish_notice(state, source == destination, destination, apic);
}

/* A fresh NORMAL stack enables IF directly. A single hardware edge also
 * covers that case, using the same latch as a concurrent remote publisher. */
reschedule_notice_t reschedule_ipi_interrupt(reschedule_ipi_t *state,
                                             cpu_slot_t destination, uint32_t apic)
{
    return reschedule_publish_notice(state, false, destination, apic);
}

lapic_delivery_result_t reschedule_ipi_submit(reschedule_ipi_t *state,
                                               reschedule_notice_t notice)
{
    if (notice.action != RESCHEDULE_SEND || !notice.sequence)
        return LAPIC_DELIVERY_INVALID;
    lapic_delivery_result_t result = lapic_send_ipi(notice.apic, INT_VECTOR_RESCHEDULE);
    if (result == LAPIC_DELIVERY_PRE_TIMEOUT) {
        __atomic_add_fetch(&state->pre_timeout, 1, __ATOMIC_RELAXED);
        result = lapic_send_ipi(notice.apic, INT_VECTOR_RESCHEDULE);
    }
    if (result == LAPIC_DELIVERY_SUBMITTED)
        __atomic_add_fetch(&state->submitted, 1, __ATOMIC_RELAXED);
    else if (result == LAPIC_DELIVERY_INDETERMINATE)
        __atomic_add_fetch(&state->indeterminate, 1, __ATOMIC_RELAXED);
    else
        __atomic_add_fetch(&state->send_failed, 1, __ATOMIC_RELAXED);
    /* Reception may already have claimed this or a later request. */
    return result;
}

void reschedule_ipi_accept_local(reschedule_ipi_t *state, uint64_t sequence)
{
    if (sequence > state->decided && sequence > state->due)
        state->due = sequence;
}

uint64_t reschedule_ipi_receive(reschedule_ipi_t *state)
{
    /* Rearm first. The snapshot may cover a later publication as well.
     * The destination still services every latch, even at the same serial. */
    uint64_t armed = __atomic_exchange_n(&state->outstanding, 0, __ATOMIC_ACQ_REL);
    uint64_t sequence = armed ? __atomic_load_n(&state->published, __ATOMIC_ACQUIRE) : 0;
    __atomic_add_fetch(&state->received, 1, __ATOMIC_RELAXED);
    if (sequence) reschedule_ipi_accept_local(state, sequence);
    else __atomic_add_fetch(&state->redundant, 1, __ATOMIC_RELAXED);
    return sequence;
}

void reschedule_ipi_decide(reschedule_ipi_t *state)
{
    if (state->due) {
        state->decided = state->due;
        state->due = 0;
        ++state->decisions;
    }
}
