/* Actual bounded validator operations; synthetic CPU/physical-switch delivery. */
#include "../kernel/src/core/lock_graph.h"
#include "../kernel/src/core/lock_classes.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x, why) do { if (!(x)) {fprintf(stderr,"TASK_GRAPH_ASSERT %s line=%d\n",why,__LINE__);exit(1);} } while(0)
#define OK(x) CHECK((x)==LOCK_OK,#x)
static lock_graph_t graph;
static uint64_t generations[4];
static const uintptr_t addresses[4]={0x1000,0x2000,0x3000,0x4000};
static const unsigned classes[4]={LOCK_CLASS_TASK_STATE,LOCK_CLASS_TASK_STATE,LOCK_CLASS_SCHEDULER,LOCK_CLASS_TASK_REGISTRY};
static lock_context_t context;
static lock_task_handoff_t set;
static unsigned cases;

static void reset(void)
{
    memset(&graph,0,sizeof(graph));
    context=(lock_context_t){.cpu=0,.apic=513,.task=9,.lifecycle=90};
    for(unsigned i=0;i<4;++i) OK(lock_graph_class(&graph,classes[i]));
    for(unsigned i=0;i<4;++i) OK(lock_graph_register(&graph,addresses[i],classes[i],&generations[i]));
    OK(lock_graph_task_identity(&graph,addresses[0],generations[0],9,90));
    OK(lock_graph_task_identity(&graph,addresses[1],generations[1],3,30));
    set=(lock_task_handoff_t){.scheduler=addresses[2],.scheduler_generation=generations[2],
        .outgoing={addresses[0],generations[0],9,90},.incoming={addresses[1],generations[1],3,30}};
}

static void acquire(unsigned index,bool try_only)
{
    lock_attempt_t token;
    OK(lock_graph_begin(&graph,addresses[index],generations[index],classes[index],&context,0,try_only,&token));
    OK(lock_graph_acquired(&graph,token,&context,true,false,(lock_stamp_t){0},(lock_stamp_t){0}));
}
static void release(unsigned index)
{
    uint32_t entry;OK(lock_graph_release_prepare(&graph,addresses[index],generations[index],&context,&entry));
    OK(lock_graph_release_sample(&graph,context.cpu,entry,(lock_stamp_t){0}));
    lock_graph_release_finish(&graph,context.cpu,entry);
}
static void pair(void) { acquire(1,false);acquire(0,false);acquire(2,false); }

static void transfers(void)
{
    for(unsigned abort=0;abort<2;++abort) {
        reset();pair();OK(lock_graph_task_transfer_begin(&graph,&set,&context,7));
        for(unsigned i=0;i<3;++i) CHECK(graph.held[0][i].state==LOCK_TRANSFER,"complete_transfer_set");
        OK(lock_graph_task_transfer_finish(&graph,&set,&context,7,abort!=0));
        if(!abort) {context.task=3;context.lifecycle=30;}
        release(2);release(0);release(1);
        CHECK(!graph.count[0],"all_transferred_locks_released");++cases;
    }
    for(unsigned fault=0;fault<17;++fault) {
        reset();pair();OK(lock_graph_task_transfer_begin(&graph,&set,&context,7));
        uint64_t sequence=7;lock_context_t wrong=context;lock_task_handoff_t altered=set;
        if(fault==0)wrong.cpu++;
        if(fault==1)wrong.apic++;
        if(fault==2)wrong.task++;
        if(fault==3)wrong.lifecycle++;
        if(fault==4)sequence++;
        if(fault==5)sequence=0;
        if(fault==6)altered.incoming.task++;
        if(fault==7)altered.incoming.lifecycle++;
        if(fault==8)altered.outgoing.generation++;
        if(fault==9)altered.scheduler_generation++;
        if(fault==10)altered.incoming.address=altered.outgoing.address;
        if(fault==11)wrong.enabled=true;
        if(fault==12){wrong.irq=true;wrong.depth=1;wrong.interrupt=1;}
        if(fault==13)graph.held[0][1].state=LOCK_HELD;
        if(fault==14)graph.count[0]=2;
        if(fault==15)altered.scheduler=addresses[3];
        if(fault==16)graph.instances[graph.held[0][1].instance].owned=0;
        lock_held_t before[3];memcpy(before,graph.held[0],sizeof(before));
        CHECK(lock_graph_task_transfer_finish(&graph,&altered,&wrong,sequence,false)==LOCK_BAD_TRANSFER,
              "invalid_transfer_rejected");
        CHECK(!memcmp(before,graph.held[0],sizeof(before)),"invalid_transfer_does_not_publish");++cases;
    }
    reset();pair();acquire(3,false);
    CHECK(lock_graph_task_transfer_begin(&graph,&set,&context,7)==LOCK_BAD_TRANSFER,"registry_not_transferred");++cases;
    reset();acquire(1,false);acquire(2,false);
    CHECK(lock_graph_task_transfer_begin(&graph,&set,&context,7)==LOCK_BAD_TRANSFER,"missing_task_lock");++cases;
    reset();pair();OK(lock_graph_task_transfer_begin(&graph,&set,&context,7));
    OK(lock_graph_task_transfer_finish(&graph,&set,&context,7,true));
    CHECK(lock_graph_task_transfer_finish(&graph,&set,&context,7,true)==LOCK_BAD_TRANSFER,"double_finish");++cases;
}

static void selection(void)
{
    reset();acquire(2,false);
    OK(lock_graph_task_try_begin(&graph,addresses[2],addresses[0],addresses[1],&context));
    acquire(1,true);acquire(0,true);
    CHECK(lock_graph_task_transfer_begin(&graph,&set,&context,1)==LOCK_BAD_TRANSFER,"open_try_window_not_transferred");++cases;
    reset();acquire(2,false);
    OK(lock_graph_task_try_begin(&graph,addresses[2],addresses[0],addresses[1],&context));
    acquire(1,true);acquire(0,true);OK(lock_graph_task_try_end(&graph,addresses[2],&context));
    OK(lock_graph_task_transfer_begin(&graph,&set,&context,1));
    OK(lock_graph_task_transfer_finish(&graph,&set,&context,1,true));
    release(2);release(0);release(1);++cases;
    reset();acquire(2,false);
    OK(lock_graph_task_try_begin(&graph,addresses[2],addresses[0],addresses[1],&context));
    acquire(1,true);
    CHECK(lock_graph_task_try_end(&graph,addresses[2],&context)==LOCK_BAD_TRANSFER,"partial_pair_not_published");++cases;
    reset();acquire(2,false);
    OK(lock_graph_task_try_begin(&graph,addresses[2],addresses[0],addresses[1],&context));
    lock_attempt_t token;
    CHECK(lock_graph_begin(&graph,addresses[0],generations[0],classes[0],&context,0,false,&token)==LOCK_BAD_TRANSFER,
          "try_window_never_blocks");++cases;
    reset();acquire(2,false);
    OK(lock_graph_task_try_begin(&graph,addresses[2],addresses[0],addresses[1],&context));
    uint32_t entry;
    CHECK(lock_graph_release_prepare(&graph,addresses[2],generations[2],&context,&entry)==LOCK_BAD_TRANSFER,
          "queue_owned_until_try_window_closes");++cases;
    reset();acquire(3,false);
    CHECK(lock_graph_task_try_begin(&graph,addresses[3],addresses[0],addresses[1],&context)==LOCK_BAD_TRANSFER,
          "no_other_lock_can_authorize_window");++cases;
    reset();acquire(2,false);context.task=100;
    CHECK(lock_graph_task_try_begin(&graph,addresses[2],addresses[0],addresses[1],&context)==LOCK_BAD_TRANSFER,
          "window_requires_outgoing_identity");++cases;
}

static void lifetime(void)
{
    reset();uint64_t old=generations[0];OK(lock_graph_retire(&graph,addresses[0],old));
    OK(lock_graph_register(&graph,addresses[0],LOCK_CLASS_TASK_STATE,&generations[0]));
    OK(lock_graph_task_identity(&graph,addresses[0],generations[0],9,91));
    lock_attempt_t token;
    CHECK(generations[0]!=old && lock_graph_begin(&graph,addresses[0],old,LOCK_CLASS_TASK_STATE,
          &context,0,false,&token)==LOCK_STALE,"address_reuse_changes_instance");++cases;
    reset();acquire(0,false);
    CHECK(lock_graph_task_identity(&graph,addresses[0],generations[0],9,91)==LOCK_LIVE_INSTANCE,
          "identity_cannot_change_while_owned");++cases;
    reset();OK(lock_graph_begin(&graph,addresses[0],generations[0],LOCK_CLASS_TASK_STATE,&context,0,false,&token));
    CHECK(lock_graph_retire(&graph,addresses[0],generations[0])==LOCK_LIVE_INSTANCE,"waiting_instance_not_destroyed");++cases;
    reset();uint64_t fresh;
    OK(lock_graph_register(&graph,0x5000,LOCK_CLASS_TASK_STATE,&fresh));
    CHECK(lock_graph_task_identity(&graph,0x5000,fresh,9,90)==LOCK_INSTANCE_ORDER,"duplicate_identity_not_published");++cases;
}

static void capacity(void)
{
    memset(&graph,0,sizeof(graph));
    OK(lock_graph_class(&graph,LOCK_CLASS_TASK_STATE));
    OK(lock_graph_class(&graph,LOCK_CLASS_SEMAPHORE));
    CHECK(LOCK_GRAPH_INSTANCES>=1024u+STACK_TASK_SLOTS+HOBBYOS_MAX_CPUS,
        "task_instances_preserve_existing_object_capacity");
    for (unsigned i=0;i<LOCK_GRAPH_INSTANCES;++i) {
        uint64_t generation;
        uintptr_t address=0x1000u+(uintptr_t)i*64u;
        unsigned cls=i<1024u?LOCK_CLASS_SEMAPHORE:LOCK_CLASS_TASK_STATE;
        OK(lock_graph_register(&graph,address,cls,&generation));
        if (cls==LOCK_CLASS_TASK_STATE)
            OK(lock_graph_task_identity(&graph,address,generation,i+1u,1));
    }
    uint64_t unchanged=UINT64_MAX;
    CHECK(lock_graph_register(&graph,0x1000u+(uintptr_t)LOCK_GRAPH_INSTANCES*64u,
        LOCK_CLASS_TASK_STATE,&unchanged)==LOCK_INSTANCE_CAPACITY && unchanged==UINT64_MAX,
        "capacity_exhaustion_preserves_output");
    ++cases;
}

int main(void)
{
    transfers();selection();lifetime();capacity();
    printf("TASK_STATE_GRAPH PASS cases=%u\n",cases);return 0;
}
