/* Exercise the real runqueue marker validator on the highest logical slot. */
#include "../kernel/src/core/lock_graph.h"
#include "../kernel/src/core/lock_classes.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static lock_graph_t graph;
static uint64_t generation[HOBBYOS_MAX_CPUS];
static lock_context_t context={.cpu=HOBBYOS_MAX_CPUS-1,.apic=0x12345,.task=9,.lifecycle=90};

static uintptr_t address(unsigned slot) { return 0x1000+32*(HOBBYOS_MAX_CPUS-slot); }
static void setup(unsigned n)
{
    memset(&graph,0,sizeof graph);
    assert(lock_graph_class(&graph,LOCK_CLASS_RUNQUEUE)==LOCK_OK);
    for (unsigned i=0;i<n;++i) {
        assert(lock_graph_register(&graph,address(i),LOCK_CLASS_RUNQUEUE,&generation[i])==LOCK_OK);
        assert(lock_graph_runqueue_identity(&graph,address(i),generation[i],i)==LOCK_OK);
    }
}
static lock_error_t acquire(unsigned i,bool attempt)
{
    lock_attempt_t token;
    lock_error_t e=lock_graph_begin(&graph,address(i),generation[i],LOCK_CLASS_RUNQUEUE,
                                    &context,0,attempt,&token);
    if (e) return e;
    return lock_graph_acquired(&graph,token,&context,true,false,(lock_stamp_t){0},(lock_stamp_t){0});
}
int main(void)
{
    const unsigned n=HOBBYOS_MAX_CPUS;
    setup(n);
    for (unsigned i=0;i<n;++i) assert(acquire(i,false)==LOCK_OK);
    assert(graph.count[context.cpu]==n && graph.marker_owner==context.cpu+1);
    for (unsigned i=n;i--;) {
        uint32_t entry;
        assert(lock_graph_release_prepare(&graph,address(i),generation[i],&context,&entry)==LOCK_OK);
        assert(entry==i);
        assert(lock_graph_release_sample(&graph,context.cpu,entry,(lock_stamp_t){0})==LOCK_OK);
        lock_graph_release_finish(&graph,context.cpu,entry);
    }
    assert(!graph.marker_owner && !graph.count[context.cpu]);
    setup(34);
    for (unsigned i=0;i<32;++i) assert(acquire(i,false)==LOCK_OK);
    assert(acquire(32,true)==LOCK_DEPTH_CAPACITY && !graph.marker_owner);
    setup(34);
    for (unsigned i=0;i<31;++i) assert(acquire(i,false)==LOCK_OK);
    assert(acquire(33,false)==LOCK_OK);
    assert(acquire(32,false)==LOCK_INSTANCE_ORDER);
    printf("RUNQUEUE marker=%u order=checked try=refused status=PASS\n",n);
    return 0;
}
