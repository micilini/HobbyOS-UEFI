/* Actual concurrent-churn snapshot worker and actual scheduler/registry/cut.
 * Hosted IRQ delivery rendezvouses with a real peer publishing READY tasks. */
#define HOBBYOS_REAP_SNAPSHOT_HOST 1
#define main reap_retained_scheduler_main
#include "per-cpu-runqueue-scheduler-host.c"
#undef main
#include <stdarg.h>

static task_snapshot_result_t observation_last;
static unsigned observation_calls, refused_calls, completed_pages, progress_sleeps;
static bool inject_accounting_after_refusal;
static task_snapshot_result_t reap_observed_snapshot(task_snapshot_t *, uint32_t, uint32_t);
#define scheduler_snapshot_tasks reap_observed_snapshot
#define check reap_command_check
#ifndef REAP_COMMAND_IMPLEMENTATION
#define REAP_COMMAND_IMPLEMENTATION "../kernel/src/shell/commands/cmd_reaptest.c"
#endif
#include REAP_COMMAND_IMPLEMENTATION
#undef check
#undef scheduler_snapshot_tasks

enum { REAP_PUBLICATIONS = TASK_OBSERVATION_ATTEMPTS };
static task_t published[REAP_PUBLICATIONS];
static uint8_t published_stacks[REAP_PUBLICATIONS][HOBBYOS_KERNEL_STACK_SIZE] __attribute__((aligned(4096)));
static uint32_t publish_requested, publish_finished, publish_stop;
static uint64_t published_sequence, workspace_sequence;
static bool publish_enabled, release_workspace_on_progress;
static task_registry_reference_t workspace_reference;
static reap_concurrent_ctx_t *boundary_context;

int ksnprintf(char *out, size_t capacity, const char *format, ...)
{
    va_list args; va_start(args, format);
    int size = vsnprintf(out, capacity, format, args);
    va_end(args); return size;
}

static task_snapshot_result_t reap_observed_snapshot(task_snapshot_t *out,
    uint32_t capacity, uint32_t offset)
{
    CHECK(capacity == 4, "caller_page_population_unchanged");
    task_snapshot_t before[4]; memcpy(before, out, sizeof(before));
    ++observation_calls;
    observation_last = scheduler_snapshot_tasks(out, capacity, offset);
    if (observation_last.status != TASK_OBSERVE_OK) {
        ++refused_calls;
        CHECK(!memcmp(before, out, sizeof(before)), "refused_page_preserves_caller_storage");
        if (inject_accounting_after_refusal && refused_calls == 1)
            __atomic_store_n(&g_scheduler_cpus[1].accounting.first_error,
                             SCHED_ACCOUNT_INVALID, __ATOMIC_RELEASE);
    } else if (!observation_last.truncated) ++completed_pages;
    return observation_last;
}

static void release_workspace(void)
{
    CHECK(task_observation_cut_finish(&g_task_observation_cut, workspace_sequence) == TASK_OBSERVE_OK,
          "real_workspace_release");
    CHECK(task_registry_put(&workspace_reference) == TASK_REGISTRY_OK,
          "workspace_reference_conservation");
    workspace_sequence = 0;
}

void timer_sleep(uint64_t milliseconds)
{
    CHECK(host_if && !preempt_count() && !g_lock_graph.count[cpu_local_slot_raw()],
          "retry_progress_has_no_snapshot_protection");
    CHECK(++progress_sleeps < 128, "caller_retry_is_finite");
    CHECK(!boundary_context || boundary_context->boundary_state != CC_BOUNDARY_FAILED,
          "retry_preserves_pending_boundary_verification");
    if (release_workspace_on_progress && workspace_sequence) release_workspace();
    __atomic_add_fetch(&host_now, (milliseconds ? milliseconds : 1) * 1000000ULL,
                       __ATOMIC_SEQ_CST);
    sched_yield();
}

static void publish_task(unsigned index)
{
    CHECK(index < REAP_PUBLICATIONS, "bounded_peer_population");
    task_t *task = &published[index];
    task->state = TASK_READY;
    task->current_cpu_slot = task->last_cpu_slot = TASK_CPU_SLOT_NONE;
    task->flags = TASK_FLAG_SYSTEM;
    task->task_class = TASK_CLASS_NORMAL;
    task->quantum = task->quantum_default = DEFAULT_QUANTUM;
    task->stack_base = published_stacks[index];
    task->kernel_stack_bytes = sizeof(published_stacks[index]);
    task->kernel_stack_guard_bytes = HOBBYOS_KERNEL_STACK_GUARD_BYTES;
    task->kernel_stack_canary = HOBBYOS_KERNEL_STACK_CANARY;
    task->kernel_stack_guard_valid = 1;
    task->rsp = (uintptr_t)(published_stacks[index] + sizeof(published_stacks[index]) - 56);
    memset(published_stacks[index], 0xa5, sizeof(published_stacks[index]));
    list_init(&task->list); list_init(&task->registry_list);
    strcpy(task->name, "snapshot-peer");
    task_registry_guard_t registry = scheduler_registry_enter();
    CHECK(task_registry_identify(&registry, task) == TASK_REGISTRY_OK, "peer_unique_identity");
    scheduler_registry_leave(&registry);
    irq_flags_t flags = irq_save(); OK(task_state_init(task)); irq_restore(flags);
    scheduler_task_transaction_t transaction = private_domain(task, 1);
    registry = scheduler_registry_enter();
    CHECK(task_registry_publish(&registry, task) == TASK_REGISTRY_OK, "peer_real_publication");
    scheduler_registry_leave(&registry);
    CHECK(enqueue_task_locked(task), "peer_real_ready_membership");
    scheduler_task_leave(&transaction);
}

static void *reap_publisher(void *unused)
{
    (void)unused; bind(1);
    while (!__atomic_load_n(&publish_stop, __ATOMIC_ACQUIRE)) {
        uint32_t request = __atomic_load_n(&publish_requested, __ATOMIC_ACQUIRE);
        uint32_t done = __atomic_load_n(&publish_finished, __ATOMIC_RELAXED);
        if (request == done) { sched_yield(); continue; }
        CHECK(request == done + 1 && request <= REAP_PUBLICATIONS, "peer_request_sequence");
        publish_task(done);
        __atomic_store_n(&publish_finished, request, __ATOMIC_RELEASE);
    }
    unbind(); return NULL;
}

void reap_snapshot_test_irq_restored(void)
{
    if (cpu_local_slot_raw() != 0 || !publish_enabled || !host_if ||
        preempt_count() != 1 || g_lock_graph.count[0]) return;
    uint64_t sequence = __atomic_load_n(&g_task_observation_cut.active, __ATOMIC_SEQ_CST);
    if (!sequence || sequence == published_sequence) return;
    uint32_t next = __atomic_load_n(&publish_requested, __ATOMIC_RELAXED) + 1;
    if (next > REAP_PUBLICATIONS) return;
    published_sequence = sequence;
    __atomic_store_n(&publish_requested, next, __ATOMIC_RELEASE);
    uint64_t limit = host_deadline() + 10000000000ULL;
    while (__atomic_load_n(&publish_finished, __ATOMIC_ACQUIRE) != next) {
        CHECK(host_deadline() < limit, "peer_can_run_after_marker");
        sched_yield();
    }
}

static void policy_controls(void)
{
    CHECK(cc_snapshot_refusal_limit(1000, 1000, 1000) == 5000,
          "budget_fixed_from_requested_population");
    const task_snapshot_result_t valid = {.schema=TASK_SNAPSHOT_SCHEMA,
        .status=TASK_OBSERVE_EXHAUSTED, .first_status=TASK_OBSERVE_CHANGED,
        .first_stage=TASK_OBSERVE_MEMBERSHIP, .attempts=TASK_OBSERVATION_ATTEMPTS,
        .offset=4, .first_task={17,31}};
    for (unsigned index=0;index<12;++index) {
        reap_concurrent_ctx_t context={.snapshot_refusal_budget=10};
        task_snapshot_result_t result=valid;
        switch(index) {
        case 0:result.schema=0;break;
        case 1:result.attempts=3;break;
        case 2:result.first_status=TASK_OBSERVE_ACCOUNTING;break;
        case 3:result.first_stage=UINT32_MAX;break;
        case 4:result.written=1;break;
        case 5:result.total=1;break;
        case 6:result.truncated=1;break;
        case 7:result.registry_generation=1;break;
        case 8:result.sample_time_ns=1;break;
        case 9:result.offset=5;break;
        case 10:result.status=TASK_OBSERVE_CAPACITY;break;
        case 11:result.status=TASK_OBSERVE_REGISTRY;break;
        }
        CHECK(!cc_snapshot_retry(&context,&result,4) && context.snapshot_refusals==1 &&
              !context.snapshot_refusal_retries && !context.snapshots_completed,
              "malformed_or_stable_refusal_is_not_retried");
    }
    reap_concurrent_ctx_t context={.snapshot_refusal_budget=3};
    CHECK(cc_snapshot_retry(&context,&valid,4),"first_transient_retry");
    task_snapshot_result_t changed=valid;changed.first_status=TASK_OBSERVE_BUSY;
    changed.first_stage=TASK_OBSERVE_CAPTURE;changed.first_task=TASK_HANDLE_INVALID;
    CHECK(cc_snapshot_retry(&context,&changed,4),"second_transient_retry");
    CHECK(!cc_snapshot_retry(&context,&changed,4) && context.snapshot_refusal_exhausted &&
        context.snapshot_refusals==3 && context.snapshot_refusal_retries==2 &&
        !memcmp(&context.snapshot_first_refusal,&valid,sizeof(valid)),
        "budget_and_first_cause_are_not_reset");
    CHECK(!cc_snapshot_report(&context),"report_requires_worker_publication");
    __atomic_store_n(&context.snapshot_done,1,__ATOMIC_RELEASE);
    CHECK(cc_snapshot_report(&context),"published_report_is_bounded");
}

int main(int argc,char **argv)
{
    CHECK(argc==2,"named_finite_caller_scenario");
    bool membership=!strcmp(argv[1],"membership");
    bool workspace=!strcmp(argv[1],"workspace");
    bool exhausted=!strcmp(argv[1],"exhausted");
    bool accounting=!strcmp(argv[1],"accounting");
    bool structural=!strcmp(argv[1],"structural");
    bool bad_clock=!strcmp(argv[1],"clock");
    bool mixed=!strcmp(argv[1],"mixed");
    bool policy=!strcmp(argv[1],"policy");
    bool boundary=!strcmp(argv[1],"boundary-restart");
    CHECK(membership||workspace||exhausted||accounting||structural||bad_clock||mixed||policy||boundary||
          !strcmp(argv[1],"stable"),"known_caller_scenario");
    mode="reap-snapshot-caller";initialize();
    if(policy) {
        policy_controls();balance();unbind();
        puts("REAP_SNAPSHOT_CALLER PASS scenario=policy cases=16 guest_boots=0");return 0;
    }
    reap_concurrent_ctx_t context={0};
    context.release=context.normal_active=context.killed_active=context.reaper_active=1;
    context.normal_target=context.killed_target=context.snapshot_target=2;
    context.normal_created=context.killed_created=1;
    context.forced_generation_changes=1;
    context.snapshot_refusal_budget=cc_snapshot_refusal_limit(2,2,2);
    if(boundary) {
        /* The reaper completion is a supplied state boundary, not a claim
         * that this fixture executes the reaper or reproduces the guest. */
        task_snapshot_t initial[HOST_TASKS];
        task_snapshot_result_t before=scheduler_snapshot_tasks(initial,HOST_TASKS,0);
        CHECK(before.status==TASK_OBSERVE_OK,"initial_real_snapshot");
        unbind();bind(1);publish_task(0);unbind();bind(0);
        context.forced_generation_changes=0;
        context.boundary_state=CC_BOUNDARY_TARGET_REMOVED;
        context.boundary_generation_before=before.registry_generation;
        context.boundary_target.handle=(task_handle_t){UINT64_MAX,UINT64_MAX};
        context.boundary_target_present_before=context.boundary_target_gone_after=1;
        context.boundary_reap_claimed=context.boundary_free_inflight_zero=1;
        boundary_context=&context;
    }
    pthread_t peer;
    if(membership||mixed) {
        CHECK(!pthread_create(&peer,NULL,reap_publisher,NULL),"real_peer_created");
        publish_enabled=true;
    }
    if(workspace||exhausted||boundary) {
        CHECK(task_registry_get(scheduler_task_identity(&tasks[NORMAL]),&workspace_reference)==TASK_REGISTRY_OK,
              "busy_workspace_reference");
        CHECK(task_observation_cut_prepare(&g_task_observation_cut,&workspace_reference,1,
              &workspace_sequence)==TASK_OBSERVE_OK,"busy_workspace_admission");
        release_workspace_on_progress=workspace||boundary;
    }
    if(accounting)__atomic_store_n(&g_scheduler_cpus[1].accounting.first_error,SCHED_ACCOUNT_INVALID,__ATOMIC_RELEASE);
    if(structural){tasks[0].on_cpu=1;tasks[0].current_cpu_slot=0;}
    if(bad_clock)__atomic_store_n(&host_now,0,__ATOMIC_SEQ_CST);
    inject_accounting_after_refusal=mixed;
    cc_snapshot_worker(&context);
    publish_enabled=false;
    if(membership||mixed) {
        __atomic_store_n(&publish_stop,1,__ATOMIC_RELEASE);
        CHECK(!pthread_join(peer,NULL) && publish_finished==REAP_PUBLICATIONS,
              "real_peer_publication_population");
    }
    if(workspace_sequence)release_workspace();
    CHECK(context.snapshot_done && !context.partial && !context.duplicates,
          "caller_finishes_without_partial_or_duplicate_rows");
    CHECK(context.snapshots_completed==completed_pages,
          "only_complete_accepted_snapshots_count");
    bool failed=exhausted||accounting||structural||bad_clock||mixed;
    CHECK((context.failed!=0)==failed && (context.stop!=0)==failed,
          "stable_errors_and_exhaustion_stop_transient_progress_completes");
    if(!failed)CHECK(context.snapshots_completed==2,"requested_success_population_preserved");
    else CHECK(!context.snapshots_completed,"refusal_cannot_complete_population");
    CHECK(context.snapshot_refusals==refused_calls,"every_refusal_is_accounted");
    if(exhausted)CHECK(context.snapshot_refusals==10 && context.snapshot_refusal_retries==9 &&
        context.snapshot_refusal_exhausted,"whole_command_refusal_budget");
    if(accounting||structural||bad_clock)CHECK(refused_calls==1 && !context.snapshot_refusal_retries &&
        observation_last.attempts==1,"stable_error_is_not_retried");
    if(membership||workspace)CHECK(refused_calls==1 && context.snapshot_refusal_retries==1 &&
        progress_sleeps && context.snapshot_first_refusal.attempts==4,
        "transient_retry_preserves_internal_budget_and_progress");
    if(mixed)CHECK(refused_calls==2 && context.snapshot_refusal_retries==1 &&
        context.snapshot_first_refusal.first_status==TASK_OBSERVE_CHANGED &&
        context.snapshot_last_refusal.first_status==TASK_OBSERVE_ACCOUNTING,
        "first_cause_survives_later_stable_failure");
    if(boundary)CHECK(refused_calls==1 && context.snapshot_refusal_retries==1 &&
        context.forced_generation_changes==1 && context.generation_changes==1 &&
        context.snapshot_restarts==1 && context.boundary_state==CC_BOUNDARY_PAGE_VERIFIED,
        "retry_preserves_pending_boundary_verification");
    CHECK(cc_snapshot_report(&context),"completed_worker_report");
    __atomic_store_n(&g_scheduler_cpus[1].accounting.first_error,0,__ATOMIC_RELEASE);
    tasks[0].on_cpu=0;tasks[0].current_cpu_slot=TASK_CPU_SLOT_NONE;
    __atomic_store_n(&host_now,10000000000ULL,__ATOMIC_SEQ_CST);
    task_snapshot_t stable[HOST_TASKS];
    CHECK(scheduler_snapshot_tasks(stable,HOST_TASKS,0).status==TASK_OBSERVE_OK,
          "stable_followup_with_references_and_workspace_released");
    balance();unbind();
    printf("REAP_SNAPSHOT_CALLER PASS scenario=%s refused=%u snapshots=%llu attempts_per_refusal=%u guest_boots=0\n",
        argv[1],refused_calls,(unsigned long long)context.snapshots_completed,TASK_OBSERVATION_ATTEMPTS);
    return 0;
}
