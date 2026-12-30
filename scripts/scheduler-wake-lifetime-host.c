/* Actual wake validation and registry retirement; privileged delivery uses the
 * existing hosted boundary. Reused storage remains private between lifetimes. */
#define main inherited_scheduler_main
#include "per-cpu-runqueue-scheduler-host.c"
#undef main

static void stale_intent(void)
{
    task_t *subject=&tasks[RUNNER];
    g_scheduler_cpus[0].resident_interactive=1;
    subject->task_class=TASK_CLASS_INTERACTIVE;
    subject->last_cpu_slot=0;subject->schedule_count=1;
    scheduler_wait_admission_t admission;
    CHECK(scheduler_wait_admit(&admission,0),"intent_wait_admission");
    irq_flags_t flags=irq_save();task_block_token_t token;
    CHECK(scheduler_prepare_block(NULL,TASK_SLEEPING,TASK_WAIT_TIMER_SLEEP,0,&token,&admission),
          "intent_wait_prepare");
    (void)scheduler_begin_wait_selection(&token);
    CHECK(!syscall(SYS_arch_prctl,ARCH_SET_GS,&areas[1]),"intent_remote_delivery");
    CHECK(scheduler_wake_task_by_identity(subject->id,subject->lifecycle_generation,
        token.wait_generation,TASK_WAKE_TIMEOUT)==SCHED_WAKE_WON,"intent_actual_winner");
    task_registry_reference_t reference;
    CHECK(task_registry_get(scheduler_task_identity(subject),&reference)==TASK_REGISTRY_OK,
          "intent_inspection_pins_lifetime_before_task_lock");
    scheduler_task_transaction_t transaction=scheduler_wake_enter(reference.task,true);
    task_wake_intent_t saved=subject->wake_intent;
    CHECK(scheduler_wake_intent_valid(subject,TASK_WAKE_INTENT_DEPARTURE),"current_intent_valid");
#define REJECT(field, value, name) do { \
    subject->wake_intent.field=(value); \
    CHECK(!scheduler_wake_intent_valid(subject,TASK_WAKE_INTENT_DEPARTURE),(name)); \
    subject->wake_intent=saved; \
} while (0)
    REJECT(owner.id,saved.owner.id+1,"stale_intent_task_rejected");
    REJECT(owner.lifecycle_generation,saved.owner.lifecycle_generation+1,"stale_intent_lifecycle_rejected");
    REJECT(wait_generation,saved.wait_generation+1,"stale_intent_wait_rejected");
    REJECT(sequence,saved.sequence+1,"stale_intent_sequence_rejected");
    REJECT(source_generation,saved.source_generation+1,"stale_intent_queue_generation_rejected");
    REJECT(source_slot,3,"stale_intent_source_rejected");
    REJECT(destination_slot,512,"intent_apic_is_not_destination_slot");
    REJECT(reason,TASK_WAKE_SIGNAL,"stale_intent_reason_rejected");
    REJECT(stage,TASK_WAKE_INTENT_NONE,"consumed_intent_rejected");
#undef REJECT
    scheduler_task_leave_reference(&transaction,&reference);
    CHECK(!syscall(SYS_arch_prctl,ARCH_SET_GS,&areas[0]),"intent_departure_cpu");
    CHECK(schedule_impl_at(1,0,true),"valid_intent_completes_after_stale_controls");
    host_drain(1);
    CHECK(subject->state==TASK_READY && subject->runqueue_slot==1 &&
        subject->wake_intent.stage==TASK_WAKE_INTENT_NONE && g_wake_stats.ready==1 &&
        g_wake_stats.completed==1 && !g_wake_stats.completion_references,
        "stale_controls_preserve_current_obligation_and_single_completion");
    irq_restore(flags);
}

static void retired_identity(void)
{
    /* This inherited producer uses real peer references, the actual reaper,
     * lock destruction and host free. ASan observes the old allocation. */
    reap_reference();
    CHECK(scheduler_wake_task_by_identity(waiting_handle.id,
        waiting_handle.lifecycle_generation,1,TASK_WAKE_TIMEOUT)==SCHED_WAKE_NO_MATCH,
        "retired_wake_has_no_dereference_after_free");

    task_t *subject=&tasks[INTERACTIVE];
    task_handle_t old=scheduler_task_identity(subject);
    task_registry_reference_t owner;
    CHECK(task_registry_get(old,&owner)==TASK_REGISTRY_OK,"reuse_exclusive_candidate_pin");
    scheduler_task_transaction_t transaction=scheduler_task_enter_coordinated(owner.task);
    subject->state=TASK_ZOMBIE;subject->wait_active=0;subject->wait_kind=TASK_WAIT_NONE;
    subject->exit_started=subject->cleanup_started=subject->cleanup_done=1;
    subject->lifecycle_notify_started=subject->lifecycle_notify_completed=1;
    subject->exit_reason=TASK_EXIT_NORMAL;subject->zombie_generation=2;
    subject->exit_started_ns=1000000000;subject->cleanup_completed_ns=2000000000;
    subject->zombie_entered_ns=3000000000;subject->zombie_since_ms=3000;
    CHECK(!task_reap_mask_with_reference_locked(subject,host_now/1000000,0,&owner),
          "reused_storage_satisfies_all_terminal_predicates");
    task_registry_guard_t registry=scheduler_registry_enter();
    CHECK(task_registry_claim_reference(&registry,&owner)==TASK_REGISTRY_OK,
          "reuse_requires_exclusive_terminal_claim");
    scheduler_registry_leave(&registry);scheduler_task_leave(&transaction);
    irq_flags_t flags=irq_save();
    uint64_t old_lock_generation=subject->state_lock.validator_generation;
    OK(task_state_destroy(subject));
    memset(subject,0,sizeof(*subject));
    list_init(&subject->list);list_init(&subject->registry_list);
    subject->state=TASK_BLOCKED;subject->current_cpu_slot=TASK_CPU_SLOT_NONE;
    subject->last_cpu_slot=TASK_CPU_SLOT_NONE;subject->wait_active=1;
    subject->wait_generation=1;subject->wait_kind=TASK_WAIT_GENERIC;
    /* The replacement needs a real, fresh lane on a remote winner. */
    subject->stack_owner=(stack_handle_t){2,STACK_CPU_SLOTS+INTERACTIVE};
    g_scheduler_cpus[0].resident_interactive=1;
    subject->task_class=TASK_CLASS_INTERACTIVE;strcpy(subject->name,"wake-reused-storage");
    registry=scheduler_registry_enter();
    CHECK(task_registry_identify(&registry,subject)==TASK_REGISTRY_OK,"reuse_new_identity");
    scheduler_registry_leave(&registry);OK(task_state_init(subject));
    transaction=private_domain(subject,3);registry=scheduler_registry_enter();
    CHECK(task_registry_publish(&registry,subject)==TASK_REGISTRY_OK,"reuse_new_publication");
    scheduler_registry_leave(&registry);scheduler_task_leave(&transaction);irq_restore(flags);
    CHECK(subject->id!=old.id && subject->lifecycle_generation!=old.lifecycle_generation &&
        subject->state_lock.validator_generation!=old_lock_generation,
        "same_address_has_new_identity_lifecycle_and_lock_instance");
    task_t before=*subject;
    CHECK(scheduler_wake_task_by_identity(old.id,old.lifecycle_generation,1,TASK_WAKE_SIGNAL)==
        SCHED_WAKE_NO_MATCH && !memcmp(subject,&before,sizeof(before)),
        "old_wake_cannot_modify_reused_address");
    CHECK(scheduler_wake_task_by_identity(subject->id,subject->lifecycle_generation,1,
        TASK_WAKE_SIGNAL)==SCHED_WAKE_WON && subject->wake_count==1 &&
        subject->wake_intent.destination_slot==1 && subject->registry_references==1,
        "new_lifetime_owns_remote_lane");
    host_drain(1);
    CHECK(subject->runqueue_slot==1 && !subject->registry_references &&
        subject->queue_membership==TASK_QUEUE_RUNQ_INTERACTIVE,
        "new_lifetime_still_publishes_once");
}

int main(int argc,char **argv)
{
    CHECK(argc==2,"one_finite_lifetime_case_required");mode=argv[1];initialize();
    if (!strcmp(mode,"stale-intent")) stale_intent();
    else if (!strcmp(mode,"retired-identity")) retired_identity();
    else CHECK(false,"known_lifetime_case");
    balance();unbind();
    printf("SCHEDULER_WAKE_LIFETIME PASS case=%s guest_boots=0\n",mode);
    return 0;
}
