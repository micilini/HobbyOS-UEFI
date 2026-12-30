/* The shared fixture supplies a real kill, two blocked exit callbacks,
 * two remote publications, inbox drains, three pulls and terminal cleanup.
 * Add real timer nodes during the first off-CPU exit wait. */
#define TIMER_BASE_LIFETIME 1
#include "task-lifecycle-host.c"
#undef main

static timer_handle_t pending,late;
static uint32_t dispatching,inspected;
static unsigned early_callbacks;
static void first_callback(void *unused)
{
    CHECK(!unused && !host_if && !preempt_count(),"unlocked_first_callback");
    ++early_callbacks;
}
static void arm_exit_wait(uint64_t generation)
{
    CHECK(cpu_local_slot_raw()==0 && generation==timer_generation,"exit_producer_identity");
    task_id_t id=subject.id;
    uint64_t life=subject.lifecycle_generation;
    timer_handle_t invalid={40,50};
    CHECK(!timers_arm_task_wake(1,id,life+1,generation,TASK_WAKE_TIMEOUT,&invalid) &&
          !invalid.id && !invalid.generation &&
          !timers_arm_task_wake(1,id,life,generation+1,TASK_WAKE_TIMEOUT,&invalid) &&
          !invalid.id && !invalid.generation && snapshot().task_wake_timer_refs==1,
          "bad_wait_or_lifecycle_has_no_obligation");
    CHECK(timers_arm_task_wake(60000,id,life,generation,TASK_WAKE_TIMEOUT,&pending) &&
          timers_handle_owner(pending)==0,"pending_exit_reference");
    on_cpu(PEER);
    CHECK(timers_add(0,first_callback,NULL)==0 &&
          timers_arm_task_wake(0,id,life,generation,TASK_WAKE_TIMEOUT,&late) &&
          timers_handle_owner(late)==PEER && snapshot().task_wake_timer_refs==3,
          "all_bases_pin_same_lifetime");
    on_cpu(0);
}

extern bool __real_scheduler_task_timer_ref_release_by_identity(task_id_t,uint64_t,uint64_t);
bool __wrap_scheduler_task_timer_ref_release_by_identity(task_id_t id,uint64_t life,uint64_t wait)
{
    if (cpu_local_slot_raw()==PEER && wait==timer_generation) {
        CHECK(!host_if && !preempt_count() && id==subject.id && life==subject.lifecycle_generation &&
              timers_test_dispatch_active(late),"pause_after_stale_before_release");
        signal_peer(&dispatching);wait_flag(&inspected);
    }
    return __real_scheduler_task_timer_ref_release_by_identity(id,life,wait);
}
static void *drain_late(void *arg)
{
    (void)arg;bind(PEER);
    irq_flags_t flags=irq_save();
    CHECK(timers_poll_at(PEER,timer_get_uptime_ms())==TIMER_POLL_COMPLETE,"second_dispatch");
    irq_restore(flags);unbind();return NULL;
}
static void deferred(unsigned references)
{
    inspect_claim=true;
    CHECK(snapshot().task_wake_timer_refs==references && !scheduler_reap_zombies(0) &&
          !freed_tasks && snapshot().reap_defer_mask_last==TASK_REAP_DEFER_TIMER_REFS,
          "all_timer_bases_guard_terminal_storage");
    inspect_claim=false;
}
static void expect_backlog(uint32_t linked,uint32_t dispatching,const char *reason)
{
    timer_stats_t sample;
    bool drained=timers_test_backlog_drained(&sample);
    if (sample.claimed_now!=linked || sample.dispatching_now!=dispatching ||
        drained!=(!linked && !dispatching)) {
        fprintf(stderr,"TIMER_ASSERT %s\n",reason);
        abort();
    }
}
int main(int argc,char **argv)
{
    CHECK(argc==2 && !strcmp(argv[1],"retirement"),"lifetime_case");
    mode="callbacks";setup();timers_init();pull(PULLER);
    CHECK(scheduler_request_kill(subject.id)==TASK_KILL_ACCEPTED,"kill_before_timer_exit");
    finish_subject(true);
    task_snapshot_t state=snapshot();
    CHECK(callback_returns==2 && pulls==3 && state.wait_generation>timer_generation &&
          state.timer_ref_acquires==3 && !state.timer_ref_releases,
          "both_generations_complete_while_timers_remain");
    CHECK(scheduler_task_timer_ref_release_by_identity(subject.id,subject.lifecycle_generation,
          timer_generation),"return_inherited_pin");
    deferred(2);
    CHECK(timers_cancel(pending)==TIMER_CANCELLED &&
          timers_cancel(pending)==TIMER_CANCEL_NOT_FOUND,"cancel_remote_terminal");
    deferred(1);
    on_cpu(PEER);irq_flags_t flags=irq_save();
    CHECK(timers_poll_at(PEER,timer_get_uptime_ms())==TIMER_POLL_COMPLETE && early_callbacks==1,
          "retain_second_claim");
    irq_restore(flags);on_cpu(0);
    CHECK(timers_cancel(late)==TIMER_CANCEL_ALREADY_CLAIMED,"preserve_claimed_pin");
    expect_backlog(1,0,"linked_claim_not_drained");
    deferred(1);
    pthread_t peer=spawn(drain_late);
    wait_flag(&dispatching);
    CHECK(timers_cancel(late)==TIMER_CANCEL_ALREADY_CLAIMED,"preserve_dispatch_pin");
    expect_backlog(0,1,"active_dispatch_not_drained");
    timer_stats_t stats;timers_get_stats(&stats);
    CHECK(!stats.pending && !stats.claimed_now && stats.stale_task_wakes==1 &&
          stats.task_refs_acquired==2 && stats.task_refs_released==1,"empty_lists_still_pinned");
    deferred(1);
    signal_peer(&inspected);join_peer(peer);
    state=snapshot();timers_get_stats(&stats);
    CHECK(!state.task_wake_timer_refs && state.timer_ref_releases==3 &&
          stats.task_refs_released==2 && stats.dispatched==2 &&
          timers_cancel(late)==TIMER_CANCEL_NOT_FOUND && timers_validate(),"exact_terminal_release");
    expect_backlog(0,0,"release_drained");
    /* Reproduce a completed callback with two unrelated claims behind it. */
    on_cpu(PEER);
    timer_handle_t head;
    CHECK(timers_add_callback(0,first_callback,NULL,&head) &&
          !timers_add(0,first_callback,NULL) && !timers_add(0,first_callback,NULL),
          "background_arrivals");
    for (unsigned i=0;i<3;++i) {
        flags=irq_save();
        CHECK(timers_poll_at(PEER,timer_get_uptime_ms())==TIMER_POLL_COMPLETE,"background_poll");
        irq_restore(flags);
        CHECK(early_callbacks==2+i && timers_cancel(head)==TIMER_CANCEL_NOT_FOUND,
              "first_callback_retired");
        expect_backlog(2-i,0,"background_drain");
    }
    on_cpu(0);
    reap();balance();unbind();
    puts("TIMER_LIFETIME PASS pins=3 released=3 retirement=1 guest_boots=0");
    return 0;
}
