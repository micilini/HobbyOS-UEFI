/* Actual common-cut collector and scheduler writers. A real peer thread
 * delivers transitions after activation; privileged stack delivery is hosted. */
#define main retained_queue_host_main
#include "per-cpu-runqueue-scheduler-host.c"
#undef main

static uint32_t cut_request,cut_completed,cut_stop,cut_free_running;
static uint64_t cut_transitions;
static bool cut_switch;
static uint32_t cut_barrier_held,cut_barrier_violation;

static void *cut_existing_writer(void *unused)
{
    (void)unused;bind(1);
    scheduler_task_transaction_t transaction=scheduler_task_enter(&tasks[NORMAL]);
    __atomic_store_n(&cut_barrier_held,1,__ATOMIC_RELEASE);
    uint64_t deadline=host_deadline()+10000000000ULL;
    for (;;) {
        if (spinlock_waiter_present(&g_scheduler_cpus[0].runqueue.lock) ||
            __atomic_load_n(&g_task_observation_cut.active,__ATOMIC_SEQ_CST)) break;
        CHECK(host_deadline()<deadline,"cut_existing_writer_sees_bounded_marker_admission");sched_yield();
    }
    if (__atomic_load_n(&g_task_observation_cut.active,__ATOMIC_SEQ_CST))
        __atomic_store_n(&cut_barrier_violation,1,__ATOMIC_RELEASE);
    CHECK(queue_detach_locked(&tasks[NORMAL]) && enqueue_task_locked(&tasks[NORMAL]),
        "cut_existing_writer_completes_actual_membership_transition");
    scheduler_task_leave(&transaction);unbind();return NULL;
}

static void cut_barrier(void)
{
    uint64_t generation=tasks[NORMAL].runqueue_generation;
    pthread_t peer;CHECK(!pthread_create(&peer,NULL,cut_existing_writer,NULL),"cut_start_existing_writer");
    wait_flag(&cut_barrier_held);
    task_snapshot_t values[HOST_TASKS];
    task_snapshot_result_t result=scheduler_snapshot_tasks(values,HOST_TASKS,0);
    CHECK(!pthread_join(peer,NULL),"cut_join_existing_writer");
    CHECK(!cut_barrier_violation,"cut_cannot_activate_before_existing_queue_writer_finishes");
    CHECK(result.status==TASK_OBSERVE_OK && result.attempts==1 &&
        values[NORMAL].runqueue_generation==generation+2 &&
        values[NORMAL].queue_membership==TASK_QUEUE_RUNQ_NORMAL,
        "cut_includes_transition_finished_before_marker");
    /* Synthetic capacity coverage for the marker, not additional discovered
     * guest CPUs or a bootstrap/topology proof. */
    irq_flags_t flags=irq_save();
    for (cpu_slot_t slot=HOST_CPUS;slot<HOBBYOS_MAX_CPUS;++slot) {
        CHECK(scheduler_runqueue_init(&g_scheduler_cpus[slot].runqueue,slot)==SCHED_RUNQ_OK,
            "cut_capacity_queue_initialization");
        g_scheduler_cpus[slot].initialized=1;
    }
    irq_restore(flags);g_cpu_count=HOBBYOS_MAX_CPUS;
    result=scheduler_snapshot_tasks(values,HOST_TASKS,0);
    CHECK(result.status==TASK_OBSERVE_OK && result.attempts==1 && !g_lock_graph.count[0] &&
        !preempt_count() && host_if,"cut_marker_fits_full_central_queue_and_validator_bounds");
    g_cpu_count=HOBBYOS_MAX_CPUS+1u;scheduler_observation_context_t capture={0};
    CHECK(scheduler_cut_begin(NULL,1,&capture)==TASK_OBSERVE_INVALID && !capture.sequence &&
        !g_task_observation_cut.busy,"cut_refuses_invalid_cpu_bound_before_locking");
    g_cpu_count=HOST_CPUS;
}

static void cut_wait_transition(void)
{
    scheduler_wait_admission_t admission;
    CHECK(scheduler_wait_admit(&admission,1),"cut_peer_wait_admission");
    spinlock_t object=SPINLOCK_INITIALIZER(LOCK_CLASS_SEMAPHORE);
    wait_queue_t queue;wait_queue_init(&queue);
    irq_flags_t flags=spin_lock_irqsave(&object);
    task_block_token_t token;
    CHECK(scheduler_prepare_block(&queue,TASK_BLOCKED,TASK_WAIT_GENERIC,
        (uintptr_t)&object,&token,&admission),"cut_peer_wait_prepare");
    spin_unlock(&object);scheduler_abort_block(&token,TASK_WAKE_SPURIOUS);
    CHECK(!token.prepared && list_empty(&queue.head),"cut_peer_wait_abort");
    irq_restore(flags);lock_validator_retire(&object);
}

static void *cut_peer(void *unused)
{
    (void)unused;bind(1);
    while (!__atomic_load_n(&cut_stop,__ATOMIC_ACQUIRE)) {
        uint32_t sequence=__atomic_load_n(&cut_request,__ATOMIC_ACQUIRE);
        if (sequence==__atomic_load_n(&cut_completed,__ATOMIC_RELAXED) &&
            !__atomic_load_n(&cut_free_running,__ATOMIC_ACQUIRE)) {sched_yield();continue;}
        __atomic_add_fetch(&host_now,1000000ULL,__ATOMIC_SEQ_CST);
        if (cut_switch) schedule_voluntary();
        else cut_wait_transition();
        CHECK(host_if && !preempt_count() && !g_lock_graph.count[1],"cut_peer_balances_protection");
        __atomic_add_fetch(&cut_transitions,1,__ATOMIC_RELEASE);
        __atomic_store_n(&cut_completed,sequence,__ATOMIC_RELEASE);
    }
    unbind();return NULL;
}

static task_observation_status_t cut_begin_then_change(const task_registry_reference_t *references,
    uint32_t count,void *context)
{
    task_observation_status_t status=scheduler_cut_begin(references,count,context);
    if (status!=TASK_OBSERVE_OK) return status;
    CHECK(host_if && preempt_count()==1 && !g_lock_graph.count[0],
        "cut_releases_all_queues_before_peer_or_row_copy");
    uint32_t sequence=__atomic_add_fetch(&cut_request,1,__ATOMIC_RELEASE);
    uint64_t deadline=host_deadline()+10000000000ULL;
    while (__atomic_load_n(&cut_completed,__ATOMIC_ACQUIRE)<sequence) {
        CHECK(host_deadline()<deadline,"cut_peer_progress_without_observer_exclusion");
        sched_yield();
    }
    return status;
}

int main(int argc,char **argv)
{
    CHECK(argc==2 && (!strcmp(argv[1],"wait") || !strcmp(argv[1],"switch") ||
        !strcmp(argv[1],"barrier")),"cut_scenario");
    cut_switch=!strcmp(argv[1],"switch");mode="cut-observation";initialize();
    if (!strcmp(argv[1],"barrier")) {
        cut_barrier();balance();unbind();
        puts("TASK_OBSERVATION_CUT PASS scenario=barrier snapshots=2 threads=2 guest_boots=0");return 0;
    }
    if (!cut_switch) {
        unbind();bind(1);schedule_voluntary();unbind();bind(0);
        CHECK(g_scheduler_cpus[1].current==&tasks[NORMAL],"cut_wait_peer_has_real_current");
    }
    task_snapshot_t before[HOST_TASKS],values[HOST_TASKS];
    task_registry_reference_t references[HOST_TASKS];task_observation_row_t rows[HOST_TASKS];
    for (unsigned i=0;i<HOST_TASKS;++i)
        CHECK(scheduler_snapshot_task_by_handle(scheduler_task_identity(&tasks[i]),&before[i]),"cut_before_state");
    pthread_t peer;CHECK(!pthread_create(&peer,NULL,cut_peer,NULL),"cut_start_peer");
    scheduler_observation_context_t capture={0};
    const task_observation_source_t source={scheduler_cut_copy,scheduler_cut_validate,scheduler_cut_time,&capture};
    const task_observation_boundary_t boundary={cut_begin_then_change,scheduler_cut_end,&capture};
    preempt_disable();
    task_observation_result_t result=task_observation_collect_at_cut(&source,&boundary,
        references,rows,HOST_TASKS,values,HOST_TASKS,0);
    preempt_enable();
    CHECK(result.status==TASK_OBSERVE_OK && result.attempts==1 && result.registry.count==HOST_TASKS,
        "cut_accepts_complete_observation_during_real_transition");
    for (unsigned i=0;i<HOST_TASKS;++i)
        CHECK(!memcmp(&before[i],&values[i],sizeof(values[i])),
            "cut_preserves_state_before_peer_transition");
    if (cut_switch)
        CHECK(switches[1]==1 && g_scheduler_cpus[1].current==&tasks[NORMAL] &&
            values[NORMAL].state==TASK_READY && !values[NORMAL].on_cpu,
            "cut_does_not_export_arriving_task_as_already_running");
    else {
        CHECK(tasks[NORMAL].wait_generation==before[NORMAL].wait_generation+1,
            "cut_witnesses_real_post_cut_change");
        __atomic_store_n(&cut_free_running,1,__ATOMIC_RELEASE);
        uint64_t transitions=__atomic_load_n(&cut_transitions,__ATOMIC_ACQUIRE);
        for (unsigned i=0;i<200;++i) {
            task_snapshot_result_t snapshot=scheduler_snapshot_tasks(values,HOST_TASKS,0);
            CHECK(snapshot.status==TASK_OBSERVE_OK && snapshot.attempts==1 && snapshot.written==HOST_TASKS,
                "cut_makes_progress_during_continuous_real_wait_changes");
            CHECK(values[NORMAL].id==tasks[NORMAL].id && values[NORMAL].on_cpu &&
                values[NORMAL].current_cpu_slot==1 &&
                (values[NORMAL].state==TASK_RUNNING || values[NORMAL].transition==TASK_TRANSITION_WAIT),
                "cut_exports_one_certified_task_generation");
            CHECK(values[NORMAL].runtime_ns_total==snapshot.sample_time_ns-10000000000ULL,
                "cut_runtime_matches_independent_interval_sum");
        }
        CHECK(__atomic_load_n(&cut_transitions,__ATOMIC_ACQUIRE)>transitions,
            "cut_does_not_serialize_away_peer_progress");
        __atomic_store_n(&cut_free_running,0,__ATOMIC_RELEASE);
    }
    __atomic_store_n(&cut_stop,1,__ATOMIC_RELEASE);CHECK(!pthread_join(peer,NULL),"cut_join_peer");
    CHECK(!g_task_observation_cut.busy && !g_task_observation_cut.active && !g_task_observation_cut.users,
        "cut_releases_session_and_all_admitted_users");
    balance();unbind();
    printf("TASK_OBSERVATION_CUT PASS scenario=%s snapshots=%u threads=2 guest_boots=0\n",
        argv[1],cut_switch?1u:201u);return 0;
}
