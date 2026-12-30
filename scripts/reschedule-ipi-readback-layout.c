/* Hosted layout only. Link-time section GC discards kernel functions. */
#include <stddef.h>
#include <stdio.h>
#include "../kernel/src/core/idt.h"
#include "../kernel/src/core/scheduler.c"

#define FIELD(type, member) printf("\"" #member "\":[%zu,%zu],", \
    offsetof(type, member), sizeof(((type *)0)->member))

int main(void)
{
    printf("{\"vector\":%u,\"entries\":%u,\"gate\":{", INT_VECTOR_RESCHEDULE, IDT_ENTRIES);
    FIELD(IdtEntry, offset_low);
    FIELD(IdtEntry, selector);
    FIELD(IdtEntry, ist);
    FIELD(IdtEntry, type_attributes);
    FIELD(IdtEntry, offset_mid);
    FIELD(IdtEntry, offset_high);
    FIELD(IdtEntry, reserved);
    printf("\"size\":%zu},\"idtr\":{", sizeof(IdtEntry));
    FIELD(IdtPtr, base);
    FIELD(IdtPtr, limit);
    printf("\"size\":%zu},\"cpu\":{", sizeof(IdtPtr));
    FIELD(scheduler_cpu_state_t, inbox);
    FIELD(scheduler_cpu_state_t, resident_interactive);
    FIELD(scheduler_cpu_state_t, interactive_assignment);
    FIELD(scheduler_cpu_state_t, interactive_arrivals);
    FIELD(scheduler_cpu_state_t, class_requested);
    FIELD(scheduler_cpu_state_t, class_settled);
    FIELD(scheduler_cpu_state_t, notification);
    FIELD(scheduler_cpu_state_t, slot);
    FIELD(scheduler_cpu_state_t, apic_id);
    printf("\"size\":%zu},\"notification\":{", sizeof(scheduler_cpu_state_t));
    FIELD(reschedule_ipi_t, published);
    FIELD(reschedule_ipi_t, outstanding);
    FIELD(reschedule_ipi_t, local_requests);
    FIELD(reschedule_ipi_t, coalesced);
    FIELD(reschedule_ipi_t, submitted);
    FIELD(reschedule_ipi_t, received);
    FIELD(reschedule_ipi_t, redundant);
    FIELD(reschedule_ipi_t, pre_timeout);
    FIELD(reschedule_ipi_t, send_failed);
    FIELD(reschedule_ipi_t, indeterminate);
    FIELD(reschedule_ipi_t, due);
    FIELD(reschedule_ipi_t, decided);
    FIELD(reschedule_ipi_t, decisions);
    FIELD(reschedule_ipi_t, deferred);
    printf("\"size\":%zu},\"inbox\":{", sizeof(reschedule_ipi_t));
    FIELD(remote_wake_queue_t, bits); FIELD(remote_wake_queue_t, published);
    FIELD(remote_wake_queue_t, consumed); FIELD(remote_wake_queue_t, busy);
    FIELD(remote_wake_queue_t, budget_exits); FIELD(remote_wake_queue_t, cursor);
    FIELD(remote_wake_queue_t, draining); FIELD(remote_wake_queue_t, due);
    printf("\"size\":%zu},\"cell\":{", sizeof(remote_wake_queue_t));
    FIELD(remote_wake_cell_t, generation); FIELD(remote_wake_cell_t, value);
    printf("\"size\":%zu},\"intent\":{", sizeof(remote_wake_cell_t));
    FIELD(task_wake_intent_t, owner.id); FIELD(task_wake_intent_t, owner.lifecycle_generation);
    FIELD(task_wake_intent_t, source_generation); FIELD(task_wake_intent_t, source_slot);
    FIELD(task_wake_intent_t, destination_slot); FIELD(task_wake_intent_t, producer_slot);
    FIELD(task_wake_intent_t, sequence); FIELD(task_wake_intent_t, wait_generation);
    FIELD(task_wake_intent_t, cell); FIELD(task_wake_intent_t, cell_generation);
    FIELD(task_wake_intent_t, stage); FIELD(task_wake_intent_t, reason);
    printf("\"size\":%zu},\"stats\":{", sizeof(task_wake_intent_t));
    FIELD(scheduler_wake_stats_t, requested); FIELD(scheduler_wake_stats_t, winners);
    FIELD(scheduler_wake_stats_t, ready); FIELD(scheduler_wake_stats_t, refused);
    FIELD(scheduler_wake_stats_t, obsolete); FIELD(scheduler_wake_stats_t, deferred);
    FIELD(scheduler_wake_stats_t, completed); FIELD(scheduler_wake_stats_t, delivery_pins);
    FIELD(scheduler_wake_stats_t, completion_references); FIELD(scheduler_wake_stats_t, interactive_pending);
    FIELD(scheduler_wake_stats_t, remote_admitted); FIELD(scheduler_wake_stats_t, remote_ready);
    printf("\"size\":%zu},\"coordination\":{", sizeof(scheduler_wake_stats_t));
    FIELD(spinlock_t,word);
    printf("\"size\":%zu},\"capacity\":%u,\"remote\":%u,\"reason_max\":%u}\n",
        sizeof(spinlock_t), STACK_TASK_SLOTS, TASK_WAKE_INTENT_REMOTE, TASK_WAKE_ERROR);
    return 0;
}
