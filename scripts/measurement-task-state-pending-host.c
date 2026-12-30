/* Actual source-tree graph counters: task-state publication across a cut.
 * Hosted mutexes and a monotonic clock stand in for physical ownership/time.
 * This proves counter semantics and a capacity bound, not physical latency. */
#include GRAPH_HEADER
#include CLASSES_HEADER
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

enum { PUBLISHERS = 23, DEPTH_EXPECTED = 32 };
static lock_graph_t graph;
static lock_statistics_t inner[LOCK_GRAPH_CLASSES], outer[LOCK_GRAPH_CLASSES];
static uint64_t generation[PUBLISHERS], waits[PUBLISHERS];
static pthread_mutex_t physical[PUBLISHERS];
static pthread_barrier_t stamped, copied;

static void barrier(pthread_barrier_t *b)
{
    int rc = pthread_barrier_wait(b);
    assert(rc == 0 || rc == PTHREAD_BARRIER_SERIAL_THREAD);
}

static lock_stamp_t now(unsigned cpu)
{
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (lock_stamp_t){.collection=2, .source=4, .epoch=4, .valid=true,
        .cpu=cpu, .ns=(uint64_t)t.tv_sec*1000000000u+t.tv_nsec};
}

static void *publish(void *arg)
{
    unsigned i = (uintptr_t)arg;
    uintptr_t address = 0x1000u + 32u*i;
    lock_context_t context = {.cpu=i, .apic=i, .task=i+1, .lifecycle=1};
    lock_attempt_t token;
    uint32_t entry;
    assert(lock_graph_begin(&graph,address,generation[i],LOCK_CLASS_TASK_STATE,
                            &context,0,false,&token)==LOCK_OK);
    lock_stamp_t before=now(i);
    assert(!pthread_mutex_lock(&physical[i]));
    lock_stamp_t after=now(i);
    waits[i]=after.ns-before.ns;
    barrier(&stamped);
    barrier(&copied);
    assert(lock_graph_acquired(&graph,token,&context,true,false,before,after)==LOCK_OK);
    assert(lock_graph_release_prepare(&graph,address,generation[i],&context,&entry)==LOCK_OK);
    assert(lock_graph_release_sample(&graph,i,entry,(lock_stamp_t){0})==LOCK_OK);
    assert(!pthread_mutex_unlock(&physical[i]));
    lock_graph_release_finish(&graph,i,entry);
    return NULL;
}

static void depth_bound(void)
{
    memset(&graph,0,sizeof(graph));
    assert(LOCK_GRAPH_DEPTH==DEPTH_EXPECTED);
    assert(lock_graph_class(&graph,LOCK_CLASS_TASK_STATE)==LOCK_OK);
    lock_context_t context = {.cpu=0, .task=1, .lifecycle=1};
    for (unsigned i=0;i<=LOCK_GRAPH_DEPTH;i++) {
        uint64_t gen;
        uintptr_t address=0x10000u+32u*i;
        assert(lock_graph_register(&graph,address,LOCK_CLASS_TASK_STATE,&gen)==LOCK_OK);
        assert(lock_graph_task_identity(&graph,address,gen,100u+i,1)==LOCK_OK);
        lock_attempt_t token;
        lock_error_t result=lock_graph_begin(&graph,address,gen,LOCK_CLASS_TASK_STATE,
                                             &context,0,false,&token);
        if (i==LOCK_GRAPH_DEPTH) {
            assert(result==LOCK_DEPTH_CAPACITY);
        } else {
            assert(result==LOCK_OK);
            assert(lock_graph_acquired(&graph,token,&context,true,false,
                                       (lock_stamp_t){0},(lock_stamp_t){0})==LOCK_OK);
        }
    }
    puts("PASS task-state depth bound: entry 33 refused");
}

int main(void)
{
    pthread_t threads[PUBLISHERS];
    uint64_t sequence,pending,owned,total=0;
    assert(!pthread_barrier_init(&stamped,NULL,PUBLISHERS+1));
    assert(!pthread_barrier_init(&copied,NULL,PUBLISHERS+1));
    assert(lock_graph_class(&graph,LOCK_CLASS_TASK_STATE)==LOCK_OK);
    for (unsigned i=0;i<PUBLISHERS;i++) {
        uintptr_t address=0x1000u+32u*i;
        assert(!pthread_mutex_init(&physical[i],NULL));
        assert(lock_graph_register(&graph,address,LOCK_CLASS_TASK_STATE,&generation[i])==LOCK_OK);
        assert(lock_graph_task_identity(&graph,address,generation[i],100u+i,1)==LOCK_OK);
    }
    for (unsigned i=0;i<PUBLISHERS;i++)
        assert(!pthread_create(&threads[i],NULL,publish,(void *)(uintptr_t)i));
    barrier(&stamped);
    assert(lock_graph_snapshot(&graph,inner,LOCK_GRAPH_CLASSES,&sequence,&pending,&owned)==LOCK_OK);
    assert(pending==PUBLISHERS && !owned);
    barrier(&copied);
    for (unsigned i=0;i<PUBLISHERS;i++) {
        assert(!pthread_join(threads[i],NULL)); total+=waits[i];
        assert(!pthread_mutex_destroy(&physical[i]));
    }
    assert(lock_graph_snapshot(&graph,outer,LOCK_GRAPH_CLASSES,&sequence,&pending,&owned)==LOCK_OK);
    const lock_statistics_t *a=&inner[LOCK_CLASS_TASK_STATE],*b=&outer[LOCK_CLASS_TASK_STATE];
    assert(!pending && !owned && a->pending==PUBLISHERS && !a->acquired && !a->wait_valid);
    assert(b->acquired==PUBLISHERS && b->released==PUBLISHERS && b->wait_valid==PUBLISHERS);
    assert(b->wait_total==total && !b->wait_invalid && !b->wait_unavailable);
    assert(!b->hold_valid && !b->hold_invalid && b->hold_unavailable==PUBLISHERS);
    assert(!pthread_barrier_destroy(&stamped) && !pthread_barrier_destroy(&copied));
    printf("PASS task-state pending publishers=%u wait_ns=%llu hold_valid=0\n",
           PUBLISHERS,(unsigned long long)total);
    depth_bound();
    return 0;
}
