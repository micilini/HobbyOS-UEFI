/* Actual permanent preimage workspace. Task exclusion is supplied by the
 * fixture; one real paused publisher tests retirement without storage reuse. */
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../kernel/src/core/task_observation_cut.h"
#define CHECK(x,why) do {if (!(x)) {fprintf(stderr,"CUT_STORAGE_ASSERT %s\n",why);abort();}} while(0)
static task_observation_cut_t cut;
static task_t tasks[3];
static task_registry_reference_t references[3];
static uint32_t entered,release_writer,blocked;
static uint32_t late_entered,late_release;
static _Thread_local bool late_user;
static uint64_t fills,value=19;
static task_observation_status_t row_status=TASK_OBSERVE_OK;

static uint64_t now(void)
{struct timespec t;CHECK(!clock_gettime(CLOCK_MONOTONIC,&t),"host_clock");return (uint64_t)t.tv_sec*1000000000u+t.tv_nsec;}
static void wait_flag(uint32_t *flag)
{uint64_t end=now()+10000000000ULL;while (!__atomic_load_n(flag,__ATOMIC_ACQUIRE)){CHECK(now()<end,"peer_progress");sched_yield();}}
void task_observation_cut_test_admission(void)
{
    if (!late_user) return;
    __atomic_store_n(&late_entered,1,__ATOMIC_RELEASE);wait_flag(&late_release);
}
static task_observation_status_t fill(task_observation_row_t *out,void *context)
{
    task_handle_t *handle=context;++fills;
    if (__atomic_load_n(&blocked,__ATOMIC_ACQUIRE)) {
        __atomic_store_n(&entered,1,__ATOMIC_RELEASE);wait_flag(&release_writer);
    }
    if (row_status!=TASK_OBSERVE_OK) return row_status;
    *out=(task_observation_row_t){.value={.id=handle->id,.lifecycle_generation=handle->lifecycle_generation,
        .schema=TASK_SNAPSHOT_SCHEMA,.wait_generation=value}};
    return TASK_OBSERVE_OK;
}
static void *writer(void *context)
{CHECK(task_observation_cut_preserve(&cut,*(task_handle_t *)context,fill,context)==TASK_OBSERVE_OK,"writer_admission");return NULL;}
static void *late_writer(void *context)
{late_user=true;return writer(context);}

int main(void)
{
    references[0]=(task_registry_reference_t){&tasks[0],{300,9}};
    references[1]=(task_registry_reference_t){&tasks[1],{1,11}};
    references[2]=(task_registry_reference_t){&tasks[2],{19,4}};
    uint64_t epoch=UINT64_MAX,other=UINT64_MAX;
    task_observation_row_t out,before;
    memset(&out,0xa5,sizeof(out));before=out;
    CHECK(task_observation_cut_prepare(&cut,references,0,&epoch)==TASK_OBSERVE_INVALID && epoch==UINT64_MAX,
        "invalid_prepare_preserves_output");
    CHECK(task_observation_cut_prepare(&cut,references,TASK_OBSERVATION_CAPACITY+1u,&epoch)==TASK_OBSERVE_CAPACITY,
        "capacity_is_not_truncated");
    CHECK(task_observation_cut_prepare(&cut,references,3,&epoch)==TASK_OBSERVE_OK && epoch==1,"prepare_unordered_ids");
    CHECK(task_observation_cut_prepare(&cut,references,3,&other)==TASK_OBSERVE_BUSY && other==UINT64_MAX,
        "second_observer_cannot_reconfigure_live_session");
    CHECK(task_observation_cut_activate(&cut,epoch,0)==TASK_OBSERVE_CLOCK && !cut.active,"invalid_clock_does_not_publish");
    CHECK(task_observation_cut_activate(&cut,epoch,123)==TASK_OBSERVE_OK,"activate_valid_cut");
    CHECK(task_observation_cut_read(&cut,epoch,references[0].handle,&out)==TASK_OBSERVE_INVALID &&
        !memcmp(&out,&before,sizeof(out)),"unpublished_row_output_intact");
    task_handle_t stale={300,10};
    CHECK(task_observation_cut_preserve(&cut,stale,fill,&stale)==TASK_OBSERVE_OK && !fills,
        "same_id_wrong_lifecycle_is_not_a_member");
    for (unsigned i=0;i<3;++i)
        CHECK(task_observation_cut_preserve(&cut,references[i].handle,fill,&references[i].handle)==TASK_OBSERVE_OK,
            "save_sorted_handle_with_original_row_index");
    value=27;
    CHECK(task_observation_cut_preserve(&cut,references[0].handle,fill,&references[0].handle)==TASK_OBSERVE_OK && fills==3,
        "first_preimage_is_not_overwritten");
    CHECK(task_observation_cut_read(&cut,epoch,references[0].handle,&out)==TASK_OBSERVE_OK &&
        out.value.wait_generation==19 && out.value.id==300 && out.revision==epoch,
        "saved_row_uses_exact_cut_and_identity");
    CHECK(task_observation_cut_finish(&cut,epoch+1)==TASK_OBSERVE_INVALID && cut.active==epoch,
        "stale_finish_cannot_retire_current_session");
    CHECK(task_observation_cut_finish(&cut,epoch)==TASK_OBSERVE_OK &&
        task_observation_cut_finish(&cut,epoch)==TASK_OBSERVE_INVALID,"finish_exactly_once");

    CHECK(task_observation_cut_prepare(&cut,references,3,&epoch)==TASK_OBSERVE_OK &&
        task_observation_cut_activate(&cut,epoch,456)==TASK_OBSERVE_OK,"prepare_publisher_lifetime_case");
    __atomic_store_n(&blocked,1,__ATOMIC_RELEASE);
    pthread_t peer;CHECK(!pthread_create(&peer,NULL,writer,&references[0].handle),"start_publisher");wait_flag(&entered);
    CHECK(task_observation_cut_finish(&cut,epoch)==TASK_OBSERVE_OK,"retirement_does_not_wait_for_publisher");
    CHECK(task_observation_cut_prepare(&cut,references,3,&other)==TASK_OBSERVE_BUSY && other==UINT64_MAX,
        "inflight_publisher_prevents_workspace_reuse");
    __atomic_store_n(&release_writer,1,__ATOMIC_RELEASE);CHECK(!pthread_join(peer,NULL),"join_publisher");
    __atomic_store_n(&blocked,0,__ATOMIC_RELEASE);
    CHECK(!cut.users && task_observation_cut_prepare(&cut,references,3,&other)==TASK_OBSERVE_OK && other>epoch,
        "quiescent_workspace_gets_new_epoch");
    CHECK(task_observation_cut_activate(&cut,other,789)==TASK_OBSERVE_OK,"activate_successor");
    row_status=TASK_OBSERVE_ACCOUNTING;
    CHECK(task_observation_cut_preserve(&cut,references[0].handle,fill,&references[0].handle)==TASK_OBSERVE_OK,
        "stable_row_error_is_retained");
    row_status=TASK_OBSERVE_OK;
    CHECK(task_observation_cut_preserve(&cut,references[0].handle,fill,&references[0].handle)==TASK_OBSERVE_OK,
        "later_good_read_does_not_replace_first_error");
    out=before;
    CHECK(task_observation_cut_read(&cut,other,references[0].handle,&out)==TASK_OBSERVE_ACCOUNTING &&
        !memcmp(&out,&before,sizeof(out)),"stable_error_does_not_publish_output");
    CHECK(task_observation_cut_finish(&cut,other)==TASK_OBSERVE_OK,"release_error_session");

    CHECK(task_observation_cut_prepare(&cut,references,3,&epoch)==TASK_OBSERVE_OK &&
        task_observation_cut_activate(&cut,epoch,900)==TASK_OBSERVE_OK,"prepare_late_admission");
    uint64_t prior_fills=fills;
    CHECK(!pthread_create(&peer,NULL,late_writer,&references[0].handle),"start_late_user");wait_flag(&late_entered);
    CHECK(!cut.users && task_observation_cut_finish(&cut,epoch)==TASK_OBSERVE_OK &&
        task_observation_cut_prepare(&cut,references,3,&other)==TASK_OBSERVE_OK,
        "late_unadmitted_user_does_not_pin_old_workspace");
    /* A successor may prepare storage while the old caller holds T/Q, but
     * its queue marker cannot activate before that caller leaves. */
    __atomic_store_n(&late_release,1,__ATOMIC_RELEASE);CHECK(!pthread_join(peer,NULL),"join_late_user");
    CHECK(fills==prior_fills && !cut.users && !cut.saved[0].ready,
        "late_user_cannot_touch_reprepared_workspace");
    CHECK(task_observation_cut_activate(&cut,other,901)==TASK_OBSERVE_OK &&
        task_observation_cut_preserve(&cut,references[0].handle,fill,&references[0].handle)==TASK_OBSERVE_OK &&
        task_observation_cut_read(&cut,other,references[0].handle,&out)==TASK_OBSERVE_OK && out.revision==other,
        "successor_publishes_only_its_own_epoch");
    CHECK(task_observation_cut_finish(&cut,other)==TASK_OBSERVE_OK,"release_successor_epoch");
    cut.sequence=UINT64_MAX;other=23;
    CHECK(task_observation_cut_prepare(&cut,references,3,&other)==TASK_OBSERVE_INVALID && other==23 && !cut.busy,
        "epoch_overflow_is_not_wrap");
    puts("TASK_OBSERVATION_STORAGE PASS threads=2 guest_boots=0");return 0;
}
