/* Actual laboratory observer with a coherent, independently generated snapshot
 * boundary. These cases exercise neither a full scheduler nor a guest CPU. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef REAPTEST_IMPLEMENTATION
#define REAPTEST_IMPLEMENTATION "../kernel/src/shell/commands/cmd_reaptest.c"
#endif
#include REAPTEST_IMPLEMENTATION

static uint32_t population, reported_total, snapshot_calls;
static bool duplicate;
static task_observation_status_t refusal;
static uint32_t refusal_sleeps;
#define CHECK(condition, name) do { if (!(condition)) { \
    fprintf(stderr,"REAP_OBSERVER_ASSERT %s\n",name);abort(); } } while (0)

task_snapshot_result_t scheduler_snapshot_tasks(task_snapshot_t *out,
                                                uint32_t capacity,
                                                uint32_t offset)
{
    ++snapshot_calls;
    task_snapshot_result_t result = {0};
    if (refusal) { result.status=refusal;return result; }
    result.offset = offset;
    result.total = reported_total;
    result.registry_generation = 1;
    result.schema = TASK_SNAPSHOT_SCHEMA;
    while (out && result.written < capacity && offset + result.written < population) {
        task_snapshot_t *row = &out[result.written];
        memset(row,0,sizeof(*row));
        row->id = offset + result.written + 1;
        if (duplicate && row->id == population) row->id = 1;
        row->lifecycle_generation = row->id;
        ++result.written;
    }
    result.truncated = (uint64_t)offset + result.written < population;
    return result;
}

bool scheduler_snapshot_task_by_handle(task_handle_t handle,task_snapshot_t *out)
{ (void)handle;(void)out;abort(); }
bool scheduler_test_reap_observe_now(task_id_t id,uint64_t grace,
                                    scheduler_test_reap_observation_t *out)
{ (void)id;(void)grace;(void)out;abort(); }
uint64_t timer_get_uptime_ms(void) { return 1; }
void timer_sleep(uint64_t ms)
{
    CHECK(refusal && ms==1 && !refusal_sleeps++, "refusal_does_not_repeat_snapshot");
}

static reap_concurrent_ctx_t observe(uint32_t actual,uint32_t total,bool repeat)
{
    population=actual;reported_total=total;duplicate=repeat;snapshot_calls=0;
    reap_concurrent_ctx_t context={0};
    context.release=1;context.snapshot_target=1;context.forced_generation_changes=1;
    context.boundary_state=CC_BOUNDARY_PAGE_VERIFIED;
    cc_snapshot_worker(&context);
    CHECK(context.snapshots_completed==1 && context.snapshot_done,
          "one_complete_finite_observation");
    return context;
}

int main(void)
{
    const uint32_t populations[]={1128,1129,1130,1536,STACK_OWNER_COUNT};
    for (unsigned i=0;i<sizeof(populations)/sizeof(populations[0]);++i) {
        reap_concurrent_ctx_t result=observe(populations[i],populations[i],false);
        CHECK(!result.partial && !result.duplicates,"unique_full_owner_population");
    }
    reap_concurrent_ctx_t result=observe(STACK_OWNER_COUNT,STACK_OWNER_COUNT,true);
    CHECK(!result.partial && result.duplicates==1,"duplicate_remains_rejected");
    result=observe(STACK_OWNER_COUNT+1,STACK_OWNER_COUNT+1,false);
    CHECK(result.partial && snapshot_calls==1,"oversized_total_rejected_before_page_scan");
    result=observe(STACK_OWNER_COUNT+4,STACK_OWNER_COUNT,false);
    CHECK(result.partial && !result.duplicates,"understated_total_cannot_overrun_id_storage");
    const task_observation_status_t failures[]={TASK_OBSERVE_EXHAUSTED,TASK_OBSERVE_INVALID,TASK_OBSERVE_CAPACITY};
    for (unsigned i=0;i<sizeof(failures)/sizeof(failures[0]);++i) {
        refusal=failures[i];refusal_sleeps=0;snapshot_calls=0;
        reap_concurrent_ctx_t context={0};context.release=1;context.snapshot_target=1;
        context.forced_generation_changes=1;context.boundary_state=CC_BOUNDARY_PAGE_VERIFIED;
        cc_snapshot_worker(&context);
        CHECK(context.failed && context.stop && context.snapshot_done && !context.snapshots_completed &&
              snapshot_calls==1 && refusal_sleeps==1,"refused_snapshot_is_not_empty_success");
    }
    puts("REAP_OBSERVER_HOST PASS cases=11 guest_boots=0");
    return 0;
}
