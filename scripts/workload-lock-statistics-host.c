/* Actual graph counters across independent collection generations. */
#include "../kernel/src/core/lock_graph.h"
#include "../kernel/src/core/lock_classes.h"
#include <assert.h>
#include <stdio.h>

static lock_graph_t graph;
static lock_statistics_t rows[LOCK_GRAPH_CLASSES];
static uint64_t instance;
static lock_context_t context = {.cpu=0, .apic=0, .task=1, .lifecycle=1};

static lock_stamp_t stamp(uint64_t collection, uint64_t ns)
{
    return (lock_stamp_t){.collection=collection, .ns=ns, .epoch=4, .source=4,
                          .cpu=0, .valid=true};
}

static void operation(uint64_t collection, uint64_t begin, uint64_t wait, uint64_t hold)
{
    lock_attempt_t token;
    uint32_t entry;
    assert(lock_graph_begin(&graph,0x1000,instance,LOCK_CLASS_SCHEDULER,
                             &context,0,false,&token)==LOCK_OK);
    assert(lock_graph_acquired(&graph,token,&context,true,true,
                               stamp(collection,begin),stamp(collection,begin+wait))==LOCK_OK);
    assert(lock_graph_release_prepare(&graph,0x1000,instance,&context,&entry)==LOCK_OK);
    assert(lock_graph_release_sample(&graph,0,entry,stamp(collection,begin+wait+hold))==LOCK_OK);
    lock_graph_release_finish(&graph,0,entry);
}

static lock_statistics_t snapshot(void)
{
    uint64_t seq,pending,owned;
    assert(lock_graph_snapshot(&graph,rows,LOCK_GRAPH_CLASSES,&seq,&pending,&owned)==LOCK_OK);
    assert(seq && !pending && !owned);
    return rows[LOCK_CLASS_SCHEDULER];
}

int main(void)
{
    assert(lock_graph_class(&graph,LOCK_CLASS_SCHEDULER)==LOCK_OK);
    assert(lock_graph_register(&graph,0x1000,LOCK_CLASS_SCHEDULER,&instance)==LOCK_OK);
    operation(2,100,30,50);
    operation(2,200,40,20);
    lock_statistics_t first=snapshot();
    assert(first.acquired==2 && first.released==2 && first.contended==2);
    assert(first.wait_valid==2 && first.hold_valid==2 && first.wait_total==70 && first.hold_total==70);
    assert(first.collection==2 && first.recent_wait_max==40 && first.recent_hold_max==50);
    operation(4,300,5,7);
    lock_statistics_t last=snapshot();
    assert(last.acquired==3 && last.released==3 && last.contended==3);
    assert(last.wait_valid==3 && last.hold_valid==3 && last.wait_total==75 && last.hold_total==77);
    assert(last.collection==4 && last.recent_wait_max==5 && last.recent_hold_max==7);
    assert(last.wait_max==40 && last.hold_max==50);
    assert(!last.wait_invalid && !last.wait_unavailable && !last.hold_invalid && !last.hold_unavailable);
    puts("PASS actual lock graph collection totals, local maxima, lifetime maxima and continuous counts");
    return 0;
}
