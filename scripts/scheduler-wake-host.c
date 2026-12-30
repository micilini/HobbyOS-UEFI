/* Real scheduler callers and locks, with the existing privileged host seams.
 * No result from this executable supplies guest or physical execution credit. */
#define main inherited_scheduler_main
#include "per-cpu-runqueue-scheduler-host.c"
#undef main

static void wake_subject(uint32_t source, uint32_t last, uint64_t dispatched)
{
    task_t *subject=&tasks[INTERACTIVE];
    irq_flags_t flags=irq_save();
    task_state_guard_t state;
    OK(task_state_enter(subject,scheduler_task_identity(subject),false,&state));
    scheduler_runqueue_pair_t pair;
    CHECK(scheduler_runqueue_pair_enter(scheduler_task_queue(subject),
        &g_scheduler_cpus[source].runqueue,false,&pair)==SCHED_RUNQ_OK,"wake_fixture_ordered_queues");
    scheduler_observe_before_write(subject);
    subject->runqueue_slot=source;
    ++subject->runqueue_generation;
    subject->last_cpu_slot=last;
    subject->schedule_count=dispatched;
    CHECK(scheduler_runqueue_pair_leave(&pair)==SCHED_RUNQ_OK,"wake_fixture_release_queues");
    OK(task_state_leave(&state));irq_restore(flags);
}

static void publication(uint32_t expected)
{
    task_t *subject=&tasks[INTERACTIVE];
    CHECK(scheduler_wake_task_by_identity(subject->id,subject->lifecycle_generation,
        subject->wait_generation,TASK_WAKE_SIGNAL)==SCHED_WAKE_WON,"wake_valid_generation_wins");
    host_drain(expected);
    CHECK(subject->runqueue_slot==expected && subject->state==TASK_READY && !subject->on_cpu &&
        subject->queue_membership==TASK_QUEUE_RUNQ_INTERACTIVE && subject->wake_count==1 &&
        subject->wake_intent.destination_slot==expected && subject->wake_intent.stage==TASK_WAKE_INTENT_NONE,
        "wake_published_once_at_authoritative_destination");
    bool available=false;
    CHECK(scheduler_runqueue_class_hint(&g_scheduler_cpus[expected].runqueue,
        TASK_CLASS_INTERACTIVE,&available)==SCHED_RUNQ_OK && available,
        "wake_publishes_exact_selection_hint");
    CHECK(g_scheduler_cpus[expected].runqueue.interactive_count==1 && g_interactive_available==1,
          "wake_publication_updates_queue_and_exact_class_authority");
    for (uint32_t slot=0;slot<HOST_CPUS;++slot) {
        scheduler_runqueue_t *queue=&g_scheduler_cpus[slot].runqueue;
        CHECK(queue->enqueued-queue->dequeued==queue->interactive_count+queue->normal_count &&
            queue->moved_in<=queue->enqueued && queue->moved_out<=queue->dequeued &&
            queue->generation==1+queue->enqueued+queue->dequeued+queue->reservations+
                queue->reservation_commits+queue->reservation_cancels,
            "wake_preserves_ready_queue_counter_universes");
    }
    CHECK(scheduler_wake_task_by_identity(subject->id,subject->lifecycle_generation,
        subject->wait_generation,TASK_WAKE_TIMEOUT)==SCHED_WAKE_NO_MATCH && subject->wake_count==1,
        "duplicate_does_not_publish_or_replace_winner");
    scheduler_wake_stats_t stats;scheduler_wake_stats_snapshot(&stats);
    CHECK(stats.requested==2 && stats.winners==1 && stats.ready==1 && stats.obsolete==1 &&
        !stats.deferred && !stats.completed && !stats.completion_references && !stats.interactive_pending,
        "wake_counters_reconcile_admitted_requests");
}

static void placement(void)
{
    if (!strcmp(mode,"wake-last")) {wake_subject(0,2,1);publication(2);}
    else if (!strcmp(mode,"wake-last-before-irq-release")) {
        host_irq_ready[2]=false;
        /* The waker is already serving INTERACTIVE. Preserve a real
         * cross-queue publication while the last CPU is still unopened. */
        g_scheduler_cpus[0].resident_interactive=1;
        tasks[RUNNER].task_class=TASK_CLASS_INTERACTIVE;
        wake_subject(0,2,1);
        publication(1);
        CHECK(!host_ipi_submissions[2],"publication_before_irq_release_keeps_transport_quiescent");
    }
    else if (!strcmp(mode,"wake-never")) {
        wake_subject(2,3,0);unbind();bind(1);publication(1);unbind();bind(0);
    }
    else if (!strcmp(mode,"wake-invalid-last")) {
        wake_subject(2,512,1);unbind();bind(1);publication(1);unbind();bind(0);
    }
    else if (!strcmp(mode,"wake-same")) {wake_subject(0,0,1);publication(0);}
    else if (!strcmp(mode,"wake-source-higher")) {wake_subject(3,1,1);publication(1);}
    else if (!strcmp(mode,"wake-busy-last")) {
        /* Fixture current class is configured before any peer is launched. */
        g_scheduler_cpus[0].resident_interactive=1;
        tasks[RUNNER].task_class=TASK_CLASS_INTERACTIVE;
        wake_subject(0,0,1);unbind();bind(1);publication(1);unbind();bind(0);
    } else CHECK(false,"placement_case_known");
}

static void no_runtime(void)
{
    task_t *subject=&tasks[INTERACTIVE];
    task_t before=*subject;
    host_runtime_ready=false;
    CHECK(scheduler_wake_task_by_identity(subject->id,subject->lifecycle_generation,1,
        TASK_WAKE_SIGNAL)==SCHED_WAKE_REFUSED,"wake_invalid_runtime_identity_refused");
    host_runtime_ready=true;
    CHECK(!memcmp(subject,&before,sizeof(before)) && !g_wake_stats.winners,
          "refused_context_preserves_wait_and_output");
}

static void deferred(void)
{
    task_t *subject=&tasks[RUNNER];
    g_scheduler_cpus[0].resident_interactive=1;
    subject->task_class=TASK_CLASS_INTERACTIVE;
    subject->last_cpu_slot=0;subject->schedule_count=1;
    scheduler_wait_admission_t admission;
    CHECK(scheduler_wait_admit(&admission,0),"deferred_wait_admission");
    irq_flags_t flags=irq_save();task_block_token_t token;
    CHECK(scheduler_prepare_block(NULL,TASK_SLEEPING,TASK_WAIT_TIMER_SLEEP,0,&token,&admission),
          "deferred_prepare");
    (void)scheduler_begin_wait_selection(&token);
    CHECK(!syscall(SYS_arch_prctl,ARCH_SET_GS,&areas[1]),"deliver_remote_waker");
    CHECK(scheduler_wake_task_by_identity(subject->id,subject->lifecycle_generation,
        token.wait_generation,TASK_WAKE_TIMEOUT)==SCHED_WAKE_WON,"on_cpu_wake_wins");
    CHECK(subject->on_cpu && subject->deferred_ready && subject->state==TASK_SLEEPING &&
        subject->queue_membership==TASK_QUEUE_NONE && subject->runqueue_slot==0 &&
        subject->wake_intent.stage==TASK_WAKE_INTENT_DEPARTURE &&
        subject->wake_intent.destination_slot==1 && !g_wake_stats.ready,
        "on_cpu_intent_does_not_publish_or_move_before_physical_exit");
    CHECK(!syscall(SYS_arch_prctl,ARCH_SET_GS,&areas[0]),"deliver_departure_cpu");
    CHECK(schedule_impl_at(1,0,true),"physical_exit_completes");
    CHECK(subject->wake_intent.stage==TASK_WAKE_INTENT_REMOTE && !subject->on_cpu &&
        g_wake_stats.delivery_pins==1 && !g_wake_stats.ready && g_wake_stats.interactive_pending==1,
        "deferred_obligation_transferred_to_remote_consumer");
    host_drain(1);
    CHECK(subject->state==TASK_READY && !subject->on_cpu && !subject->deferred_ready &&
        subject->runqueue_slot==1 && subject->queue_membership==TASK_QUEUE_RUNQ_INTERACTIVE &&
        subject->wake_intent.stage==TASK_WAKE_INTENT_NONE && g_wake_stats.deferred==1 &&
        g_wake_stats.completed==1 && g_wake_stats.ready==1 && !g_wake_stats.completion_references &&
        !g_wake_stats.interactive_pending,"deferred_remote_completion_consumed_exactly_once");
    CHECK(!syscall(SYS_arch_prctl,ARCH_SET_GS,&areas[1]),"deliver_remote_boundary");
    if (!strcmp(mode,"wake-deferred-ipi")) {
        CHECK(host_ipi_submissions[1]==1 && g_scheduler_cpus[1].notification.outstanding==1,
              "exactly_one_notification_after_physical_completion");
        areas[1].preempt_active=1;
        scheduler_reschedule_irq_receive();
        scheduler_preempt_reschedule_irq(INT_VECTOR_RESCHEDULE,512);
        CHECK(!g_scheduler_cpus[1].received_ticks && !g_scheduler_cpus[1].test_accounting_ticks &&
              g_scheduler_cpus[1].notification.decided==1,
              "deferred_publication_receives_non_tick_decision");
    } else {
        interrupts_request_reschedule();
        scheduler_preempt_from_irq(__atomic_add_fetch(&host_now,1000000,__ATOMIC_SEQ_CST));
    }
    CHECK(g_scheduler_cpus[1].current==subject && subject->current_cpu_slot==1 &&
        subject->last_cpu_slot==1,"selected_boundary_dispatches_remote_publication");
    CHECK(scheduler_complete_wait(&token)==TASK_WAIT_RESULT_TIMEOUT,
          "resumed_wait_uses_new_cpu_and_original_winner");
    CHECK(!syscall(SYS_arch_prctl,ARCH_SET_GS,&areas[0]),"restore_test_cpu");
    irq_restore(flags);
}

static void partial_publication(void)
{
    task_t *subject=&tasks[INTERACTIVE];
    scheduler_task_transaction_t transaction=scheduler_wake_enter(subject,false);
    task_t before=*subject;
    scheduler_runqueue_t *source=scheduler_task_queue(subject);
    uint64_t old=source->enqueued;source->enqueued=UINT64_MAX;
    CHECK(scheduler_runqueue_wake(source,source,subject)==SCHED_RUNQ_OVERFLOW &&
        !memcmp(subject,&before,sizeof(before)),"wake_overflow_refuses_before_any_task_mutation");
    source->enqueued=old;scheduler_task_leave(&transaction);

    /* Admission must precede withdrawal of a linked wait and consumption of
     * its winning reason. A primitive-only refusal cannot prove this. */
    wake_subject(3,1,1);
    wait_queue_t waiting;list_init(&waiting.head);
    transaction=scheduler_wake_enter(subject,false);
    subject->wait_object_key=(uintptr_t)&waiting;
    list_add_tail(&subject->list,&waiting.head);
    subject->queue_membership=TASK_QUEUE_WAIT;
    scheduler_runqueue_t *destination=&g_scheduler_cpus[1].runqueue;
    for (unsigned limit=0;limit<4;++limit) {
        uint64_t generation=destination->generation,enqueued=destination->enqueued;
        uint64_t task_generation=subject->runqueue_generation;
        uint32_t population=destination->interactive_count;
        if (limit==0) destination->interactive_count=UINT32_MAX;
        if (limit==1) destination->generation=UINT64_MAX;
        if (limit==2) destination->enqueued=UINT64_MAX;
        if (limit==3) subject->runqueue_generation=UINT64_MAX;
        before=*subject;
        scheduler_runqueue_t queue_before=*destination;
        CHECK(scheduler_wake_task_locked(subject,subject->lifecycle_generation,
            subject->wait_generation,TASK_WAKE_SIGNAL,&transaction.notice)==SCHED_WAKE_REFUSED &&
            !memcmp(subject,&before,sizeof(before)) &&
            !memcmp(destination,&queue_before,sizeof(queue_before)) &&
            waiting.head.next==&subject->list && waiting.head.prev==&subject->list &&
            !g_wake_stats.winners && !g_wake_stats.ready,
            "wake_capacity_refusal_preserves_winner_and_wait");
        if (limit==0)
            CHECK(task_mark_kill_pending_locked(subject,&transaction.notice),
                  "kill_cannot_report_success_after_capacity_refusal");
        destination->interactive_count=population;destination->generation=generation;
        destination->enqueued=enqueued;subject->runqueue_generation=task_generation;
    }
    old=destination->enqueued;destination->enqueued=UINT64_MAX;
    scheduler_task_leave(&transaction);
    CHECK(scheduler_wake_task_by_identity(subject->id,subject->lifecycle_generation,
        subject->wait_generation,TASK_WAKE_TIMEOUT)==SCHED_WAKE_REFUSED,
        "public_wake_preserves_capacity_refusal");
    transaction=scheduler_wake_enter(subject,false);
    destination->enqueued=old;scheduler_task_leave(&transaction);
    CHECK(scheduler_wake_task_by_identity(subject->id,subject->lifecycle_generation,
        subject->wait_generation,TASK_WAKE_SIGNAL)==SCHED_WAKE_WON,"retry_same_wait_is_admitted");
    host_drain(1);
    CHECK(subject->state==TASK_READY && subject->runqueue_slot==1 && subject->wake_count==1 &&
        subject->wait_generation==1 && list_empty(&waiting.head),
        "same_wait_generation_can_publish_after_refusal");
    CHECK(scheduler_wake_task_by_identity(subject->id,subject->lifecycle_generation,
        subject->wait_generation,TASK_WAKE_TIMEOUT)==SCHED_WAKE_NO_MATCH &&
        subject->wake_reason==TASK_WAKE_SIGNAL && subject->wake_count==1,
        "refused_attempt_does_not_replace_later_winner");
    scheduler_wake_stats_t stats;scheduler_wake_stats_snapshot(&stats);
    CHECK(stats.requested==8 && stats.refused==6 && stats.winners==1 && stats.ready==1 &&
        stats.obsolete==1 && !stats.deferred && !stats.completion_references &&
        stats.requested==stats.refused+stats.winners+stats.obsolete,
        "refused_wake_counters_reconcile_without_consumption");
}

static void exit_wait(void)
{
    bool on_cpu=strstr(mode,"deferred")!=NULL;
    bool notification=strstr(mode,"notification")!=NULL;
    bool killed=strstr(mode,"killed")!=NULL;
    task_t *subject=&tasks[on_cpu ? RUNNER : INTERACTIVE];
    scheduler_task_transaction_t transaction=scheduler_task_enter_coordinated(subject);
    subject->exit_started=subject->cleanup_started=1;
    subject->cleanup_done=notification;
    subject->lifecycle_notify_started=notification;
    subject->exit_reason=killed ? TASK_EXIT_KILLED : TASK_EXIT_NORMAL;
    subject->kill_pending=killed;
    scheduler_task_leave(&transaction);
    if (on_cpu) deferred();
    else { wake_subject(3,1,1);publication(1); }
    CHECK(subject->exit_started && subject->cleanup_started &&
        subject->cleanup_done==notification && subject->lifecycle_notify_started==notification &&
        !subject->lifecycle_notify_completed && !subject->reap_claimed &&
        subject->exit_reason==(killed ? TASK_EXIT_KILLED : TASK_EXIT_NORMAL) &&
        subject->kill_pending==killed,
        "exit_callback_wait_preserves_lifecycle_until_terminal_commit");
}

static uint32_t occupancy_departing,occupancy_published;

static void occupancy_switch(task_t *prev,task_t *next,void *state,uint64_t sequence)
{
    (void)prev;(void)sequence;
    scheduler_cpu_state_t *cpu=state;
    CHECK(cpu->slot==2 && next==&tasks[NORMAL] && next->task_class==TASK_CLASS_INTERACTIVE,
          "occupancy_peer_changes_current_through_real_dispatch");
    __atomic_store_n(&occupancy_departing,1,__ATOMIC_RELEASE);
    wait_flag(&occupancy_published);
    CHECK(!cpu->resident_interactive && cpu->interactive_assignment &&
          !remote_wake_pending(&cpu->inbox) && tasks[INTERACTIVE].wake_intent.destination_slot==1,
          "incoming_assignment_overrides_old_occupancy");
}

static void *occupancy_dispatcher(void *unused)
{
    (void)unused;bind(2);schedule_voluntary();
    CHECK(g_scheduler_cpus[2].current==&tasks[NORMAL],"occupancy_dispatch_committed");
    unbind();return NULL;
}

static void *occupancy_waker(void *unused)
{
    (void)unused;bind(1);wait_flag(&occupancy_departing);
    task_t *task=&tasks[INTERACTIVE];
    CHECK(scheduler_wake_task_by_identity(task->id,task->lifecycle_generation,
        task->wait_generation,TASK_WAKE_SIGNAL)==SCHED_WAKE_WON,
        "publication_does_not_wait_for_occupancy_transfer");
    __atomic_store_n(&occupancy_published,1,__ATOMIC_RELEASE);
    unbind();return NULL;
}

static void occupancy_race(void)
{
    wake_subject(3,2,1);
    scheduler_task_transaction_t transaction=scheduler_task_enter_coordinated(&tasks[NORMAL]);
    CHECK(queue_detach_locked(&tasks[NORMAL]),"prepare_occupancy_current_class");
    tasks[NORMAL].task_class=TASK_CLASS_INTERACTIVE;
    CHECK(enqueue_task_locked(&tasks[NORMAL]),"publish_occupancy_peer_work");
    scheduler_task_leave(&transaction);
    host_switch_observer=occupancy_switch;
    pthread_t dispatcher,waker;
    CHECK(!pthread_create(&dispatcher,NULL,occupancy_dispatcher,NULL),"create_occupancy_dispatcher");
    CHECK(!pthread_create(&waker,NULL,occupancy_waker,NULL),"create_occupancy_waker");
    CHECK(!pthread_join(dispatcher,NULL) && !pthread_join(waker,NULL),"join_occupancy_peers");
    host_switch_observer=NULL;
    CHECK(g_scheduler_cpus[2].resident_interactive && tasks[INTERACTIVE].runqueue_slot==1 &&
        tasks[INTERACTIVE].state==TASK_READY && g_wake_stats.ready==1 && !g_wake_stats.delivery_pins,
        "replacement_does_not_retarget_the_accepted_winner");
}

static uint32_t boundary_finished,boundary_normal_checked;
static task_handle_t boundary_owner;
static task_snapshot_t boundary_values[HOST_TASKS];

static void wait_phase(uint32_t phase)
{
    uint64_t deadline=host_deadline()+10000000000ULL;
    while (scheduler_wake_test_phase()!=phase) {
        CHECK(host_deadline()<deadline,"bounded_wake_boundary_delivery");sched_yield();
    }
}

static task_observation_status_t boundary_cut_begin(const task_registry_reference_t *refs,
    uint32_t count,void *context)
{
    task_observation_status_t result=scheduler_cut_begin(refs,count,context);
    if (result!=TASK_OBSERVE_OK) return result;
    CHECK(host_if && preempt_count()==1 && !g_lock_graph.count[1],
          "wake_cut_marker_releases_queues_before_completion");
    scheduler_wake_test_release(2);wait_flag(&boundary_finished);
    return result;
}

static void *boundary_observer(void *unused)
{
    (void)unused;bind(1);preempt_disable();
    wait_phase(1);
    task_snapshot_t row;
    CHECK(scheduler_snapshot_task_by_handle(boundary_owner,&row) && row.on_cpu &&
        row.state==TASK_BLOCKED && row.wake_reason==TASK_WAKE_NONE,"peer_observes_actual_departure_wait");
    CHECK(scheduler_wake_task_by_identity(row.id,row.lifecycle_generation,row.wait_generation,
        TASK_WAKE_SIGNAL)==SCHED_WAKE_WON,"peer_wins_in_departure_window");
    CHECK(scheduler_wake_task_by_identity(row.id,row.lifecycle_generation,row.wait_generation,
        TASK_WAKE_TIMEOUT)==SCHED_WAKE_NO_MATCH,"peer_duplicate_preserves_departure_intent");
    CHECK(scheduler_request_kill(row.id)==TASK_KILL_ACCEPTED,
          "cooperative_cancel_after_signal_preserves_winning_obligation");
    scheduler_wake_test_release(1);wait_phase(2);
    CHECK(scheduler_snapshot_task_by_handle(boundary_owner,&row) && !row.on_cpu &&
        row.state==TASK_BLOCKED && row.transition==TASK_TRANSITION_WAKE &&
        row.wake_intent.stage==TASK_WAKE_INTENT_COMPLETION &&
        row.wake_intent.destination_slot==1 && row.deferred_ready &&
        row.queue_membership==TASK_QUEUE_NONE,"typed_pending_interval_is_coherent_and_not_selectable");
    scheduler_wake_stats_t stats;scheduler_wake_stats_snapshot(&stats);
    CHECK(stats.completion_references==1 && stats.interactive_pending==1 && !stats.ready,
          "pending_completion_owns_reference_and_interactive_authority");
    task_registry_stats_t registry;
    CHECK(task_registry_stats(&registry)==TASK_REGISTRY_OK && registry.references_current==1,
          "completion_reference_exists_after_transferred_locks_are_released");
    wait_flag(&boundary_normal_checked);
    task_registry_reference_t refs[HOST_TASKS];task_observation_row_t rows[HOST_TASKS];
    scheduler_observation_context_t capture={0};
    const task_observation_source_t source={scheduler_cut_copy,scheduler_cut_validate,scheduler_cut_time,&capture};
    const task_observation_boundary_t boundary={boundary_cut_begin,scheduler_cut_end,&capture};
    task_observation_result_t result=task_observation_collect_at_cut(&source,&boundary,
        refs,rows,HOST_TASKS,boundary_values,HOST_TASKS,0);
    CHECK(result.status==TASK_OBSERVE_OK && result.attempts==1 &&
        boundary_values[RUNNER].transition==TASK_TRANSITION_WAKE &&
        boundary_values[RUNNER].wake_intent.stage==TASK_WAKE_INTENT_COMPLETION &&
        boundary_values[RUNNER].state==TASK_BLOCKED && !boundary_values[RUNNER].on_cpu &&
        boundary_values[RUNNER].runqueue_slot==0,
        "common_cut_preserves_pending_preimage_before_remote_publication");
    preempt_enable();unbind();return NULL;
}

static void *boundary_normal_selector(void *unused)
{
    (void)unused;bind(2);wait_phase(2);schedule_voluntary();
    CHECK(g_scheduler_cpus[2].current==&tasks[2] && !switches[2] &&
        tasks[NORMAL].state==TASK_READY && !tasks[NORMAL].on_cpu,
        "pending_interactive_completion_prevents_normal_admission");
    __atomic_store_n(&boundary_normal_checked,1,__ATOMIC_RELEASE);unbind();return NULL;
}

static void boundary_race(void)
{
    task_t *subject=&tasks[RUNNER];
    g_scheduler_cpus[0].resident_interactive=1;
    subject->task_class=TASK_CLASS_INTERACTIVE;subject->last_cpu_slot=0;subject->schedule_count=1;
    subject->flags|=TASK_FLAG_KILLABLE;
    tasks[NORMAL].test_cpu_plus_one=3;
    boundary_owner=scheduler_task_identity(subject);
    CHECK(scheduler_wake_test_arm(boundary_owner,host_now+3000000000ULL),"arm_bounded_wake_fixture");
    pthread_t observer,selector;
    CHECK(!pthread_create(&observer,NULL,boundary_observer,NULL),"start_real_wake_observer");
    CHECK(!pthread_create(&selector,NULL,boundary_normal_selector,NULL),"start_real_pending_selector");
    scheduler_wait_admission_t admission;
    CHECK(scheduler_wait_admit(&admission,0),"boundary_wait_admission");
    irq_flags_t flags=irq_save();task_block_token_t token;
    CHECK(scheduler_prepare_block(NULL,TASK_BLOCKED,TASK_WAIT_GENERIC,0,&token,&admission),"boundary_prepare");
    (void)scheduler_begin_wait_selection(&token);
    CHECK(schedule_impl_at(1,0,true),"boundary_physical_departure");
    __atomic_store_n(&boundary_finished,1,__ATOMIC_RELEASE);
    CHECK(!pthread_join(observer,NULL) && !pthread_join(selector,NULL),"join_real_wake_peers");
    host_drain(1);
    CHECK(subject->runqueue_slot==1 && subject->state==TASK_READY &&
        !subject->on_cpu && subject->wake_intent.stage==TASK_WAKE_INTENT_NONE &&
        g_wake_stats.ready==1 && g_wake_stats.completed==1 &&
        !g_wake_stats.completion_references && !g_wake_stats.interactive_pending &&
        subject->kill_pending && subject->wake_reason==TASK_WAKE_SIGNAL,
        "threaded_completion_conserves_publication_and_references");
    CHECK(scheduler_wake_test_disarm(),"bounded_fixture_completes_both_boundaries");
    irq_restore(flags);
}

int main(int argc,char **argv)
{
    if (argc==2 && strncmp(argv[1],"wake-",5)) return inherited_scheduler_main(argc,argv);
    CHECK(argc==2,"one_finite_wake_scenario_required");mode=argv[1];initialize();
    if (!strncmp(mode,"wake-exit-",10)) exit_wait();
    else if (!strcmp(mode,"wake-no-runtime")) no_runtime();
    else if (!strcmp(mode,"wake-deferred") || !strcmp(mode,"wake-deferred-ipi")) deferred();
    else if (!strcmp(mode,"wake-partial")) partial_publication();
    else if (!strcmp(mode,"wake-boundary")) boundary_race();
    else if (!strcmp(mode,"wake-occupancy-race")) occupancy_race();
    else if (!strcmp(mode,"wake-race")) wake_race();
    else placement();
    balance();unbind();
    printf("SCHEDULER_WAKE_HOST PASS case=%s guest_boots=0\n",mode);
    return 0;
}
