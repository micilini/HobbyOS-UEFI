/* Real reservation producer, with independently enumerated priority sequences.
 * This tests the descriptor algorithm, not the complete scheduler queue walk. */
#include "../kernel/src/core/scheduler_selection.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x,why) do { if (!(x)) {fprintf(stderr,"SELECTION_ASSERT %s line=%d\n",why,__LINE__);exit(1);} } while(0)
static task_t tasks[3];
static task_handle_t owner={999,1000};
static unsigned cases;

static void setup(void)
{
    memset(tasks,0,sizeof(tasks));
    for(unsigned i=0;i<3;++i) {
        tasks[i].id=10+i;tasks[i].lifecycle_generation=100+i;
        tasks[i].registry_registered=1;tasks[i].state_lock_ready=1;
        tasks[i].state_lock_lifecycle=tasks[i].lifecycle_generation;
        tasks[i].state=TASK_READY;
        tasks[i].task_class=i==0?TASK_CLASS_INTERACTIVE:TASK_CLASS_NORMAL;
        tasks[i].queue_membership=i==0?TASK_QUEUE_RUNQ_INTERACTIVE:TASK_QUEUE_RUNQ_NORMAL;
    }
    tasks[2].flags=TASK_FLAG_IDLE;tasks[2].queue_membership=TASK_QUEUE_NONE;
    tasks[2].last_cpu_slot=2;
}

static void priorities(void)
{
    for(unsigned encoded=0;encoded<729;++encoded) {
        unsigned digits=encoded, minimum=2, transitions=1;
        scheduler_selection_t state={0};
        CHECK(scheduler_selection_begin(&state,owner,2,513,&tasks[2],SCHED_SELECT_IDLE)==SCHED_SELECT_OK,
              "initial_reservation");
        for(unsigned step=0;step<6;++step) {
            unsigned observed=digits%3;digits/=3;
            scheduler_selection_result_t result=scheduler_selection_promote(&state,&tasks[observed],observed);
            if(observed<minimum) {minimum=observed;++transitions;CHECK(result==SCHED_SELECT_OK,"higher_priority_promoted");}
            else CHECK(result==SCHED_SELECT_KEEP,"no_equal_or_lower_reselection");
            CHECK(state.candidate==&tasks[minimum] && state.rank==minimum &&
                  state.acquisitions==transitions && transitions<=3,"independent_priority_oracle");
            CHECK(scheduler_selection_matches(&state,owner,2,513,&tasks[minimum]),"identity_and_candidate_revalidated");
        }
        CHECK(scheduler_selection_end(&state,owner,2,513,state.sequence)==SCHED_SELECT_OK &&
              !state.active && !state.candidate && state.sequence==1,"reservation_drained");
        ++cases;
    }
}

static void refusals(void)
{
    for(unsigned fault=0;fault<13;++fault) {
        scheduler_selection_t state={0};
        CHECK(scheduler_selection_begin(&state,owner,2,513,&tasks[1],SCHED_SELECT_NORMAL)==SCHED_SELECT_OK,"setup_normal");
        task_handle_t wrong=owner;uint32_t slot=2,apic=513;task_t *candidate=&tasks[1];
        if(fault==0)wrong.id++;
        if(fault==1)wrong.lifecycle_generation++;
        if(fault==2)slot++;
        if(fault==3)apic++;
        if(fault==4)candidate=&tasks[0];
        if(fault==5)tasks[1].lifecycle_generation++;
        if(fault==6)tasks[1].state=TASK_BLOCKED;
        if(fault==7)tasks[1].on_cpu=1;
        if(fault==8)tasks[1].queue_membership=TASK_QUEUE_NONE;
        if(fault==9)tasks[1].registry_registered=0;
        if(fault==10)tasks[1].state_lock_ready=0;
        if(fault==11)tasks[1].reap_claimed=1;
        if(fault==12)state.acquisitions=4;
        CHECK(!scheduler_selection_matches(&state,wrong,slot,apic,candidate),"invalid_selection_not_committed");
        setup();++cases;
    }
    scheduler_selection_t state={.sequence=UINT64_MAX},before=state;
    CHECK(scheduler_selection_begin(&state,owner,2,513,&tasks[1],SCHED_SELECT_NORMAL)==SCHED_SELECT_OVERFLOW &&
          !memcmp(&state,&before,sizeof(state)),"sequence_does_not_wrap");++cases;
    state=(scheduler_selection_t){0};
    CHECK(scheduler_selection_begin(&state,owner,2,513,&tasks[2],SCHED_SELECT_IDLE)==SCHED_SELECT_OK,"setup_idle");
    state.acquisitions=3;before=state;
    CHECK(scheduler_selection_promote(&state,&tasks[0],SCHED_SELECT_INTERACTIVE)==SCHED_SELECT_EXHAUSTED &&
          !memcmp(&state,&before,sizeof(state)),"bounded_acquisitions_preserve_output");++cases;
    CHECK(scheduler_selection_end(&state,owner,2,513,state.sequence+1)==SCHED_SELECT_STALE &&
          !memcmp(&state,&before,sizeof(state)),"stale_end_preserves_reservation");++cases;
    state=(scheduler_selection_t){0};before=state;
    CHECK(scheduler_selection_begin(&state,owner,2,513,&tasks[1],(scheduler_selection_rank_t)-1)==SCHED_SELECT_INVALID &&
          !memcmp(&state,&before,sizeof(state)),"invalid_rank_intact");++cases;
    tasks[2].on_cpu=1;tasks[2].state=TASK_RUNNING;tasks[2].current_cpu_slot=2;
    CHECK(scheduler_selection_begin(&state,owner,2,513,&tasks[2],SCHED_SELECT_IDLE)==SCHED_SELECT_INVALID,
          "foreign_running_idle_rejected");++cases;
}

int main(void)
{
    setup();priorities();refusals();
    printf("SCHEDULER_SELECTION PASS cases=%u priority_sequences=729 maximum_acquisitions=3\n",cases);
    return 0;
}
