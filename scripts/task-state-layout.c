/* Actual C layout producer. Linking discards unused kernel paths; this program
 * executes no privileged instruction and supplies no guest execution credit. */
#include <stddef.h>
#include <stdio.h>
#include "../kernel/src/core/scheduler.c"
#include "../kernel/src/core/lock_graph.h"
#define FIELD(type,name) printf("\"" #name "\":[%zu,%zu],",offsetof(type,name),sizeof(((type *)0)->name))
int main(void)
{
    printf("{\"schema\":6,\"snapshot_schema\":%u,\"maximum_cpus\":%u,\"lock_instances\":%u,\"task_class\":%u,\"scheduler_class\":%u,\"registry_class\":%u,\"cpu\":{",
        TASK_SNAPSHOT_SCHEMA,HOBBYOS_MAX_CPUS,LOCK_GRAPH_INSTANCES,
        LOCK_CLASS_TASK_STATE,LOCK_CLASS_SCHEDULER,LOCK_CLASS_TASK_REGISTRY);
    FIELD(scheduler_cpu_state_t,slot);FIELD(scheduler_cpu_state_t,apic_id);
    FIELD(scheduler_cpu_state_t,runqueue);
    FIELD(scheduler_cpu_state_t,current);FIELD(scheduler_cpu_state_t,idle);
    FIELD(scheduler_cpu_state_t,handoff);FIELD(scheduler_cpu_state_t,selection);
    FIELD(scheduler_cpu_state_t,transition_owner);FIELD(scheduler_cpu_state_t,transition_wait_generation);
    FIELD(scheduler_cpu_state_t,transition_kind);
    printf("\"size\":%zu},\"handoff\":{",sizeof(scheduler_cpu_state_t));
    FIELD(scheduler_switch_handoff_t,prev);FIELD(scheduler_switch_handoff_t,next);
    FIELD(scheduler_switch_handoff_t,sequence);FIELD(scheduler_switch_handoff_t,active);
    FIELD(scheduler_switch_handoff_t,started_count);FIELD(scheduler_switch_handoff_t,finished_count);
    FIELD(scheduler_switch_handoff_t,expected_slot);FIELD(scheduler_switch_handoff_t,owner_apic_id);
    FIELD(scheduler_switch_handoff_t,state_pair);
    FIELD(scheduler_switch_handoff_t,queue_guard);
    printf("\"size\":%zu},\"pair\":{",sizeof(scheduler_switch_handoff_t));
    FIELD(task_state_pair_t,guards);FIELD(task_state_pair_t,outgoing);FIELD(task_state_pair_t,incoming);
    FIELD(task_state_pair_t,sequence);FIELD(task_state_pair_t,count);FIELD(task_state_pair_t,slot);
    FIELD(task_state_pair_t,apic);FIELD(task_state_pair_t,stage);
    printf("\"size\":%zu},\"guard\":{",sizeof(task_state_pair_t));
    FIELD(task_state_guard_t,task);FIELD(task_state_guard_t,handle);FIELD(task_state_guard_t,lease);
    FIELD(task_state_guard_t,slot);FIELD(task_state_guard_t,active);
    FIELD(task_state_guard_t,read_only);
    printf("\"size\":%zu},\"task\":{",sizeof(task_state_guard_t));
    FIELD(task_t,id);FIELD(task_t,lifecycle_generation);FIELD(task_t,state);
    FIELD(task_t,on_cpu);FIELD(task_t,current_cpu_slot);FIELD(task_t,queue_membership);
    FIELD(task_t,runqueue_slot);FIELD(task_t,runqueue_generation);
    FIELD(task_t,reservation_slot);FIELD(task_t,reservation_sequence);
    FIELD(task_t,reservation_generation);FIELD(task_t,state_revision);
    FIELD(task_t,registry_registered);FIELD(task_t,registry_references);FIELD(task_t,reap_claimed);
    FIELD(task_t,state_lock);FIELD(task_t,state_lock_lifecycle);FIELD(task_t,state_lock_lease);
    FIELD(task_t,state_lock_owner);FIELD(task_t,state_lock_ready);
    FIELD(task_t,wait_active);FIELD(task_t,wait_generation);FIELD(task_t,wait_kind);
    FIELD(task_t,wake_reason);FIELD(task_t,deferred_ready);FIELD(task_t,wait_object_key);
    FIELD(task_t,wake_intent);FIELD(task_t,wake_count);FIELD(task_t,stack_owner);
    FIELD(task_t,exit_started);FIELD(task_t,cleanup_done);
    FIELD(task_t,lifecycle_notify_completed);FIELD(task_t,lifecycle_notify_failed);
    printf("\"size\":%zu},\"stack_owner\":{",sizeof(task_t));
    FIELD(stack_handle_t,slot);FIELD(stack_handle_t,generation);
    printf("\"size\":%zu},\"wake_intent\":{",sizeof(stack_handle_t));
    FIELD(task_wake_intent_t,owner);FIELD(task_wake_intent_t,wait_generation);
    FIELD(task_wake_intent_t,sequence);FIELD(task_wake_intent_t,source_generation);
    FIELD(task_wake_intent_t,source_slot);FIELD(task_wake_intent_t,destination_slot);
    FIELD(task_wake_intent_t,cell);FIELD(task_wake_intent_t,cell_generation);
    FIELD(task_wake_intent_t,producer_slot);FIELD(task_wake_intent_t,reason);FIELD(task_wake_intent_t,stage);
    printf("\"size\":%zu},\"handle\":{",sizeof(task_wake_intent_t));
    FIELD(task_handle_t,id);FIELD(task_handle_t,lifecycle_generation);
    printf("\"size\":%zu},\"lock\":{",sizeof(task_handle_t));
    FIELD(spinlock_t,word);
    printf("\"size\":%zu},\"snapshot\":{",sizeof(spinlock_t));
    FIELD(task_snapshot_t,id);FIELD(task_snapshot_t,lifecycle_generation);FIELD(task_snapshot_t,state);
    FIELD(task_snapshot_t,schema);FIELD(task_snapshot_t,transition);FIELD(task_snapshot_t,transition_generation);
    FIELD(task_snapshot_t,wake_intent);
    printf("\"size\":%zu},\"result\":{",sizeof(task_snapshot_t));
    FIELD(task_snapshot_result_t,schema);FIELD(task_snapshot_result_t,registry_generation);
    FIELD(task_snapshot_result_t,status);FIELD(task_snapshot_result_t,first_status);
    FIELD(task_snapshot_result_t,attempts);FIELD(task_snapshot_result_t,first_stage);
    FIELD(task_snapshot_result_t,first_task);
    printf("\"size\":%zu},\"queue\":{",sizeof(task_snapshot_result_t));
    FIELD(scheduler_runqueue_t,lock);FIELD(scheduler_runqueue_t,interactive);FIELD(scheduler_runqueue_t,normal);
    FIELD(scheduler_runqueue_t,generation);FIELD(scheduler_runqueue_t,lease);
    FIELD(scheduler_runqueue_t,enqueued);FIELD(scheduler_runqueue_t,dequeued);
    FIELD(scheduler_runqueue_t,moved_in);FIELD(scheduler_runqueue_t,moved_out);
    FIELD(scheduler_runqueue_t,reservations);FIELD(scheduler_runqueue_t,reservation_commits);
    FIELD(scheduler_runqueue_t,reservation_cancels);FIELD(scheduler_runqueue_t,reserved_count);
    FIELD(scheduler_runqueue_t,slot);FIELD(scheduler_runqueue_t,holder);
    FIELD(scheduler_runqueue_t,interactive_count);FIELD(scheduler_runqueue_t,normal_count);
    FIELD(scheduler_runqueue_t,initialized);
    FIELD(scheduler_runqueue_t,class_hint);
    printf("\"size\":%zu},\"values\":{\"running\":%u,\"none\":%u,\"wait\":%u,\"exit\":%u,\"invalid\":%u,\"transferring\":%u,\"finished\":%u,\"no_cpu\":%u,",
        sizeof(scheduler_runqueue_t),TASK_RUNNING,TASK_TRANSITION_NONE,TASK_TRANSITION_WAIT,
        TASK_TRANSITION_EXIT,TASK_TRANSITION_INVALID,TASK_STATE_PAIR_TRANSFERRING,
        TASK_STATE_PAIR_FINISHED,TASK_CPU_SLOT_NONE);
    printf("\"intent_remote\":%u,\"cpu_slots\":%u,\"task_slots\":%u,",
        TASK_WAKE_INTENT_REMOTE,STACK_CPU_SLOTS,STACK_TASK_SLOTS);
    printf("\"wake\":%u,\"intent_none\":%u,\"intent_departure\":%u,\"intent_completion\":%u,",
        TASK_TRANSITION_WAKE,TASK_WAKE_INTENT_NONE,TASK_WAKE_INTENT_DEPARTURE,TASK_WAKE_INTENT_COMPLETION);
    printf("\"blocked\":%u,\"sleeping\":%u,\"zombie\":%u,\"queue_none\":%u,\"queue_wait\":%u,\"wait_none\":%u,\"wake_none\":%u}}\n",
        TASK_BLOCKED,TASK_SLEEPING,TASK_ZOMBIE,TASK_QUEUE_NONE,TASK_QUEUE_WAIT,
        TASK_WAIT_NONE,TASK_WAKE_NONE);
    return 0;
}
