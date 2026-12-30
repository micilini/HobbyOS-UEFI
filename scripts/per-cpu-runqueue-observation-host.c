/* Real collector, reference, revision and queue producers. The scheduler's
 * protected row backend and clock are the declared hosted boundaries. */
#define RUNQUEUE_HOST_MAIN runqueue_primitive_reference_main
#include "rcu-host-runtime.h"
#include "per-cpu-runqueue-host.c"
#undef RUNQUEUE_HOST_MAIN
#include "../kernel/src/core/task_observation.h"

typedef enum { OBS_STABLE, OBS_CHANGE_ONCE, OBS_CHANGE_ALWAYS, OBS_BAD_ROW,
    OBS_BUSY, OBS_RENAME, OBS_BAD_CLOCK, OBS_INTERVAL, OBS_INTERVAL_OVERFLOW,
    OBS_THREADS, OBS_CHANGE_BUSY } observation_mode_t;
static observation_mode_t mode;
static unsigned samples, copies, validations;
static uint64_t logical_clock=1000;
static uint32_t observation_writer_start, observation_writer_done;
static uint32_t progress_observed;
static bool checking_publication;
static task_registry_reference_t references[4];
static task_observation_row_t rows[4];
static task_snapshot_t output[4], preserved[4];

static task_observation_status_t copy_row(const task_registry_reference_t *reference,
    task_observation_row_t *out, void *context)
{
    (void)context;++copies;
    if(mode==OBS_BUSY || (mode==OBS_CHANGE_BUSY && samples))return TASK_OBSERVE_BUSY;
    if(mode==OBS_BAD_ROW && reference->task==&members[1])return TASK_OBSERVE_INVALID;
    irq_flags_t flags=irq_save();task_state_guard_t state;
    OK(task_state_read_enter(reference->task,reference->handle,false,&state));
    scheduler_runqueue_guard_t q;RQ(scheduler_runqueue_enter(owner(reference->task),false,&q));
    task_t *task=reference->task;task_observation_row_t row={0};
    OK(task_state_revision(&state,&row.revision));
    row.value=(task_snapshot_t){.id=task->id,.lifecycle_generation=task->lifecycle_generation,
        .schema=TASK_SNAPSHOT_SCHEMA,.state=task->state,.task_class=task->task_class,
        .schedule_count=task->schedule_count,.kill_request_count=task->kill_request_count,
        .queue_membership=task->queue_membership,.last_cpu_slot=task->last_cpu_slot,
        .current_cpu_slot=TASK_CPU_SLOT_NONE,.current_cpu=TASK_CPU_SLOT_NONE};
    task_identity_snapshot_t name;
    CHECK(task_registry_identity(task->id,&name)==TASK_REGISTRY_OK,"row_name_under_registry");
    memcpy(row.value.name,name.name,sizeof(row.value.name));
    if(mode==OBS_INTERVAL || mode==OBS_INTERVAL_OVERFLOW) {
        row.has_interval=1;row.interval=(scheduler_accounting_interval_t){
            .owner=reference->handle,.generation=1,.start_ns=100,.active=1,
            .task_base_ns=mode==OBS_INTERVAL?200:UINT64_MAX};
    }
    RQ(scheduler_runqueue_leave(&q));OK(task_state_leave(&state));irq_restore(flags);
    *out=row;return TASK_OBSERVE_OK;
}

static task_observation_status_t validate_row(const task_registry_reference_t *reference,
    const task_observation_row_t *row, void *context)
{
    (void)context;++validations;irq_flags_t flags=irq_save();task_state_guard_t state;
    OK(task_state_read_enter(reference->task,reference->handle,false,&state));
    uint64_t revision;OK(task_state_revision(&state,&revision));
    bool same=revision==row->revision;
    OK(task_state_leave(&state));irq_restore(flags);
    return same?TASK_OBSERVE_OK:TASK_OBSERVE_CHANGED;
}

static void move_sample(task_t *task)
{
    irq_flags_t flags=irq_save();task_state_guard_t state;
    OK(task_state_enter(task,handle(task),false,&state));
    scheduler_runqueue_pair_t pair;
    RQ(scheduler_runqueue_pair_enter(&queues[0],&queues[1],false,&pair));
    scheduler_runqueue_t *source=owner(task),*destination=source==&queues[0]?&queues[1]:&queues[0];
    RQ(scheduler_runqueue_move(source,destination,task));
    ++task->schedule_count;task->kill_request_count=2*task->schedule_count;
    task->last_cpu_slot=destination->slot;
    __atomic_store_n(&logical_clock,1000+task->schedule_count,__ATOMIC_RELEASE);
    RQ(scheduler_runqueue_pair_leave(&pair));OK(task_state_leave(&state));irq_restore(flags);
}

static uint64_t sample(void *context)
{
    (void)context;++samples;
    if(checking_publication)
        CHECK(!memcmp(output,preserved,sizeof(output)),"publication_waits_for_validation");
    if(mode==OBS_BAD_CLOCK)return 0;
    if(mode==OBS_CHANGE_ALWAYS || ((mode==OBS_CHANGE_ONCE || mode==OBS_CHANGE_BUSY) && samples==1))move_sample(&members[0]);
    if(mode==OBS_RENAME && samples==1)
        CHECK(task_registry_rename(members[0].id,"observed-rename")==TASK_REGISTRY_OK,"rename_during_observation");
    return __atomic_load_n(&logical_clock,__ATOMIC_ACQUIRE);
}
static const task_observation_source_t source={copy_row,validate_row,sample,NULL};

static task_observation_result_t collect(observation_mode_t value)
{
    mode=value;samples=copies=validations=0;
    memset(output,0xa5,sizeof(output));memcpy(preserved,output,sizeof(output));
    checking_publication=true;
    task_observation_result_t result=task_observation_collect(&source,references,rows,4,output,4,0);
    checking_publication=false;
    task_registry_stats_t stats;
    CHECK(task_registry_stats(&stats)==TASK_REGISTRY_OK && !stats.references_current &&
        stats.references_acquired==stats.references_released,"observation_references_conserved");
    if(result.status!=TASK_OBSERVE_OK)
        CHECK(!memcmp(output,preserved,sizeof(output)),"rejected_observation_never_publishes");
    return result;
}

static void revision_cases(void)
{
    irq_flags_t flags=irq_save();task_state_guard_t guard,before;uint64_t revision;
    OK(task_state_read_enter(&members[0],handle(&members[0]),false,&guard));
    OK(task_state_revision(&guard,&revision));
    CHECK(!task_state_owned(&members[0]),"read_guard_cannot_authorize_transition");
    scheduler_runqueue_guard_t q;RQ(scheduler_runqueue_enter(owner(&members[0]),false,&q));
    CHECK(scheduler_runqueue_dequeue(q.queue,&members[0])==SCHED_RUNQ_NOT_HELD,
          "read_guard_cannot_mutate_membership");
    RQ(scheduler_runqueue_leave(&q));OK(task_state_leave(&guard));
    OK(task_state_read_enter(&members[0],handle(&members[0]),false,&guard));
    uint64_t second;OK(task_state_revision(&guard,&second));
    CHECK(revision==second,"readers_do_not_invalidate_other_readers");
    OK(task_state_leave(&guard));
    uint64_t saved=members[0].state_revision;members[0].state_revision=UINT64_MAX;
    memset(&guard,0xa5,sizeof(guard));before=guard;
    CHECK(task_state_enter(&members[0],handle(&members[0]),false,&guard)==TASK_STATE_OVERFLOW &&
        !memcmp(&guard,&before,sizeof(guard)) && !preempt_count(),"revision_overflow_preserves_output");
    OK(task_state_read_enter(&members[0],handle(&members[0]),false,&guard));
    OK(task_state_leave(&guard));members[0].state_revision=saved;irq_restore(flags);cases+=4;
}

static void deterministic(void)
{
    task_observation_result_t r=collect(OBS_STABLE);
    CHECK(r.status==TASK_OBSERVE_OK && r.attempts==1 && r.registry.count==4 && samples==1,
          "stable_complete_page");++cases;
    r=collect(OBS_CHANGE_ONCE);
    CHECK(r.status==TASK_OBSERVE_OK && r.attempts==2 && r.first_status==TASK_OBSERVE_CHANGED &&
        r.first_stage==TASK_OBSERVE_VALIDATE && r.first_task.id==members[0].id &&
        output[0].schedule_count==members[0].schedule_count,"changed_revision_retries_without_mixing");++cases;
    r=collect(OBS_CHANGE_ALWAYS);
    CHECK(r.status==TASK_OBSERVE_EXHAUSTED && r.attempts==4 && samples==4 &&
        r.first_status==TASK_OBSERVE_CHANGED && r.first_task.id==members[0].id,
        "exhausted_observation_keeps_first_cause");++cases;
    r=collect(OBS_BAD_ROW);
    CHECK(r.status==TASK_OBSERVE_INVALID && r.attempts==1 && !samples &&
        r.first_task.id==members[1].id,"stable_invalid_row_is_not_retried");++cases;
    r=collect(OBS_BUSY);
    CHECK(r.status==TASK_OBSERVE_EXHAUSTED && r.attempts==4 && copies==4 && !samples,
          "busy_observation_has_fixed_budget");++cases;
    r=collect(OBS_CHANGE_BUSY);
    CHECK(r.status==TASK_OBSERVE_EXHAUSTED && r.attempts==4 && samples==1 &&
        r.first_status==TASK_OBSERVE_CHANGED && r.first_stage==TASK_OBSERVE_VALIDATE,
        "later_busy_does_not_erase_first_change");++cases;
    task_registry_stats_t before,after;
    CHECK(task_registry_stats(&before)==TASK_REGISTRY_OK,"rename_generation_before");
    r=collect(OBS_RENAME);
    CHECK(task_registry_stats(&after)==TASK_REGISTRY_OK,"rename_generation_after");
    CHECK(r.status==TASK_OBSERVE_OK && r.attempts==2 && r.first_stage==TASK_OBSERVE_MEMBERSHIP &&
        before.generation==after.generation && !strcmp(output[0].name,"observed-rename"),
        "rename_changes_observation_not_membership_generation");++cases;
    r=collect(OBS_BAD_CLOCK);
    CHECK(r.status==TASK_OBSERVE_CLOCK && r.attempts==1,"clock_failure_not_retried");++cases;
    r=collect(OBS_INTERVAL);
    CHECK(r.status==TASK_OBSERVE_OK && output[0].runtime_ns_total==r.sample_ns+100,
          "independent_interval_sum_at_common_time");++cases;
    r=collect(OBS_INTERVAL_OVERFLOW);
    CHECK(r.status==TASK_OBSERVE_ACCOUNTING && r.attempts==1,"accounting_overflow_not_published");++cases;
    r=task_observation_collect(&source,references,rows,3,output,4,0);
    CHECK(r.status==TASK_OBSERVE_CAPACITY && !r.attempts,"capacity_checked_before_pinning");++cases;
    r=task_observation_collect(&source,references,rows,4,(task_snapshot_t *)&rows[1],4,0);
    CHECK(r.status==TASK_OBSERVE_INVALID && !r.attempts,"overlapping_staging_rejected");++cases;
    mode=OBS_STABLE;r=task_observation_collect(&source,NULL,NULL,0,NULL,0,0);
    CHECK(r.status==TASK_OBSERVE_OK && !r.registry.count && r.registry.total==4,"metadata_only_observation");++cases;
    task_registry_guard_t guard;
    CHECK(task_registry_enter(&guard)==TASK_REGISTRY_OK,"capture_overflow_guard");
    uint32_t saved_refs=members[1].registry_references;uint64_t saved_acquires=members[1].registry_ref_acquires;
    members[1].registry_references=UINT32_MAX;
    members[1].registry_ref_acquires=members[1].registry_ref_releases+UINT32_MAX;
    task_registry_capture_t capture,old_capture;memset(&capture,0xa5,sizeof(capture));old_capture=capture;
    task_registry_reference_t pins[4],old_pins[4];memset(pins,0xa5,sizeof(pins));memcpy(old_pins,pins,sizeof(pins));
    CHECK(task_registry_capture_locked(&guard,pins,4,0,&capture)==TASK_REGISTRY_OVERFLOW &&
        !memcmp(pins,old_pins,sizeof(pins)) && !memcmp(&capture,&old_capture,sizeof(capture)) &&
        !members[0].registry_references,"capture_preflight_prevents_partial_references");
    members[1].registry_references=saved_refs;members[1].registry_ref_acquires=saved_acquires;
    CHECK(task_registry_leave(&guard)==TASK_REGISTRY_OK,"capture_overflow_leave");++cases;
}

static void *observation_writer(void *unused)
{
    (void)unused;bind(2);
    while(!__atomic_load_n(&observation_writer_start,__ATOMIC_ACQUIRE))spin_cpu_relax();
    for(unsigned i=0;i<4000;++i)move_sample(&members[0]);
    __atomic_store_n(&observation_writer_done,1,__ATOMIC_RELEASE);unbind();return NULL;
}

static void concurrent(void)
{
    pthread_t thread;CHECK(!pthread_create(&thread,NULL,observation_writer,NULL),"create_observation_writer");
    __atomic_store_n(&observation_writer_start,1,__ATOMIC_RELEASE);
    uint32_t accepted=0,exhausted=0;
    for(unsigned i=0;i<1000;++i) {
        uint64_t before=__atomic_load_n(&logical_clock,__ATOMIC_ACQUIRE);
        task_observation_result_t r=collect(OBS_THREADS);
        uint64_t after=__atomic_load_n(&logical_clock,__ATOMIC_ACQUIRE);
        if(after>before)++progress_observed;
        if(r.status==TASK_OBSERVE_OK) {
            CHECK(output[0].schedule_count==r.sample_ns-1000 &&
                output[0].kill_request_count==2*output[0].schedule_count,
                "independent_sequence_oracle_at_sample_time");++accepted;
        } else {
            CHECK(r.status==TASK_OBSERVE_EXHAUSTED,"concurrent_refusal_is_explicit");++exhausted;
        }
    }
    CHECK(!pthread_join(thread,NULL),"join_observation_writer");
    CHECK(progress_observed && accepted && accepted+exhausted==1000 && observation_writer_done,
          "bounded_concurrent_population_has_writer_progress");
    CHECK(collect(OBS_STABLE).status==TASK_OBSERVE_OK,"stable_observation_after_writer_completion");cases+=2;
}

int main(void)
{
    bind(0);CHECK(task_registry_init() && rcu_host_boot(4),"registry_bootstrap");
    irq_flags_t flags=irq_save();RQ(scheduler_runqueue_init(&queues[0],5));
    RQ(scheduler_runqueue_init(&queues[1],1));irq_restore(flags);
    for(unsigned i=0;i<4;++i)new_member(&members[i],&queues[i%2],TASK_CLASS_NORMAL);
    revision_cases();deterministic();concurrent();
    CHECK(!g_lock_graph.failure.error && !preempt_count() && host_if,"observation_scope_clean");
    printf("PER_CPU_RUNQUEUE_OBSERVATION PASS cases=%u snapshots=1000 moves=4000 guest_boots=0\n",cases);
    unbind();return 0;
}
