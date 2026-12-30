/* Use the actual scheduler and transport through the hosted GS, IF, physical
 * switch, clock and LAPIC boundaries. The only additional substitutes are
 * stack storage and the entry trampoline, which a hosted switch never runs. */
#define HOBBYOS_REMOTE_WAKE_HOST_TEST 1
#define main inherited_queue_main
#include "per-cpu-runqueue-scheduler-host.c"
#undef main

static uint8_t pool[12][HOBBYOS_KERNEL_STACK_SIZE] __attribute__((aligned(4096)));
static unsigned allocated;
static unsigned pause_point;
static uint32_t stopped, proceed, observed;
static pthread_barrier_t together;
static _Thread_local bool producer_thread;

bool kernel_stack_acquire(stack_handle_t *owner,void **base)
{
    CHECK(!preempt_count() && allocated<12,"unprotected_stack_mapping");
    *owner=(stack_handle_t){1,STACK_CPU_SLOTS+HOST_TASKS+allocated};
    *base=pool[allocated++];
    return true;
}
bool kernel_stack_bind_task(stack_handle_t owner,uint64_t id,uint64_t life,const char *name)
{ (void)owner;return id && life && name; }
bool kernel_stack_publish(stack_handle_t owner) { (void)owner;return true; }
void kernel_stack_discard(stack_handle_t owner) { (void)owner;abort(); }
void thread_wrapper(void) { abort(); }
const SmpCpuInfo *smp_cpu_by_slot_const(cpu_slot_t slot)
{ return slot<g_cpu_count ? &g_cpus[slot] : NULL; }

static void stop_here(void)
{
    __atomic_store_n(&stopped,1,__ATOMIC_RELEASE);
    wait_flag(&proceed);
}
void remote_wake_host_ticket(uintptr_t lock)
{
    if (!producer_thread) return;
    for (unsigned i=0;i<HOST_CPUS;++i)
        CHECK(i==cpu_local_slot_raw() || lock!=(uintptr_t)&g_scheduler_cpus[i].runqueue.lock,
              "sender_does_not_join_a_remote_ticket");
}
void remote_wake_host_serial(uint64_t serial)
{
    if (producer_thread && serial && pause_point==7) stop_here();
}
void remote_wake_host_boundary(unsigned point,uint32_t index)
{
    if (producer_thread && index==INTERACTIVE && point==pause_point) stop_here();
}

static void on(unsigned slot)
{
    CHECK(host_if,"host_return_preserves_if");
    unbind();bind(slot);
}

static void entry(void *unused) { (void)unused;abort(); }
static task_handle_t create_task(int cls)
{
    task_handle_t task;
    CHECK(thread_create_with_class_handle(entry,NULL,cls,&task),"actual_creation");
    return task;
}

static void occupy(unsigned slot)
{
    on(slot);
    task_handle_t task=create_task(TASK_CLASS_INTERACTIVE);
    schedule_voluntary();
    CHECK(g_scheduler_cpus[slot].current->id==task.id &&
          g_scheduler_cpus[slot].resident_interactive,"real_interactive_resident");
    irq_flags_t flags=irq_save();
    (void)interrupts_consume_reschedule();
    irq_restore(flags);
}

static void prepare_subject(task_t *t,unsigned last)
{
    scheduler_task_transaction_t tr=scheduler_task_enter_coordinated(t);
    if (t->queue_membership!=TASK_QUEUE_NONE) CHECK(queue_detach_locked(t),"private_subject_detached");
    t->state=TASK_BLOCKED;
    t->task_class=TASK_CLASS_INTERACTIVE;
    t->quantum=t->quantum_default=INTERACTIVE_QUANTUM;
    t->wait_active=1;
    t->wait_kind=TASK_WAIT_GENERIC;
    t->wait_generation=7;
    t->last_cpu_slot=last;
    t->schedule_count=1;
    scheduler_task_leave(&tr);
}

static void publish_subject(task_t *t)
{
    producer_thread=true;
    CHECK(scheduler_wake_task_by_identity(t->id,t->lifecycle_generation,7,TASK_WAKE_SIGNAL)
          ==SCHED_WAKE_WON,"one_live_winner");
    producer_thread=false;
}

static void receive(unsigned slot)
{
    on(slot);
    irq_flags_t flags=irq_save();
    areas[slot].preempt_active=1;
    scheduler_reschedule_irq_receive();
    scheduler_preempt_reschedule_irq(INT_VECTOR_RESCHEDULE,512);
    areas[slot].preempt_active=0;
    irq_restore(flags);
}

static void quiet(void)
{
    CHECK(!g_interactive_assigned && !g_wake_stats.interactive_pending &&
          !g_wake_stats.delivery_pins,"no_unretired_assignment_or_delivery");
    for (unsigned slot=0;slot<g_cpu_count;++slot) {
        scheduler_cpu_state_t *cpu=&g_scheduler_cpus[slot];
        CHECK(!cpu->interactive_arrivals && !cpu->interactive_assignment &&
              !cpu->received_ticks && !cpu->pending_ticks && !cpu->charged_ticks &&
              !cpu->test_accounting_ticks,"per_slot_conservation_and_no_timer_charge");
    }
}

static void creation(void)
{
    occupy(1);
    task_handle_t task=create_task(TASK_CLASS_INTERACTIVE);
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[0];
    CHECK(g_interactive_available==1 && scheduler_class_due(cpu) &&
          !cpu->inbox.published,"creation_has_distinct_class_debt");
    CHECK(host_ipi_submissions[0]==1 && !host_ipi_submissions[2] &&
          !host_ipi_submissions[3],"targeted_edge_without_broadcast");
    task_snapshot_t row;
    CHECK(scheduler_snapshot_task_by_handle(task,&row) && row.state==TASK_READY &&
          !row.on_cpu && row.queue_membership==TASK_QUEUE_RUNQ_INTERACTIVE,
          "creation_snapshot_before_service");
    receive(0);
    CHECK(cpu->current->id==task.id && cpu->current->quantum==INTERACTIVE_QUANTUM &&
          !g_interactive_available && !scheduler_class_due(cpu) &&
          cpu->notification.received==1 && cpu->notification.decided==1,
          "normal_continuation_must_revalidate");
    CHECK(scheduler_snapshot_task_by_handle(task,&row) && row.on_cpu &&
          row.state==TASK_RUNNING && row.queue_membership==TASK_QUEUE_NONE,
          "snapshot_after_cross_queue_service");
}

static void *sender_thread(void *arg)
{
    task_t *task=arg;
    bind(task==&tasks[INTERACTIVE] ? 0 : 1);
    if (!strcmp(mode,"simultaneous")) pthread_barrier_wait(&together);
    publish_subject(task);
    unbind();
    return NULL;
}

static void split(void)
{
    occupy(0);occupy(1);
    prepare_subject(&tasks[INTERACTIVE],1);
    prepare_subject(&tasks[NORMAL],1);
    on(2);
    irq_flags_t flags=irq_save();
    scheduler_runqueue_guard_t held;
    CHECK(scheduler_runqueue_enter(&g_scheduler_cpus[2].runqueue,false,&held)==SCHED_RUNQ_OK,
          "third_cpu_holds_its_actual_queue");
    CHECK(!pthread_barrier_init(&together,NULL,2),"concurrent_start");
    pthread_t a,b;
    CHECK(!pthread_create(&a,NULL,sender_thread,&tasks[INTERACTIVE]) &&
          !pthread_create(&b,NULL,sender_thread,&tasks[NORMAL]),"launch_two_senders");
    CHECK(!pthread_join(a,NULL) && !pthread_join(b,NULL),"both_finish_before_queue_release");
    pthread_barrier_destroy(&together);
    unsigned x=tasks[INTERACTIVE].wake_intent.destination_slot;
    unsigned y=tasks[NORMAL].wake_intent.destination_slot;
    CHECK((x==2 && y==3) || (x==3 && y==2),"simultaneous_winners_cover_both_free_slots");
    CHECK(g_wake_stats.interactive_pending==2 && g_wake_stats.delivery_pins==2 &&
          g_scheduler_cpus[x].interactive_arrivals==1 && g_scheduler_cpus[y].interactive_arrivals==1 &&
          host_ipi_submissions[x]==1 && host_ipi_submissions[y]==1,"distinct_arrival_ownership");
    CHECK(scheduler_runqueue_leave(&held)==SCHED_RUNQ_OK,"release_third_queue");
    irq_restore(flags);
    receive(y);receive(x);
    CHECK(g_scheduler_cpus[x].current==&tasks[INTERACTIVE] && g_scheduler_cpus[y].current==&tasks[NORMAL] &&
          g_wake_stats.remote_ready==2 && !g_interactive_available,"two_different_physical_assignments");
}

static void stale(unsigned boundary)
{
    occupy(0);occupy(1);
    task_t *subject=&tasks[INTERACTIVE];
    prepare_subject(subject,1);
    on(2);
    scheduler_cpu_state_t *dest=&g_scheduler_cpus[2];
    pause_point=boundary;
    pthread_t peer;
    CHECK(!pthread_create(&peer,NULL,sender_thread,subject),"start_delayed_publisher");
    wait_flag(&stopped);
    CHECK(subject->wake_intent.destination_slot==2 && subject->registry_references==1 &&
          dest->interactive_arrivals==1 && !g_interactive_available,"third_slot_selected_and_pinned");
    task_wake_intent_t before=subject->wake_intent;
    /* The target admits a different arrival before this ICR. A voluntary
     * drain is deliberately unavailable at a nonblocking IRQ decision. */
    task_handle_t different=create_task(TASK_CLASS_INTERACTIVE);
    irq_flags_t flags=irq_save();
    CHECK(schedule_impl_at(1,0,false) && dest->current->id==different.id,
          "destination_changes_occupancy_before_delivery");
    irq_restore(flags);
    CHECK(!memcmp(&before,&subject->wake_intent,sizeof(before)),"immutable_chosen_descriptor");
    /* Retire the creation notice on the idle CPU before the late READY.
     * It must receive another edge for the newly uncovered demand. */
    receive(3);
    CHECK(!scheduler_class_due(&g_scheduler_cpus[3]),"earlier_decision_is_closed");
    __atomic_store_n(&proceed,1,__ATOMIC_RELEASE);
    CHECK(!pthread_join(peer,NULL),"finish_delayed_publisher");
    receive(2);
    CHECK(dest->current->id==different.id && dest->current->quantum==INTERACTIVE_QUANTUM &&
          subject->state==TASK_READY && !subject->registry_references &&
          dest->inbox.consumed==1 && g_interactive_available==1,
          "stale_delivery_preserves_occupant_quantum_and_ownership");
    CHECK(scheduler_class_due(&g_scheduler_cpus[3]) && host_ipi_submissions[3]==2,
          "stale_hint_cannot_hide_replacement_service");
    receive(3);
    CHECK(g_scheduler_cpus[3].current==subject && subject->schedule_count==2 &&
          !g_interactive_available,"stale_descriptor_completed_once");
}

static void requeue_observer(task_t *prev,task_t *next,void *state,uint64_t sequence)
{
    scheduler_cpu_state_t *cpu=state;
    CHECK(cpu->handoff.sequence==sequence && cpu->handoff.active && prev->on_cpu &&
          prev->state==TASK_RUNNING && prev->task_class==TASK_CLASS_INTERACTIVE &&
          prev->queue_membership==TASK_QUEUE_NONE && next->task_class==TASK_CLASS_NORMAL &&
          !g_interactive_available && !cpu->interactive_assignment,
          "runnable_exit_is_not_ready_before_finish");
    ++observed;
}

static void requeue(bool single)
{
    if (single) g_scheduler_online_count=g_cpu_count=1;
    occupy(0);
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[0];
    task_t *outgoing=cpu->current;
    host_switch_observer=requeue_observer;
    schedule_voluntary();
    host_switch_observer=NULL;
    CHECK(observed==1 && cpu->current==&tasks[NORMAL] && !outgoing->on_cpu &&
          outgoing->state==TASK_READY && g_interactive_available==1 &&
          scheduler_class_due(cpu) && host_ipi_submissions[0]==1,
          "finish_requeue_owes_a_new_decision");
    receive(0);
    CHECK(cpu->current==outgoing && outgoing->schedule_count==2 &&
          !scheduler_class_due(cpu) && !g_interactive_available &&
          host_ipi_submissions[0]==1,"single_finish_edge_serves_requeue");
}

static void saturated(void)
{
    for (unsigned i=0;i<HOST_CPUS;++i) occupy(i);
    task_handle_t first=create_task(TASK_CLASS_INTERACTIVE);
    task_handle_t second=create_task(TASK_CLASS_INTERACTIVE);
    for (unsigned i=0;i<HOST_CPUS;++i) {
        on(i);
        task_t *resident=g_scheduler_cpus[i].current;
        irq_flags_t flags=irq_save();
        CHECK(schedule_impl_at(0,0,false) && g_scheduler_cpus[i].current==resident &&
              resident->quantum==INTERACTIVE_QUANTUM && !host_ipi_submissions[i] &&
              !scheduler_class_due(&g_scheduler_cpus[i]),"full_occupancy_keeps_quanta_without_storm");
        irq_restore(flags);
    }
    CHECK(g_interactive_available==2,"both_fifo_members_preserved");
    on(1);
    scheduler_wait_admission_t admission;
    CHECK(scheduler_wait_admit(&admission,0),"block_admission");
    task_block_token_t token;
    irq_flags_t flags=irq_save();
    CHECK(scheduler_prepare_block(NULL,TASK_BLOCKED,TASK_WAIT_GENERIC,0,&token,&admission),
          "block_returns_capacity");
    CHECK(scheduler_begin_wait_selection(&token)==1 && schedule_impl_at(1,0,true) &&
          g_scheduler_cpus[1].current->id==first.id && g_interactive_available==1,
          "returning_capacity_serves_first_without_new_wake");
    irq_restore(flags);
    schedule_voluntary();
    CHECK(g_scheduler_cpus[1].current->id==second.id && g_interactive_available==1,
          "second_precedes_requeued_first");
}

static void guarded(void)
{
    occupy(1);
    task_handle_t task=create_task(TASK_CLASS_INTERACTIVE);
    on(0);
    pthread_t peer;
    CHECK(!pthread_create(&peer,NULL,holder,&tasks[RUNNER]),"hold_outgoing_state");
    wait_flag(&ready);
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[0];
    irq_flags_t flags=irq_save();
    areas[0].preempt_active=1;
    preempt_disable();
    scheduler_reschedule_irq_receive();
    scheduler_preempt_reschedule_irq(INT_VECTOR_RESCHEDULE,512);
    CHECK(cpu->current==&tasks[RUNNER] && cpu->notification.deferred==1 &&
          scheduler_class_due(cpu) && interrupts_reschedule_pending(),"ineligible_boundary_retains_service");
    preempt_enable_no_resched();
    scheduler_preempt_deferred();
    CHECK(cpu->current==&tasks[RUNNER] && cpu->deferred_misses==1 &&
          !preempt_count() && scheduler_class_due(cpu) && interrupts_reschedule_pending() &&
          !cpu->notification.decided,"busy_decision_cannot_acknowledge");
    __atomic_store_n(&release_holder,1,__ATOMIC_RELEASE);
    CHECK(!pthread_join(peer,NULL),"join_state_holder");
    scheduler_preempt_deferred();
    CHECK(cpu->current->id==task.id && !scheduler_class_due(cpu) &&
          cpu->notification.decided==1 && host_ipi_submissions[0]==1,"retry_services_same_request");
    areas[0].preempt_active=0;
    irq_restore(flags);
}

static void coalesced(void)
{
    occupy(1);
    task_t *subject=&tasks[INTERACTIVE];
    prepare_subject(subject,0);
    scheduler_task_transaction_t tr=scheduler_task_enter_coordinated(subject);
    subject->task_class=TASK_CLASS_NORMAL;
    subject->quantum=subject->quantum_default=DEFAULT_QUANTUM;
    scheduler_task_leave(&tr);
    publish_subject(subject);
    task_handle_t task=create_task(TASK_CLASS_INTERACTIVE);
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[0];
    CHECK(cpu->notification.coalesced==1 && host_ipi_submissions[0]==1 &&
          scheduler_class_due(cpu) && cpu->inbox.published==1,
          "one_latch_covers_delivery_and_class");
    receive(0);
    CHECK(cpu->current->id==task.id && !scheduler_class_due(cpu) &&
          cpu->notification.decided==2 && subject->state==TASK_READY &&
          subject->queue_membership==TASK_QUEUE_RUNQ_NORMAL && cpu->inbox.consumed==1,
          "coalescing_preserves_both_obligations");
}

static void assignment_observer(task_t *prev,task_t *next,void *state,uint64_t sequence)
{
    scheduler_cpu_state_t *cpu=state;
    if (cpu->slot!=1) return;
    CHECK(cpu->handoff.sequence==sequence && prev->on_cpu && !next->on_cpu &&
          next->task_class==TASK_CLASS_INTERACTIVE && cpu->interactive_assignment &&
          g_interactive_assigned==1 && !g_interactive_available,
          "one_irreversible_assignment_consumes_exactly_one_ready");
    stop_here();
}

static void *admit_peer(void *unused)
{
    (void)unused;
    bind(0);
    wait_flag(&stopped);
    schedule_voluntary();
    CHECK(g_scheduler_cpus[0].current==&tasks[NORMAL] && !g_interactive_available,
          "assigned_subject_does_not_exclude_another_normal");
    publish_subject(&tasks[INTERACTIVE]);
    CHECK(tasks[INTERACTIVE].state==TASK_READY && g_interactive_available==1 &&
          scheduler_class_due(&g_scheduler_cpus[0]) && !g_wake_stats.delivery_pins,
          "committed_target_is_no_longer_capacity");
    __atomic_store_n(&proceed,1,__ATOMIC_RELEASE);
    unbind();
    return NULL;
}

static void assignment(void)
{
    prepare_subject(&tasks[INTERACTIVE],1);
    on(1);
    task_handle_t first=create_task(TASK_CLASS_INTERACTIVE);
    pthread_t peer;
    CHECK(!pthread_create(&peer,NULL,admit_peer,NULL),"concurrent_admission");
    host_switch_observer=assignment_observer;
    schedule_voluntary();
    CHECK(!pthread_join(peer,NULL),"join_concurrent_admission");
    host_switch_observer=NULL;
    CHECK(g_scheduler_cpus[1].current->id==first.id && !g_interactive_assigned &&
          g_interactive_available==1,"new_availability_not_subtracted_twice");
    on(0);
    irq_flags_t flags=irq_save();
    scheduler_preempt_deferred();
    irq_restore(flags);
    CHECK(g_scheduler_cpus[0].current==&tasks[INTERACTIVE],"local_request_after_assignment");
}

int main(int argc,char **argv)
{
    CHECK(argc==2,"scenario_name");
    mode=argv[1];
    initialize();
    if (!strcmp(mode,"creation")) creation();
    else if (!strcmp(mode,"sparse")) {
        static const uint32_t ids[]={251,9,127,55};
        for (unsigned i=0;i<HOST_CPUS;i++)
            areas[i].apic_id=g_cpus[i].apic_id=g_scheduler_cpus[i].apic_id=ids[i];
        creation();
    }
    else if (!strcmp(mode,"simultaneous")) split();
    else if (!strcmp(mode,"reserved")) stale(1);
    else if (!strcmp(mode,"published")) stale(3);
    else if (!strcmp(mode,"serial")) stale(7);
    else if (!strcmp(mode,"coalesced")) coalesced();
    else if (!strcmp(mode,"guarded")) guarded();
    else if (!strcmp(mode,"saturated")) saturated();
    else if (!strcmp(mode,"assignment")) assignment();
    else if (!strcmp(mode,"requeue")) requeue(false);
    else if (!strcmp(mode,"single")) requeue(true);
    else if (!strcmp(mode,"admission")) fast_priority();
    else if (!strcmp(mode,"reservation")) reserved_priority();
    else CHECK(false,"known_scenario");
    quiet();balance();unbind();
    printf("GLOBAL_CLASS_HOST PASS case=%s guest_boots=0\n",mode);
    return 0;
}
