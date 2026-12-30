/* Concurrent lifetime and snapshots against the actual bounded graph C. */
#include "../kernel/src/core/lock_graph.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

static lock_graph_t graph;
static pthread_barrier_t boundary;
static uint64_t generation[4];
static unsigned held_mode;
static uint32_t completed;

static void barrier(void)
{
    int result=pthread_barrier_wait(&boundary);
    assert(result==0 || result==PTHREAD_BARRIER_SERIAL_THREAD);
}

static lock_context_t context(unsigned cpu)
{
    return (lock_context_t){.cpu=cpu,.apic=cpu+17,.task=cpu+1,.lifecycle=1};
}

static void *owner(void *unused)
{
    (void)unused;
    lock_context_t c=context(0);lock_attempt_t attempt;
    assert(lock_graph_begin(&graph,0x1000,generation[0],1,&c,1,false,&attempt)==LOCK_OK);
    if (held_mode)
        assert(lock_graph_acquired(&graph,attempt,&c,true,false,(lock_stamp_t){0},
                                   (lock_stamp_t){0})==LOCK_OK);
    barrier();barrier();
    /* A rejected retirement cannot remove the live owner's metadata. */
    assert(graph.count[0]==1 && graph.held[0][0].generation==generation[0]);
    assert(graph.held[0][0].state==(held_mode?LOCK_HELD:LOCK_ATTEMPT));
    return NULL;
}

static void *destroyer(void *unused)
{
    (void)unused;barrier();
    assert(lock_graph_retire(&graph,0x1000,generation[0])==LOCK_LIVE_INSTANCE);
    assert(graph.failure.error==LOCK_LIVE_INSTANCE && graph.failure.address==0x1000);
    barrier();return NULL;
}

static void *accountant(void *argument)
{
    unsigned cpu=(unsigned)(uintptr_t)argument;lock_context_t c=context(cpu);
    uintptr_t address=0x1000+cpu*32;
    for (unsigned n=0;n<1000;++n) {
        lock_attempt_t attempt;uint32_t entry;
        assert(lock_graph_begin(&graph,address,generation[cpu],1,&c,1,false,&attempt)==LOCK_OK);
        if (!n) { barrier();barrier(); }
        assert(lock_graph_acquired(&graph,attempt,&c,true,false,(lock_stamp_t){0},
                                   (lock_stamp_t){0})==LOCK_OK);
        if (!n) { barrier();barrier(); }
        assert(lock_graph_release_prepare(&graph,address,generation[cpu],&c,&entry)==LOCK_OK);
        assert(lock_graph_release_sample(&graph,cpu,entry,(lock_stamp_t){0})==LOCK_OK);
        lock_graph_release_finish(&graph,cpu,entry);
    }
    __atomic_add_fetch(&completed,1,__ATOMIC_RELEASE);return NULL;
}

int main(void)
{
    pthread_t first,second,workers[4];
    for (held_mode=0;held_mode<2;++held_mode) {
        memset(&graph,0,sizeof(graph));
        assert(lock_graph_class(&graph,1)==LOCK_OK);
        assert(lock_graph_register(&graph,0x1000,1,&generation[0])==LOCK_OK);
        assert(!pthread_barrier_init(&boundary,NULL,2));
        assert(!pthread_create(&first,NULL,owner,NULL));
        assert(!pthread_create(&second,NULL,destroyer,NULL));
        assert(!pthread_join(first,NULL) && !pthread_join(second,NULL));
        assert(!pthread_barrier_destroy(&boundary));
    }
    memset(&graph,0,sizeof(graph));assert(lock_graph_class(&graph,1)==LOCK_OK);
    assert(!pthread_barrier_init(&boundary,NULL,5));
    for (unsigned cpu=0;cpu<4;++cpu) {
        assert(lock_graph_register(&graph,0x1000+cpu*32,1,&generation[cpu])==LOCK_OK);
        assert(!pthread_create(&workers[cpu],NULL,accountant,(void *)(uintptr_t)cpu));
    }
    lock_statistics_t snapshot[LOCK_GRAPH_CLASSES];uint64_t sequence=0,previous=0,pending,owned;
    barrier();
    assert(lock_graph_snapshot(&graph,snapshot,LOCK_GRAPH_CLASSES,&sequence,&pending,&owned)==LOCK_OK);
    assert(pending==4 && !owned && snapshot[1].attempts==4 && !snapshot[1].acquired);
    barrier();barrier();
    assert(lock_graph_snapshot(&graph,snapshot,LOCK_GRAPH_CLASSES,&sequence,&pending,&owned)==LOCK_OK);
    assert(!pending && owned==4 && snapshot[1].acquired==4 && !snapshot[1].released);
    previous=sequence;barrier();
    do {
        assert(lock_graph_snapshot(&graph,snapshot,LOCK_GRAPH_CLASSES,&sequence,&pending,&owned)==LOCK_OK);
        assert(sequence>previous);previous=sequence;
        const lock_statistics_t *s=&snapshot[1];
        assert(s->attempts==s->acquired+s->try_failed+pending && s->acquired==s->released+owned);
        assert(s->pending==pending && s->owned==owned && s->wait_unavailable==s->acquired &&
               s->hold_unavailable==s->released);
    } while (__atomic_load_n(&completed,__ATOMIC_ACQUIRE)!=4);
    for (unsigned cpu=0;cpu<4;++cpu) assert(!pthread_join(workers[cpu],NULL));
    assert(!pthread_barrier_destroy(&boundary));
    assert(lock_graph_snapshot(&graph,snapshot,LOCK_GRAPH_CLASSES,&sequence,&pending,&owned)==LOCK_OK);
    assert(!pending && !owned && snapshot[1].acquired==4000 && snapshot[1].released==4000);
    puts("PASS concurrent lifetime: pending=REJECTED held=REJECTED snapshots=COHERENT acquisitions=4000");
    return 0;
}
