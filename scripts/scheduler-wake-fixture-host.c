/* Execute the real SELFTEST workers with a deliberately delayed observer.
 * Scheduling, snapshots, timer delivery and the switch are controlled seams;
 * this proves fixture rendezvous, not kernel wake or physical CPU execution. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <asm/prctl.h>
#ifndef FIXTURE_SOURCE
#define FIXTURE_SOURCE "../kernel/src/core/scheduler_wake_test.c"
#endif
#include FIXTURE_SOURCE

#define CHECK(value,reason) do { if (!(value)) { \
    fprintf(stderr,"WAKE_FIXTURE_ASSERT %s\n",reason);abort(); } } while (0)
uint32_t g_cpu_count=4;
static pthread_mutex_t mutex=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed=PTHREAD_COND_INITIALIZER;
static unsigned sleeping, released_observer, armed, boundary, released, wake_calls;
static _Thread_local bool observer_thread, interrupts=true;
static _Thread_local uint32_t pins;

uint64_t clock_monotonic_ns(void)
{
    struct timespec now;CHECK(clock_gettime(CLOCK_MONOTONIC,&now)==0,"host_clock");
    return (uint64_t)now.tv_sec*UINT64_C(1000000000)+(uint64_t)now.tv_nsec;
}
void timer_sleep(uint64_t milliseconds)
{
    (void)milliseconds;
    CHECK(false,"rendezvous_cannot_require_pinned_timer_consumer");
}
void schedule_voluntary(void)
{
    CHECK(interrupts && !pins,"yield_before_causal_hold");
    pthread_mutex_lock(&mutex);
    if (observer_thread) {
        sleeping=1;pthread_cond_broadcast(&changed);
        while (!released_observer) pthread_cond_wait(&changed,&mutex);
    } else {
        /* Allow the observer to run while the subject still has IF=1. */
        released_observer=1;pthread_cond_broadcast(&changed);
        while (!__atomic_load_n(&fixture.observer_running,__ATOMIC_ACQUIRE))
            pthread_cond_wait(&changed,&mutex);
    }
    pthread_mutex_unlock(&mutex);
}
void preempt_disable(void) { CHECK(!pins,"pin_once");++pins; }
void preempt_enable(void) { CHECK(pins==1,"unpin_once");--pins; }
irq_flags_t irq_save(void) { irq_flags_t old=interrupts?512u:0;interrupts=false;return old; }
void irq_restore(irq_flags_t flags) { interrupts=(flags&512u)!=0; }
bool scheduler_wake_test_arm(task_handle_t owner,uint64_t deadline)
{
    CHECK(__atomic_load_n(&fixture.observer_running,__ATOMIC_ACQUIRE),
          "resident_observer_before_clockevent_hold");
    CHECK(owner.id==17 && deadline>clock_monotonic_ns(),"arm_identity_deadline");
    pthread_mutex_lock(&mutex);armed=1;pthread_mutex_unlock(&mutex);return true;
}
uint32_t scheduler_wake_test_phase(void)
{
    pthread_mutex_lock(&mutex);pthread_cond_broadcast(&changed);
    uint32_t result=boundary;pthread_mutex_unlock(&mutex);return result;
}
void scheduler_wake_test_release(uint32_t phase)
{
    pthread_mutex_lock(&mutex);CHECK(phase==released+1,"release_once_in_order");
    released=phase;pthread_cond_broadcast(&changed);pthread_mutex_unlock(&mutex);
}
bool scheduler_wait_admit(scheduler_wait_admission_t *admission,uint32_t depth)
{ CHECK(armed && !depth,"admit_after_rendezvous");*admission=(scheduler_wait_admission_t){0};return true; }
bool scheduler_prepare_block(wait_queue_t *queue,task_state_t state,task_wait_kind_t kind,
    uintptr_t key,task_block_token_t *token,const scheduler_wait_admission_t *admission)
{
    (void)admission;
    CHECK(!interrupts && !queue && state==TASK_BLOCKED && kind==TASK_WAIT_GENERIC && !key,
          "prepare_original_wait");*token=(task_block_token_t){0};return true;
}
task_wait_result_t scheduler_commit_block(task_block_token_t *token)
{
    (void)token;pthread_mutex_lock(&mutex);boundary=1;pthread_cond_broadcast(&changed);
    while (released<1) pthread_cond_wait(&changed,&mutex);
    boundary=2;pthread_cond_broadcast(&changed);
    while (released<2) pthread_cond_wait(&changed,&mutex);
    pthread_mutex_unlock(&mutex);return TASK_WAIT_RESULT_OK;
}
bool scheduler_snapshot_task_by_handle(task_handle_t owner,task_snapshot_t *row)
{
    CHECK(owner.id==17,"snapshot_subject_identity");memset(row,0,sizeof(*row));
    row->id=17;row->lifecycle_generation=29;row->wait_generation=3;
    row->wake_intent.sequence=4;row->wake_intent.destination_slot=1;
    if (!observer_thread) { row->on_cpu=1;row->current_cpu_slot=0;return true; }
    CHECK(pins==1,"observer_residency_stable");row->state=TASK_BLOCKED;
    pthread_mutex_lock(&mutex);
    if (boundary==1) { row->on_cpu=1;row->current_cpu_slot=0; }
    else { row->transition=TASK_TRANSITION_WAKE;row->wake_intent.stage=TASK_WAKE_INTENT_COMPLETION;
        row->deferred_ready=1;row->wake_reason=TASK_WAKE_SIGNAL; }
    pthread_mutex_unlock(&mutex);return true;
}
scheduler_wake_status_t scheduler_wake_task_by_identity(task_id_t id,uint64_t life,
    uint64_t generation,task_wake_reason_t reason)
{
    CHECK(id==17 && life==29 && generation==3 &&
        reason==(wake_calls?TASK_WAKE_TIMEOUT:TASK_WAKE_SIGNAL),"original_winner_attempts");
    return wake_calls++?SCHED_WAKE_NO_MATCH:SCHED_WAKE_WON;
}
static void *worker(void *argument)
{
    observer_thread=argument!=NULL;
    cpu_local_t area={0};area.self=&area;area.slot=observer_thread?1u:0u;
    CHECK(!syscall(SYS_arch_prctl,ARCH_SET_GS,&area),"host_thread_gs");
    if (observer_thread) observer(NULL);else subject(NULL);
    CHECK(interrupts && !pins,"worker_scope_balanced");
    CHECK(!syscall(SYS_arch_prctl,ARCH_SET_GS,0),"host_thread_gs_release");return NULL;
}
int main(void)
{
    fixture.subject=(task_handle_t){17,29};fixture.deadline_ns=clock_monotonic_ns()+UINT64_C(3000000000);
    pthread_t peer,owner;CHECK(!pthread_create(&peer,NULL,worker,(void *)1),"create_observer");
    pthread_mutex_lock(&mutex);
    while (!sleeping) pthread_cond_wait(&changed,&mutex);
    __atomic_store_n(&fixture.ready,1,__ATOMIC_RELEASE);pthread_mutex_unlock(&mutex);
    CHECK(!pthread_create(&owner,NULL,worker,NULL),"create_subject");
    CHECK(!pthread_join(owner,NULL) && !pthread_join(peer,NULL),"join_workers");
    CHECK(fixture.done[0] && fixture.done[1] && !fixture.error && released==2 && wake_calls==2 &&
        fixture.result==TASK_WAIT_RESULT_OK,"rendezvous_completes_original_workers");
    puts("SCHEDULER_WAKE_FIXTURE PASS resident_peer=1 cases=1 guest_boots=0");return 0;
}
