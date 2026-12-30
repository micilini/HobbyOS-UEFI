/* Reuse real ticket/task/registry/queue adapters. The physical stack boundary
 * is controlled; this population confers no scheduler or guest credit. */
#define RUNQUEUE_HOST_MAIN runqueue_primitive_reference_main
#include "rcu-host-runtime.h"
#include "per-cpu-runqueue-host.c"
#undef RUNQUEUE_HOST_MAIN

static lock_runqueue_handoff_t local_set(task_t *outgoing, task_t *incoming)
{
    return (lock_runqueue_handoff_t){
        .queue={(uintptr_t)&queues[1].lock,queues[1].lock.validator_generation,queues[1].slot},
        .outgoing={(uintptr_t)&outgoing->state_lock,outgoing->state_lock.validator_generation,
                   outgoing->id,outgoing->lifecycle_generation},
        .incoming={(uintptr_t)&incoming->state_lock,incoming->state_lock.validator_generation,
                   incoming->id,incoming->lifecycle_generation}};
}

static void try_and_transfer(unsigned count)
{
    actor=handle(&members[0]);irq_flags_t flags=irq_save();
    scheduler_runqueue_pair_t pair;
    RQ(scheduler_runqueue_pair_enter(&queues[1],&queues[count==2?0:1],false,&pair));
    task_state_pair_t states;
    OK(scheduler_runqueue_try_tasks(&pair,&queues[1],&members[0],&members[1],&states));
    CHECK(preempt_count()==count+2 && states.count==2,"queue_task_scope_exact");
    if(count==2) {
        CHECK(task_state_transfer_begin(&states,&members[0],&members[1],42)==TASK_STATE_BAD_TRANSFER,
              "remote_queue_cannot_cross_switch");
        RQ(scheduler_runqueue_leave(&pair.guards[1]));pair.count=1;
    }
    lock_runqueue_handoff_t set=local_set(&members[0],&members[1]);
    OK(task_state_transfer_begin(&states,&members[0],&members[1],42));
    lock_validator_runqueue_handoff_begin(&set,42);
    task_state_pair_t before=states;
    CHECK(task_state_transfer_finish(&states,&members[0],&members[1],43)==TASK_STATE_BAD_TRANSFER &&
        !memcmp(&states,&before,sizeof(states)),"wrong_sequence_preserves_transfer");
    ++area.apic_id;
    CHECK(task_state_transfer_finish(&states,&members[0],&members[1],42)==TASK_STATE_BAD_TRANSFER,
          "physical_apic_is_not_queue_slot");--area.apic_id;
    preempt_disable();
    CHECK(task_state_transfer_finish(&states,&members[0],&members[1],42)==TASK_STATE_BAD_TRANSFER,
          "external_reference_is_not_handoff_ownership");preempt_enable();
    OK(task_state_transfer_finish(&states,&members[0],&members[1],42));
    CHECK(task_state_transfer_finish(&states,&members[0],&members[1],42)==TASK_STATE_BAD_TRANSFER,
          "handoff_consumed_once");
    lock_validator_runqueue_handoff_finish(&set,42,false);actor=handle(&members[1]);
    RQ(scheduler_runqueue_pair_leave(&pair));OK(task_state_pair_leave(&states));irq_restore(flags);
    CHECK(!preempt_count() && host_if,"physical_set_released_once");cases+=7;
}

static void *selected_holder(void *unused)
{
    (void)unused;bind(2);irq_flags_t flags=irq_save();task_state_guard_t guard;
    OK(task_state_enter(&members[1],handle(&members[1]),false,&guard));
    __atomic_store_n(&thread_ready,1,__ATOMIC_RELEASE);
    while(!__atomic_load_n(&thread_release,__ATOMIC_ACQUIRE)) spin_cpu_relax();
    OK(task_state_leave(&guard));irq_restore(flags);unbind();return NULL;
}

static void busy_selected(void)
{
    actor=handle(&members[0]);pthread_t thread;
    CHECK(!pthread_create(&thread,NULL,selected_holder,NULL),"create_remote_state_holder");
    while(!__atomic_load_n(&thread_ready,__ATOMIC_ACQUIRE))spin_cpu_relax();
    irq_flags_t flags=irq_save();scheduler_runqueue_pair_t pair;
    RQ(scheduler_runqueue_pair_enter(&queues[0],&queues[1],false,&pair));
    task_state_pair_t states,before;memset(&states,0xa5,sizeof(states));before=states;
    area.need_resched=1;
    CHECK(scheduler_runqueue_try_tasks(&pair,&queues[1],&members[0],&members[1],&states)==TASK_STATE_BUSY &&
        !memcmp(&states,&before,sizeof(states)) && preempt_count()==2 && area.need_resched &&
        !task_state_owned(&members[0]) && !g_lock_graph.task_try[1].active,
        "busy_selected_preserves_request_and_releases_partial_pair");
    area.need_resched=0;RQ(scheduler_runqueue_pair_leave(&pair));irq_restore(flags);
    __atomic_store_n(&thread_release,1,__ATOMIC_RELEASE);
    CHECK(!pthread_join(thread,NULL),"join_remote_state_holder");++cases;
}

int main(void)
{
    bind(1);CHECK(task_registry_init() && rcu_host_boot(4),"registry_bootstrap");
    irq_flags_t flags=irq_save();
    RQ(scheduler_runqueue_init(&queues[0],5));RQ(scheduler_runqueue_init(&queues[1],1));
    irq_restore(flags);
    new_member(&members[0],&queues[1],TASK_CLASS_NORMAL);
    new_member(&members[1],&queues[0],TASK_CLASS_INTERACTIVE);
    busy_selected();try_and_transfer(1);try_and_transfer(2);
    actor=handle(&members[0]);flags=irq_save();scheduler_runqueue_pair_t pair;
    RQ(scheduler_runqueue_pair_enter(&queues[1],&queues[1],false,&pair));
    task_state_pair_t state,before;memset(&state,0xa5,sizeof(state));before=state;
    CHECK(scheduler_runqueue_try_tasks(&pair,&queues[0],&members[0],&members[1],&state)==TASK_STATE_INVALID &&
        !memcmp(&state,&before,sizeof(state)),"foreign_local_queue_preserves_output");++cases;
    scheduler_runqueue_pair_t wrong=pair;++wrong.guards[0].lease;
    CHECK(scheduler_runqueue_try_tasks(&wrong,&queues[1],&members[0],&members[1],&state)==TASK_STATE_NOT_HELD &&
        !memcmp(&state,&before,sizeof(state)),"stale_queue_lease_preserves_output");++cases;
    OK(scheduler_runqueue_try_tasks(&pair,&queues[1],&members[0],&members[0],&state));
    CHECK(state.count==1 && preempt_count()==2,"selection_alias_acquired_once");++cases;
    OK(task_state_pair_leave(&state));RQ(scheduler_runqueue_pair_leave(&pair));irq_restore(flags);
    CHECK(!g_lock_graph.failure.error && !preempt_count() && host_if,"final_scope_clean");
    printf("PER_CPU_RUNQUEUE_TRANSFER PASS cases=%u threads=2 guest_boots=0\n",cases);
    unbind();return 0;
}
