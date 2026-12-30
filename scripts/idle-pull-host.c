/* GS threads run the production selector, transports and physical finish.
 * The host substitutes IF delivery, HLT, clock, storage and stack transfer.
 * Stops model the order of real writers, never an invented queue result. */
#define HOBBYOS_IDLE_PULL_HOST_TEST 1
#define HOBBYOS_REMOTE_WAKE_HOST_TEST 1
static _Thread_local unsigned host_irq_depth, host_in_epilogue;
static void idle_pull_host_resume(_Bool);
static void idle_pull_host_return(void);
#define main inherited_runqueue_main
#include "per-cpu-runqueue-scheduler-host.c"
#undef main

enum { TARGET=2 };
static uint8_t storage[8][HOBBYOS_KERNEL_STACK_SIZE] __attribute__((aligned(4096)));
static unsigned allocated;
static _Thread_local unsigned sleeps, returns, hints, idle_hooks;
static _Thread_local bool attempting, after_switch;
static uint32_t start_peer, peer_finished, resume_peer;
static unsigned point, at_slot;
static pthread_barrier_t race;
static task_handle_t created;
static bool scenario(const char *name) { return !strcmp(mode,name); }

bool kernel_stack_acquire(stack_handle_t *owner,void **base)
{
    CHECK(!preempt_count() && allocated<8,"unprotected_mapping");
    *owner=(stack_handle_t){1,STACK_CPU_SLOTS+HOST_TASKS+allocated};
    *base=storage[allocated++];
    return true;
}
bool kernel_stack_bind_task(stack_handle_t owner,uint64_t id,uint64_t life,const char *name)
{ (void)owner;return id && life && name; }
bool kernel_stack_publish(stack_handle_t owner) { (void)owner;return true; }
void kernel_stack_discard(stack_handle_t owner) { (void)owner;abort(); }
void thread_wrapper(void) { abort(); }
const SmpCpuInfo *smp_cpu_by_slot_const(cpu_slot_t slot)
{ return slot<g_cpu_count ? &g_cpus[slot] : NULL; }
static void entry(void *unused) { (void)unused;abort(); }

static task_handle_t create(int cls)
{
    task_handle_t result;
    CHECK(thread_create_with_class_handle(entry,NULL,cls,&result),"real_creation");
    return result;
}

static void on(unsigned slot)
{
    CHECK(host_if,"if_enabled_between_attempts");
    unbind();bind(slot);
}
static void signal_word(uint32_t *word) { __atomic_store_n(word,1,__ATOMIC_RELEASE); }
static void rendezvous(void) { signal_word(&start_peer);wait_flag(&peer_finished); }
static void finish_thread(pthread_t peer) { CHECK(!pthread_join(peer,NULL),"join_peer"); }

void remote_wake_host_ticket(uintptr_t lock)
{
    (void)lock;
    CHECK(!attempting,"no_blocking_acquisition_before_assignment");
}

void remote_wake_host_serial(uint64_t serial)
{
    if (scenario("late-class") && serial && cpu_local_slot_raw()==1) {
        signal_word(&peer_finished);wait_flag(&resume_peer);
    }
}

void remote_wake_host_boundary(unsigned n,uint32_t slot)
{
    if (attempting && (n==11 || n==12)) {
        CHECK(!host_if && ++hints<=3*g_scheduler_online_count,"finite_shared_scan");
        if (scenario("two") && n==12 && slot==0) pthread_barrier_wait(&race);
    }
    if (attempting && n==13 && scenario("late-request")) interrupts_request_reschedule();
    if (attempting && n==point && slot==at_slot && !start_peer) rendezvous();
    if (n==3 && slot==NORMAL && (scenario("before-notice") || scenario("late-inbox"))) {
        signal_word(&peer_finished);wait_flag(&resume_peer);
    }
}

static void observe_switch(task_t *prev,task_t *next,void *state,uint64_t sequence)
{
    scheduler_cpu_state_t *cpu=state;
    CHECK(!host_if && cpu->handoff.active && cpu->handoff.sequence==sequence &&
          cpu->handoff.prev==prev && cpu->handoff.next==next && prev->on_cpu &&
          !next->on_cpu && next->state==TASK_READY && !next->reservation_sequence &&
          next->queue_membership==TASK_QUEUE_NONE && !scheduler_coordination_owned() &&
          cpu->handoff.queue_guard.queue==&cpu->runqueue,"unique_physical_assignment");
    attempting=false;
    if (scenario("assigned") && cpu->slot==1) {
        signal_word(&peer_finished);wait_flag(&resume_peer);
    }
}

static void idle_pull_host_return(void)
{
    if (!scenario("return") || after_switch) return;
    /* Return to the original idle owner through a second real decision. */
    after_switch=true;
    schedule_voluntary();
    CHECK(g_scheduler_cpus[TARGET].current==&tasks[TARGET] && switches[TARGET]==2,
          "second_finish_resumes_idle");
    interrupts_request_reschedule();
}

bool scheduler_idle_test_hold(void) { abort(); }

void scheduler_ipi_test_idle(void)
{
    CHECK(!host_if && !preempt_count(),"last_hook_if_clear");
    ++idle_hooks;
    if (scenario("final-ipi") && !start_peer) rendezvous();
}

static void idle_pull_host_resume(bool halt)
{
    CHECK(!host_if && !preempt_count() && !g_lock_graph.count[cpu_local_slot_raw()],
          "no_owner_crosses_interrupt_boundary");
    if (halt) ++sleeps;
    else ++returns;
    host_if=true;
}

static void attempt(void)
{
    CHECK(host_if,"interrupts_can_run_before_next_attempt");
    hints=0;
    attempting=true;
    scheduler_idle_wait();
    attempting=false;
    CHECK(host_if && !preempt_count() && !g_lock_graph.count[cpu_local_slot_raw()] &&
          !g_scheduler_cpus[cpu_local_slot_raw()].selection.active,
          "released_every_partial_acquisition");
}

static void park(task_t *task,unsigned last)
{
    scheduler_task_transaction_t tr=scheduler_task_enter_coordinated(task);
    if (task->queue_membership!=TASK_QUEUE_NONE)
        CHECK(queue_detach_locked(task),"withdraw_fixture");
    task->state=TASK_BLOCKED;
    task->wait_generation++;
    task->wait_active=1;
    task->wait_kind=TASK_WAIT_GENERIC;
    task->last_cpu_slot=last;
    task->schedule_count=1;
    scheduler_task_leave(&tr);
}

static void wake(task_t *task)
{
    CHECK(scheduler_wake_task_by_identity(task->id,task->lifecycle_generation,
          task->wait_generation,TASK_WAKE_SIGNAL)==SCHED_WAKE_WON,"one_real_winner");
}

static void move_ready(task_t *task,unsigned dest)
{
    task_registry_reference_t ref;
    CHECK(task_registry_get(scheduler_task_identity(task),&ref)==TASK_REGISTRY_OK,"movement_pin");
    irq_flags_t flags=irq_save();
    task_state_guard_t state;
    OK(task_state_enter(task,ref.handle,false,&state));
    scheduler_runqueue_t *from=scheduler_task_queue(task);
    scheduler_runqueue_t *to=&g_scheduler_cpus[dest].runqueue;
    scheduler_runqueue_pair_t pair;
    CHECK(scheduler_runqueue_pair_enter(from,to,false,&pair)==SCHED_RUNQ_OK,"ordered_pair");
    scheduler_observe_before_write(task);
    CHECK(scheduler_runqueue_move(from,to,task)==SCHED_RUNQ_OK,"move_actual_ready");
    CHECK(scheduler_runqueue_pair_leave(&pair)==SCHED_RUNQ_OK,"drop_pair");
    OK(task_state_leave(&state));
    CHECK(task_registry_put(&ref)==TASK_REGISTRY_OK,"movement_put");
    irq_restore(flags);
}

static void *reserve(void *unused)
{
    (void)unused;bind(1);
    task_registry_reference_t ref;
    CHECK(task_registry_get(scheduler_task_identity(&tasks[NORMAL]),&ref)==TASK_REGISTRY_OK,"reservation_pin");
    irq_flags_t f=irq_save();
    scheduler_runqueue_guard_t guard;
    scheduler_runqueue_t *q=&g_scheduler_cpus[0].runqueue;
    CHECK(scheduler_runqueue_enter(q,false,&guard)==SCHED_RUNQ_OK &&
          scheduler_runqueue_reserve(q,&ref,1,7)==SCHED_RUNQ_OK &&
          scheduler_runqueue_leave(&guard)==SCHED_RUNQ_OK,"real_reversible_reservation");
    signal_word(&ready);wait_flag(&release_holder);
    CHECK(scheduler_runqueue_enter(q,false,&guard)==SCHED_RUNQ_OK &&
          scheduler_runqueue_unreserve(q,&ref,1,7,false)==SCHED_RUNQ_OK &&
          scheduler_runqueue_leave(&guard)==SCHED_RUNQ_OK &&
          task_registry_put(&ref)==TASK_REGISTRY_OK,"reservation_cancelled_by_owner");
    irq_restore(f);unbind();return NULL;
}

static void *peer_action(void *unused)
{
    (void)unused;bind(1);
    wait_flag(&start_peer);
    if (scenario("bootstrap")) wake(&tasks[NORMAL]);
    else if (scenario("local-race")) {
        created=create(TASK_CLASS_NORMAL);
        task_registry_reference_t ref;
        CHECK(task_registry_get(created,&ref)==TASK_REGISTRY_OK,"pin_fresh_head");
        move_ready(ref.task,TARGET);
        CHECK(task_registry_put(&ref)==TASK_REGISTRY_OK,"release_fresh_head");
    } else if (scenario("move")) move_ready(&tasks[NORMAL],1);
    else if (scenario("withdraw")) schedule_voluntary();
    else if (scenario("before-notice") || scenario("late-inbox")) wake(&tasks[NORMAL]);
    else if (scenario("late-class") || scenario("promote")) created=create(TASK_CLASS_INTERACTIVE);
    else if (scenario("late-normal") || scenario("between")) created=create(TASK_CLASS_NORMAL);
    else if (scenario("assigned")) {
        created=create(TASK_CLASS_INTERACTIVE);
        schedule_voluntary();
    } else {
        irq_flags_t f=irq_save();
        scheduler_cpu_state_t *cpu=&g_scheduler_cpus[TARGET];
        reschedule_notice_t notice=reschedule_ipi_publish(&cpu->notification,1,TARGET,cpu->apic_id);
        CHECK(notice.action==RESCHEDULE_SEND &&
              reschedule_ipi_submit(&cpu->notification,notice)==LAPIC_DELIVERY_SUBMITTED,
              "hardware_edge_submitted_once");
        irq_restore(f);
    }
    signal_word(&peer_finished);unbind();return NULL;
}
static pthread_t peer_at(unsigned n,unsigned slot)
{
    point=n;at_slot=slot;
    pthread_t peer;
    CHECK(!pthread_create(&peer,NULL,peer_action,NULL),"start_peer");
    return peer;
}

static void receive_notice(void)
{
    irq_flags_t flags=irq_save();
    scheduler_reschedule_irq_receive();
    scheduler_preempt_reschedule_irq(INT_VECTOR_RESCHEDULE,512);
    irq_restore(flags);
}

static void stable(void)
{
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[TARGET];
    uint64_t gen=tasks[NORMAL].runqueue_generation;
    on(TARGET);
    irq_flags_t flags=irq_save();
    CHECK(scheduler_idle_owner()==cpu && !scheduler_idle_pending(cpu) &&
          !cpu->runqueue.normal_count && !cpu->runqueue.interactive_count &&
          tasks[NORMAL].state==TASK_READY && tasks[NORMAL].runqueue_slot==0,
          "quiet_idle_real_remote_ready");
    irq_restore(flags);
    attempt();
    CHECK(!sleeps && !idle_hooks && returns==1 && cpu->current==&tasks[NORMAL] &&
          switches[TARGET]==1 && tasks[NORMAL].schedule_count==1,
          "quiet_idle_pulls_before_halt");
    CHECK(hints==7 && !cpu->notification.received && !cpu->notification.published &&
          !cpu->received_ticks && !cpu->pending_ticks && !cpu->charged_ticks &&
          !cpu->test_accounting_ticks && tasks[NORMAL].quantum==DEFAULT_QUANTUM &&
          cpu->runqueue.moved_in==1 && g_scheduler_cpus[0].runqueue.moved_out==1 &&
          tasks[NORMAL].runqueue_generation==gen+2 && tasks[NORMAL].current_cpu_slot==TARGET,
          "ordered_movement_without_tick_or_notice");
}

static void contended(void)
{
    bool inbox=scenario("busy-inbox");
    if (inbox) { park(&tasks[NORMAL],TARGET);wake(&tasks[NORMAL]); }
    on(TARGET);
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[TARGET];
    pthread_t holder_thread;
    void *(*fn)(void *)=scenario("queue")?queue_holder:scenario("coord")?coordination_holder:
                         scenario("reservation")?reserve:holder;
    CHECK(!pthread_create(&holder_thread,NULL,fn,fn==holder?&tasks[NORMAL]:NULL),"launch_holder");
    wait_flag(&ready);
    if (inbox) {
        irq_flags_t flags=irq_save();
        scheduler_reschedule_irq_receive();
        irq_restore(flags);
    }
    for (unsigned i=0;i<2;++i) {
        attempt();
        CHECK(returns==i+1 && !sleeps && !idle_hooks && !switches[TARGET] &&
              areas[TARGET].need_resched && cpu->current==cpu->idle,
              "busy_is_not_empty_even_on_retry");
        if (scenario("reservation"))
            CHECK(tasks[NORMAL].reservation_sequence==7 && tasks[NORMAL].registry_references==1,
                  "peer_reservation_stays_live");
        if (inbox)
            CHECK(cpu->notification.due && !cpu->notification.decided && cpu->inbox.due &&
                  remote_wake_pending(&cpu->inbox) && g_wake_stats.delivery_pins==1,
                  "busy_drain_preserves_notice_and_pin");
    }
    signal_word(&release_holder);finish_thread(holder_thread);
    attempt();
    CHECK(cpu->current==&tasks[NORMAL] && !areas[TARGET].need_resched &&
          !sleeps && switches[TARGET]==1 && !tasks[NORMAL].reservation_sequence &&
          !g_wake_stats.delivery_pins && cpu->notification.decided==(unsigned)inbox,
          "resumes_after_release_once");
}

static void *second_idle(void *unused)
{
    (void)unused;bind(3);attempt();unbind();return NULL;
}

static void two(void)
{
    on(TARGET);
    CHECK(!pthread_barrier_init(&race,NULL,2),"initialize_competing_boundary");
    pthread_t other;
    CHECK(!pthread_create(&other,NULL,second_idle,NULL),"start_second_owner");
    attempt();finish_thread(other);pthread_barrier_destroy(&race);
    CHECK(switches[2]+switches[3]==1 && tasks[NORMAL].schedule_count==1 &&
          tasks[NORMAL].on_cpu && g_scheduler_cpus[tasks[NORMAL].current_cpu_slot].current==&tasks[NORMAL] &&
          g_scheduler_cpus[0].runqueue.moved_out==1 &&
          (g_scheduler_cpus[2].current==&tasks[NORMAL])!=(g_scheduler_cpus[3].current==&tasks[NORMAL]),
          "two_consumers_one_execution");
}

static void order(void)
{
    if (scenario("local")) {
        on(TARGET);
        task_handle_t first=create(TASK_CLASS_NORMAL);
        task_handle_t second=create(TASK_CLASS_NORMAL);
        attempt();
        CHECK(g_scheduler_cpus[TARGET].current->id==first.id && second.id!=first.id &&
              tasks[NORMAL].state==TASK_READY && g_scheduler_cpus[TARGET].runqueue.normal_count==1,
              "local_fifo_before_remote_normal");
    } else {
        task_handle_t first=create(TASK_CLASS_INTERACTIVE);
        task_handle_t second=create(TASK_CLASS_INTERACTIVE);
        on(TARGET);
        created=create(TASK_CLASS_NORMAL);
        attempt();
        CHECK(!sleeps && g_scheduler_cpus[TARGET].current->id==first.id && first.id!=second.id &&
              g_scheduler_cpus[TARGET].current->quantum==INTERACTIVE_QUANTUM &&
              g_scheduler_cpus[TARGET].runqueue.normal_count==1 && g_interactive_available==1,
              "remote_interactive_fifo_precedes_local_normal");
    }
}

static void previews(void)
{
    if (scenario("late-normal") || scenario("between")) park(&tasks[NORMAL],0);
    on(TARGET);
    pthread_t peer=peer_at(12,scenario("late-normal")?1:0);
    attempt();
    finish_thread(peer);
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[TARGET];
    if (scenario("withdraw")) {
        CHECK(sleeps==1 && cpu->current==cpu->idle && switches[1]==1 &&
              g_scheduler_cpus[1].current==&tasks[NORMAL] && tasks[NORMAL].schedule_count==1,
              "stale_positive_hint_is_revalidated");
    } else if (scenario("move")) {
        CHECK(!sleeps && cpu->current==&tasks[NORMAL] && tasks[NORMAL].schedule_count==1 &&
              g_scheduler_cpus[1].runqueue.moved_in==1 && g_scheduler_cpus[1].runqueue.moved_out==1,
              "candidate_revalidated_on_its_new_queue");
    } else if (scenario("local-race")) {
        CHECK(!sleeps && returns==1 && areas[TARGET].need_resched &&
              tasks[NORMAL].state==TASK_READY && !cpu->runqueue.moved_out,
              "late_local_head_refuses_stale_preview");
        attempt();
        CHECK(cpu->current->id==created.id && tasks[NORMAL].state==TASK_READY,
              "fresh_local_head_wins_retry");
    } else if (scenario("promote")) {
        CHECK(!sleeps && created.id && cpu->current->id==created.id &&
              tasks[NORMAL].state==TASK_READY && tasks[NORMAL].schedule_count==0 &&
              !g_interactive_available && hints==11,"revalidate_class_before_normal");
    } else {
        if (scenario("late-normal")) {
            CHECK(sleeps==1 && !switches[TARGET] && g_scheduler_cpus[1].runqueue.normal_count==1,
                  "late_normal_is_outside_examined_cut");
            attempt();
        }
        CHECK(cpu->current->id==created.id && switches[TARGET]==1,
              "stable_normal_taken_at_next_observable_cut");
    }
}

static void occupy(unsigned slot)
{
    on(slot);
    task_handle_t task=create(TASK_CLASS_INTERACTIVE);
    schedule_voluntary();
    CHECK(g_scheduler_cpus[slot].current->id==task.id && !g_interactive_available,
          "interactive_owns_a_cpu");
}

static void assigned(void)
{
    on(TARGET);
    pthread_t peer=peer_at(0,0);
    rendezvous();
    CHECK(g_interactive_assigned==1 && !g_interactive_available &&
          g_scheduler_cpus[1].interactive_assignment,"physical_assignment_in_flight");
    attempt();
    CHECK(g_scheduler_cpus[TARGET].current==&tasks[NORMAL] && !sleeps,
          "assigned_interactive_no_longer_blocks_normal");
    signal_word(&resume_peer);finish_thread(peer);
    CHECK(g_scheduler_cpus[1].current->id==created.id && !g_interactive_assigned,
          "running_interactive_accounted_once");
}

static void near_sleep(void)
{
    park(&tasks[NORMAL],TARGET);
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[TARGET];
    if (scenario("late-class")) {
        occupy(0);
        /* The displaced original runner is now READY. Park it before
         * claiming that the next attempt reaches the final sleep check. */
        park(&tasks[RUNNER],0);
        occupy(1);
    }
    on(TARGET);
    if (scenario("late-request")) {
        attempt();
        CHECK(!sleeps && returns==1 && areas[TARGET].need_resched,
              "final_recheck_retains_new_request");
        return;
    }
    pthread_t peer=peer_at(scenario("final-ipi") || scenario("before-notice")?0:13,TARGET);
    if (scenario("before-notice")) rendezvous();
    attempt();
    if (scenario("before-notice") || scenario("late-inbox")) {
        if (scenario("late-inbox")) {
            CHECK(!sleeps && returns==1 && remote_wake_pending(&cpu->inbox) &&
                  !cpu->inbox.due && g_wake_stats.delivery_pins==1,
                  "late_publication_prevents_halt");
            attempt();
        }
        CHECK(cpu->current==&tasks[NORMAL] && cpu->inbox.consumed==1 &&
              !cpu->notification.published && !cpu->notification.decided &&
              !cpu->inbox.due && !g_wake_stats.delivery_pins && !sleeps,
              "consume_visible_lane_before_notice");
        signal_word(&resume_peer);finish_thread(peer);
    } else if (scenario("late-class")) {
        CHECK(!sleeps && scheduler_class_due(cpu) && !cpu->notification.outstanding &&
              !areas[TARGET].need_resched,"class_generation_precedes_edge");
        signal_word(&resume_peer);finish_thread(peer);
    } else {
        finish_thread(peer);
        CHECK(sleeps==(unsigned)scenario("final-ipi") && idle_hooks==sleeps &&
              cpu->notification.outstanding && !cpu->notification.received &&
              !cpu->notification.due && !cpu->notification.decided,
              "pending_edge_not_cleared_by_idle");
    }
    receive_notice();
    CHECK(cpu->notification.received==1 && cpu->notification.decided==1 &&
          !cpu->notification.outstanding && !cpu->notification.due &&
          !scheduler_class_due(cpu) && !cpu->received_ticks,"real_return_services_edge_once");
    if (scenario("late-class"))
        CHECK(cpu->current->id==created.id && switches[TARGET]==1,"late_class_served_at_return");
}

static void single(void)
{
    park(&tasks[NORMAL],0);
    g_scheduler_online_count=g_cpu_count=1;
    scheduler_wait_admission_t admission;
    task_block_token_t token;
    CHECK(scheduler_wait_admit(&admission,0),"admit_last_runner");
    irq_flags_t f=irq_save();
    CHECK(scheduler_prepare_block(NULL,TASK_BLOCKED,TASK_WAIT_GENERIC,0,&token,&admission) &&
          scheduler_begin_wait_selection(&token)==0 &&
          schedule_impl_at(1,0,true)==SCHED_SWITCHED,"only_runner_departs");
    irq_restore(f);
    attempt();
    CHECK(sleeps==1 && idle_hooks==1 && hints==2 && !host_ipi_submissions[0] &&
          !areas[0].need_resched && !g_scheduler_cpus[0].received_ticks,
          "single_cpu_can_halt");
    created=create(TASK_CLASS_NORMAL);
    attempt();
    CHECK(sleeps==1 && g_scheduler_cpus[0].current->id==created.id,"single_cpu_local_progress");
}

static void bootstrap(void)
{
    /* CPU 1 is the producer. A local wake makes the subject READY
     * without an unrelated remote inbox at CPU 0. */
    park(&tasks[NORMAL],1);
    on(TARGET);
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[TARGET];
    cpu->bootstrap_attached=cpu->handoff_complete=cpu->irq_preemption_enabled=0;
    areas[TARGET].preempt_active=host_irq_ready[TARGET]=false;
    (void)irq_save();
    interrupts_request_reschedule();
    scheduler_preempt_from_irq(host_now);
    CHECK(interrupts_reschedule_pending() && !cpu->received_ticks &&
          scheduler_bootstrap_handoff_current_cpu() && !host_if &&
          interrupts_reschedule_pending() && scheduler_cpu_enable_irq_preemption(TARGET) &&
          interrupts_reschedule_pending(),"bootstrap_tick_survives_early_gates");
    CHECK(scheduler_idle_attempt()==SCHED_GUARDED && interrupts_reschedule_pending(),
          "guard_preserves_bootstrap_request");
    host_irq_ready[TARGET]=true;
    irq_restore(512);
    pthread_t peer=peer_at(0,0);
    rendezvous();finish_thread(peer);
    CHECK(areas[TARGET].need_resched,"published_readiness_still_owes_tick");
    attempt();
    CHECK(!areas[TARGET].need_resched && cpu->current==&tasks[NORMAL] &&
          !cpu->received_ticks && !sleeps,"first_eligible_idle_selects_work");
}

static void guards(void)
{
    on(TARGET);
    irq_flags_t f=irq_save();
    interrupts_request_reschedule();
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[TARGET];
#define GUARD(field,invalid) do { __typeof__(field) old=(field); (field)=(invalid); \
    CHECK(scheduler_idle_attempt()==SCHED_GUARDED && interrupts_reschedule_pending(), \
          "guard_cannot_consume"); (field)=old; } while(0)
    GUARD(areas[TARGET].bound,0);
    GUARD(areas[TARGET].scheduler,NULL);
    GUARD(areas[TARGET].apic_id,77);
    GUARD(areas[TARGET].exception_depth,1);
    GUARD(host_irq_depth,1);
    GUARD(host_in_epilogue,1);
    GUARD(cpu->handoff.active,1);
    GUARD(cpu->selection.active,1);
    GUARD(cpu->inbox.draining,1);
    GUARD(cpu->current,&tasks[0]);
    GUARD(cpu->online,0);
    GUARD(g_panic_in_progress,1);
#undef GUARD
    preempt_disable();
    CHECK(scheduler_idle_attempt()==SCHED_GUARDED && interrupts_reschedule_pending(),
          "preemption_guard_holds_request");
    preempt_enable_no_resched();irq_restore(f);
    CHECK(scheduler_idle_attempt()==SCHED_GUARDED && areas[TARGET].need_resched,
          "enabled_if_cannot_consume");
    attempt();
    CHECK(switches[TARGET]==1 && !areas[TARGET].need_resched,"eligible_entry_after_guards");
}

#ifdef HOBBYOS_LOAD_BALANCE_HOST
#define main inherited_idle_main
#endif
int main(int argc,char **argv)
{
    CHECK(argc==2,"single_idle_scenario");mode=argv[1];initialize();
    for (unsigned i=0;i<HOST_CPUS;++i) areas[i].preempt_active=1;
    host_switch_observer=observe_switch;
    if (scenario("stable") || scenario("sparse")) {
        if (scenario("sparse")) {
            for (unsigned i=0;i<HOST_CPUS;++i)
                areas[i].apic_id=g_cpus[i].apic_id=g_scheduler_cpus[i].apic_id=19+273*i;
        }
        stable();
    } else if (scenario("local") || scenario("class")) order();
    else if (scenario("queue") || scenario("task") || scenario("coord") ||
             scenario("reservation") || scenario("busy-inbox")) contended();
    else if (scenario("two")) two();
    else if (scenario("assigned")) assigned();
    else if (scenario("between") || scenario("late-normal") || scenario("move") ||
             scenario("withdraw") || scenario("promote") || scenario("local-race")) previews();
    else if (scenario("before-notice") || scenario("late-inbox") || scenario("late-class") ||
             scenario("late-request") || scenario("late-ipi") || scenario("final-ipi")) near_sleep();
    else if (scenario("single")) single();
    else if (scenario("bootstrap")) bootstrap();
    else if (scenario("guards")) guards();
    else if (scenario("budget")) {
        on(TARGET);
        irq_flags_t f=irq_save();
        scheduler_dispatch_t dispatch={.idle_pull=1};
        uint32_t left=2;
        CHECK(!scheduler_select_dispatch(TARGET,false,false,&left,&dispatch) && left==1 &&
              !dispatch.queues.count && !dispatch.states.count && !preempt_count(),
              "budget_exhaustion_cannot_certify_empty");
        irq_restore(f);
        attempt();
        CHECK(switches[TARGET]==1 && !sleeps,"full_budget_reaches_remote_task");
    }
    else if (scenario("return")) {
        on(TARGET);attempt();
        CHECK(after_switch && switches[TARGET]==2 && !sleeps && !idle_hooks && returns==1 &&
              areas[TARGET].need_resched,"resumed_stack_never_uses_old_sleep_decision");
        attempt();
        CHECK(switches[TARGET]==3 && !areas[TARGET].need_resched && !sleeps,
              "fresh_attempt_consumes_new_request");
    } else if (scenario("empty")) {
        park(&tasks[NORMAL],0);on(TARGET);attempt();
        CHECK(sleeps==1 && !returns && idle_hooks==1 && hints==8 && !switches[TARGET] &&
              !areas[TARGET].need_resched && !host_ipi_submissions[TARGET] &&
              !g_scheduler_cpus[TARGET].notification.published &&
              !g_scheduler_cpus[TARGET].received_ticks,"one_bounded_idle_observation");
    } else CHECK(false,"known_scenario");
    balance();unbind();
    printf("IDLE_PULL_HOST PASS case=%s guest_boots=0\n",mode);
    return 0;
}
