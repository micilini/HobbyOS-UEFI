/* Compare the optimized absence check to an independent full interval scan.
 * Keys include unaligned addresses, wraparound probes and retired entries. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include SUBJECT

static lock_graph_t graph;
static lock_instance_t expected[LOCK_GRAPH_INSTANCES];
static uint64_t seed=0x48ad36d60ab917ULL;

static uint64_t random_word(void)
{
    seed^=seed<<13;
    seed^=seed>>7;
    seed^=seed<<17;
    return seed;
}

static unsigned add(uintptr_t a)
{
    uint64_t gen;
    assert(lock_graph_register(&graph,a,0,&gen)==LOCK_OK);
    unsigned slot=find_instance(&graph,a,false);
    assert(slot<LOCK_GRAPH_INSTANCES && graph.instances[slot].generation==gen);
    return slot;
}

static void compare_range(uintptr_t start,size_t length)
{
    memcpy(expected,graph.instances,sizeof(expected));
    lock_error_t want=LOCK_OK;
    uintptr_t failure=0;
    if (!length || length>UINTPTR_MAX-start) {
        want=LOCK_STALE;
        failure=start;
    } else {
        for (unsigned i=0;i<LOCK_GRAPH_INSTANCES;++i) {
            lock_instance_t *v=&expected[i];
            if (!v->retired && v->address>=start && v->address<start+length &&
                (v->pending || v->owned)) {
                want=LOCK_LIVE_INSTANCE;
                failure=v->address;
                break;
            }
        }
        if (want==LOCK_OK) for (unsigned i=0;i<LOCK_GRAPH_INSTANCES;++i)
            if (expected[i].address>=start && expected[i].address<start+length)
                expected[i].retired=true;
    }
    assert(lock_graph_retire_range(&graph,start,length)==want);
    assert(!memcmp(expected,graph.instances,sizeof(expected)));
    assert(graph.failure.error==want && graph.failure.address==failure && !graph.gate);
    memset(&graph.failure,0,sizeof(graph.failure));
}

int main(int argc,char **argv)
{
    assert(argc==2 && lock_graph_class(&graph,0)==LOCK_OK);
    const char *mode=argv[1];
    if (!strcmp(mode,"boundaries")) {
        assert(range_has_no_instances(&graph,17,17+688));
        assert(!range_has_no_instances(&graph,17,17+1025));
        for (unsigned i=0;i<8;++i) {
            uintptr_t a=0x20000+i;
            add(a); compare_range(a-1,1); compare_range(a,1);
            add(a); compare_range(a-8,9);
        }
        add(UINTPTR_MAX-1);compare_range(UINTPTR_MAX-8,8);
        compare_range(UINTPTR_MAX-2,4); compare_range(1,0);compare_range(0,16);
    } else if (!strcmp(mode,"collision")) {
        unsigned old=add(0x1230);
        unsigned live_slot=add(0x1237);
        assert(lock_graph_retire(&graph,0x1230,graph.instances[old].generation)==LOCK_OK);
        graph.instances[live_slot].pending=1;
        compare_range(0x1237,1);
        graph.instances[live_slot].pending=0;
        graph.instances[live_slot].owned=1;
        add(0x1200);compare_range(0x1200,56);
        graph.instances[live_slot].owned=0;compare_range(0x1237,1);
        add(0x1232);compare_range(0x1231,3);
    } else if (!strcmp(mode,"dense")) {
        for (unsigned i=0;i<280;++i) add(0x10000+8*i);
        add(0x10007);
        assert(!range_has_no_instances(&graph,0x10006,0x10007));
        compare_range(0x10007,1);
    } else {
        assert(!strcmp(mode,"random"));
        for (unsigned k=0;k<3000;++k) {
            uintptr_t a=UINT64_C(0xffffe00000000000)+(random_word()%0x70000);
            unsigned i=add(a);
            size_t len=(random_word()%1200)+1;
            uintptr_t begin=a-(random_word()%1500);
            graph.instances[i].pending=k%3==0;
            graph.instances[i].owned=k%3==1;
            compare_range(begin,len);
            graph.instances[i].pending=graph.instances[i].owned=0;
        }
    }
    puts("LOCK_RETIREMENT PASS");
}
