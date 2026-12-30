#ifndef HOBBYOS_RESCHEDULE_IPI_H
#define HOBBYOS_RESCHEDULE_IPI_H

#include "../apic/lapic_delivery.h"
#include "../smp/smp_topology.h"

typedef enum {
    RESCHEDULE_NONE, RESCHEDULE_LOCAL, RESCHEDULE_SEND, RESCHEDULE_COALESCED
} reschedule_action_t;

typedef struct {
    uint64_t sequence;
    cpu_slot_t destination;
    uint32_t apic;
    reschedule_action_t action;
} reschedule_notice_t;

typedef struct {
    uint64_t published, outstanding;
    uint64_t local_requests, coalesced, submitted, received, redundant;
    uint64_t pre_timeout, send_failed, indeterminate;
    /* Only the destination writes these fields, with local IRQs masked. */
    uint64_t due, decided, decisions, deferred;
} reschedule_ipi_t;

/* A binary notification latch is independent of the publication serial. */
reschedule_notice_t reschedule_ipi_publish(reschedule_ipi_t *state,
    cpu_slot_t source, cpu_slot_t destination, uint32_t apic);
reschedule_notice_t reschedule_ipi_interrupt(reschedule_ipi_t *state,
                                             cpu_slot_t destination, uint32_t apic);
lapic_delivery_result_t reschedule_ipi_submit(reschedule_ipi_t *state,
                                               reschedule_notice_t notice);
void reschedule_ipi_accept_local(reschedule_ipi_t *state, uint64_t sequence);
uint64_t reschedule_ipi_receive(reschedule_ipi_t *state);
void reschedule_ipi_decide(reschedule_ipi_t *state);

#endif
