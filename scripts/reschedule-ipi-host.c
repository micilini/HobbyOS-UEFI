/* Run the production scheduler, tickets, queue publication and mailbox with
 * real pthreads. GS, IRQ delivery, the physical switch and the ICR have the
 * same explicit hosted boundaries as the queue integration tests. */
#define main original_queue_main
#include "per-cpu-runqueue-scheduler-host.c"
#undef main
#ifndef RESCHEDULE_TEST_IMPLEMENTATION
#define RESCHEDULE_TEST_IMPLEMENTATION "../kernel/src/core/reschedule_ipi_test.c"
#endif
static bool fixture_create(const task_create_options_t *options, task_handle_t *out);
#define thread_create_ex_handle(callback, context, options, handle) \
    ((void)sizeof(&(callback)), (void)(context), fixture_create((options), (handle)))
#include RESCHEDULE_TEST_IMPLEMENTATION
#undef thread_create_ex_handle

enum { TARGET = 2 };
static pthread_barrier_t simultaneous;
static uint32_t transport_entered, release_transport, one_returned;
static uint32_t holder_entered, release_queue;
static uint32_t inside_switch;
static lapic_delivery_result_t delivery_sequence[2];
static unsigned delivery_index;
static uint32_t test_lvt, test_timer_irr, test_lvt_writes;
static unsigned fixture_creations, fail_creation, stack_admissions;
static pthread_barrier_t allocation_phase;
static bool maintenance_peer;

/* Exercise the actual creation policy up to its first privileged stack mapping. */
bool kernel_stack_acquire(stack_handle_t *handle, void **base)
{
    (void)handle;
    (void)base;
    ++stack_admissions;
    return false;
}

static void refused_stack_entry(void *unused) { (void)unused; }

cpu_slot_t smp_bsp_cpu_slot(void) { return 0; }

const SmpCpuInfo *smp_cpu_by_slot_const(cpu_slot_t slot)
{
    return slot<g_cpu_count ? &g_cpus[slot] : NULL;
}

uint32_t lapic_read(uint32_t reg)
{
    CHECK(!irq_is_enabled(), "timer_register_access_with_if_clear");
    if (reg == LAPIC_LVT_TIMER) return test_lvt;
    if (reg == LAPIC_TICR) return 10000;
    if (reg == LAPIC_TDCR) return 3;
    CHECK(reg == TIMER_IRR, "timer_guard_reads_only_its_own_registers");
    return test_timer_irr;
}

void lapic_write(uint32_t reg, uint32_t value)
{
    CHECK(!irq_is_enabled() && reg == LAPIC_LVT_TIMER, "timer_guard_only_writes_its_lvt");
    ++test_lvt_writes;
    test_lvt = value;
}

static void block_on_target(task_t *task)
{
    scheduler_task_transaction_t t = scheduler_task_enter_coordinated(task);
    if (task->queue_membership != TASK_QUEUE_NONE)
        CHECK(queue_detach_locked(task), "fixture_detaches_ready_task");
    task->state = TASK_BLOCKED;
    task->task_class = TASK_CLASS_INTERACTIVE;
    task->wait_active = 1;
    task->wait_kind = TASK_WAIT_GENERIC;
    task->wait_generation = 7;
    task->last_cpu_slot = TARGET;
    task->schedule_count = 1;
    scheduler_task_leave(&t);
}

static void wake(task_t *task)
{
    CHECK(scheduler_wake_task_by_identity(task->id, task->lifecycle_generation,
          7, TASK_WAKE_SIGNAL) == SCHED_WAKE_WON, "real_identity_wake_wins");
}

static lapic_delivery_result_t hold_first(cpu_slot_t target, uint32_t vector)
{
    CHECK(target == TARGET && vector == INT_VECTOR_RESCHEDULE &&
          !preempt_count() && !g_lock_graph.count[cpu_local_slot_raw()],
          "send_after_task_queue_coordination_and_registry_release");
    uint32_t first = 0;
    if (__atomic_compare_exchange_n(&transport_entered, &first, 1, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        wait_flag(&release_transport);
    return LAPIC_DELIVERY_SUBMITTED;
}

static void *publish(void *argument)
{
    task_t *task = argument;
    bind(task == &tasks[INTERACTIVE] ? 1 : 3);
    if (!strcmp(mode, "coalesce")) pthread_barrier_wait(&simultaneous);
    wake(task);
    __atomic_store_n(&one_returned, 1, __ATOMIC_RELEASE);
    unbind();
    return NULL;
}

static void on_target(void)
{
    unbind();
    bind(TARGET);
    (void)irq_save();
    areas[TARGET].preempt_active = 1;
}

static void receive_race(bool together)
{
    block_on_target(&tasks[INTERACTIVE]);
    block_on_target(&tasks[NORMAL]);
    /* Keep the intended coalescence topology. No spare destination can
     * take the second interactive winner in these two transport tests. */
    for (cpu_slot_t i=0;i<HOST_CPUS;++i)
        if (i!=TARGET) g_scheduler_cpus[i].resident_interactive=1;
    on_target();
    interrupts_request_reschedule(); /* A stale local hint cannot suppress an ICR. */
    host_ipi_transport = hold_first;
    pthread_t first, second;
    CHECK(!pthread_barrier_init(&simultaneous, NULL, 2), "producer_barrier");
    CHECK(!pthread_create(&first, NULL, publish, &tasks[INTERACTIVE]), "start_publisher");
    if (together)
        CHECK(!pthread_create(&second, NULL, publish, &tasks[NORMAL]), "start_peer");
    wait_flag(&transport_entered);
    reschedule_ipi_t *state = &g_scheduler_cpus[TARGET].notification;
    if (together) {
        wait_flag(&one_returned);
        CHECK(state->outstanding == 1 && state->published == 2 && state->coalesced == 1 && state->submitted == 0 &&
              host_ipi_submissions[TARGET] == 1, "two_publications_share_one_inflight_ipi");
        CHECK(tasks[NORMAL].state == TASK_BLOCKED && tasks[INTERACTIVE].state == TASK_BLOCKED &&
              !g_scheduler_cpus[TARGET].runqueue.interactive_count &&
              g_scheduler_cpus[TARGET].inbox.published == 2 && g_wake_stats.interactive_pending == 2,
              "both_published_before_receiving_the_ipi");
    }
    scheduler_reschedule_irq_receive();
    CHECK(state->due == (together ? 2u : 1u) && !state->outstanding && !state->submitted,
          "receiver_consumes_before_sender_completes");
    if (!together) {
        CHECK(!pthread_create(&second, NULL, publish, &tasks[NORMAL]), "start_later_publisher");
        wait_flag(&one_returned);
        CHECK(state->outstanding == 1 && state->published == 2 && state->due == 1 && host_ipi_submissions[TARGET] == 2,
              "publication_after_receive_arms_new_ipi");
    }
    scheduler_remote_drain(&g_scheduler_cpus[TARGET]);
    CHECK(g_scheduler_cpus[TARGET].runqueue.interactive_count == 2 &&
          g_scheduler_cpus[TARGET].inbox.consumed == 2 && !g_wake_stats.interactive_pending &&
          !g_wake_stats.delivery_pins, "both_drained_before_sender_return");
    __atomic_store_n(&release_transport, 1, __ATOMIC_RELEASE);
    CHECK(!pthread_join(first, NULL) && !pthread_join(second, NULL), "join_publishers");
    if (!together) {
        CHECK(state->outstanding == 1 && state->published == 2, "late_sender_cannot_clear_new_generation");
        scheduler_reschedule_irq_receive();
    }
    scheduler_preempt_reschedule_irq(INT_VECTOR_RESCHEDULE, 512);
    CHECK(state->decided == 2 && !state->due && state->decisions == 1 &&
          g_scheduler_cpus[TARGET].current != g_scheduler_cpus[TARGET].idle,
          "reschedule_commit_consumes_received_generation");
    CHECK(!g_scheduler_cpus[TARGET].received_ticks && !g_scheduler_cpus[TARGET].pending_ticks &&
          !g_scheduler_cpus[TARGET].test_accounting_ticks, "ipi_cannot_charge_tick");
    scheduler_reschedule_irq_receive();
    CHECK(state->redundant == 1 && !state->due && !interrupts_reschedule_pending(),
          "duplicate_irq_cannot_repeat_decision");
    pthread_barrier_destroy(&simultaneous);
}

static void *hold_queue(void *unused)
{
    (void)unused;
    bind(3);
    irq_flags_t flags = irq_save();
    scheduler_runqueue_guard_t guard;
    CHECK(scheduler_runqueue_enter(&g_scheduler_cpus[TARGET].runqueue, false, &guard) ==
          SCHED_RUNQ_OK, "holder_acquires_target_queue");
    __atomic_store_n(&holder_entered, 1, __ATOMIC_RELEASE);
    wait_flag(&release_queue);
    CHECK(scheduler_runqueue_leave(&guard) == SCHED_RUNQ_OK, "holder_releases_target_queue");
    irq_restore(flags);
    unbind();
    return NULL;
}

static void defer_and_retry(void)
{
    block_on_target(&tasks[INTERACTIVE]);
    wake(&tasks[INTERACTIVE]);
    on_target();
    scheduler_cpu_state_t *cpu = &g_scheduler_cpus[TARGET];
    scheduler_reschedule_irq_receive();
    scheduler_preempt_reschedule_irq(INT_VECTOR_RESCHEDULE, 0);
    CHECK(cpu->notification.due && !switches[TARGET], "masked_interrupted_context_defers");
    ++areas[TARGET].exception_depth;
    scheduler_preempt_reschedule_irq(INT_VECTOR_RESCHEDULE, 512);
    --areas[TARGET].exception_depth;
    preempt_disable();
    scheduler_preempt_reschedule_irq(INT_VECTOR_RESCHEDULE, 512);
    preempt_enable_no_resched();
    CHECK(cpu->notification.due && !switches[TARGET], "pin_and_exception_defer_request");
    pthread_t holder;
    CHECK(!pthread_create(&holder, NULL, hold_queue, NULL), "start_queue_holder");
    wait_flag(&holder_entered);
    scheduler_preempt_reschedule_irq(INT_VECTOR_KEYBOARD, 512);
    CHECK(cpu->notification.due && !cpu->notification.decided && !switches[TARGET] &&
          interrupts_reschedule_pending(), "trylock_refusal_retains_generation_and_request");
    __atomic_store_n(&release_queue, 1, __ATOMIC_RELEASE);
    CHECK(!pthread_join(holder, NULL), "join_queue_holder");
    scheduler_preempt_reschedule_irq(INT_VECTOR_KEYBOARD, 512);
    CHECK(cpu->current == &tasks[INTERACTIVE] && cpu->notification.decided == 1 &&
          cpu->received_ticks == 0 && cpu->test_accounting_ticks == 0,
          "outer_device_return_services_without_tick");
}

static void *publish_during_decision(void *unused)
{
    (void)unused;
    bind(1);
    wait_flag(&inside_switch);
    wake(&tasks[INTERACTIVE]);
    __atomic_store_n(&one_returned, 1, __ATOMIC_RELEASE);
    unbind();
    return NULL;
}

static void observe_first_dispatch(task_t *prev, task_t *next, void *state, uint64_t sequence)
{
    (void)sequence;
    scheduler_cpu_state_t *cpu = state;
    CHECK(cpu->slot == TARGET && prev == cpu->idle && next == &tasks[NORMAL] &&
          cpu->notification.decided == 1 && !cpu->notification.due,
          "first_decision_consumes_only_its_received_generation");
    __atomic_store_n(&inside_switch, 1, __ATOMIC_RELEASE);
    wait_flag(&one_returned);
    CHECK(remote_wake_pending(&cpu->inbox) && !cpu->runqueue.interactive_count,
          "publication_completes_inside_physical_transfer");
    host_switch_observer = NULL;
}

static void during_decision(void)
{
    block_on_target(&tasks[NORMAL]);
    block_on_target(&tasks[INTERACTIVE]);
    tasks[NORMAL].task_class = TASK_CLASS_NORMAL; /* No concurrent owner yet. */
    wake(&tasks[NORMAL]);
    on_target();
    pthread_t writer;
    CHECK(!pthread_create(&writer, NULL, publish_during_decision, NULL), "start_concurrent_publisher");
    host_switch_observer = observe_first_dispatch;
    scheduler_reschedule_irq_receive();
    scheduler_preempt_reschedule_irq(INT_VECTOR_RESCHEDULE, 512);
    CHECK(!pthread_join(writer, NULL), "join_concurrent_publisher");
    scheduler_cpu_state_t *cpu = &g_scheduler_cpus[TARGET];
    CHECK(cpu->notification.outstanding == 1 && cpu->notification.published == 2 && cpu->notification.decided == 1 &&
          cpu->current == &tasks[NORMAL] && host_ipi_submissions[TARGET] == 2,
          "decision_cannot_erase_racing_publication");
    scheduler_reschedule_irq_receive();
    scheduler_preempt_reschedule_irq(INT_VECTOR_RESCHEDULE, 512);
    CHECK(cpu->current == &tasks[INTERACTIVE] && cpu->notification.decided == 2 &&
          !cpu->received_ticks && !cpu->test_accounting_ticks && switches[TARGET] == 2,
          "eligible_interactive_preempts_running_normal_without_tick");
}

static void admission(void)
{
    block_on_target(&tasks[INTERACTIVE]);
    host_irq_ready[TARGET] = false;
    wake(&tasks[INTERACTIVE]);
    host_drain(TARGET);
    /* Admission now routes away from the unopened target. Check the
     * transport guard independently, even when no edge can get that far. */
    irq_flags_t flags = irq_save();
    bool notice = scheduler_notice_binding(cpu_local_slot_raw(), TARGET);
    irq_restore(flags);
    CHECK(!notice && tasks[INTERACTIVE].runqueue_slot != TARGET &&
          tasks[INTERACTIVE].state == TASK_READY && !host_ipi_submissions[TARGET] &&
          !g_scheduler_cpus[TARGET].notification.published, "partial_boot_preserves_ready_without_ipi");
    block_on_target(&tasks[NORMAL]);
    on_target();
    host_irq_ready[TARGET] = true;
    wake(&tasks[NORMAL]);
    reschedule_ipi_t *state = &g_scheduler_cpus[TARGET].notification;
    CHECK(state->local_requests == 1 && state->due == 1 &&
          !state->outstanding && !host_ipi_submissions[TARGET], "local_request_uses_no_hardware_ipi");
    scheduler_preempt_from_irq(++host_now);
    CHECK(state->decided == 1 && !state->due && g_scheduler_cpus[TARGET].received_ticks == 1 &&
          g_scheduler_cpus[TARGET].test_accounting_ticks == 1, "timer_and_logical_request_charge_one_tick");
}

static void timer_guard(void)
{
    uint32_t original = APIC_TIMER_PERIODIC | INT_VECTOR_LAPIC_TIMER;
    test_lvt = original;
    irq_flags_t flags = irq_save();
    probe.target = smp_bsp_cpu_slot();
    CHECK(!prepare_timer() && probe.error == 10 && !test_lvt_writes, "bsp_clockevent_is_excluded");
    probe.error = 0;
    probe.target = TARGET;
    on_target();
    test_timer_irr = 1u << (INT_VECTOR_LAPIC_TIMER % 32u);
    CHECK(!prepare_timer() && probe.drains == 1 && test_lvt == original &&
          !probe.error && !probe.timer_armed, "already_pending_timer_drains_before_admission");
    test_timer_irr = 0;
    CHECK(prepare_timer() && test_lvt == (original | APIC_TIMER_MASKED) &&
          probe.timer_armed && probe.initial_count == 10000 && probe.divide == 3,
          "admit_target_lvt_mask_with_period_unchanged");
    scheduler_ipi_test_rescue_irq();
    CHECK(probe.timer_armed, "ordinary_delivery_does_not_disarm_guard");
    restore_timer();
    CHECK(probe.masks == probe.restores && !probe.timer_armed && test_lvt == original,
          "timer_restoration_balances_and_disarms");
    CHECK(prepare_timer(), "arm_timer_for_cancelled_subject");
    probe.cancel = 1;
    scheduler_ipi_test_rescue_irq();
    CHECK(!probe.timer_armed && test_lvt == original && probe.masks == probe.restores &&
          test_lvt_writes == 6, "cancelled_remote_delivery_restores_timer_once");
    scheduler_ipi_test_rescue_irq();
    CHECK(test_lvt_writes == 6, "redundant_rescue_is_idempotent");
    irq_restore(flags);
}

static bool fixture_create(const task_create_options_t *options, task_handle_t *out)
{
    unsigned step=++fixture_creations;
    CHECK(!__atomic_load_n(&probe.active,__ATOMIC_ACQUIRE),
          "both_stack_allocations_precede_hold_admission");
    unsigned before=stack_admissions;
    task_handle_t not_published;
    CHECK(!thread_create_ex_handle(refused_stack_entry,NULL,options,&not_published) &&
          !not_published.id && stack_admissions==before+1,
          "fixture_options_pass_actual_creation_admission");
    CHECK(step<=2 && options->test_cpu_plus_one==(step==1 ? TARGET+1 : 1) &&
          options->task_class==TASK_CLASS_NORMAL,
          "fixture_workers_have_their_declared_slots_and_classes");
    if (maintenance_peer && step==2) {
        pthread_barrier_wait(&allocation_phase);
        pthread_barrier_wait(&allocation_phase);
    }
    if (step==fail_creation) return false;
    *out=(task_handle_t){.id=40+step, .lifecycle_generation=50+step};
    return true;
}

static void *fixture_target(void *unused)
{
    (void)unused;
    bind(TARGET);
    irq_flags_t flags=irq_save();
    pthread_barrier_wait(&allocation_phase);
    CHECK(!idle_hold_admitted(), "target_services_maintenance_during_stack_creation");
    pthread_barrier_wait(&allocation_phase);
    pthread_barrier_wait(&allocation_phase);
    CHECK(!idle_hold_admitted(), "target_waits_for_resident_sender_after_allocation");
    pthread_barrier_wait(&allocation_phase);
    pthread_barrier_wait(&allocation_phase);
    CHECK(idle_hold_admitted(), "resident_sender_allows_bounded_target_hold");
    irq_restore(flags);
    unbind();
    return NULL;
}

static void background_checks(void)
{
    background.before=12;
    usb_hotplug_readiness_snapshot_t progress={.initialized=1,.poll_completions=12};
    CHECK(!poll_completed(&progress),"previous_poll_is_not_a_fresh_boundary");
    ++progress.poll_completions;
    CHECK(poll_completed(&progress),"fresh_poll_with_no_active_enumeration");
    progress.active_enumerations=1;
    CHECK(!poll_completed(&progress),"enumeration_still_active");

    /* A real competing INTERACTIVE changes the first idle decision even
     * when the NORMAL delivery is accepted by the same interrupt. */
    task_t *worker=&tasks[INTERACTIVE];
    block_on_target(worker);
    block_on_target(&tasks[NORMAL]);
    scheduler_task_transaction_t tr=scheduler_task_enter_coordinated(&tasks[NORMAL]);
    tasks[NORMAL].task_class=TASK_CLASS_NORMAL;
    tasks[NORMAL].quantum_default=tasks[NORMAL].quantum=DEFAULT_QUANTUM;
    scheduler_task_leave(&tr);
    task_snapshot_t row;
    task_handle_t handle=scheduler_task_identity(worker);
    CHECK(scheduler_snapshot_task_by_handle(handle,&row) && !worker_parked(&row),
          "generic_wait_is_not_the_background_barrier");
    wake(&tasks[NORMAL]);wake(worker);
    CHECK(scheduler_snapshot_task_by_handle(handle,&row) && !worker_parked(&row),
          "admitted_delivery_is_not_parked");
    on_target();
    scheduler_reschedule_irq_receive();
    scheduler_preempt_reschedule_irq(INT_VECTOR_RESCHEDULE,512);
    CHECK(g_scheduler_cpus[TARGET].current==worker && tasks[NORMAL].state==TASK_READY &&
          !g_scheduler_cpus[TARGET].received_ticks,"interactive_wins_before_normal_subject");
    task_block_token_t resumed={.task=worker,.prepared=1,.wait_generation=7,
        .lifecycle_generation=handle.lifecycle_generation,.kind=TASK_WAIT_GENERIC};
    CHECK(scheduler_complete_wait(&resumed)==TASK_WAIT_RESULT_OK,"resume_prior_worker_wait");
    areas[TARGET].preempt_active=0;
    irq_restore(512);
    scheduler_wait_admission_t admission;
    CHECK(scheduler_wait_admit(&admission,1),"worker_wait_admission");
    static wait_queue_t queue;wait_queue_init(&queue);
    spinlock_t sem=SPINLOCK_INITIALIZER(LOCK_CLASS_SEMAPHORE);
    irq_flags_t flags=spin_lock_irqsave(&sem);
    task_block_token_t token;
    CHECK(scheduler_prepare_block(&queue,TASK_BLOCKED,TASK_WAIT_SEMAPHORE,(uintptr_t)&sem,
                                  &token,&admission),"actual_worker_wait");
    spin_unlock(&sem);
    CHECK(scheduler_begin_wait_selection(&token)==TARGET &&
          scheduler_snapshot_task_by_handle(handle,&row) && row.on_cpu && !worker_parked(&row),
          "worker_still_on_cpu_cannot_open_measurement");
    CHECK(schedule_impl_at(1,0,true) && g_scheduler_cpus[TARGET].current==&tasks[NORMAL] &&
          scheduler_snapshot_task_by_handle(handle,&row) && worker_parked(&row),
          "off_cpu_worker_returns_normal_capacity");
    row.wake_reason=TASK_WAKE_SIGNAL;
    CHECK(!worker_parked(&row),"won_wait_is_not_quiescent");
    irq_restore(flags);
    lock_validator_retire(&sem);
}

static void preparation(void)
{
    g_scheduler_cpus[0].timer_ready=1;
    g_scheduler_cpus[TARGET].timer_ready=1;
    probe.target=TARGET;
    probe.phase=SUBJECT_PARKING;
    for (fail_creation=1; fail_creation<=2; ++fail_creation) {
        fixture_creations=0;
        CHECK(!create_fixture_workers(0) && !probe.active,
              "refused_worker_creation_keeps_target_available");
    }
    fail_creation=0;
    fixture_creations=0;
    maintenance_peer=true;
    pthread_t target;
    CHECK(!pthread_barrier_init(&allocation_phase,NULL,2) &&
          !pthread_create(&target,NULL,fixture_target,NULL), "start_target_maintenance_peer");
    CHECK(create_fixture_workers(0) && probe.active && probe.producer.id!=probe.subject.id,
          "allocation_returns_two_distinct_handles_before_arming");
    pthread_barrier_wait(&allocation_phase);
    pthread_barrier_wait(&allocation_phase);
    __atomic_store_n(&probe.producer_ready,1,__ATOMIC_RELEASE);
    pthread_barrier_wait(&allocation_phase);
    CHECK(!pthread_join(target,NULL) && !pthread_barrier_destroy(&allocation_phase),
          "finish_target_maintenance_peer");
}

static lapic_delivery_result_t scripted_delivery(cpu_slot_t target, uint32_t vector)
{
    CHECK(target == TARGET && vector == INT_VECTOR_RESCHEDULE && delivery_index < 2,
          "transport_destination_vector_and_bound");
    return delivery_sequence[delivery_index++];
}

static void failures(void)
{
    reschedule_ipi_t state = {0};
    reschedule_notice_t notice = reschedule_ipi_publish(&state, 0, TARGET, g_cpus[TARGET].apic_id);
    host_ipi_transport = scripted_delivery;
    irq_flags_t flags = irq_save();
    delivery_sequence[0] = LAPIC_DELIVERY_PRE_TIMEOUT;
    delivery_sequence[1] = LAPIC_DELIVERY_SUBMITTED;
    CHECK(reschedule_ipi_submit(&state, notice) == LAPIC_DELIVERY_SUBMITTED && delivery_index == 2 &&
          state.pre_timeout == 1 && state.submitted == 1, "one_retry_only_before_trigger");
    delivery_index = 0;
    delivery_sequence[0] = LAPIC_DELIVERY_INDETERMINATE;
    CHECK(reschedule_ipi_submit(&state, notice) == LAPIC_DELIVERY_INDETERMINATE &&
          delivery_index == 1 && state.indeterminate == 1 && state.outstanding == 1,
          "ambiguous_delivery_retains_work_and_is_not_reissued");
    delivery_index = 0;
    delivery_sequence[0] = LAPIC_DELIVERY_WRITE_FAILED;
    CHECK(reschedule_ipi_submit(&state, notice) == LAPIC_DELIVERY_WRITE_FAILED &&
          delivery_index == 1 && state.send_failed == 1 && state.outstanding == 1,
          "failed_write_retains_work");
    irq_restore(flags);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2, "one_reschedule_scenario");
    mode = argv[1];
    initialize();
    if (!strcmp(mode, "coalesce")) receive_race(true);
    else if (!strcmp(mode, "rearm")) receive_race(false);
    else if (!strcmp(mode, "defer")) defer_and_retry();
    else if (!strcmp(mode, "during-decision")) during_decision();
    else if (!strcmp(mode, "admission")) admission();
    else if (!strcmp(mode, "failure")) failures();
    else if (!strcmp(mode, "timer-guard")) timer_guard();
    else if (!strcmp(mode, "preparation")) preparation();
    else if (!strcmp(mode, "background")) background_checks();
    else CHECK(false, "known_reschedule_scenario");
    balance();
    unbind();
    printf("RESCHEDULE_IPI_HOST PASS case=%s guest_boots=0\n", mode);
    return 0;
}
