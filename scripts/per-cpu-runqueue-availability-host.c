/* Actual queue and scheduler C. Threads deliver a removal/publication across
 * an availability read; the existing hosted IF/GS/switch seams are unchanged. */
#define main retained_queue_host_main
#include "per-cpu-runqueue-scheduler-host.c"
#undef main

static uint32_t removal_requested, removal_complete, empty_release;
static uint32_t publication_requested, publication_complete;

static void *availability_writer(void *unused)
{
    (void)unused;bind(3);wait_flag(&removal_requested);
    scheduler_task_transaction_t transaction=scheduler_task_enter(&tasks[NORMAL]);
    CHECK(queue_detach_locked(&tasks[NORMAL]),"remove_only_ready_member");
    tasks[NORMAL].state=TASK_BLOCKED;
    tasks[NORMAL].wait_active=1;tasks[NORMAL].wait_generation=1;
    tasks[NORMAL].wait_kind=TASK_WAIT_GENERIC;
    scheduler_task_leave(&transaction);
    __atomic_store_n(&removal_complete,1,__ATOMIC_RELEASE);
    wait_flag(&publication_requested);
    transaction=scheduler_task_enter(&tasks[NORMAL]);
    tasks[NORMAL].state=TASK_READY;tasks[NORMAL].wait_active=0;
    tasks[NORMAL].wait_kind=TASK_WAIT_NONE;
    CHECK(enqueue_task_locked(&tasks[NORMAL]),"publish_ready_member");
    scheduler_task_leave(&transaction);
    __atomic_store_n(&publication_complete,1,__ATOMIC_RELEASE);
    unbind();return NULL;
}

static uint32_t empty_owner_ready;
static void *empty_owner(void *unused)
{
    (void)unused;bind(2);irq_flags_t flags=irq_save();
    scheduler_runqueue_guard_t guard;
    CHECK(scheduler_runqueue_enter(&g_scheduler_cpus[0].runqueue,false,&guard)==SCHED_RUNQ_OK,
          "empty_queue_metadata_owner");
    __atomic_store_n(&empty_owner_ready,1,__ATOMIC_RELEASE);
    wait_flag(&empty_release);
    CHECK(scheduler_runqueue_leave(&guard)==SCHED_RUNQ_OK,"empty_queue_owner_release");
    irq_restore(flags);unbind();return NULL;
}

int main(void)
{
    mode="availability-observation";initialize();unbind();bind(1);
    bool available=false;
    CHECK(scheduler_runqueue_class_hint(&g_scheduler_cpus[0].runqueue,TASK_CLASS_NORMAL,
          &available)==SCHED_RUNQ_OK && available,"initial_ready_hint_published");
    pthread_t writer;
    CHECK(!pthread_create(&writer,NULL,availability_writer,NULL),"start_availability_writer");
    __atomic_store_n(&removal_requested,1,__ATOMIC_RELEASE);wait_flag(&removal_complete);
    /* The reader's saved positive is now stale. The real locked preview must
     * reject it without a reservation, switch, reference or partial output. */
    irq_flags_t flags=irq_save();scheduler_dispatch_t selected={0};
    CHECK(!scheduler_probe_queue(1,&g_scheduler_cpus[0].runqueue,SCHED_SELECT_NORMAL,
          false,&selected) && !selected.busy && !selected.reserved && !selected.queues.count &&
          !preempt_count() && !switches[1],"stale_positive_requires_locked_revalidation");
    irq_restore(flags);
    CHECK(scheduler_runqueue_class_hint(&g_scheduler_cpus[0].runqueue,TASK_CLASS_NORMAL,
          &available)==SCHED_RUNQ_OK && !available,"last_dequeue_clears_ready_hint");
    uint64_t before[HOST_CPUS];
    for(unsigned i=0;i<HOST_CPUS;i++)before[i]=g_scheduler_cpus[i].runqueue.lease;
    for(unsigned iteration=0;iteration<32;iteration++) {
        CHECK(schedule_impl_at(0,host_now,false),"empty_idle_scan_completes");
        CHECK(host_if && !preempt_count() && !switches[1],"empty_scan_balanced_no_switch");
    }
    unsigned remote_acquisitions=0;
    for(unsigned i=0;i<HOST_CPUS;i++)if(i!=1)
        remote_acquisitions+=(unsigned)(g_scheduler_cpus[i].runqueue.lease-before[i]);
    CHECK(remote_acquisitions==0,"empty_scan_does_not_acquire_remote_queues");
    pthread_t owner;
    CHECK(!pthread_create(&owner,NULL,empty_owner,NULL),"start_empty_queue_owner");
    wait_flag(&empty_owner_ready);flags=irq_save();
    ++g_scheduler_cpus[1].pending_ticks;++g_scheduler_cpus[1].received_ticks;
    bool accepted=schedule_impl_at(0,host_now,false);
    CHECK(accepted && !g_scheduler_cpus[1].pending_ticks && !preempt_count(),
          "unrelated_empty_owner_does_not_refuse_local_idle_progress");
    irq_restore(flags);__atomic_store_n(&empty_release,1,__ATOMIC_RELEASE);
    CHECK(!pthread_join(owner,NULL),"join_empty_queue_owner");
    /* The former empty observation is not a permanent decision. A subsequent
     * ordinary selection must find the peer's newly published work. */
    __atomic_store_n(&publication_requested,1,__ATOMIC_RELEASE);wait_flag(&publication_complete);
    CHECK(!pthread_join(writer,NULL),"join_availability_writer");
    CHECK(scheduler_runqueue_class_hint(&g_scheduler_cpus[0].runqueue,TASK_CLASS_NORMAL,
          &available)==SCHED_RUNQ_OK && available,"remote_publication_is_observable");
    CHECK(schedule_impl_at(0,host_now,false),"new_remote_work_selectable");
    CHECK(g_scheduler_cpus[1].current==&tasks[NORMAL] && tasks[NORMAL].on_cpu &&
          tasks[NORMAL].current_cpu_slot==1 && tasks[NORMAL].runqueue_slot==1 && switches[1]==1,
          "hint_does_not_replace_real_remote_assignment");
    CHECK(scheduler_runqueue_class_hint(&g_scheduler_cpus[0].runqueue,TASK_CLASS_NORMAL,
          &available)==SCHED_RUNQ_OK && !available,"source_empty_after_assignment");
    CHECK(scheduler_runqueue_class_hint(&g_scheduler_cpus[1].runqueue,TASK_CLASS_NORMAL,
          &available)==SCHED_RUNQ_OK && !available,"running_task_is_not_queued_hint");
    balance();unbind();
    puts("RUNQUEUE_AVAILABILITY PASS scans=32 remote_empty_acquisitions=0 stale_positive=1 publications=1 threads=3 guest_boots=0");
    return 0;
}
