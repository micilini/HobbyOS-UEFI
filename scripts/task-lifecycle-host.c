/* The existing host supplies CPU-local GS, IF, monotonic clock, allocator
 * and stack transfer seams. All decisions, wait links, task lookups, exit
 * listeners, accounting, queue movement and reclamation use kernel code. */
#define HOBBYOS_IDLE_PULL_HOST_TEST 1
#define HOBBYOS_REMOTE_WAKE_HOST_TEST 1
#define HOBBYOS_REAP_SNAPSHOT_HOST 1
static _Thread_local unsigned host_irq_depth, host_in_epilogue;
static void idle_pull_host_resume(_Bool);
static void idle_pull_host_return(void);
#define main inherited_runqueue_main
#include "per-cpu-runqueue-scheduler-host.c"
#undef main
#include "../kernel/src/core/irq_bootstrap.h"
irq_bootstrap_state_t irq_bootstrap_state(void) { return IRQ_BOOTSTRAP_SERVICES_ACTIVE; }
cpu_slot_t smp_bsp_cpu_slot(void) { return 0; }
#include <setjmp.h>
#include "../kernel/src/core/timers.h"

enum { PULLER=2, HELPER=1, PEER=3 };
static task_handle_t subject;
static unsigned allocations, cleanups, notifications, pulls, departures;
static unsigned callback_wait, callback_returns, z_handoffs;
static uint64_t timer_generation, recorded_time;
static task_lifecycle_exit_event_t notified;
static _Thread_local jmp_buf terminal;
static _Thread_local bool leave_stack, pulling, blocked_return;
static uint32_t begin_kill, kill_done, published, resume_sender;
static task_kill_result_t kill_result;
static uint32_t claim_unlinked, claim_checked, marked, changed;
static uint32_t holding_registry, release_registry;
static _Thread_local bool expect_refusal, inspect_claim;
static _Thread_local uint64_t churn_sequence;
static _Thread_local unsigned churn_count;
static _Thread_local bool churn;
static _Thread_local bool observe_claim, observe_cut;
static unsigned claim_peer_count, claim_winner_count;
static task_snapshot_result_t cut_result;
static task_snapshot_t cut_page[HOST_TASKS+3];
static task_exit_reason_t intended;
static bool named(const char *s) { return !strcmp(mode,s); }
static void signal_peer(uint32_t *p) { __atomic_store_n(p,1,__ATOMIC_RELEASE); }
static pthread_t spawn(void *(*fn)(void *))
{
    pthread_t id;
    CHECK(!pthread_create(&id,NULL,fn,NULL),"create_peer");
    return id;
}
static void join_peer(pthread_t id) { CHECK(!pthread_join(id,NULL),"join_peer"); }
static void on_cpu(unsigned slot) { unbind();bind(slot); }
static void advance(uint64_t ns) { __atomic_add_fetch(&host_now,ns,__ATOMIC_SEQ_CST); }
static void cleanup(void *);
static void listener(const task_lifecycle_exit_event_t *,void *);
static void migrate_waiter(void);

bool kernel_stack_acquire(stack_handle_t *owner,void **base)
{
    CHECK(!preempt_count() && allocations<16,"stack_mapping_in_blockable_scope");
    *owner=(stack_handle_t){1,STACK_CPU_SLOTS+HOST_TASKS+allocations++};
    *base=aligned_alloc(4096,HOBBYOS_KERNEL_STACK_SIZE);
    return *base!=NULL;
}
bool kernel_stack_bind_task(stack_handle_t owner,uint64_t id,uint64_t life,const char *name)
{ return owner.generation && id && life && name; }
bool kernel_stack_publish(stack_handle_t owner) { return owner.generation!=0; }
void kernel_stack_discard(stack_handle_t owner) { (void)owner;abort(); }
void thread_wrapper(void) { abort(); }
const SmpCpuInfo *smp_cpu_by_slot_const(cpu_slot_t slot)
{ return slot<g_cpu_count ? &g_cpus[slot] : NULL; }
static void entry(void *ctx) { (void)ctx;abort(); }
bool scheduler_idle_test_hold(void) { abort(); }
void scheduler_ipi_test_idle(void) { abort(); }
void remote_wake_host_ticket(uintptr_t lock)
{ (void)lock;CHECK(!pulling,"idle_does_not_take_a_ticket_before_assignment"); }
void remote_wake_host_serial(uint64_t n) { (void)n; }
void remote_wake_host_boundary(unsigned point,uint32_t index)
{
    if (point==3 && named("before-notice") && cpu_local_slot_raw()==HELPER) {
        CHECK(g_wake_cells[index].generation && g_wake_cells[index].value.owner.id==subject.id &&
              g_wake_cells[index].value.owner.lifecycle_generation==subject.lifecycle_generation,
              "published_cell_carries_the_exact_lifetime");
        signal_peer(&published);
        wait_flag(&resume_sender);
    }
}

static void await_ticket(task_t *t)
{
    uint64_t until=host_deadline()+10000000000ULL;
    for (;;) {
        if (spinlock_waiter_present(&t->state_lock)) return;
        CHECK(host_deadline()<until,"peer_did_not_reach_state_ticket");
        sched_yield();
    }
}
static void *killer(void *unused)
{
    (void)unused;bind(HELPER);wait_flag(&begin_kill);
    kill_result=scheduler_request_kill(subject.id);
    signal_peer(&kill_done);unbind();return NULL;
}
static void observe_switch(task_t *from,task_t *to,void *state,uint64_t seq)
{
    scheduler_cpu_state_t *cpu=state;
    CHECK(!expect_refusal,"registry_refusal_cannot_assign");
    CHECK(!host_if && cpu->handoff.active && cpu->handoff.sequence==seq &&
          cpu->handoff.prev==from && cpu->handoff.next==to && from->on_cpu &&
          !to->on_cpu && !to->reservation_sequence && to->queue_membership==TASK_QUEUE_NONE &&
          !scheduler_coordination_owned() && cpu->handoff.queue_guard.queue==&cpu->runqueue,
          "exclusive_assignment_and_physical_lock_set");
    if (pulling) {
        pulling=false;
        CHECK(to->id==subject.id && to->lifecycle_generation==subject.lifecycle_generation &&
              from==cpu->idle && to->state==TASK_READY && to->runqueue_slot==cpu->slot,
              "pulled_subject_detached_on_destination");
        if (named("pull-kill") && !pulls) {
            signal_peer(&begin_kill);
            await_ticket(to);
            CHECK(!to->kill_pending && !__atomic_load_n(&kill_done,__ATOMIC_ACQUIRE),
                  "kill_waits_on_transferred_task_lock");
        }
        ++pulls;
    }
    if (from->id!=subject.id) return;
    if (from->state==TASK_ZOMBIE) {
        CHECK(from->lifecycle_notify_completed && from->cleanup_done &&
              !from->lifecycle_notify_failed && !from->wait_active && !from->deferred_ready &&
              from->wake_intent.stage==TASK_WAKE_INTENT_NONE && !from->reap_claimed,
              "terminal_before_off_cpu_has_no_publication");
        ++z_handoffs;leave_stack=true;
    } else if (callback_wait) {
        CHECK(from->exit_started && from->wait_active && from->state==TASK_SLEEPING,
              "exit_can_block_before_terminal_commit");
        blocked_return=true;
    } else if (from->deferred_ready) {
        CHECK(from->wake_intent.stage==TASK_WAKE_INTENT_DEPARTURE &&
              from->queue_membership==TASK_QUEUE_NONE && from->registry_references==1 &&
              g_wake_stats.delivery_pins==1 && !g_wake_stats.ready,
              "departure_pin_and_no_early_ready");
        ++departures;
    }
}

static void idle_pull_host_return(void)
{
    if (leave_stack) {
        leave_stack=false;
        CHECK(!preempt_count() && !host_if && !g_lock_graph.count[cpu_local_slot_raw()],
              "physical_exit_discharges_the_transferred_set");
        longjmp(terminal,1); /* no execution on the retired context */
    }
    if (blocked_return) { blocked_return=false;migrate_waiter(); }
}
static void idle_pull_host_resume(bool halt)
{
    if (expect_refusal) {
        CHECK(!halt && pulling && interrupts_reschedule_pending() && !host_if &&
              !preempt_count() && !g_lock_graph.count[cpu_local_slot_raw()],
              "busy_registry_keeps_request_without_sleep_or_assignment");
        pulling=false;expect_refusal=false;host_if=true;
        return;
    }
    CHECK(!halt && !host_if && !preempt_count() && !pulling,"handoff_returns_without_halt");
    host_if=true;
}

static void pull(unsigned slot)
{
    if (cpu_local_slot_raw()!=slot) on_cpu(slot);
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[slot];
    irq_flags_t f=irq_save();
    bool retry=named("snapshot-busy") && release_registry;
    CHECK(scheduler_idle_owner()==cpu && scheduler_idle_pending(cpu)==retry &&
          !!interrupts_reschedule_pending()==retry &&
          !cpu->runqueue.normal_count && !cpu->runqueue.interactive_count,
          "idle_entry_has_only_the_expected_retry");
    irq_restore(f);
    uint64_t sequence=cpu->handoff.finished_count;
    pulling=true;
    scheduler_idle_wait();
    CHECK(cpu->current->id==subject.id && cpu->current->lifecycle_generation==subject.lifecycle_generation &&
          cpu->current->on_cpu && cpu->current->current_cpu_slot==slot &&
          cpu->handoff.finished_count==sequence+1 && !cpu->received_ticks && host_if,
          "idle_assignment_finishes_on_the_same_identity");
}
static task_snapshot_t snapshot(void)
{
    task_snapshot_t s;
    CHECK(scheduler_snapshot_task_by_handle(subject,&s) && s.id==subject.id &&
          s.lifecycle_generation==subject.lifecycle_generation,"live_handle_returns_a_copy");
    return s;
}

static void create(void)
{
    task_create_options_t options={.name="lifecycle-host",.task_class=TASK_CLASS_NORMAL,
        .flags=TASK_FLAG_SYSTEM|TASK_FLAG_KILLABLE,.cleanup_fn=cleanup,.cleanup_ctx=&subject};
    CHECK(thread_create_ex_handle(entry,NULL,&options,&subject) && subject.id &&
          subject.lifecycle_generation,"create_and_publish_killable_subject");
    task_registry_reference_t ref;
    CHECK(task_registry_get(subject,&ref)==TASK_REGISTRY_OK,"identify_stack_allocation");
    retirement_task=ref.task; /* allocator bookkeeping only, never passed to a worker */
    CHECK(task_registry_put(&ref)==TASK_REGISTRY_OK,"release_allocation_lookup");
}
static void setup(void)
{
    initialize();
    for (unsigned i=0;i<HOST_CPUS;i++) areas[i].preempt_active=1;
    host_switch_observer=observe_switch;
    task_lifecycle_init();
    /* Remove the inherited fixture's unrelated READY competitor. */
    scheduler_task_transaction_t tr=scheduler_task_enter_coordinated(&tasks[NORMAL]);
    CHECK(queue_detach_locked(&tasks[NORMAL]),"withdraw_unrelated_fixture");
    tasks[NORMAL].state=TASK_BLOCKED;
    tasks[NORMAL].wait_active=1;
    tasks[NORMAL].wait_generation=1;
    tasks[NORMAL].wait_kind=TASK_WAIT_GENERIC;
    scheduler_task_leave(&tr);
    if (named("notify-failure")) {
        task_lifecycle_exit_event_t prior={.task_id=91,.lifecycle_generation=91,
            .reason=TASK_EXIT_NORMAL,.zombie_generation=g_next_zombie_generation,
            .exit_started_ns=1,.cleanup_completed_ns=2,.notification_ns=3};
        CHECK(task_lifecycle_publish_exit(&prior),"prime_duplicate_notification_control");
    }
    CHECK(task_lifecycle_register_exit_listener(listener,&subject),"register_exit_listener");
    create();
}

#ifdef TIMER_BASE_LIFETIME
static void arm_exit_wait(uint64_t generation);
#endif
static void *wake_callback(void *unused)
{
    (void)unused;bind(0);
    task_snapshot_t s=snapshot();
    CHECK(s.exit_started && !s.on_cpu && s.wait_active && s.state==TASK_SLEEPING &&
          !!s.cleanup_done==(callback_wait==2) &&
          !!s.lifecycle_notify_started==(callback_wait==2) &&
          !s.lifecycle_notify_completed && !s.reap_claimed,"unfinished_exit_not_terminal");
    CHECK(scheduler_request_kill(subject.id)==TASK_KILL_ALREADY_EXITING,
          "exiting_kill_never_cancels_callback");
    CHECK(!scheduler_reap_zombies(0),"no_reap_during_exit_wait");
#ifdef TIMER_BASE_LIFETIME
    if (callback_wait==1) arm_exit_wait(s.wait_generation);
#endif
    if (callback_wait==2) {
        CHECK(s.wait_generation>timer_generation &&
              scheduler_wake_task_by_identity(subject.id,subject.lifecycle_generation,
                timer_generation,TASK_WAKE_TIMEOUT)==SCHED_WAKE_NO_MATCH,
              "old_timer_does_not_wake_new_wait");
    }
    CHECK(scheduler_wake_task_by_identity(subject.id,subject.lifecycle_generation,
          s.wait_generation,TASK_WAKE_SIGNAL)==SCHED_WAKE_WON,
          "exit_started_allows_the_live_wait");
    CHECK(scheduler_wake_task_by_identity(subject.id,subject.lifecycle_generation,
          s.wait_generation,TASK_WAKE_TIMEOUT)==SCHED_WAKE_NO_MATCH,
          "callback_has_one_wait_winner");
    unbind();return NULL;
}

static void migrate_waiter(void)
{
    unsigned old=cpu_local_slot_raw(),target=callback_wait==1?PEER:HELPER;
    CHECK(old!=target && !host_if && !preempt_count() &&
          g_scheduler_cpus[old].current==g_scheduler_cpus[old].idle,
          "callback_off_cpu_before_wake");
    join_peer(spawn(wake_callback));
    CHECK(remote_wake_pending(&g_scheduler_cpus[old].inbox) &&
          g_wake_stats.delivery_pins==1,"callback_publication_holds_pin");
    host_drain(old);
    CHECK(!g_wake_stats.delivery_pins && !remote_wake_pending(&g_scheduler_cpus[old].inbox),
          "drain_closes_callback_pin");
    /* The waiting stack can resume on a different idle CPU only after
     * that CPU has performed a real selection and finish. */
    irq_restore(512);
    pull(target);
    (void)irq_save();
    ++callback_returns;
}
static void callback_block(unsigned phase)
{
    scheduler_wait_admission_t admission;
    CHECK(scheduler_wait_admit(&admission,0),"callback_wait_is_blockable");
    unsigned old=cpu_local_slot_raw();
    irq_flags_t f=irq_save();task_block_token_t token;
    CHECK(scheduler_prepare_block_interruptible(NULL,TASK_SLEEPING,TASK_WAIT_TIMER_SLEEP,
          0,&token,&admission)==SCHED_BLOCK_PREPARED,"accepted_kill_does_not_restart_exit");
    if (phase==1) {
        timer_generation=token.wait_generation;
        CHECK(scheduler_task_timer_ref_acquire_locked(token.task,token.lifecycle_generation,
              timer_generation),"old_timer_owns_a_real_pin");
    }
    callback_wait=phase;
    CHECK(scheduler_commit_block(&token)==TASK_WAIT_RESULT_OK && !token.task && !token.prepared,
          "callback_commit_returns_winning_reason");
    callback_wait=0;
    CHECK(cpu_local_slot_raw()!=old && get_current_task()->id==subject.id,
          "callback_relearns_current_cpu");
    irq_restore(f);
}

static void cleanup(void *ctx)
{
    CHECK(ctx==&subject && ++cleanups==1,"one_cleanup_invocation");
    CHECK(host_if && !preempt_count() && !g_lock_graph.count[cpu_local_slot_raw()] &&
          !task_cancel_requested(),"cleanup_without_scheduler_ownership");
    task_cancel_point();
    task_snapshot_t s=snapshot();
    CHECK(s.exit_started && s.cleanup_started && !s.cleanup_done && !s.lifecycle_notify_started &&
          s.exit_reason==intended && s.on_cpu,"cleanup_observes_fixed_reason");
    if (named("exit-twice")) thread_exit_normal();
    if (named("callbacks")) callback_block(1);
    advance(7000);
}
static void listener(const task_lifecycle_exit_event_t *event,void *ctx)
{
    CHECK(ctx==&subject && ++notifications==1 && cleanups==1,"one_listener_after_cleanup");
    CHECK(host_if && !preempt_count() && !g_lock_graph.count[cpu_local_slot_raw()] &&
          event->task_id==subject.id && event->lifecycle_generation==subject.lifecycle_generation &&
          event->reason==intended && event->zombie_generation &&
          event->last_cpu_slot==cpu_local_slot_raw() && !strcmp(event->name,"lifecycle-host"),
          "listener_receives_the_cleaned_owner");
    task_snapshot_t s=snapshot();
    CHECK(s.cleanup_done && s.lifecycle_notify_started && !s.lifecycle_notify_completed &&
          s.state==TASK_RUNNING && !s.reap_claimed &&
          scheduler_request_kill(subject.id)==TASK_KILL_ALREADY_EXITING,
          "notification_is_live_until_callback_returns");
    notified=*event;
    CHECK(!task_lifecycle_unregister_exit_listener(listener,ctx),
          "unregister_busy_keeps_inflight_context_alive");
    if (named("callbacks")) callback_block(2);
    advance(13000);
}
static void finish_subject(bool killed)
{
    intended=killed ? TASK_EXIT_KILLED : TASK_EXIT_NORMAL;
    CHECK(task_cancel_requested()==killed,"cooperative_request_visible_to_owner");
    advance(11000);
    if (!setjmp(terminal)) {
        if (killed && !named("normal-pending")) task_cancel_point();
        else thread_exit_normal();
        CHECK(false,"exit_must_transfer_control");
    }
    irq_restore(512);
    task_snapshot_t s=snapshot();
    CHECK(s.state==TASK_ZOMBIE && !s.on_cpu && s.current_cpu_slot==TASK_CPU_SLOT_NONE &&
          !s.wait_active && s.queue_membership==TASK_QUEUE_NONE && !s.deferred_ready &&
          s.cleanup_done && s.lifecycle_notify_completed && !s.lifecycle_notify_failed &&
          s.exit_reason==intended && s.kill_request_count==(uint64_t)killed &&
          s.cancellation_points==(uint64_t)killed && z_handoffs==1 &&
          s.zombie_generation==notified.zombie_generation && g_kill_stats.cleanup_callbacks_invoked==1,
          "terminal_identity_reason_and_single_cleanup");
    CHECK(s.runtime_ns_total==31000 && notified.runtime_ns_total==18000,
          "runtime_charged_to_actual_owner_once");
    recorded_time=s.runtime_ns_total;
    CHECK(task_lifecycle_unregister_exit_listener(listener,&subject),"listener_context_released");
    task_lifecycle_stats_t stats;
    task_lifecycle_get_stats(&stats);
    CHECK(cleanups==1 && notifications==1 && stats.published==1 && stats.callbacks_invoked==1 &&
          stats.unregister_busy==1 && !stats.listeners && !stats.callbacks_in_flight,
          "exactly_once_notification_accounting");
    CHECK(scheduler_request_kill(subject.id)==TASK_KILL_ALREADY_ZOMBIE,
          "terminal_kill_is_idempotent");
}
static void gone(void)
{
    task_snapshot_t out,prior;
    memset(&out,0xa5,sizeof(out));memcpy(&prior,&out,sizeof(out));
    CHECK(!scheduler_snapshot_task_by_handle(subject,&out) &&
          !scheduler_snapshot_task_by_id(subject.id,&out) && !memcmp(&prior,&out,sizeof(out)),
          "removed_identity_does_not_publish_a_row");
    CHECK(scheduler_request_kill(subject.id)==TASK_KILL_ERR_NOT_FOUND,
          "no_kill_after_claim");
}
static void released(void)
{
    gone();
    CHECK(!scheduler_reap_zombies(0) && freed_tasks==1 && retired_stacks==1 &&
          !g_reaper_stats.current_zombies && !g_reaper_stats.free_inflight &&
          g_reaper_stats.claimed==1 && g_reaper_stats.reaped==1 &&
          !g_reaper_stats.refs_current && !g_wake_stats.delivery_pins,
          "single_claim_single_retirement_and_zero_debt");
    for (unsigned n=0;n<STACK_TASK_SLOTS;++n)
        CHECK(!g_wake_cells[n].generation,"every_transport_cell_released");
}
static void reap(void)
{
    CHECK(reap_and_drain(0)==1,"terminal_becomes_reapable");
    released();
}

static void public_results(void)
{
    task_snapshot_t s,before;
    memset(&s,0x33,sizeof(s));memcpy(&before,&s,sizeof(s));
    task_handle_t stale={subject.id,subject.lifecycle_generation+1};
    task_registry_reference_t ref={0};
    CHECK(task_registry_get(stale,&ref)==TASK_REGISTRY_STALE && !ref.task &&
          !scheduler_snapshot_task_by_handle(stale,&s) && !memcmp(&s,&before,sizeof(s)),
          "stale_handle_never_borrows_a_different_lifecycle");
    CHECK(scheduler_request_kill(TASK_ID_INVALID)==TASK_KILL_ERR_INVALID &&
          scheduler_request_kill(UINT64_MAX)==TASK_KILL_ERR_NOT_FOUND &&
          scheduler_request_kill(tasks[0].id)==TASK_KILL_ERR_PROTECTED &&
          scheduler_request_kill(tasks[RUNNER].id)==TASK_KILL_ERR_NOT_KILLABLE &&
          !tasks[0].kill_pending && !tasks[RUNNER].kill_pending,"public_refusal_classes");
    CHECK(scheduler_request_kill(subject.id)==TASK_KILL_ACCEPTED &&
          scheduler_request_kill(subject.id)==TASK_KILL_ALREADY_PENDING &&
          snapshot().kill_request_count==1,"pending_request_is_idempotent");
}
static void callback_case(void)
{
    pull(PULLER);
    CHECK(scheduler_request_kill(subject.id)==TASK_KILL_ACCEPTED,"kill_before_exit");
    finish_subject(true);
    task_snapshot_t s=snapshot();
    CHECK(callback_returns==2 && pulls==3 && s.task_wake_timer_refs==1 &&
          s.wait_generation>timer_generation && s.timer_ref_acquires==1 && !s.timer_ref_releases,
          "old_timer_pin_survives_both_migrations");
    inspect_claim=true;
    CHECK(!scheduler_reap_zombies(0) && !freed_tasks &&
          snapshot().reap_defer_mask_last==TASK_REAP_DEFER_TIMER_REFS,
          "old_timer_pin_alone_prevents_reclamation");
    inspect_claim=false;
    CHECK(!scheduler_task_timer_ref_release_by_identity(subject.id,subject.lifecycle_generation+1,
          timer_generation) && snapshot().task_wake_timer_refs==1,"timer_release_requires_owner_lifecycle");
    CHECK(scheduler_task_timer_ref_release_by_identity(subject.id,subject.lifecycle_generation,
          timer_generation) && !snapshot().task_wake_timer_refs,
          "old_wait_generation_returns_its_own_pin");
    reap();
}

static void *zombie_peer(void *unused)
{
    (void)unused;bind(PEER);
    uint64_t end=host_deadline()+10000000000ULL;
    task_snapshot_t s;
    do {
        s=snapshot();
        CHECK(host_deadline()<end,"zombie_observer_deadline");
    } while (s.state!=TASK_ZOMBIE);
    CHECK(s.on_cpu && s.current_cpu_slot==PULLER && s.lifecycle_notify_completed &&
          scheduler_request_kill(subject.id)==TASK_KILL_ALREADY_ZOMBIE,
          "zombie_visible_before_stack_transfer");
    inspect_claim=true;
    CHECK(!scheduler_reap_zombies(0) && !retired_stacks && !freed_tasks,
          "no_free_on_cpu");
    inspect_claim=false;
    const uint64_t guard=TASK_REAP_DEFER_ON_CPU|TASK_REAP_DEFER_CURRENT|TASK_REAP_DEFER_CPU_SLOT;
    CHECK(snapshot().reap_defer_mask_last==guard,"on_cpu_exact_reap_guards");
    scheduler_test_release_zombie_on_cpu();
    unbind();return NULL;
}

static void *second_reaper(void *unused)
{
    (void)unused;bind(PEER);wait_flag(&claim_unlinked);
    task_registry_reference_t ref={0};
    CHECK(task_registry_get(subject,&ref)==TASK_REGISTRY_NOT_FOUND && !ref.task,
          "no_reference_after_ownership_conversion");
    gone();
    task_snapshot_t page[HOST_TASKS+1];
    task_snapshot_result_t r=scheduler_snapshot_tasks(page,HOST_TASKS+1,0);
    CHECK(r.status==TASK_OBSERVE_OK && r.written==HOST_TASKS && r.total==HOST_TASKS &&
          !r.truncated,"snapshot_excludes_claim_before_free");
    for (unsigned i=0;i<r.written;i++) CHECK(page[i].id!=subject.id,"no_removed_identity");
    claim_peer_count=scheduler_reap_zombies(0);
    task_reaper_stats_t stats;
    scheduler_reaper_stats_snapshot(&stats);
    CHECK(!claim_peer_count && stats.free_inflight==1 && stats.claimed==1 &&
          !stats.current_zombies && !freed_tasks && !retired_stacks,"one_claim_while_storage_is_live");
    signal_peer(&claim_checked);unbind();return NULL;
}

static void *hold_registry(void *unused)
{
    (void)unused;bind(PEER);
    task_registry_guard_t guard=scheduler_registry_enter();
    signal_peer(&holding_registry);wait_flag(&release_registry);
    scheduler_registry_leave(&guard);unbind();return NULL;
}
static void *cut_peer(void *unused)
{
    (void)unused;bind(PULLER);wait_flag(&marked);
    if (named("snapshot-busy")) {
        task_snapshot_t before=snapshot();
        scheduler_cpu_state_t *cpu=&g_scheduler_cpus[PULLER];
        uint64_t count=cpu->handoff.finished_count;
        pthread_t holder=spawn(hold_registry);
        wait_flag(&holding_registry);
        expect_refusal=pulling=true;
        scheduler_idle_wait();
        CHECK(!expect_refusal && host_if && cpu->current==cpu->idle &&
              cpu->handoff.finished_count==count && !pulls && !cpu->selection.active,
              "contended_cut_refuses_before_assignment");
        signal_peer(&release_registry);join_peer(holder);
        task_snapshot_t after=snapshot();
        CHECK(after.runqueue_generation==before.runqueue_generation && after.runqueue_slot==0 &&
              after.queue_membership==TASK_QUEUE_RUNQ_NORMAL && !after.on_cpu &&
              after.state==TASK_READY && interrupts_reschedule_pending(),
              "busy_does_not_change_fifo_or_consume_request");
    }
    pull(PULLER);
    CHECK(scheduler_request_kill(subject.id)==TASK_KILL_ACCEPTED,"kill_during_snapshot");
    scheduler_account_time(clock_monotonic_ns());
    finish_subject(true);
    CHECK(!scheduler_reap_zombies(0) && !freed_tasks &&
          snapshot().reap_defer_mask_last==TASK_REAP_DEFER_REGISTRY_REFS,
          "snapshot_reference_prevents_free_after_exit");
    signal_peer(&changed);unbind();return NULL;
}
static void *rename_peer(void *key)
{
    bind(PEER);
    CHECK(task_registry_rename(subject.id,key)==TASK_REGISTRY_OK,"rename_changes_observation");
    unbind();return NULL;
}
static void change_name(char *name)
{
    pthread_t peer;
    CHECK(!pthread_create(&peer,NULL,rename_peer,name),"create_rename_peer");
    join_peer(peer);
}
void reap_snapshot_test_irq_restored(void)
{
    /* R release restores IF before the claimant releases S/Q/T. These
     * three scans must never claim their still-live subject. Inspect the
     * allocator's object only under this thread's T, before destruction. */
    if (inspect_claim && !host_if && retirement_task && task_state_owned(retirement_task) &&
        retirement_task->reap_claimed) {
        CHECK(!retirement_task->on_cpu,"claim_must_exclude_current_owner");
        CHECK(!retirement_task->task_wake_timer_refs,"claim_must_exclude_outstanding_timer");
        CHECK(!retirement_task->wait_active,"claim_must_exclude_active_wait");
        CHECK(false,"unexpected_claim_in_guarded_scan");
    }
    if (!host_if) return;
    if (churn) {
        uint64_t active=__atomic_load_n(&g_task_observation_cut.active,__ATOMIC_SEQ_CST);
        if (active && active!=churn_sequence) {
            CHECK(preempt_count()==1 && !g_lock_graph.count[0] && cpu_local_slot_raw()==0,
                  "rename_between_rows_preserves_observer_identity");
            churn_sequence=active;
            change_name(++churn_count%2?"changed":"lifecycle-host");
        }
    }
    if (observe_claim && !preempt_count() && retirement_task && retirement_task->reap_claimed &&
        retirement_task->state_lock_ready) {
        observe_claim=false;
        CHECK(!retirement_task->registry_registered && !retirement_task->registry_references &&
              !g_lock_graph.count[cpu_local_slot_raw()],"claim_unlinks_but_keeps_lock_until_gp");
        task_registry_reference_t repeated={retirement_task,subject};
        task_registry_guard_t guard=scheduler_registry_enter();
        CHECK(task_registry_claim_reference(&guard,&repeated)==TASK_REGISTRY_STALE &&
              repeated.task==retirement_task,"claimed_owner_cannot_be_claimed_twice");
        scheduler_registry_leave(&guard);
        signal_peer(&claim_unlinked);wait_flag(&claim_checked);
    }
    if (observe_cut && __atomic_load_n(&g_task_observation_cut.active,__ATOMIC_SEQ_CST)) {
        observe_cut=false;
        CHECK(preempt_count()==1 && !g_lock_graph.count[cpu_local_slot_raw()] &&
              cpu_local_slot_raw()==0,"cut_copies_with_only_observer_pinned");
        signal_peer(&marked);wait_flag(&changed);
    }
}

static unsigned borrowed, drop_borrow;
static void *borrow_before_claim(void *unused)
{
    (void)unused;
    bind(PEER);
    task_registry_reference_t pin;
    CHECK(rcu_read_lock() && task_registry_get(subject,&pin)==TASK_REGISTRY_OK,"old_reader_pin");
    task_t *old=pin.task;
    CHECK(task_registry_put(&pin)==TASK_REGISTRY_OK,"only_rcu_borrow_remains");
    signal_peer(&borrowed);
    wait_flag(&drop_borrow);
    CHECK(old->id==subject.id && old->lifecycle_generation==subject.lifecycle_generation &&
        old->state_lock_ready && !freed_tasks && !retired_stacks,"reader_keeps_old_storage");
    CHECK(rcu_read_unlock(),"old_reader_exit");
    unbind();
    return NULL;
}

static void rcu_retirement(void)
{
    pull(PULLER);
    finish_subject(false);
    static rcu_head_t nodes[RCU_QUEUE_LIMIT];
    rcu_reservation_t credits[RCU_QUEUE_LIMIT];
    for (unsigned i=0;i<RCU_QUEUE_LIMIT;i++)
        CHECK(rcu_reserve(nodes+i,scheduler_finish_retirement,credits+i)==RCU_OK,"own_every_credit");
    CHECK(!scheduler_reap_zombies(0) && !freed_tasks && !retired_stacks &&
          !g_reaper_stats.claimed && !g_reaper_stats.free_inflight &&
          g_reaper_stats.reservation_refusals==1 && g_reaper_stats.current_zombies==1 &&
          snapshot().state==TASK_ZOMBIE,"admission_failure_preserves_zombie");
    for (unsigned i=0;i<RCU_QUEUE_LIMIT;i++)
        CHECK(rcu_cancel(credits+i)==RCU_OK,"return_pressure_credit");
    pthread_t peer=spawn(borrow_before_claim);
    wait_flag(&borrowed);
    CHECK(scheduler_reap_zombies(0)==1 && !freed_tasks &&
        g_reaper_stats.free_inflight==1 && g_reaper_stats.retired_pending==1 &&
        !g_reaper_stats.reaped && !g_reaper_stats.current_zombies,"claimed_is_not_freed");
    CHECK(rcu_dispatch()==RCU_DELAY,"announce_only");
    rcu_host_except(PEER);
    rcu_snapshot_t state;
    CHECK(rcu_dispatch()==RCU_DELAY && rcu_snapshot(&state) && state.pending==(1u<<PEER) &&
        !retired_stacks && !freed_tasks && !g_reaper_stats.reaped,"no_free_while_old_reader");
    signal_peer(&drop_borrow);
    join_peer(peer);
    CHECK(rcu_dispatch()==RCU_PARK && !g_reaper_stats.retired_pending &&
          !g_reaper_stats.free_running && g_reaper_stats.reaped==1,"release_after_ack");
    released();
}

static void two_reapers(void)
{
    pull(PULLER);
    finish_subject(false);
    task_registry_reference_t ref;
    CHECK(task_registry_get(subject,&ref)==TASK_REGISTRY_OK,"pin_terminal_before_scan");
    CHECK(!scheduler_reap_zombies(0) && !freed_tasks &&
          snapshot().reap_defer_mask_last==TASK_REAP_DEFER_REGISTRY_REFS,
          "external_lookup_blocks_claim");
    task_registry_reference_t extra;
    CHECK(task_registry_get(subject,&extra)==TASK_REGISTRY_OK,"competitor_holds_real_reference");
    task_registry_guard_t guard=scheduler_registry_enter();
    CHECK(task_registry_claim_reference(&guard,&extra)==TASK_REGISTRY_REFERENCED &&
          extra.task==ref.task && ref.task->registry_references==2 && ref.task->registry_registered,
          "claim_cannot_convert_a_shared_reference");
    task_registry_reference_t other=ref;
    ++other.handle.lifecycle_generation;
    CHECK(task_registry_claim_reference(&guard,&other)==TASK_REGISTRY_STALE &&
          other.task==ref.task && ref.task->registry_registered && !ref.task->reap_claimed,
          "claim_revalidates_pinned_lifecycle");
    scheduler_registry_leave(&guard);
    CHECK(task_registry_put(&extra)==TASK_REGISTRY_OK,"put_second_reference");
    CHECK(task_registry_put(&ref)==TASK_REGISTRY_OK,"drop_last_external_pin");
    CHECK(!scheduler_reap_zombies(5) && snapshot().reap_defer_mask_last==TASK_REAP_DEFER_GRACE,
          "grace_starts_at_terminal_commit");
    advance(5000000);
    pthread_t peer=spawn(second_reaper);
    observe_claim=true;
    claim_winner_count=scheduler_reap_zombies(5);
    rcu_host_drain();
    join_peer(peer);
    CHECK(!observe_claim && claim_winner_count==1 && !claim_peer_count && claim_checked,
          "reapers_linearize_at_registry_removal");
    released();
}
static void snapshot_exit(void)
{
    task_snapshot_t before=snapshot();
    uint64_t start=clock_monotonic_ns();
    pthread_t peer=spawn(cut_peer);
    observe_cut=true;
    cut_result=scheduler_snapshot_tasks(cut_page,HOST_TASKS+3,0);
    join_peer(peer);
    CHECK(!observe_cut && changed && cut_result.status==TASK_OBSERVE_OK &&
          cut_result.attempts==1 && cut_result.sample_time_ns==start &&
          cut_result.written==HOST_TASKS+1 && !cut_result.truncated,
          "cut_survives_remote_exit_and_accounting");
    task_snapshot_t *row=&cut_page[HOST_TASKS];
    CHECK(row->id==subject.id && row->lifecycle_generation==subject.lifecycle_generation &&
          row->state==TASK_READY && row->runqueue_slot==0 && row->queue_membership==TASK_QUEUE_RUNQ_NORMAL &&
          row->runqueue_generation==before.runqueue_generation && !row->kill_pending &&
          !row->exit_started && !row->on_cpu && !row->runtime_ns_total,
          "snapshot_uses_preimage_not_post_exit_state");
    CHECK(snapshot().state==TASK_ZOMBIE && recorded_time==31000,"later_snapshot_sees_terminal_accounting");
    task_snapshot_t copy=*row;
    reap();
    CHECK(!memcmp(row,&copy,sizeof(copy)),"copy_remains_valid_after_storage_release");
    task_snapshot_result_t later=scheduler_snapshot_tasks(cut_page,HOST_TASKS,0);
    CHECK(later.status==TASK_OBSERVE_OK && later.total==HOST_TASKS && later.written==HOST_TASKS &&
          !later.truncated && later.registry_generation>cut_result.registry_generation,
          "next_page_reflects_removal");
}
static void snapshot_churn(void)
{
    task_snapshot_t prior[HOST_TASKS+3];
    memset(cut_page,0x5a,sizeof(cut_page));
    memcpy(prior,cut_page,sizeof(prior));
    task_snapshot_result_t r=scheduler_snapshot_tasks(NULL,1,1);
    CHECK(r.status==TASK_OBSERVE_INVALID && !r.attempts,"invalid_call_is_not_retried");
    churn=true;
    r=scheduler_snapshot_tasks(cut_page,HOST_TASKS+1,0);
    churn=false;
    CHECK(churn_count==4 && r.status==TASK_OBSERVE_EXHAUSTED && r.attempts==4 &&
          r.first_status==TASK_OBSERVE_CHANGED && r.first_stage==TASK_OBSERVE_MEMBERSHIP &&
          !r.written && !r.total && !r.sample_time_ns && !r.registry_generation &&
          !memcmp(prior,cut_page,sizeof(prior)),"four_distinct_cuts_preserve_first_cause_and_output");
    r=scheduler_snapshot_tasks(cut_page,HOST_TASKS,0);
    CHECK(r.status==TASK_OBSERVE_OK && r.total==HOST_TASKS+1 && r.written==HOST_TASKS &&
          !r.offset && r.truncated && r.sample_time_ns && r.attempts==1,"first_page_is_truncated");
    task_snapshot_result_t last=scheduler_snapshot_tasks(cut_page+HOST_TASKS,1,HOST_TASKS);
    CHECK(last.status==TASK_OBSERVE_OK && last.total==r.total && last.written==1 &&
          last.offset==HOST_TASKS && last.registry_generation==r.registry_generation &&
          last.sample_time_ns>=r.sample_time_ns && !last.truncated &&
          cut_page[HOST_TASKS].id==subject.id &&
          cut_page[HOST_TASKS].lifecycle_generation==subject.lifecycle_generation,
          "stable_last_page_contains_the_same_owner_once");
    for (unsigned i=1;i<last.total;i++)
        CHECK(cut_page[i-1].id<cut_page[i].id,"no_duplicate_identity_across_pages");
    r=scheduler_snapshot_tasks(cut_page,1,UINT32_MAX);
    CHECK(r.status==TASK_OBSERVE_OK && !r.written && !r.truncated && r.total==last.total,
          "offset_beyond_end_publishes_no_phantom_row");
    pull(PULLER);finish_subject(false);reap();
}
static void terminal_guard(void)
{
    pull(PULLER);finish_subject(false);
    task_registry_reference_t ref;
    CHECK(task_registry_get(subject,&ref)==TASK_REGISTRY_OK,"negative_terminal_reference");
    scheduler_task_transaction_t tr=scheduler_task_enter_coordinated(ref.task);
    if (named("bad-intent")) ref.task->wake_intent.stage=TASK_WAKE_INTENT_REMOTE;
    else ref.task->wait_active=1;
    scheduler_task_leave_reference(&tr,&ref);
    inspect_claim=true;
    scheduler_reap_zombies(0);
    CHECK(false,"incompatible_zombie_must_be_rejected");
}

static uint64_t active_generation;
static void *early_signal(void *unused)
{
    (void)unused;bind(HELPER);
    CHECK(scheduler_wake_task_by_identity(subject.id,subject.lifecycle_generation+1,
          active_generation,TASK_WAKE_SIGNAL)==SCHED_WAKE_NO_MATCH && !g_wake_stats.winners,
          "wrong_lifecycle_cannot_win_live_wait");
    CHECK(scheduler_wake_task_by_identity(subject.id,subject.lifecycle_generation,
          active_generation,TASK_WAKE_SIGNAL)==SCHED_WAKE_WON,"first_signal_wins");
    unbind();return NULL;
}
static void remote_interleave(task_block_token_t *token)
{
    (void)scheduler_begin_wait_selection(token);
    schedule_voluntary();
    CHECK(!snapshot().on_cpu && snapshot().state==TASK_BLOCKED,
          "real_wait_departure_precedes_remote_publication");
    pthread_t sender=spawn(early_signal);
    wait_flag(&published);
    task_snapshot_t s=snapshot();
    CHECK(!s.on_cpu && s.wait_active && s.wake_intent.stage==TASK_WAKE_INTENT_REMOTE &&
          s.wake_intent.wait_generation==active_generation &&
          s.wake_intent.destination_slot==PULLER && s.wake_reason==TASK_WAKE_SIGNAL &&
          s.deferred_ready && s.queue_membership==TASK_QUEUE_NONE &&
          g_wake_stats.delivery_pins==1 && remote_wake_pending(&g_scheduler_cpus[PULLER].inbox) &&
          !g_scheduler_cpus[PULLER].notification.published,
          "visible_cell_before_notice_remains_pinned");
    CHECK(scheduler_request_kill(subject.id)==TASK_KILL_ACCEPTED &&
          scheduler_wake_task_by_identity(subject.id,subject.lifecycle_generation,
            active_generation,TASK_WAKE_TIMEOUT)==SCHED_WAKE_NO_MATCH,
          "kill_and_timeout_cannot_replace_signal");
    task_snapshot_t after=snapshot();
    CHECK(after.kill_pending && after.wake_reason==TASK_WAKE_SIGNAL &&
          after.wake_intent.stage==TASK_WAKE_INTENT_REMOTE &&
          after.wake_intent.cell_generation==s.wake_intent.cell_generation &&
          g_wake_stats.delivery_pins==1,"cancel_preserves_pending_cell");
    host_drain(PULLER);
    CHECK(!g_wake_stats.delivery_pins && g_wake_stats.remote_ready==1 &&
          !g_wake_cells[s.wake_intent.cell].generation &&
          snapshot().state==TASK_READY,"consumer_releases_cell_and_pin_exactly_once");
    signal_peer(&resume_sender);join_peer(sender);
    CHECK(g_scheduler_cpus[PULLER].notification.published==1 &&
          g_scheduler_cpus[PULLER].inbox.consumed==1,"late_notification_does_not_duplicate_ready");
    schedule_voluntary();
    CHECK(scheduler_complete_wait(token)==TASK_WAIT_RESULT_OK,"signal_result_survives_pending_kill");
}

static void wait_case(void)
{
    pull(PULLER);
    bool pre=named("pre-cancel") || named("uninterruptible");
    if (pre) CHECK(scheduler_request_kill(subject.id)==TASK_KILL_ACCEPTED,"pre_wait_kill");
    scheduler_wait_admission_t admission;
    CHECK(scheduler_wait_admit(&admission,1),"admit_before_object_lock");
    spinlock_t object=SPINLOCK_INITIALIZER(LOCK_CLASS_SEMAPHORE);
    wait_queue_t queue;wait_queue_init(&queue);
    task_block_token_t token;
    pthread_t actor={0};
    if (!pre && !named("before-notice")) actor=spawn(killer);
    irq_flags_t flags=spin_lock_irqsave(&object);
    if (named("uninterruptible") || named("generic-cancel")) {
        CHECK(scheduler_prepare_block(&queue,TASK_BLOCKED,TASK_WAIT_GENERIC,
              (uintptr_t)&object,&token,&admission),"pending_does_not_reject_noninterruptible_wait");
    } else {
        scheduler_block_prepare_result_t result=scheduler_prepare_block_interruptible(&queue,TASK_BLOCKED,
            TASK_WAIT_GENERIC,(uintptr_t)&object,&token,&admission);
        if (pre) {
            CHECK(result==SCHED_BLOCK_CANCELLED && !token.prepared && !token.task &&
                  list_empty(&queue.head) && preempt_count()==1 && g_waits_preblock_cancelled==1,
                  "pending_cancellation_cannot_escape_into_wait");
            spin_unlock_irqrestore(&object,flags);
            CHECK(!snapshot().wait_generation,"pre_cancel_does_not_consume_generation");
            goto complete;
        }
        CHECK(result==SCHED_BLOCK_PREPARED,"prepared_interruptible_wait");
    }
    active_generation=token.wait_generation;
    CHECK(token.prepared && token.task->id==subject.id && !list_empty(&queue.head) &&
          token.task->queue_membership==TASK_QUEUE_WAIT && preempt_count()==3,
          "prepared_wait_owns_state_queue_and_object");
    if (!pre && !named("before-notice")) {
        signal_peer(&begin_kill);await_ticket(token.task);
        CHECK(!token.task->kill_pending,"prepare_excludes_request");
    }
    if (named("abort")) {
        scheduler_abort_block(&token,TASK_WAKE_ERROR);
        CHECK(!token.task && !token.prepared && preempt_count()==1 &&
              list_empty(&queue.head) && !g_scheduler_cpus[PULLER].transition_kind,
              "abort_restores_links_before_kill");
        spin_unlock_irqrestore(&object,flags);
        join_peer(actor);
        CHECK(kill_result==TASK_KILL_ACCEPTED && !snapshot().wait_active &&
              !g_wake_stats.winners && g_waits_aborted==1,"kill_after_abort_never_enqueues_owner");
    } else {
        spin_unlock(&object);
        if (named("before-notice")) remote_interleave(&token);
        else {
            (void)scheduler_begin_wait_selection(&token);
            if (pre) {
                CHECK(scheduler_wake_task_by_identity(subject.id,subject.lifecycle_generation,
                    active_generation,TASK_WAKE_TIMEOUT)==SCHED_WAKE_WON,
                    "noninterruptible_wait_retains_timeout");
            } else {
                join_peer(actor);
                CHECK(kill_result==TASK_KILL_ACCEPTED &&
                      scheduler_wake_task_by_identity(subject.id,subject.lifecycle_generation,
                        active_generation,TASK_WAKE_TIMEOUT)==SCHED_WAKE_NO_MATCH,
                      "timeout_loses_after_cancel");
            }
            task_snapshot_t s=snapshot();
            CHECK(s.on_cpu && s.deferred_ready && s.wake_intent.stage==TASK_WAKE_INTENT_DEPARTURE &&
                  s.wake_reason==(pre?TASK_WAKE_TIMEOUT:TASK_WAKE_CANCELLED) &&
                  !g_wake_stats.ready && g_wake_stats.delivery_pins==1,
                  "one_reason_retained_until_departure");
            schedule_voluntary();
            s=snapshot();
            CHECK(!s.on_cpu && s.state==TASK_READY && !s.deferred_ready && departures==1 &&
                  g_wake_stats.completed==1 && !g_wake_stats.completion_references &&
                  !g_wake_stats.delivery_pins && s.wake_intent.stage==TASK_WAKE_INTENT_NONE,
                  "completion_only_publishes_after_off_cpu");
            schedule_voluntary();
            CHECK(scheduler_complete_wait(&token)==(pre?TASK_WAIT_RESULT_TIMEOUT:TASK_WAIT_RESULT_CANCELLED),
                  "resume_preserves_wait_reason");
        }
        irq_restore(flags);
        CHECK(g_wake_stats.winners==1 && g_wake_stats.ready==1 &&
              !token.prepared && !token.task && !snapshot().wait_active &&
              list_empty(&queue.head),"one_wait_one_dispatch");
    }
complete:
    lock_validator_retire(&object);
    finish_subject(true);
    reap();
}

bool cpu_local_prepare_timers(cpu_slot_t slot, struct cpu_timer_state *base)
{
    if (slot >= HOST_CPUS || areas[slot].timers || !base) return false;
    areas[slot].timers = base;
    return true;
}

static timer_handle_t unrelated;
static uint32_t timer_admitted, timer_changed;
static bool arm_during_admission;
extern int lifecycle_host_oom(void);
extern bool lifecycle_host_oom_pending(const timer_stats_t *,const timer_stats_t *);
extern bool __real_scheduler_wait_admit(scheduler_wait_admission_t *,uint32_t);

/* A real, successful admission precedes node allocation. Pause only the
 * test subject, with no object or scheduler locks held, at this boundary. */
bool __wrap_scheduler_wait_admit(scheduler_wait_admission_t *admission,uint32_t refs)
{
    bool ok=__real_scheduler_wait_admit(admission,refs);
    if (arm_during_admission) {
        CHECK(ok && refs==1 && !preempt_count() && host_if &&
              admission->owner.id==subject.id &&
              admission->owner.lifecycle_generation==subject.lifecycle_generation,
              "allocation_after_real_wait_admission");
        signal_peer(&timer_admitted);
        wait_flag(&timer_changed);
    }
    return ok;
}

static void unexpected_callback(void *ctx) { (void)ctx;abort(); }
static void *timer_peer(void *unused)
{
    (void)unused;bind(HELPER);
    wait_flag(&timer_admitted);
    if (named("oom-arm")) {
        CHECK(timers_add_callback(60000,unexpected_callback,NULL,&unrelated),
              "foreign_allocation_cannot_consume_sleep_fault");
    } else {
        CHECK(timers_cancel(unrelated)==TIMER_CANCELLED,"peer_removes_own_timer");
    }
    signal_peer(&timer_changed);
    unbind();
    return NULL;
}

static void oom_case(void)
{
    pull(PULLER);
    timers_init();
    if (named("oom-cancel"))
        CHECK(timers_add_callback(60000,unexpected_callback,NULL,&unrelated),
              "unrelated_pending_timer_before_oom");
    timer_stats_t start;
    timers_get_stats(&start);
    task_snapshot_t before=snapshot();
    pthread_t peer=spawn(timer_peer);
    arm_during_admission=true;
    int result=lifecycle_host_oom();
    arm_during_admission=false;
    join_peer(peer);
    timer_stats_t stats;
    timers_get_stats(&stats);
    CHECK(stats.armed==1 && stats.pending==(uint32_t)named("oom-arm") &&
          stats.cancelled==(uint64_t)named("oom-cancel") && !stats.claimed &&
          stats.alloc_failures==1 && !stats.task_refs_acquired && !stats.task_refs_released,
          "only_the_peer_changes_timer_population");
    task_snapshot_t after=snapshot();
    CHECK(after.state==TASK_RUNNING && after.on_cpu && !after.wait_active &&
          after.wait_kind==TASK_WAIT_NONE && after.wake_reason==TASK_WAKE_NONE &&
          !after.task_wake_timer_refs && after.wait_generation==before.wait_generation,
          "failed_allocation_never_publishes_a_wait");
    if (named("oom-arm"))
        CHECK(result==0,"oom_requires_own_allocation_receipt");
    else
        CHECK(result==0,"oom_observes_owner_despite_remote_timer_activity");
    CHECK(lifecycle_host_oom_pending(&start,&stats),"real_peer_timer_delta_is_conserved");
    timer_stats_t invalid=stats;
    ++invalid.pending;
    CHECK(!lifecycle_host_oom_pending(&start,&invalid),"extra_pending_node_is_rejected");
    invalid=stats;
    ++invalid.claimed;
    CHECK(!lifecycle_host_oom_pending(&start,&invalid),"unmatched_claim_is_rejected");
    if (named("oom-arm"))
        CHECK(timers_cancel(unrelated)==TIMER_CANCELLED,"release_foreign_callback");
    timers_get_stats(&stats);
    CHECK(!stats.pending && !stats.claimed_now && timers_validate(),"no_oom_timer_residue");
    finish_subject(false);
    reap();
}

#ifdef TIMER_BASE_LIFETIME
#define main inherited_lifecycle_main
#endif
int main(int argc,char **argv)
{
    CHECK(argc==2,"one_scenario");mode=argv[1];setup();
    if (named("oom-arm") || named("oom-cancel")) oom_case();
    else if (named("callbacks")) callback_case();
    else if (named("rcu-retirement")) rcu_retirement();
    else if (named("two-reapers")) two_reapers();
    else if (named("snapshot-exit") || named("snapshot-busy")) snapshot_exit();
    else if (named("snapshot-churn")) snapshot_churn();
    else if (named("bad-intent") || named("bad-wait")) terminal_guard();
    else if (named("pre-cancel") || named("uninterruptible") || named("generic-cancel") || named("abort") ||
             named("departure") || named("before-notice")) wait_case();
    else if (named("pull-kill")) {
        pthread_t peer=spawn(killer);pull(PULLER);join_peer(peer);
        CHECK(kill_result==TASK_KILL_ACCEPTED && kill_done && pulls==1 && snapshot().kill_pending,
              "kill_follows_migration_not_old_queue");
        finish_subject(true);reap();
    } else if (named("normal-pending")) {
        public_results();pull(PULLER);finish_subject(true);reap();
    } else if (named("on-cpu")) {
        pull(PULLER);scheduler_test_hold_next_zombie_on_cpu();
        pthread_t peer=spawn(zombie_peer);finish_subject(false);join_peer(peer);reap();
    } else if (named("exit-twice") || named("notify-failure")) {
        pull(PULLER);finish_subject(false);CHECK(false,"fault_did_not_stop_exit");
    } else CHECK(false,"known_lifecycle_case");
    balance();unbind();
    printf("LIFECYCLE_HOST PASS case=%s guest_boots=0 task=%llu life=%llu pulls=%u "
           "cleanup=%u notified=%u claims=%llu retired=%u freed=%u runtime=%llu\n",
           mode,(unsigned long long)subject.id,(unsigned long long)subject.lifecycle_generation,
           pulls,cleanups,notifications,(unsigned long long)g_reaper_stats.claimed,
           retired_stacks,freed_tasks,(unsigned long long)recorded_time);
    return 0;
}
