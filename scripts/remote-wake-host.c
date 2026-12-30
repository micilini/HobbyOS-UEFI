/* Actual scheduler and transport. Controlled peer stops occur outside the
 * ticket implementation, except for the explicit forbidden-ticket oracle. */
#define HOBBYOS_REMOTE_WAKE_HOST_TEST 1
#define main inherited_queue_main
#include "per-cpu-runqueue-scheduler-host.c"
#undef main

enum { DEST = 2 };
static unsigned pause_at;
static uint32_t probe_entered, local_rechecks, local_previews;
static uint32_t reached, resume, second_done, sender_finished;
static _Thread_local bool sending, consuming;
static scheduler_cpu_state_t *destination;
static task_t extra[REMOTE_WAKE_BUDGET];

/* Hold an actual RCU identity read outside R. The receiver is the only
 * writer of the trace. Never require the holder to take a scheduler lock
 * to release admission, even on the deliberately blocking predecessor. */
static task_t *subject;
static _Thread_local bool reading_identity;
static unsigned visits[REMOTE_WAKE_BUDGET], attempts, collisions, claims[HOST_TASKS];
static bool lost_bit, waited, early_pin, reader_cut;
static unsigned expected_pins;

static bool published(unsigned cell)
{
    return (__atomic_load_n(&destination->inbox.bits[cell/64],__ATOMIC_ACQUIRE) &
            remote_wake_bit(cell))!=0;
}

void remote_wake_host_admission(task_t *task, bool single, bool busy)
{
    if (reading_identity && task==subject) {
        CHECK(!single && !busy && !host_if && cpu_local_slot_raw()==3 &&
              preempt_count() && !g_lock_graph.count[3],"identity_holds_only_object_gate");
        __atomic_store_n(&reached,1,__ATOMIC_RELEASE);
        wait_flag(&resume);
    }
    if (!consuming || !subject) return;
    unsigned cell=task->stack_owner.slot-STACK_CPU_SLOTS;
    CHECK(!host_if && cpu_local_slot_raw()==DEST && g_lock_graph.count[DEST]==4 &&
          task_state_owned(task) && scheduler_runqueue_owned(&destination->runqueue) &&
          scheduler_coordination_owned(),"gate_after_ordered_tries");
    if (!single) {
        if (busy && !waited) {
            fprintf(stderr,"R1 collision cell=%u IF=%u locks=%u ready=%u refs=%u generation=%llu busy=%llu\n",
                cell,host_if,g_lock_graph.count[DEST],task->state==TASK_READY,
                task_registry_reference_count(task),(unsigned long long)g_wake_cells[cell].generation,
                (unsigned long long)destination->inbox.busy);
            __atomic_store_n(&resume,1,__ATOMIC_RELEASE);
        }
        waited=true;
        return;
    }
    CHECK(attempts<REMOTE_WAKE_BUDGET,"admission_inside_global_budget");
    visits[attempts++]=cell;
    if (!published(cell)) lost_bit=true;
    if (busy) ++collisions;
}

static void observe_claim(unsigned index)
{
    CHECK(index==NORMAL || index==INTERACTIVE,"only_tested_cell_claimed");
    ++claims[index];
    task_t *task=&tasks[index];
    if (task==subject && !__atomic_load_n(&resume,__ATOMIC_ACQUIRE)) lost_bit=true;
    if (task_registry_reference_count(task)!=expected_pins ||
        !__atomic_load_n(&task->registry_busy,__ATOMIC_ACQUIRE) ||
        !g_wake_cells[index].generation || task->state!=TASK_BLOCKED) early_pin=true;
}

void remote_wake_host_ticket(uintptr_t lock)
{
    CHECK(!consuming,"drain_never_joins_a_ticket");
    if (sending)
        for (unsigned i=0;i<HOST_CPUS;++i)
            CHECK(i==cpu_local_slot_raw() || lock!=(uintptr_t)&g_scheduler_cpus[i].runqueue.lock,
                  "sender_never_joins_remote_queue");
}

static void pause_sender(void)
{
    __atomic_store_n(&reached,1,__ATOMIC_RELEASE);
    wait_flag(&resume);
}

void remote_wake_host_serial(uint64_t serial)
{
    if (pause_at==7 && serial==1) pause_sender();
}

void remote_wake_host_boundary(unsigned point,uint32_t index)
{
    if (subject && point==4) observe_claim(index);
    /* The physical finish after the drain has a separate mandatory S lock. */
    if (subject && point==6 && index==DEST) {
        CHECK(consuming && !host_if && !preempt_count() && !g_lock_graph.count[DEST],
              "drain_releases_before_selection");
        consuming=false;
    }
    if (pause_at>=10 && pause_at<=12 && cpu_local_slot_raw()==DEST) {
        if (point==6 && index==DEST) {
            __atomic_store_n(&reached,1,__ATOMIC_RELEASE);
            wait_flag(&second_done);
        } else if (point==9 && index==DEST) {
            ++local_previews;
            consuming=false;
        } else if (point==10 && index==DEST) {
            CHECK(!host_if && !preempt_count() && !g_lock_graph.count[DEST] &&
                  !destination->selection.active && !destination->notification.decided,
                  "fresh_probe_starts_without_ownership_or_acknowledgement");
            CHECK(++local_rechecks==1,"second_pass_is_the_last_probe");
            if (pause_at!=10) {
                __atomic_store_n(&resume,1,__ATOMIC_RELEASE);
                wait_flag(&sender_finished);
            }
            consuming=true;
        }
        return;
    }
    if (pause_at==9) {
        if (point==6 && index==DEST) {
            __atomic_store_n(&reached,1,__ATOMIC_RELEASE);
            wait_flag(&second_done);
        } else if (point==9 && index==DEST && cpu_local_slot_raw()==1) {
            probe_entered=1;
            __atomic_store_n(&second_done,1,__ATOMIC_RELEASE);
            wait_flag(&resume);
        }
        return;
    }
    if (point!=pause_at) return;
    if (point==8) {
        __atomic_store_n(&resume,1,__ATOMIC_RELEASE);
        wait_flag(&second_done);
    }
    if (point<=3 && index==INTERACTIVE) pause_sender();
    if (point>=4 && point<=6 && !__atomic_exchange_n(&reached,1,__ATOMIC_ACQ_REL)) {
        if (point==4) {
            CHECK(g_wake_cells[index].generation && tasks[INTERACTIVE].registry_references==1,
                  "claim_retains_pin_and_cell_until_ready");
            CHECK(!remote_wake_reserve(&g_wake_cells[index],900),"no_reuse_while_consuming");
            scheduler_remote_drain(destination);
            CHECK(destination->inbox.draining && !destination->inbox.consumed,
                  "reentry_cannot_consume_a_detached_item");
        } else wait_flag(&second_done);
    }
}

static void prepare(task_t *task)
{
    scheduler_task_transaction_t tr=scheduler_task_enter_coordinated(task);
    if (task->queue_membership!=TASK_QUEUE_NONE)
        CHECK(queue_detach_locked(task),"remove_fixture_ready");
    task->state=TASK_BLOCKED;
    task->last_cpu_slot=DEST;
    task->schedule_count=1;
    task->wait_active=1;
    task->wait_kind=TASK_WAIT_GENERIC;
    task->wake_reason=TASK_WAKE_NONE;
    ++task->wait_generation;
    scheduler_task_leave(&tr);
}

static void send_task(task_t *task)
{
    sending=true;
    scheduler_wake_status_t status=scheduler_wake_task_by_identity(task->id,
        task->lifecycle_generation,task->wait_generation,TASK_WAKE_SIGNAL);
    CHECK(status==SCHED_WAKE_WON,"admit_one_real_generation");
    sending=false;
}

static void *sender(void *target_task)
{
    bind(1);
    send_task(target_task ? target_task : &tasks[INTERACTIVE]);
    __atomic_store_n(&sender_finished,1,__ATOMIC_RELEASE);
    unbind();
    return NULL;
}

static void *later(void *unused)
{
    (void)unused;
    bind(3);
    wait_flag(&reached);
    send_task(&tasks[NORMAL]);
    __atomic_store_n(&second_done,1,__ATOMIC_RELEASE);
    unbind();
    return NULL;
}

static void target(void)
{
    unbind();
    bind(DEST);
    (void)irq_save();
    areas[DEST].preempt_active=1;
}

static void drain(void)
{
    consuming=true;
    scheduler_remote_drain(destination);
    consuming=false;
    CHECK(!preempt_count() && !g_lock_graph.count[DEST] && !host_if,"partial_tries_release_exact_set");
    CHECK(!destination->received_ticks && !destination->pending_ticks &&
          !destination->test_accounting_ticks,"delivery_is_not_a_tick");
}

static void completed(unsigned count)
{
    CHECK(destination->inbox.published==count && destination->inbox.consumed==count &&
          !remote_wake_pending(&destination->inbox) && !destination->inbox.draining &&
          !g_wake_stats.delivery_pins && !g_wake_stats.interactive_pending &&
          g_wake_stats.remote_admitted==count && g_wake_stats.remote_ready==count &&
          g_wake_stats.winners==count && g_wake_stats.ready==count,"stable_remote_cut");
    for (unsigned i=0;i<STACK_TASK_SLOTS;++i)
        CHECK(!g_wake_cells[i].generation,"no_cell_leaked");
}

static void interleave(unsigned point)
{
    pause_at=point;
    prepare(&tasks[INTERACTIVE]);
    prepare(&tasks[NORMAL]);
    target();
    pthread_t first,second;
    CHECK(!pthread_create(&first,NULL,sender,NULL),"start_real_sender");
    wait_flag(&reached);
    CHECK(tasks[INTERACTIVE].registry_references==1 && g_wake_stats.delivery_pins==1,
          "reserved_winner_owns_a_registry_pin");
    CHECK(!__atomic_load_n(&sender_finished,__ATOMIC_ACQUIRE),"first_producer_still_active");
    CHECK(!pthread_create(&second,NULL,later,NULL),"start_other_sender");
    CHECK(!pthread_join(second,NULL),"join_other_sender");
    CHECK(tasks[INTERACTIVE].state==TASK_BLOCKED && tasks[NORMAL].state==TASK_BLOCKED &&
          !destination->runqueue.interactive_count && !destination->runqueue.normal_count,
          "remote_winner_is_not_ready");
    CHECK(destination->inbox.published==(point==7 ? 2u : 1u),"publication_boundary_is_measured");
    scheduler_reschedule_irq_receive();
    drain();
    CHECK(tasks[NORMAL].state==TASK_READY,"second_lane_progresses_across_a_hole");
    if (point<3) {
        CHECK(tasks[INTERACTIVE].state==TASK_BLOCKED && tasks[INTERACTIVE].registry_references==1 &&
              g_wake_stats.interactive_pending==1 && destination->inbox.consumed==1,
              "unpublished_lane_is_unread");
    } else {
        CHECK(tasks[INTERACTIVE].state==TASK_READY && !tasks[INTERACTIVE].registry_references &&
              destination->inbox.consumed==2,"consumer_can_finish_before_sender");
    }
    reschedule_ipi_decide(&destination->notification);
    __atomic_store_n(&resume,1,__ATOMIC_RELEASE);
    CHECK(!pthread_join(first,NULL),"join_delayed_sender");
    CHECK(destination->notification.outstanding==1 && host_ipi_submissions[DEST]==2,
          "delayed_serial_still_rearms");
    scheduler_reschedule_irq_receive();
    CHECK(destination->inbox.due && !destination->notification.outstanding,
          "receipt_does_not_consume_drain");
    drain();
    completed(2);
}

static void last_item(unsigned point)
{
    pause_at=point;
    prepare(&tasks[INTERACTIVE]);
    prepare(&tasks[NORMAL]);
    send_task(&tasks[INTERACTIVE]);
    target();
    pthread_t peer;
    if (point!=4) CHECK(!pthread_create(&peer,NULL,later,NULL),"start_late_publication");
    scheduler_reschedule_irq_receive();
    drain();
    CHECK(reached && destination->inbox.consumed==1,"single_consumer_claim");
    if (point!=4) {
        CHECK(!pthread_join(peer,NULL),"join_late_sender");
        CHECK(remote_wake_pending(&destination->inbox) && destination->notification.outstanding,
              "last_item_race_leaves_interrupt_or_debt");
        scheduler_reschedule_irq_receive();
        drain();
        completed(2);
    } else completed(1);
}

static void independence(void)
{
    prepare(&tasks[INTERACTIVE]);
    target();
    scheduler_runqueue_guard_t guard;
    CHECK(scheduler_runqueue_enter(&destination->runqueue,false,&guard)==SCHED_RUNQ_OK,"hold_real_queue");
    uint64_t before=spinlock_state(&destination->runqueue.lock);
    pthread_t peer;
    CHECK(!pthread_create(&peer,NULL,sender,NULL),"start_producer_against_held_queue");
    wait_flag(&sender_finished);
    CHECK(!pthread_join(peer,NULL),"sender_returns_before_queue_release");
    CHECK(guard.active && scheduler_runqueue_owned(&destination->runqueue) &&
          spinlock_state(&destination->runqueue.lock)==before && !destination->inbox.consumed &&
          remote_wake_pending(&destination->inbox),"independent_of_destination_queue");
    CHECK(scheduler_runqueue_leave(&guard)==SCHED_RUNQ_OK,"release_held_queue");
    scheduler_reschedule_irq_receive();
    drain();
    completed(1);
}

static void *hold_subject(void *unused)
{
    (void)unused;
    bind(3);
    irq_flags_t flags=irq_save();
    task_state_guard_t guard;
    OK(task_state_enter(&tasks[NORMAL],scheduler_task_identity(&tasks[NORMAL]),false,&guard));
    __atomic_store_n(&reached,1,__ATOMIC_RELEASE);
    wait_flag(&resume);
    OK(task_state_leave(&guard));
    __atomic_store_n(&second_done,1,__ATOMIC_RELEASE);
    irq_restore(flags);
    unbind();
    return NULL;
}

static void busy_head(void)
{
    prepare(&tasks[NORMAL]);
    prepare(&tasks[INTERACTIVE]);
    send_task(&tasks[NORMAL]);
    send_task(&tasks[INTERACTIVE]);
    target();
    pthread_t peer;
    CHECK(!pthread_create(&peer,NULL,hold_subject,NULL),"start_busy_head_holder");
    wait_flag(&reached);
    scheduler_reschedule_irq_receive();
    drain();
    CHECK(destination->inbox.busy==1 && destination->inbox.due && interrupts_reschedule_pending() &&
          tasks[NORMAL].state==TASK_BLOCKED && tasks[INTERACTIVE].state==TASK_READY &&
          tasks[NORMAL].registry_references==1,"busy_head_kept_without_starving_later_item");
    __atomic_store_n(&resume,1,__ATOMIC_RELEASE);
    CHECK(!pthread_join(peer,NULL),"join_busy_head_holder");
    reschedule_ipi_decide(&destination->notification);
    scheduler_preempt_deferred();
    CHECK(destination->current==&tasks[INTERACTIVE] && !destination->received_ticks,
          "deferred_boundary_retries_without_timer");
    completed(2);
}

static void hold_identity(void)
{
    task_identity_snapshot_t row;
    reading_identity=true;
    CHECK(task_registry_identity(subject->id,&row)==TASK_REGISTRY_OK &&
          row.handle.id==subject->id && row.handle.lifecycle_generation==subject->lifecycle_generation &&
          !strcmp(row.name,subject->name),"paused_identity_remains_valid");
    reading_identity=false;
}

static task_observation_status_t begin_observation(const task_registry_reference_t *refs,
    uint32_t count,void *context)
{
    task_observation_status_t result=scheduler_cut_begin(refs,count,context);
    if (result==TASK_OBSERVE_OK) hold_identity();
    return result;
}

static void *identity_peer(void *unused)
{
    (void)unused;
    bind(3);
    if (reader_cut) {
        scheduler_observation_context_t capture={0};
        task_observation_source_t source={scheduler_cut_copy,scheduler_cut_validate,
                                          scheduler_cut_time,&capture};
        task_observation_boundary_t boundary={begin_observation,scheduler_cut_end,&capture};
        task_snapshot_t values[HOST_TASKS];
        task_registry_reference_t refs[HOST_TASKS];
        task_observation_row_t rows[HOST_TASKS];
        preempt_disable();
        task_observation_result_t result=task_observation_collect_at_cut(&source,&boundary,
            refs,rows,HOST_TASKS,values,HOST_TASKS,0);
        preempt_enable();
        CHECK(result.status==TASK_OBSERVE_OK && result.attempts==1 &&
              result.registry.count==HOST_TASKS,"whole_page_during_delivery");
        for (unsigned i=NORMAL;i<=INTERACTIVE;++i) {
            const task_snapshot_t *v=&values[i];
            CHECK(v->id==tasks[i].id && v->state==TASK_BLOCKED && v->deferred_ready &&
                  v->wake_intent.stage==TASK_WAKE_INTENT_REMOTE &&
                  v->wake_intent.cell_generation==tasks[i].wake_intent.cell_generation &&
                  v->wake_intent.destination_slot==DEST && v->queue_membership==TASK_QUEUE_NONE &&
                  v->transition==TASK_TRANSITION_WAKE,"both_delivery_preimages_survive_cut");
        }
    } else hold_identity();
    CHECK(host_if && !preempt_count() && !g_lock_graph.count[3],"reader_restores_exact_context");
    __atomic_store_n(&second_done,1,__ATOMIC_RELEASE);
    unbind();
    return NULL;
}

static void admission_case(unsigned index,bool idle,bool observe,bool uncontended)
{
    unsigned other=index==NORMAL ? INTERACTIVE : NORMAL;
    subject=&tasks[index];
    reader_cut=observe;
    expected_pins=observe ? 2 : 1;
    prepare(subject);
    if (!idle) prepare(&tasks[other]);
    send_task(subject);
    if (!idle) send_task(&tasks[other]);
    task_wake_intent_t original=subject->wake_intent;
    uint64_t releases=subject->registry_ref_releases;
    uint64_t before=destination->runqueue.enqueued;
    target();
    destination->inbox.cursor=index;
    pthread_t peer;
    CHECK(!pthread_create(&peer,NULL,identity_peer,NULL),"start_identity_reader");
    wait_flag(&reached);
    CHECK(__atomic_load_n(&subject->registry_busy,__ATOMIC_ACQUIRE) &&
          task_registry_reference_count(subject)==expected_pins,"reader_precedes_drain");
    if (uncontended) {
        __atomic_store_n(&resume,1,__ATOMIC_RELEASE);
        CHECK(!pthread_join(peer,NULL),"control_reader_returns_before_drain");
    }
    scheduler_reschedule_irq_receive();
    if (idle) {
        consuming=true;
        scheduler_preempt_reschedule_irq(INT_VECTOR_RESCHEDULE,512);
        consuming=false;
    } else drain();
    /* Release and join on either failure path. A blocked predecessor has
     * already signalled resume on its very first failed exchange. */
    bool paused=!__atomic_load_n(&resume,__ATOMIC_ACQUIRE) &&
                !__atomic_load_n(&second_done,__ATOMIC_ACQUIRE);
    bool gate=__atomic_load_n(&subject->registry_busy,__ATOMIC_ACQUIRE);
    bool intact=published(index) && g_wake_cells[index].generation==original.cell_generation &&
        scheduler_wake_matches(subject,&original) &&
        scheduler_wake_matches(subject,&g_wake_cells[index].value) &&
        task_registry_reference_count(subject)==expected_pins &&
        subject->registry_ref_releases==releases && subject->state==TASK_BLOCKED &&
        !subject->test_drain_generation && !claims[index];
    bool delivered=idle || (tasks[other].state==TASK_READY && claims[other]==1 &&
        tasks[other].queue_membership==membership_for_class(tasks[other].task_class) &&
        tasks[other].runqueue_slot==DEST && !published(other) && !g_wake_cells[other].generation &&
        !__atomic_load_n(&tasks[other].registry_busy,__ATOMIC_ACQUIRE) &&
        task_registry_reference_count(&tasks[other])==expected_pins-1);
    bool pending=destination->inbox.busy==(idle ? 2u : 1u) && destination->inbox.due &&
        destination->inbox.consumed==!idle && !destination->inbox.draining &&
        destination->runqueue.enqueued==before+!idle && interrupts_reschedule_pending() &&
        destination->notification.due && !destination->notification.decided &&
        destination->current==destination->idle && !switches[DEST] &&
        g_wake_stats.delivery_pins==1 && g_wake_stats.remote_ready==!idle &&
        g_wake_stats.ready==!idle && g_wake_stats.interactive_pending==(index==INTERACTIVE) &&
        destination->interactive_arrivals==(index==INTERACTIVE) &&
        g_interactive_available==(index==NORMAL) && !host_if &&
        !g_lock_graph.count[DEST] && !preempt_count();
    if (!uncontended) {
        __atomic_store_n(&resume,1,__ATOMIC_RELEASE);
        CHECK(!pthread_join(peer,NULL),"finish_identity_reader");
    }
    CHECK(!waited,"drain_cannot_wait_for_admission");
    CHECK(!lost_bit,"admission_precedes_bit_claim");
    CHECK(!early_pin && delivered,"delivery_retains_then_returns_exactly_one_pin");
    CHECK(attempts==2 && visits[0]==index && visits[1]==(idle ? index : other) &&
          collisions==(uncontended ? 0u : idle ? 2u : 1u),"one_exchange_per_visited_lane");
    CHECK(!subject->registry_busy && !g_task_observation_cut.busy,"reader_releases_all_protection");
    if (!uncontended) {
        CHECK(paused && gate && intact && pending,"busy_preserves_descriptor_debt_and_class");
        CHECK(subject->registry_references==1,"only_delivery_pin_remains_after_observation");
        expected_pins=1;
        attempts=0;
        consuming=true;
        irq_restore(512);
        preempt_check_resched();
        consuming=false;
        CHECK(host_if && destination->current==&tasks[INTERACTIVE] && switches[DEST]==1 &&
              destination->notification.decisions==1 && !destination->inbox.due &&
              destination->notification.decided==destination->notification.published &&
              attempts==1 && visits[0]==index,"next_deferred_check_exits_idle_without_tick");
        (void)irq_save();
    }
    unsigned total=idle ? 1u : 2u;
    CHECK(claims[index]==1 && claims[other]==!idle && !waited && !early_pin && !lost_bit &&
          destination->runqueue.enqueued==before+total &&
          !subject->registry_busy && !subject->registry_references &&
          !tasks[other].registry_references && !destination->received_ticks &&
          !destination->pending_ticks && !destination->test_accounting_ticks &&
          !preempt_count() && !g_lock_graph.count[DEST],"exact_remote_retirement_without_tick");
    completed(total);
    printf("R1 first=%u busy=%u idle=%u observation=%u released=%u\n",
           index,collisions,idle,observe,total);
}

/* An observer waiting while pinned cannot be the only consumer needed
 * to wake the sleeping subject of its own rendezvous. */
static void *normal_dispatch(void *unused)
{
    (void)unused;
    bind(1);
    schedule_voluntary();
    unbind();
    return NULL;
}

static void pinned_observer(task_t *task)
{
    prepare(task);
    target();
    preempt_disable();
    pthread_t peer;
    CHECK(!pthread_create(&peer,NULL,sender,task),"wake_to_pinned_observer");
    CHECK(!pthread_join(peer,NULL),"sender_independent_of_observer");
    scheduler_reschedule_irq_receive();
    scheduler_preempt_reschedule_irq(INT_VECTOR_RESCHEDULE,512);
    CHECK(task->state==TASK_BLOCKED && task->wake_intent.destination_slot==DEST &&
          task->wake_intent.stage==TASK_WAKE_INTENT_REMOTE && task->registry_references==1 &&
          destination->inbox.due && remote_wake_pending(&destination->inbox) &&
          !destination->inbox.consumed && interrupts_reschedule_pending(),
          "observer_pin_delays_subject_admission");
    if (task==&tasks[INTERACTIVE]) {
        CHECK(!pthread_create(&peer,NULL,normal_dispatch,NULL) &&
              !pthread_join(peer,NULL),"real_peer_dispatch_under_pressure");
        CHECK(g_wake_stats.interactive_pending==1 && tasks[NORMAL].state==TASK_READY &&
              g_scheduler_cpus[1].current==g_scheduler_cpus[1].idle && !switches[1],
              "pending_supervisor_prevents_normal_dispatch");
    }
    irq_restore(512);
    preempt_enable();
    (void)irq_save();
    CHECK(destination->current==task && !destination->received_ticks &&
          !destination->test_accounting_ticks,"observer_release_consumes_without_clockevent");
    if (task==&tasks[INTERACTIVE]) {
        CHECK(!pthread_create(&peer,NULL,normal_dispatch,NULL) &&
              !pthread_join(peer,NULL),"real_peer_dispatch_after_pressure");
        CHECK(!g_wake_stats.interactive_pending && switches[1]==1 &&
              g_scheduler_cpus[1].current==&tasks[NORMAL],"normal_dispatch_after_supervisor_resumes");
    }
    completed(1);
}

static void idle_busy(bool transient)
{
    task_t *task=&tasks[NORMAL];
    prepare(task);
    send_task(task);
    target();
    CHECK(scheduler_preempt_watch(scheduler_task_identity(destination->idle)),
          "watch_physical_idle_switch");
    pthread_t peer;
    if (transient) pause_at=8;
    CHECK(!pthread_create(&peer,NULL,hold_subject,NULL),"hold_remote_waiter");
    wait_flag(&reached);
    scheduler_reschedule_irq_receive();
    scheduler_preempt_reschedule_irq(INT_VECTOR_RESCHEDULE,512);
    CHECK(destination->inbox.busy==(transient ? 1u : 2u),
          "idle_recheck_stays_inside_try_budget");
    if (transient) {
        CHECK(__atomic_load_n(&second_done,__ATOMIC_ACQUIRE) &&
              destination->current==task && task->test_drain_received==1,
              "idle_recheck_publishes_after_transient_contention");
    } else {
        CHECK(destination->current==destination->idle &&
              destination->inbox.due && interrupts_reschedule_pending() &&
              task->registry_references==1 && task->state==TASK_BLOCKED &&
              destination->notification.due==1 && !destination->notification.decided,
              "idle_cannot_retire_busy_delivery");
        __atomic_store_n(&resume,1,__ATOMIC_RELEASE);
    }
    CHECK(!pthread_join(peer,NULL),"release_remote_waiter");
    if (!transient) {
        irq_restore(512);
        preempt_check_resched();
        (void)irq_save();
    }
    scheduler_preempt_event_t event;
    CHECK(scheduler_preempt_watch_result(&event,true) && event.reason==(transient ? 4u : 3u) &&
          event.next_task==task->id && event.next_lifecycle==task->lifecycle_generation &&
          destination->current==task && task->test_drain_decision==1 &&
          task->test_drain_received==1 && destination->notification.decided==1 &&
          !destination->received_ticks && !destination->test_accounting_ticks,
          "idle_preemption_retains_actual_entry_and_delivery");
    completed(1);
}

/* A real peer previews the destination after READY, before local selection.
 * Stop only at an acquired destination Q, then measure the real IRQ result. */
static void *preview_peer(void *unused)
{
    (void)unused;
    bind(1);
    irq_flags_t flags=irq_save();
    wait_flag(&reached);
    uint32_t budget=3u*g_scheduler_online_count+1u;
    scheduler_dispatch_t dispatch={0};
    CHECK(scheduler_select_dispatch(1,false,false,&budget,&dispatch),"peer_preview_completed");
    CHECK(dispatch.next==(tasks[NORMAL].test_cpu_plus_one ? g_scheduler_cpus[1].idle : &tasks[NORMAL]),
          "peer_only_selects_eligible_worker");
    scheduler_dispatch_abort(&dispatch);
    __atomic_store_n(&second_done,1,__ATOMIC_RELEASE);
    irq_restore(flags);
    unbind();
    return NULL;
}

static void *hold_coordination(void *unused)
{
    (void)unused;
    bind(3);
    irq_flags_t flags=irq_save();
    wait_flag(&reached);
    scheduler_coordination_lock();
    __atomic_store_n(&second_done,1,__ATOMIC_RELEASE);
    wait_flag(&resume);
    scheduler_coordination_unlock();
    if (pause_at==12) send_task(&tasks[INTERACTIVE]);
    __atomic_store_n(&sender_finished,1,__ATOMIC_RELEASE);
    irq_restore(flags);
    unbind();
    return NULL;
}

/* One real S owner enters after the local drain. A transient owner
 * leaves only after all partial guards are gone. A third case admits an
 * INTERACTIVE before the new preview can commit a NORMAL. */
static void coordination_race(unsigned scenario)
{
    task_t *task=&tasks[NORMAL];
    prepare(task);
    if (scenario==12) prepare(&tasks[INTERACTIVE]);
    task->test_cpu_plus_one=DEST+1;
    send_task(task);
    target();
    CHECK(scheduler_preempt_watch(scheduler_task_identity(destination->idle)),"watch_after_delivery");
    pause_at=scenario;
    pthread_t peer;
    CHECK(!pthread_create(&peer,NULL,hold_coordination,NULL),"hold_coordinator");
    scheduler_reschedule_irq_receive();
    scheduler_preempt_reschedule_irq(INT_VECTOR_RESCHEDULE,512);
    CHECK(local_rechecks==1 && local_previews==2 && !consuming && !host_if &&
          !preempt_count() && !g_lock_graph.count[DEST] && !destination->test_queue_try_misses &&
          !destination->test_state_try_misses && destination->inbox.consumed==1,
          "revalidate_one_local_head_after_admission_collision");
    if (scenario!=11) {
        CHECK(destination->current==destination->idle && task->state==TASK_READY &&
              !task->registry_references && destination->notification.due &&
              !destination->notification.decided && interrupts_reschedule_pending(),
              "no_normal_commit_after_new_demand_or_persistent_contention");
    }
    __atomic_store_n(&resume,1,__ATOMIC_RELEASE);
    CHECK(!pthread_join(peer,NULL),"finish_coordinator");
    pause_at=0;
    if (scenario==10) schedule_voluntary();
    if (scenario==12) {
        CHECK(g_wake_stats.interactive_pending==1 && remote_wake_pending(&destination->inbox),
              "new_delivery_is_independent");
        scheduler_reschedule_irq_receive();
        scheduler_preempt_reschedule_irq(INT_VECTOR_RESCHEDULE,512);
        task=&tasks[INTERACTIVE];
    }
    scheduler_preempt_event_t event={0};
    bool reported=scheduler_preempt_watch_result(&event,true);
    CHECK(reported==(scenario!=10) && (!reported || (event.reason==4 && event.next_task==task->id)) &&
          destination->current==task && destination->notification.decided==(scenario==12?2u:1u) &&
          !destination->received_ticks && !destination->test_accounting_ticks &&
          destination->handoff.started_count==1 && destination->handoff.finished_count==1,
          "only_an_actual_irq_switch_earns_preemption_credit");
    completed(scenario==12?2:1);
}

static void preview_race(bool bound)
{
    task_t *task=&tasks[NORMAL];
    prepare(task);
    task->test_cpu_plus_one=bound ? DEST+1 : 0;
    send_task(task);
    target();
    CHECK(scheduler_preempt_watch(scheduler_task_identity(destination->idle)),"watch_preview_race");
    pause_at=9;
    pthread_t peer;
    CHECK(!pthread_create(&peer,NULL,preview_peer,NULL),"start_preview_peer");
    scheduler_reschedule_irq_receive();
    scheduler_preempt_reschedule_irq(INT_VECTOR_RESCHEDULE,512);
    bool missed=probe_entered!=0;
    CHECK(missed!=bound,"remote_preview_matches_actual_eligibility");
    if (missed) {
        CHECK(destination->current==destination->idle && destination->test_queue_try_misses==1 &&
              destination->notification.due && !destination->notification.decided &&
              interrupts_reschedule_pending() && task->state==TASK_READY &&
              destination->inbox.consumed==1,"contended_preview_retains_decision");
    }
    __atomic_store_n(&resume,1,__ATOMIC_RELEASE);
    CHECK(!pthread_join(peer,NULL),"finish_preview_peer");
    if (missed) schedule_voluntary();
    scheduler_preempt_event_t event={0};
    bool reported=scheduler_preempt_watch_result(&event,true);
    fprintf(stderr,"bound=%u probe=%u qmiss=%llu reported=%u reason=%u consumed=%llu ticks=%llu\n",
        bound,probe_entered,(unsigned long long)destination->test_queue_try_misses,reported,event.reason,
        (unsigned long long)destination->inbox.consumed,(unsigned long long)destination->received_ticks);
    CHECK(reported==!missed && (missed || (event.reason==4u && event.next_task==task->id &&
          event.next_lifecycle==task->lifecycle_generation)) &&
          destination->current==task && task->test_drain_decision==1 &&
          task->test_drain_received==1 && destination->notification.decided==1 &&
          !destination->received_ticks && !destination->test_accounting_ticks,
          "preview_preserves_physical_causality");
    completed(1);
}

static void make_extra(unsigned i)
{
    task_t *task=&extra[i];
    irq_flags_t flags=irq_save();
    list_init(&task->list);list_init(&task->registry_list);
    task->task_class=TASK_CLASS_NORMAL;
    task->current_cpu_slot=TASK_CPU_SLOT_NONE;
    task->stack_owner=(stack_handle_t){1,STACK_CPU_SLOTS+HOST_TASKS+i};
    task_registry_guard_t guard=scheduler_registry_enter();
    CHECK(task_registry_identify(&guard,task)==TASK_REGISTRY_OK,"extra_identity");
    scheduler_registry_leave(&guard);
    OK(task_state_init(task));
    scheduler_task_transaction_t tr=private_domain(task,0);
    guard=scheduler_registry_enter();
    CHECK(task_registry_publish(&guard,task)==TASK_REGISTRY_OK,"extra_publication");
    scheduler_registry_leave(&guard);scheduler_task_leave(&tr);
    irq_restore(flags);
    prepare(task);
}

static void preview_mixed(void)
{
    task_t *first=&tasks[NORMAL];
    prepare(first);
    first->test_cpu_plus_one=DEST+1;
    make_extra(0);
    send_task(first);
    host_drain(DEST);
    send_task(&extra[0]);
    host_drain(DEST);
    unbind();
    bind(1);
    (void)irq_save();
    uint32_t remaining=3u*g_scheduler_online_count+1u;
    scheduler_dispatch_t selected={0};
    CHECK(scheduler_select_dispatch(1,false,false,&remaining,&selected) &&
          selected.source==&destination->runqueue && selected.next==&extra[0],
          "mixed_queue_retains_unbound_member");
    scheduler_dispatch_abort(&selected);
    completed(2);
}

static void budget(void)
{
    prepare(&tasks[NORMAL]);
    send_task(&tasks[NORMAL]);
    for (unsigned i=0;i<REMOTE_WAKE_BUDGET;++i) {
        make_extra(i);
        send_task(&extra[i]);
    }
    target();
    scheduler_reschedule_irq_receive();
    drain();
    CHECK(destination->inbox.consumed==REMOTE_WAKE_BUDGET && destination->inbox.budget_exits==1 &&
          destination->inbox.due && remote_wake_pending(&destination->inbox) &&
          g_wake_stats.delivery_pins==1,"finite_budget_preserves_unfinished_work");
    drain();
    completed(REMOTE_WAKE_BUDGET+1u);
}

static void lifecycle(void)
{
    task_t *task=&tasks[INTERACTIVE];
    task->flags|=TASK_FLAG_KILLABLE;
    prepare(task);
    send_task(task);
    task_snapshot_t row;
    CHECK(scheduler_snapshot_task_by_handle(scheduler_task_identity(task),&row) &&
        row.transition==TASK_TRANSITION_WAKE && row.wake_intent.stage==TASK_WAKE_INTENT_REMOTE &&
        !row.on_cpu && row.deferred_ready && row.state==TASK_BLOCKED &&
        row.queue_membership==TASK_QUEUE_NONE,"typed_pending_remote_snapshot");
    CHECK(scheduler_request_kill(task->id)==TASK_KILL_ACCEPTED && task->kill_pending &&
          task->wake_reason==TASK_WAKE_SIGNAL && g_wake_stats.ready==0,
          "cooperative_kill_preserves_accepted_wake");
    CHECK(scheduler_wake_task_by_identity(task->id,task->lifecycle_generation,task->wait_generation,
        TASK_WAKE_TIMEOUT)==SCHED_WAKE_NO_MATCH && task->wake_count==1,"one_winner_only");
    task_wake_intent_t copy=task->wake_intent;
    ++copy.wait_generation;
    CHECK(!scheduler_wake_matches(task,&copy),"consumer_checks_wait_generation");
    copy=task->wake_intent;
    ++copy.owner.lifecycle_generation;
    CHECK(!scheduler_wake_matches(task,&copy),"consumer_checks_lifecycle");
    copy=task->wake_intent;
    CHECK(!remote_wake_claim(&destination->inbox,g_wake_cells,copy.cell,copy.cell_generation+1) &&
          !remote_wake_release(&g_wake_cells[copy.cell],copy.cell_generation+1),
          "stale_token_cannot_drop_live_reference");
    host_drain(DEST);
    prepare(task);
    send_task(task);
    CHECK(!remote_wake_claim(&destination->inbox,g_wake_cells,copy.cell,copy.cell_generation) &&
          !remote_wake_release(&g_wake_cells[copy.cell],copy.cell_generation) &&
          task->registry_references==1,"cell_reuse_rejects_old_generation");
    host_drain(DEST);
    completed(2);
}

static void capacity(void)
{
    task_t *task=&tasks[INTERACTIVE];
    prepare(task);
    task->stack_owner.slot=STACK_REGION_SLOTS-1;
    for (unsigned i=0;i<STACK_TASK_SLOTS-1;++i)
        CHECK(remote_wake_reserve(&g_wake_cells[i],UINT64_MAX-i),"reserve_every_other_lane");
    scheduler_task_transaction_t tr=scheduler_wake_enter(task,false);
    uint64_t saved=task->registry_ref_acquires;
    task->registry_ref_acquires=UINT64_MAX;
    CHECK(scheduler_wake_task_locked(task,task->lifecycle_generation,task->wait_generation,
          TASK_WAKE_SIGNAL,&tr.notice)==SCHED_WAKE_REFUSED && !task->wake_count &&
          task->wait_active && !task->wake_reason && !task->registry_references &&
          !g_wake_cells[STACK_TASK_SLOTS-1].generation,"reservation_rollback_precedes_winner");
    task->registry_ref_acquires=saved;
    scheduler_task_leave(&tr);
    send_task(task);
    CHECK(!remote_wake_reserve(&g_wake_cells[STACK_TASK_SLOTS-1],91),"no_double_reservation");
    for (unsigned i=0;i<STACK_TASK_SLOTS-1;++i)
        CHECK(remote_wake_release(&g_wake_cells[i],UINT64_MAX-i),"release_other_lanes");
    host_drain(DEST);
    completed(1);
}

int main(int argc,char **argv)
{
    CHECK(argc==2,"one_remote_case");
    mode=argv[1];
    initialize();
    destination=&g_scheduler_cpus[DEST];
    if (!strcmp(mode,"independence")) independence();
    else if (!strcmp(mode,"reservation")) interleave(1);
    else if (!strcmp(mode,"payload")) interleave(2);
    else if (!strcmp(mode,"published")) interleave(3);
    else if (!strcmp(mode,"serial")) interleave(7);
    else if (!strcmp(mode,"detach")) last_item(4);
    else if (!strcmp(mode,"last")) last_item(5);
    else if (!strcmp(mode,"recheck")) last_item(6);
    else if (!strcmp(mode,"busy")) busy_head();
    else if (!strcmp(mode,"gate-normal")) admission_case(NORMAL,false,false,false);
    else if (!strcmp(mode,"gate-interactive")) admission_case(INTERACTIVE,false,false,false);
    else if (!strcmp(mode,"gate-idle")) admission_case(INTERACTIVE,true,false,false);
    else if (!strcmp(mode,"gate-observation")) admission_case(NORMAL,false,true,false);
    else if (!strcmp(mode,"gate-free")) admission_case(NORMAL,false,false,true);
    else if (!strcmp(mode,"pinned-observer")) pinned_observer(&tasks[INTERACTIVE]);
    else if (!strcmp(mode,"pinned-peer")) pinned_observer(&tasks[NORMAL]);
    else if (!strcmp(mode,"idle-busy")) idle_busy(false);
    else if (!strcmp(mode,"idle-recheck")) idle_busy(true);
    else if (!strcmp(mode,"coordination")) coordination_race(10);
    else if (!strcmp(mode,"coordination-recheck")) coordination_race(11);
    else if (!strcmp(mode,"coordination-promotion")) coordination_race(12);
    else if (!strcmp(mode,"preview-bound")) preview_race(true);
    else if (!strcmp(mode,"preview-free")) preview_race(false);
    else if (!strcmp(mode,"preview-mixed")) preview_mixed();
    else if (!strcmp(mode,"budget")) budget();
    else if (!strcmp(mode,"lifecycle")) lifecycle();
    else if (!strcmp(mode,"capacity")) capacity();
    else CHECK(false,"known_remote_wake_case");
    balance();unbind();
    printf("REMOTE_WAKE_HOST PASS case=%s guest_boots=0\n",mode);
    return 0;
}
