/* Real reaper and snapshot transactions; only privileged delivery is hosted. */
#define main retained_queue_host_main
#include "per-cpu-runqueue-scheduler-host.c"
#undef main

/* Keep the prior optimistic protocol as an explicit historical control. Its
 * copy boundary still reads the actual current protected row producer. The
 * production entrypoint now uses a common-cut preimage session instead. */
static task_observation_status_t historical_copy(const task_registry_reference_t *reference,
    task_observation_row_t *out, void *unused)
{
    (void)unused;
    scheduler_task_transaction_t transaction=scheduler_task_read(reference->task);
    task_observation_row_t row;
    task_observation_status_t status=scheduler_fill_observation_locked(&row,reference->task);
    if (status==TASK_OBSERVE_OK) {
        scheduler_state_require(task_state_revision(&transaction.state,&row.revision));
        *out=row;
    }
    scheduler_task_leave(&transaction);return status;
}

static task_observation_status_t historical_validate(const task_registry_reference_t *reference,
    const task_observation_row_t *row, void *unused)
{
    (void)unused;
    scheduler_task_transaction_t transaction=scheduler_task_read(reference->task);
    uint64_t revision;
    scheduler_state_require(task_state_revision(&transaction.state,&revision));
    bool same=revision==row->revision && reference->task->runqueue_slot==row->value.runqueue_slot &&
        reference->task->runqueue_generation==row->value.runqueue_generation;
    scheduler_task_leave(&transaction);return same?TASK_OBSERVE_OK:TASK_OBSERVE_CHANGED;
}

static uint32_t scan_requested, scan_completed, scan_stop, scan_change;

static void *scan_peer(void *unused)
{
    (void)unused;
    bind(1);
    while (!__atomic_load_n(&scan_stop, __ATOMIC_ACQUIRE)) {
        uint32_t sequence = __atomic_load_n(&scan_requested, __ATOMIC_ACQUIRE);
        if (sequence == __atomic_load_n(&scan_completed, __ATOMIC_RELAXED)) {
            sched_yield();
            continue;
        }
        CHECK(scheduler_reap_zombies(TASK_REAPER_DEFAULT_GRACE_MS) == 0,
              "non_zombie_population_is_not_reaped");
        if (__atomic_load_n(&scan_change, __ATOMIC_ACQUIRE)) {
            scheduler_wait_admission_t admission;
            CHECK(scheduler_wait_admit(&admission, 1), "peer_wait_admission");
            spinlock_t object = SPINLOCK_INITIALIZER(LOCK_CLASS_SEMAPHORE);
            wait_queue_t queue;
            wait_queue_init(&queue);
            irq_flags_t flags = spin_lock_irqsave(&object);
            task_block_token_t token;
            CHECK(scheduler_prepare_block(&queue, TASK_BLOCKED, TASK_WAIT_GENERIC,
                  (uintptr_t)&object, &token, &admission), "peer_real_wait_prepare");
            spin_unlock(&object);
            scheduler_abort_block(&token, TASK_WAKE_SPURIOUS);
            CHECK(!token.prepared && list_empty(&queue.head), "peer_real_wait_abort");
            irq_restore(flags);
            lock_validator_retire(&object);
        }
        CHECK(host_if && !preempt_count() && !g_lock_graph.count[1],
              "reaper_and_peer_release_all_protection");
        __atomic_store_n(&scan_completed, sequence, __ATOMIC_RELEASE);
    }
    unbind();
    return NULL;
}

static uint64_t sample_after_scan(void *unused)
{
    (void)unused;
    CHECK(host_if && preempt_count() == 1 && !g_lock_graph.count[0],
          "peer_delivery_does_not_hold_task_queue_or_registry");
    uint32_t sequence = __atomic_add_fetch(&scan_requested, 1, __ATOMIC_RELEASE);
    uint64_t deadline = host_deadline() + 10000000000ULL;
    while (__atomic_load_n(&scan_completed, __ATOMIC_ACQUIRE) < sequence) {
        CHECK(host_deadline() < deadline, "actual_reaper_peer_progress");
        sched_yield();
    }
    return clock_monotonic_ns();
}

int main(void)
{
    mode = "reaper-observation";
    initialize();
    unbind();
    bind(1);
    schedule_voluntary();
    CHECK(g_scheduler_cpus[1].current == &tasks[NORMAL] && switches[1] == 1,
          "real_remote_selection_prepares_peer_task");
    unbind();
    bind(0);
    task_snapshot_t before[HOST_TASKS], after[HOST_TASKS];
    task_snapshot_t output[HOST_TASKS], preserved[HOST_TASKS];
    task_registry_reference_t references[HOST_TASKS];
    task_observation_row_t rows[HOST_TASKS];
    uint64_t revisions[HOST_TASKS];
    for (unsigned i = 0; i < HOST_TASKS; ++i) {
        CHECK(scheduler_snapshot_task_by_handle(scheduler_task_identity(&tasks[i]),
                                               &before[i]), "before_scan_snapshot");
        revisions[i] = tasks[i].state_revision;
    }
    pthread_t peer;
    CHECK(!pthread_create(&peer, NULL, scan_peer, NULL), "start_actual_reaper_peer");
    const task_observation_source_t source = {
        historical_copy, historical_validate, sample_after_scan, NULL
    };
    preempt_disable();
    task_observation_result_t result = task_observation_collect(&source, references,
        rows, HOST_TASKS, output, HOST_TASKS, 0);
    preempt_enable();
    CHECK(scan_completed == 1 && result.status == TASK_OBSERVE_OK &&
          result.attempts == 1 && result.registry.count == HOST_TASKS,
          "read_only_reaper_does_not_invalidate_coherent_observation");
    for (unsigned i = 0; i < HOST_TASKS; ++i) {
        CHECK(scheduler_snapshot_task_by_handle(scheduler_task_identity(&tasks[i]),
                                               &after[i]), "after_scan_snapshot");
        CHECK(!memcmp(&before[i], &after[i], sizeof(before[i])) &&
              tasks[i].state_revision == revisions[i],
              "read_only_scan_preserves_state_and_revision");
    }
    memset(output, 0xa5, sizeof(output));
    memcpy(preserved, output, sizeof(output));
    uint64_t wait_generation = tasks[NORMAL].wait_generation;
    __atomic_store_n(&scan_change, 1, __ATOMIC_RELEASE);
    preempt_disable();
    result = task_observation_collect(&source, references, rows, HOST_TASKS,
                                      output, HOST_TASKS, 0);
    preempt_enable();
    __atomic_store_n(&scan_stop, 1, __ATOMIC_RELEASE);
    CHECK(!pthread_join(peer, NULL), "join_actual_reaper_peer");
    CHECK(scan_completed == 5 && result.status == TASK_OBSERVE_EXHAUSTED &&
          result.attempts == 4 && result.first_status == TASK_OBSERVE_CHANGED &&
          result.first_stage == TASK_OBSERVE_VALIDATE &&
          result.first_task.id == tasks[NORMAL].id &&
          result.first_task.lifecycle_generation == tasks[NORMAL].lifecycle_generation &&
          tasks[NORMAL].wait_generation == wait_generation + 4 &&
          !memcmp(output, preserved, sizeof(output)),
          "real_peer_wait_changes_still_exhaust_without_partial_publication");
    task_snapshot_result_t stable = scheduler_snapshot_tasks(output, HOST_TASKS, 0);
    CHECK(stable.status == TASK_OBSERVE_OK && stable.attempts == 1 &&
          stable.written == HOST_TASKS, "stable_snapshot_after_peer_stops");
    balance();
    unbind();
    printf("REAPER_OBSERVATION PASS stable=1 changes=4 rows=7 threads=2 guest_boots=0\n");
    return 0;
}
