/* Real validator, controlled CPU contexts. No physical switch is claimed. */
#include "../kernel/src/core/lock_graph.h"
#include "../kernel/src/core/lock_classes.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x, why) do { if (!(x)) {fprintf(stderr,"RUNQUEUE_GRAPH_ASSERT %s line=%d\n",why,__LINE__);exit(1);} } while(0)
#define OK(x) CHECK((x)==LOCK_OK,#x)
static lock_graph_t graph;
static uint64_t generations[6];
static const uintptr_t addresses[6]={0x1000,0x2000,0x3000,0x4000,0x5000,0x6000};
static const unsigned classes[6]={LOCK_CLASS_TASK_STATE,LOCK_CLASS_TASK_STATE,
    LOCK_CLASS_RUNQUEUE,LOCK_CLASS_RUNQUEUE,LOCK_CLASS_SCHEDULER,LOCK_CLASS_TASK_REGISTRY};
static lock_context_t context;
static lock_runqueue_handoff_t set;
static lock_runqueue_identity_t queues[2];
static unsigned cases;

static void reset(void)
{
    memset(&graph,0,sizeof(graph));
    context=(lock_context_t){.cpu=1,.apic=513,.task=9,.lifecycle=90};
    for(unsigned i=0;i<6;++i) OK(lock_graph_class(&graph,classes[i]));
    for(unsigned i=0;i<6;++i) OK(lock_graph_register(&graph,addresses[i],classes[i],&generations[i]));
    OK(lock_graph_task_identity(&graph,addresses[0],generations[0],9,90));
    OK(lock_graph_task_identity(&graph,addresses[1],generations[1],3,30));
    OK(lock_graph_runqueue_identity(&graph,addresses[2],generations[2],1));
    OK(lock_graph_runqueue_identity(&graph,addresses[3],generations[3],5));
    queues[0]=(lock_runqueue_identity_t){addresses[2],generations[2],1};
    queues[1]=(lock_runqueue_identity_t){addresses[3],generations[3],5};
    set=(lock_runqueue_handoff_t){.queue=queues[0],
        .outgoing={addresses[0],generations[0],9,90},
        .incoming={addresses[1],generations[1],3,30}};
}
static void acquire(unsigned index,bool try_only)
{
    lock_attempt_t token;
    OK(lock_graph_begin(&graph,addresses[index],generations[index],classes[index],
        &context,0,try_only,&token));
    OK(lock_graph_acquired(&graph,token,&context,true,false,(lock_stamp_t){0},(lock_stamp_t){0}));
}
static void release(unsigned index)
{
    uint32_t entry;
    OK(lock_graph_release_prepare(&graph,addresses[index],generations[index],&context,&entry));
    OK(lock_graph_release_sample(&graph,context.cpu,entry,(lock_stamp_t){0}));
    lock_graph_release_finish(&graph,context.cpu,entry);
}
static void pair(void) { acquire(1,false);acquire(0,false);acquire(2,false); }
static void window(unsigned count)
{
    acquire(2,false);if(count==2)acquire(3,false);
    OK(lock_graph_runqueue_try_begin(&graph,queues,count,addresses[0],addresses[1],&context));
}

static void transfers(void)
{
    for(unsigned abort=0;abort<2;++abort) {
        reset();pair();OK(lock_graph_runqueue_transfer_begin(&graph,&set,&context,7));
        for(unsigned i=0;i<3;++i)
            CHECK(graph.held[1][i].state==LOCK_TRANSFER,"complete_transfer_set");
        OK(lock_graph_runqueue_transfer_finish(&graph,&set,&context,7,abort!=0));
        if(!abort) {context.task=3;context.lifecycle=30;}
        release(2);release(0);release(1);
        CHECK(!graph.count[1],"all_transferred_locks_released");++cases;
    }
    for(unsigned fault=0;fault<20;++fault) {
        reset();pair();OK(lock_graph_runqueue_transfer_begin(&graph,&set,&context,7));
        uint64_t sequence=7;lock_context_t wrong=context;lock_runqueue_handoff_t altered=set;
        if(fault==0)wrong.cpu++;
        if(fault==1)wrong.apic++;
        if(fault==2)wrong.task++;
        if(fault==3)wrong.lifecycle++;
        if(fault==4)sequence++;
        if(fault==5)sequence=0;
        if(fault==6)altered.incoming.task++;
        if(fault==7)altered.incoming.lifecycle++;
        if(fault==8)altered.outgoing.generation++;
        if(fault==9)altered.queue.generation++;
        if(fault==10)altered.incoming.address=altered.outgoing.address;
        if(fault==11)wrong.enabled=true;
        if(fault==12){wrong.irq=true;wrong.depth=1;wrong.interrupt=1;}
        if(fault==13)graph.held[1][1].state=LOCK_HELD;
        if(fault==14)graph.count[1]=2;
        if(fault==15)altered.queue.address=addresses[3];
        if(fault==16)graph.instances[graph.held[1][1].instance].owned=0;
        if(fault==17)altered.queue.slot++;
        if(fault==18)graph.instances[graph.held[1][2].instance].order_id++;
        if(fault==19)altered.queue.address=addresses[4];
        lock_held_t before[3];memcpy(before,graph.held[1],sizeof(before));
        CHECK(lock_graph_runqueue_transfer_finish(&graph,&altered,&wrong,sequence,false)==LOCK_BAD_TRANSFER,
              "invalid_transfer_rejected");
        CHECK(!memcmp(before,graph.held[1],sizeof(before)),"invalid_transfer_does_not_publish");++cases;
    }
    for(unsigned extra=3;extra<6;++extra) {
        reset();pair();acquire(extra,false);
        CHECK(lock_graph_runqueue_transfer_begin(&graph,&set,&context,7)==LOCK_BAD_TRANSFER,
              "extra_remote_coordination_registry_lock_rejected");++cases;
    }
    reset();acquire(1,false);acquire(0,false);acquire(3,false);set.queue=queues[1];
    CHECK(lock_graph_runqueue_transfer_begin(&graph,&set,&context,7)==LOCK_BAD_TRANSFER,
          "remote_queue_cannot_replace_local_queue");++cases;
    reset();acquire(1,false);acquire(2,false);
    CHECK(lock_graph_runqueue_transfer_begin(&graph,&set,&context,7)==LOCK_BAD_TRANSFER,
          "missing_task_lock_rejected");++cases;
    reset();pair();OK(lock_graph_runqueue_transfer_begin(&graph,&set,&context,7));
    OK(lock_graph_runqueue_transfer_finish(&graph,&set,&context,7,true));
    CHECK(lock_graph_runqueue_transfer_finish(&graph,&set,&context,7,true)==LOCK_BAD_TRANSFER,
          "double_finish_rejected");++cases;
}

static void selection(void)
{
    for(unsigned count=1;count<=2;++count) {
        reset();window(count);acquire(1,true);acquire(0,true);
        OK(lock_graph_runqueue_try_end(&graph,addresses[2],&context));
        if(count==2)release(3);
        OK(lock_graph_runqueue_transfer_begin(&graph,&set,&context,9));
        OK(lock_graph_runqueue_transfer_finish(&graph,&set,&context,9,true));
        release(2);release(0);release(1);++cases;
        reset();window(count);acquire(1,true);
        lock_attempt_t attempt;
        OK(lock_graph_begin(&graph,addresses[0],generations[0],classes[0],&context,0,true,&attempt));
        OK(lock_graph_acquired(&graph,attempt,&context,false,false,(lock_stamp_t){0},(lock_stamp_t){0}));
        release(1);OK(lock_graph_runqueue_try_end(&graph,addresses[2],&context));
        CHECK(graph.count[1]==count,"failed_pair_leaves_only_queues");
        if(count==2)release(3);
        release(2);++cases;
    }
    reset();acquire(2,false);
    OK(lock_graph_runqueue_try_begin(&graph,queues,1,addresses[0],addresses[0],&context));
    acquire(0,true);OK(lock_graph_runqueue_try_end(&graph,addresses[2],&context));
    release(0);release(2);++cases;
    for(unsigned fault=0;fault<12;++fault) {
        reset();acquire(2,false);unsigned count=1;uintptr_t first=addresses[0],second=addresses[1];
        if(fault==0)queues[0].slot++;
        if(fault==1)queues[0].generation++;
        if(fault==2)queues[0].address=addresses[3];
        if(fault==3){acquire(3,false);count=2;queues[1]=queues[0];}
        if(fault==4){acquire(3,false);count=2;lock_runqueue_identity_t swap=queues[0];queues[0]=queues[1];queues[1]=swap;}
        if(fault==5)count=0;
        if(fault==6)count=3;
        if(fault==7)first=addresses[4];
        if(fault==8)context.task++;
        if(fault==9)context.enabled=true;
        if(fault==10)acquire(4,false);
        if(fault==11){context.irq=true;context.depth=1;context.interrupt=1;}
        CHECK(lock_graph_runqueue_try_begin(&graph,queues,count,first,second,&context)==LOCK_BAD_TRANSFER,
              "selection_requires_exact_local_queue_set");
        CHECK(!graph.task_try[1].active,"invalid_window_not_published");++cases;
    }
    reset();acquire(3,false);
    CHECK(lock_graph_runqueue_try_begin(&graph,&queues[1],1,addresses[0],addresses[1],&context)==LOCK_BAD_TRANSFER,
          "selection_requires_exact_local_queue_set");++cases;
    reset();window(2);acquire(1,true);
    CHECK(lock_graph_runqueue_try_end(&graph,addresses[2],&context)==LOCK_BAD_TRANSFER,
          "partial_task_pair_not_published");++cases;
    reset();window(2);lock_attempt_t attempt;
    CHECK(lock_graph_begin(&graph,addresses[0],generations[0],classes[0],&context,0,false,&attempt)==LOCK_BAD_TRANSFER,
          "selection_never_waits_for_task_ticket");++cases;
    reset();window(2);uint32_t entry;
    CHECK(lock_graph_release_prepare(&graph,addresses[3],generations[3],&context,&entry)==LOCK_BAD_TRANSFER,
          "remote_queue_not_released_in_open_window");++cases;
    reset();window(1);acquire(0,true);
    CHECK(lock_graph_begin(&graph,addresses[1],generations[1],classes[1],&context,0,true,&attempt)==LOCK_INSTANCE_ORDER,
          "try_pair_still_uses_task_identity_order");++cases;
    reset();acquire(3,true);
    CHECK(lock_graph_begin(&graph,addresses[2],generations[2],classes[2],&context,0,true,&attempt)==LOCK_INSTANCE_ORDER,
          "try_queues_still_use_slot_order");++cases;
    reset();window(1);acquire(1,true);acquire(0,true);
    CHECK(lock_graph_runqueue_transfer_begin(&graph,&set,&context,1)==LOCK_BAD_TRANSFER,
          "open_window_cannot_transfer");++cases;
    reset();window(1);
    CHECK(lock_graph_task_try_end(&graph,addresses[2],&context)==LOCK_BAD_TRANSFER,
          "legacy_window_cannot_consume_per_cpu_window");++cases;
    reset();window(1);graph.task_try[1].queue_count=UINT32_MAX;
    CHECK(lock_graph_runqueue_try_end(&graph,addresses[2],&context)==LOCK_BAD_TRANSFER,
          "malformed_count_has_no_undefined_shift");++cases;
}

int main(void)
{
    transfers();selection();
    printf("PER_CPU_RUNQUEUE_GRAPH PASS cases=%u guest_boots=0\n",cases);
    return 0;
}
