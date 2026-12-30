/* Reproduce lock_graph publication on either side of the measurement cut.
 * Threads substitute logical CPUs and a monotonic hosted clock supplies
 * endpoints. This is a counter contract test, without guest timing credit. */
#include "../kernel/src/core/lock_graph.h"
#include "../kernel/src/core/lock_classes.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>

#ifdef WORKLOAD_HISTORICAL_SCHEDULER
enum { WRITERS = 1 };
#else
enum { WRITERS = 4 };
#endif
static lock_graph_t graph;
static lock_statistics_t inside[LOCK_GRAPH_CLASSES], outside[LOCK_GRAPH_CLASSES];
static pthread_barrier_t stamped, captured;
static uint64_t durations[WRITERS], generations[WRITERS];

static uintptr_t address(unsigned i) { return 0x1000u+32u*i; }
static unsigned class_id(unsigned i)
{
#ifdef WORKLOAD_HISTORICAL_SCHEDULER
    (void)i;
    return LOCK_CLASS_SCHEDULER;
#else
    return i ? LOCK_CLASS_RUNQUEUE : LOCK_CLASS_SCHEDULER;
#endif
}
static void rendezvous(pthread_barrier_t *b)
{
    int rc=pthread_barrier_wait(b);
    assert(rc==0 || rc==PTHREAD_BARRIER_SERIAL_THREAD);
}
static lock_stamp_t stamp(unsigned cpu)
{
    struct timespec now;
    assert(!clock_gettime(CLOCK_MONOTONIC,&now));
    return (lock_stamp_t){.collection=2,.source=4,.epoch=4,.valid=true,.cpu=cpu,
        .ns=(uint64_t)now.tv_sec*1000000000u+now.tv_nsec};
}
static void *publisher(void *arg)
{
    unsigned i=(uintptr_t)arg;
    lock_context_t c={.cpu=i,.apic=i,.task=i+1,.lifecycle=1};
    lock_attempt_t token;
    uint32_t entry;
    assert(lock_graph_begin(&graph,address(i),generations[i],class_id(i),&c,0,false,&token)==LOCK_OK);
    lock_stamp_t a=stamp(i),b=stamp(i);
    durations[i]=b.ns-a.ns;
    /* The spinlock caller evaluates both arguments before entering the
     * graph. No writer holds the graph gate in this interval. */
    rendezvous(&stamped);
    rendezvous(&captured);
    assert(lock_graph_acquired(&graph,token,&c,true,false,a,b)==LOCK_OK);
    assert(lock_graph_release_prepare(&graph,address(i),generations[i],&c,&entry)==LOCK_OK);
    assert(lock_graph_release_sample(&graph,i,entry,(lock_stamp_t){0})==LOCK_OK);
    lock_graph_release_finish(&graph,i,entry);
    return NULL;
}
int main(void)
{
    pthread_t threads[WRITERS];
    uint64_t seq,pending,owned;
    assert(!pthread_barrier_init(&stamped,NULL,WRITERS+1));
    assert(!pthread_barrier_init(&captured,NULL,WRITERS+1));
#ifndef WORKLOAD_HISTORICAL_SCHEDULER
    assert(lock_graph_class(&graph,LOCK_CLASS_RUNQUEUE)==LOCK_OK);
#endif
    assert(lock_graph_class(&graph,LOCK_CLASS_SCHEDULER)==LOCK_OK);
    for(unsigned i=0;i<WRITERS;i++){
        assert(lock_graph_register(&graph,address(i),class_id(i),&generations[i])==LOCK_OK);
#ifndef WORKLOAD_HISTORICAL_SCHEDULER
        if(i)assert(lock_graph_runqueue_identity(&graph,address(i),generations[i],i)==LOCK_OK);
#endif
    }
    for(unsigned i=0;i<WRITERS;i++)assert(!pthread_create(&threads[i],NULL,publisher,(void *)(uintptr_t)i));
    rendezvous(&stamped);
    assert(lock_graph_snapshot(&graph,inside,LOCK_GRAPH_CLASSES,&seq,&pending,&owned)==LOCK_OK);
    assert(pending==WRITERS && !owned);
    rendezvous(&captured);
    for(unsigned i=0;i<WRITERS;i++)assert(!pthread_join(threads[i],NULL));
    assert(lock_graph_snapshot(&graph,outside,LOCK_GRAPH_CLASSES,&seq,&pending,&owned)==LOCK_OK);
    assert(!pending && !owned);
    for(unsigned i=0;i<(WRITERS>1 ? 2u : 1u);i++){
        lock_statistics_t *a=&inside[class_id(i)],*b=&outside[class_id(i)];
        unsigned n=i ? WRITERS-1 : 1;
        uint64_t total=0;
        for(unsigned j=i;j<i+n;j++)total+=durations[j];
        assert(a->pending==n && !a->acquired && !a->wait_total && !a->wait_valid);
        assert(b->acquired==n && b->released==n && b->wait_valid==n && b->wait_total==total);
        assert(!b->hold_valid && b->hold_unavailable==n && !b->wait_invalid && !b->hold_invalid);
    }
    assert(!pthread_barrier_destroy(&stamped) && !pthread_barrier_destroy(&captured));
    puts("PASS concurrent pending acquisitions, publication after snapshot, disabled releases");
}
