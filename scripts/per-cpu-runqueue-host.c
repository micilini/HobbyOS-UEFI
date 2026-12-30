/* Reuse the established privileged-boundary adapter. Queue/task/registry,
 * ticket, graph, validator and GS/preemption operations are the real C. */
#define main task_state_boundary_reference_main
#include "rcu-host-runtime.h"
#include "task-state-lock-host.c"
#undef main
#include "../kernel/src/core/scheduler_runqueue.h"

#define RQ(call) CHECK((call)==SCHED_RUNQ_OK, #call)
static scheduler_runqueue_t queues[2];
static task_t members[4];
static uint32_t reserve_done, reserve_release, reserve_winners;
static uint32_t independent_acquired;

static scheduler_runqueue_t *owner(const task_t *task)
{
    for (unsigned i=0;i<2;++i) if (queues[i].slot==task->runqueue_slot) return &queues[i];
    CHECK(false,"known_queue_owner");return NULL;
}

static void new_member(task_t *task, scheduler_runqueue_t *queue, int task_class)
{
    memset(task,0,sizeof(*task));list_init(&task->list);list_init(&task->registry_list);
    strcpy(task->name,"runqueue-host");task->state=TASK_READY;task->task_class=task_class;
    task->current_cpu_slot=task->last_cpu_slot=TASK_CPU_SLOT_NONE;
    task_registry_guard_t registry;
    CHECK(task_registry_enter(&registry)==TASK_REGISTRY_OK,"member_identity_guard");
    CHECK(task_registry_identify(&registry,task)==TASK_REGISTRY_OK,"member_identity");
    CHECK(task_registry_leave(&registry)==TASK_REGISTRY_OK,"member_identity_leave");
    irq_flags_t flags=irq_save();OK(task_state_init(task));task_state_guard_t state;
    OK(task_state_enter(task,handle(task),false,&state));
    scheduler_runqueue_guard_t q;RQ(scheduler_runqueue_enter(queue,false,&q));
    RQ(scheduler_runqueue_bind_private(queue,task));
    CHECK(task_registry_enter(&registry)==TASK_REGISTRY_OK,"member_publish_guard");
    CHECK(task_registry_publish(&registry,task)==TASK_REGISTRY_OK,"member_publish");
    CHECK(task_registry_leave(&registry)==TASK_REGISTRY_OK,"member_publish_leave");
    RQ(scheduler_runqueue_enqueue(queue,task,false));
    RQ(scheduler_runqueue_leave(&q));OK(task_state_leave(&state));irq_restore(flags);
}

static void count_oracle(scheduler_runqueue_t *queue)
{
    scheduler_runqueue_guard_t q;RQ(scheduler_runqueue_enter(queue,false,&q));
    uint32_t counts[2]={0};struct list_head *heads[2]={&queue->interactive,&queue->normal};
    for(unsigned c=0;c<2;++c) {
        struct list_head *node;
        list_for_each(node,heads[c]) {
            task_t *task=list_entry(node,task_t,list);
            CHECK(++counts[c]<=4,"finite_unique_population");
            CHECK(task->runqueue_slot==queue->slot && task->state==TASK_READY &&
                  !task->on_cpu && task->task_class==(c?TASK_CLASS_NORMAL:TASK_CLASS_INTERACTIVE),
                  "independent_membership_oracle");
        }
    }
    CHECK(counts[0]==queue->interactive_count && counts[1]==queue->normal_count &&
          queue->enqueued-queue->dequeued==(uint64_t)counts[0]+counts[1],
          "queue_count_conservation");
    CHECK(queue->reservations==queue->reservation_commits+queue->reservation_cancels+
          queue->reserved_count,"reservation_count_conservation");
    for(unsigned c=0;c<2;++c) {
        bool present=false;
        RQ(scheduler_runqueue_class_hint(queue,c?TASK_CLASS_NORMAL:TASK_CLASS_INTERACTIVE,&present));
        CHECK(present==(counts[c]!=0),"class_hint_matches_independent_membership");
    }
    RQ(scheduler_runqueue_leave(&q));
}

static void availability_api(void)
{
    scheduler_runqueue_t absent={0};bool out=true;
    CHECK(scheduler_runqueue_class_hint(NULL,TASK_CLASS_NORMAL,&out)==SCHED_RUNQ_INVALID && out,
          "invalid_hint_preserves_output");
    CHECK(scheduler_runqueue_class_hint(&absent,TASK_CLASS_NORMAL,&out)==SCHED_RUNQ_INVALID && out,
          "unpublished_queue_is_not_empty_queue");
    CHECK(scheduler_runqueue_class_hint(&queues[0],-1,&out)==SCHED_RUNQ_INVALID && out,
          "invalid_class_preserves_output");
    CHECK(scheduler_runqueue_class_hint(&queues[0],TASK_CLASS_NORMAL,NULL)==SCHED_RUNQ_INVALID,
          "hint_requires_output");
    __atomic_store_n(&absent.initialized,1,__ATOMIC_RELEASE);
    __atomic_store_n(&absent.class_hint,4,__ATOMIC_RELEASE);
    CHECK(scheduler_runqueue_class_hint(&absent,TASK_CLASS_NORMAL,&out)==SCHED_RUNQ_INVALID && out,
          "invalid_class_bits_preserve_output");
    irq_flags_t flags=irq_save();count_oracle(&queues[0]);count_oracle(&queues[1]);irq_restore(flags);
    ++cases;
}

static void queue_basics(void)
{
    scheduler_runqueue_guard_t q,before;memset(&q,0xa5,sizeof(q));before=q;
    CHECK(scheduler_runqueue_enter(&queues[0],false,&q)==SCHED_RUNQ_INVALID &&
        !memcmp(&q,&before,sizeof(q)),"queue_entry_requires_stable_irq_scope");
    irq_flags_t flags=irq_save();
    scheduler_runqueue_t unchanged=queues[0];
    CHECK(scheduler_runqueue_init(&queues[0],5)==SCHED_RUNQ_BUSY &&
          !memcmp(&unchanged,&queues[0],sizeof(unchanged)),"queue_cannot_be_reinitialized");
    scheduler_runqueue_pair_t pair;
    RQ(scheduler_runqueue_pair_enter(&queues[0],&queues[1],false,&pair));
    CHECK(pair.count==2 && pair.guards[0].slot==1 && pair.guards[1].slot==5,
          "queue_order_is_slot_not_address_or_direction");
    scheduler_runqueue_pair_t forged=pair;forged.guards[0].holder++;
    CHECK(scheduler_runqueue_pair_leave(&forged)==SCHED_RUNQ_NOT_HELD &&
          scheduler_runqueue_owned(&queues[0]) && scheduler_runqueue_owned(&queues[1]),
          "validate_whole_set_before_release");
    RQ(scheduler_runqueue_pair_leave(&pair));
    RQ(scheduler_runqueue_pair_enter(&queues[0],&queues[0],false,&pair));
    CHECK(pair.count==1 && preempt_count()==1,"queue_alias_owned_once");
    memset(&q,0xa5,sizeof(q));before=q;area.need_resched=1;
    CHECK(scheduler_runqueue_enter(&queues[0],true,&q)==SCHED_RUNQ_BUSY &&
          !memcmp(&q,&before,sizeof(q)) && preempt_count()==1 && area.need_resched,
          "failed_queue_try_preserves_request_scope_output");
    area.need_resched=0;RQ(scheduler_runqueue_pair_leave(&pair));
    uint64_t lease=queues[0].lease;queues[0].lease=UINT64_MAX;
    CHECK(scheduler_runqueue_enter(&queues[0],false,&q)==SCHED_RUNQ_OVERFLOW &&
          !memcmp(&q,&before,sizeof(q)) && !preempt_count() && spinlock_quiescent(&queues[0].lock),
          "queue_lease_exhaustion_has_no_partial_owner");
    queues[0].lease=lease;irq_restore(flags);cases+=6;
}

static void membership_cases(void)
{
    irq_flags_t flags=irq_save();task_state_guard_t state;
    OK(task_state_enter(&members[0],handle(&members[0]),false,&state));
    scheduler_runqueue_pair_t pair;
    RQ(scheduler_runqueue_pair_enter(&queues[0],&queues[1],false,&pair));
    uint64_t generation=queues[0].generation;
    CHECK(scheduler_runqueue_enqueue(&queues[0],&members[0],false)==SCHED_RUNQ_MEMBER &&
          queues[0].generation==generation,"duplicate_enqueue_rejected");
    CHECK(queues[0].normal.next==&members[0].list &&
          members[0].list.next==&members[1].list,"fifo_is_not_slot_arithmetic");
    uint64_t placement=members[0].runqueue_generation;
    RQ(scheduler_runqueue_move(&queues[0],&queues[1],&members[0]));
    bool moved_available=false;
    RQ(scheduler_runqueue_class_hint(&queues[1],TASK_CLASS_NORMAL,&moved_available));
    CHECK(moved_available,"move_publishes_new_destination_class");
    CHECK(members[0].runqueue_slot==1 && members[0].runqueue_generation==placement+1 &&
          scheduler_runqueue_dequeue(&queues[0],&members[0])==SCHED_RUNQ_NOT_HELD,
          "stale_owner_revalidated_after_move");
    uint32_t saved_count=queues[0].normal_count;queues[0].normal_count=UINT32_MAX;
    uint64_t old_placement=members[0].runqueue_generation;
    CHECK(scheduler_runqueue_move(&queues[1],&queues[0],&members[0])==SCHED_RUNQ_OVERFLOW &&
          members[0].runqueue_slot==1 && members[0].runqueue_generation==old_placement,
          "move_capacity_failure_preserves_membership");
    queues[0].normal_count=saved_count;
    RQ(scheduler_runqueue_move(&queues[1],&queues[0],&members[0]));
    CHECK(queues[0].normal.prev==&members[0].list,"move_appends_to_destination_fifo");
    RQ(scheduler_runqueue_dequeue(&queues[0],&members[0]));
    CHECK(scheduler_runqueue_dequeue(&queues[0],&members[0])==SCHED_RUNQ_MEMBER,
          "duplicate_dequeue_rejected");
    RQ(scheduler_runqueue_enqueue(&queues[0],&members[0],false));
    RQ(scheduler_runqueue_pair_leave(&pair));OK(task_state_leave(&state));
    count_oracle(&queues[0]);count_oracle(&queues[1]);irq_restore(flags);cases+=6;
}

static void *independent_queue(void *unused)
{
    (void)unused;bind(1);irq_flags_t flags=irq_save();scheduler_runqueue_guard_t q;
    scheduler_runqueue_result_t result=scheduler_runqueue_enter(&queues[1],true,&q);
    __atomic_store_n(&independent_acquired,result==SCHED_RUNQ_OK,__ATOMIC_RELEASE);
    if(result==SCHED_RUNQ_OK) RQ(scheduler_runqueue_leave(&q));
    irq_restore(flags);unbind();return NULL;
}

static void independent_progress(void)
{
    irq_flags_t flags=irq_save();scheduler_runqueue_guard_t q;
    RQ(scheduler_runqueue_enter(&queues[0],false,&q));pthread_t thread;
    CHECK(!pthread_create(&thread,NULL,independent_queue,NULL),"create_independent_queue_writer");
    CHECK(!pthread_join(thread,NULL),"join_independent_queue_writer");
    CHECK(__atomic_load_n(&independent_acquired,__ATOMIC_ACQUIRE) &&
          scheduler_runqueue_owned(&queues[0]),"different_queues_progress_with_other_queue_owned");
    RQ(scheduler_runqueue_leave(&q));irq_restore(flags);++cases;
}

static void *move_worker(void *argument)
{
    unsigned index=(unsigned)(uintptr_t)argument;bind(index+1);
    task_t *task=&members[index];task_registry_reference_t reference;
    CHECK(task_registry_get(handle(task),&reference)==TASK_REGISTRY_OK,"move_reference");
    for(unsigned n=0;n<2000;++n) {
        irq_flags_t flags=irq_save();task_state_guard_t state;
        OK(task_state_enter(task,reference.handle,false,&state));
        scheduler_runqueue_t *source=owner(task),*destination=source==&queues[0]?&queues[1]:&queues[0];
        scheduler_runqueue_pair_t pair;
        RQ(scheduler_runqueue_pair_enter(source,destination,false,&pair));
        RQ(scheduler_runqueue_move(source,destination,task));
        CHECK(task->runqueue_slot==destination->slot,"move_writes_destination_owner");
        for(unsigned i=0;i<2;++i) {
            bool present;
            RQ(scheduler_runqueue_class_hint(&queues[i],TASK_CLASS_NORMAL,&present));
            CHECK(present==(queues[i].normal_count!=0),"move_publishes_both_queue_hints");
        }
        RQ(scheduler_runqueue_pair_leave(&pair));OK(task_state_leave(&state));irq_restore(flags);
    }
    CHECK(task_registry_put(&reference)==TASK_REGISTRY_OK,"move_reference_release");
    unbind();return NULL;
}

static void concurrent_moves(void)
{
    /* Start the two workers on opposite queues with no imposed guest affinity. */
    irq_flags_t flags=irq_save();task_state_guard_t state;
    OK(task_state_enter(&members[1],handle(&members[1]),false,&state));
    scheduler_runqueue_pair_t pair;RQ(scheduler_runqueue_pair_enter(&queues[0],&queues[1],false,&pair));
    RQ(scheduler_runqueue_move(&queues[0],&queues[1],&members[1]));
    RQ(scheduler_runqueue_pair_leave(&pair));OK(task_state_leave(&state));irq_restore(flags);
    pthread_t threads[2];
    for(unsigned i=0;i<2;++i) CHECK(!pthread_create(&threads[i],NULL,move_worker,(void *)(uintptr_t)i),"create_move_worker");
    for(unsigned i=0;i<2;++i) CHECK(!pthread_join(threads[i],NULL),"join_move_worker");
    CHECK(members[0].runqueue_slot==5 && members[1].runqueue_slot==1,
          "opposite_direction_move_parity");
    flags=irq_save();count_oracle(&queues[0]);count_oracle(&queues[1]);irq_restore(flags);++cases;
}

static void *reserve_worker(void *argument)
{
    unsigned slot=(unsigned)(uintptr_t)argument;bind(slot);
    task_registry_reference_t reference;
    CHECK(task_registry_get(handle(&members[2]),&reference)==TASK_REGISTRY_OK,"reserve_reference");
    irq_flags_t flags=irq_save();scheduler_runqueue_guard_t q;
    RQ(scheduler_runqueue_enter(&queues[0],false,&q));
    scheduler_runqueue_result_t result=scheduler_runqueue_reserve(&queues[0],&reference,slot,slot+100);
    CHECK(result==SCHED_RUNQ_OK || result==SCHED_RUNQ_RESERVED,"reservation_has_one_winner");
    if(result==SCHED_RUNQ_OK) __atomic_add_fetch(&reserve_winners,1,__ATOMIC_RELAXED);
    RQ(scheduler_runqueue_leave(&q));irq_restore(flags);
    __atomic_add_fetch(&reserve_done,1,__ATOMIC_RELEASE);
    while(!__atomic_load_n(&reserve_release,__ATOMIC_ACQUIRE)) spin_cpu_relax();
    if(result==SCHED_RUNQ_OK) {
        flags=irq_save();RQ(scheduler_runqueue_enter(&queues[0],false,&q));
        CHECK(scheduler_runqueue_unreserve(&queues[0],&reference,slot,slot+101,false)==SCHED_RUNQ_STALE,
              "stale_reservation_cannot_cancel_winner");
        RQ(scheduler_runqueue_unreserve(&queues[0],&reference,slot,slot+100,false));
        RQ(scheduler_runqueue_leave(&q));irq_restore(flags);
    }
    CHECK(task_registry_put(&reference)==TASK_REGISTRY_OK,"reservation_reference_release");
    unbind();return NULL;
}

static void competing_reservations(void)
{
    pthread_t threads[2];
    for(unsigned i=0;i<2;++i) CHECK(!pthread_create(&threads[i],NULL,reserve_worker,(void *)(uintptr_t)(i+1)),"create_selector");
    while(__atomic_load_n(&reserve_done,__ATOMIC_ACQUIRE)!=2) spin_cpu_relax();
    CHECK(__atomic_load_n(&reserve_winners,__ATOMIC_ACQUIRE)==1,"one_ready_task_cannot_be_reserved_twice");
    irq_flags_t flags=irq_save();task_state_guard_t state;
    OK(task_state_enter(&members[2],handle(&members[2]),false,&state));
    scheduler_runqueue_guard_t q;RQ(scheduler_runqueue_enter(&queues[0],false,&q));
    CHECK(scheduler_runqueue_dequeue(&queues[0],&members[2])==SCHED_RUNQ_RESERVED &&
          queues[0].reserved_count==1,"reservation_retains_membership");
    bool available=false;
    RQ(scheduler_runqueue_class_hint(&queues[0],TASK_CLASS_INTERACTIVE,&available));
    CHECK(available,"reservation_does_not_hide_interactive_availability");
    task_registry_reference_t own;
    CHECK(task_registry_get(handle(&members[2]),&own)==TASK_REGISTRY_OK,"observer_reference");
    task_registry_guard_t registry;
    CHECK(task_registry_enter(&registry)==TASK_REGISTRY_OK,"reference_claim_guard");
    CHECK(task_registry_claim_reference(&registry,&own)==TASK_REGISTRY_REFERENCED,
          "selection_reference_blocks_terminal_claim");
    CHECK(task_registry_leave(&registry)==TASK_REGISTRY_OK,"reference_claim_leave");
    CHECK(task_registry_put(&own)==TASK_REGISTRY_OK,"observer_reference_release");
    RQ(scheduler_runqueue_leave(&q));OK(task_state_leave(&state));irq_restore(flags);
    __atomic_store_n(&reserve_release,1,__ATOMIC_RELEASE);
    for(unsigned i=0;i<2;++i) CHECK(!pthread_join(threads[i],NULL),"join_selector");
    flags=irq_save();count_oracle(&queues[0]);irq_restore(flags);cases+=3;
}

static void order_fault(const char *name)
{
    negative=name;irq_save();scheduler_runqueue_guard_t first,second;
    if(!strcmp(name,"reverse-queue-order")) {
        RQ(scheduler_runqueue_enter(&queues[0],false,&first));
        (void)scheduler_runqueue_enter(&queues[1],false,&second);
    } else if(!strcmp(name,"registry-before-queue")) {
        task_registry_guard_t registry;CHECK(task_registry_enter(&registry)==TASK_REGISTRY_OK,"fault_registry_guard");
        (void)scheduler_runqueue_enter(&queues[0],false,&first);
    } else if(!strcmp(name,"queue-before-task")) {
        RQ(scheduler_runqueue_enter(&queues[0],false,&first));
        task_state_guard_t state;(void)task_state_enter(&members[0],handle(&members[0]),false,&state);
    } else CHECK(false,"known_order_fault");
    CHECK(false,"invalid_lock_order_was_accepted");
}

#ifndef RUNQUEUE_HOST_MAIN
#define RUNQUEUE_HOST_MAIN main
#endif
int RUNQUEUE_HOST_MAIN(int argc,char **argv)
{
    bind(0);CHECK(task_registry_init() && rcu_host_boot(4),"registry_bootstrap");
    irq_flags_t flags=irq_save();
    /* Reverse address/slot order deliberately; slots are not APIC IDs. */
    RQ(scheduler_runqueue_init(&queues[0],5));RQ(scheduler_runqueue_init(&queues[1],1));
    irq_restore(flags);
    new_member(&members[0],&queues[0],TASK_CLASS_NORMAL);
    new_member(&members[1],&queues[0],TASK_CLASS_NORMAL);
    new_member(&members[2],&queues[0],TASK_CLASS_INTERACTIVE);
    new_member(&members[3],&queues[1],TASK_CLASS_INTERACTIVE);
    if(argc==2) order_fault(argv[1]);
    CHECK(argc==1,"host_arguments");
    availability_api();queue_basics();membership_cases();independent_progress();concurrent_moves();competing_reservations();
    task_registry_stats_t stats;CHECK(task_registry_stats(&stats)==TASK_REGISTRY_OK,"final_registry_stats");
    CHECK(!stats.references_current && stats.references_acquired==stats.references_released,
          "all_queue_lifetime_references_balanced");
    CHECK(!g_lock_graph.failure.error && !preempt_count() && host_if,"queue_validator_and_scope_clean");
    printf("PER_CPU_RUNQUEUE_HOST PASS cases=%u moves=4000 selectors=2 independent_queues=2 references=%llu\n",
           cases,(unsigned long long)stats.references_acquired);
    unbind();return 0;
}
