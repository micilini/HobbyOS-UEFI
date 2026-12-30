/* Reuse the established real-thread architectural seams and actual PMM/heap.
 * CPU identity and IRQ state are emulated; bitmap and cache code are real C. */
#define main allocator_legacy_main
#include "per-cpu-allocator-host.c"
#undef main
#include <sys/mman.h>

static numa_plan_t plan;
static numa_node_t nodes[4];
static numa_range_t ranges[4];
static uint32_t identities[8];
static uint8_t distances[16];
static bool fail_metadata;
static void *mapping;
static unsigned geometry[4] = {2,0,3,1};
static bool apic(void *ctx,uint32_t slot,uint32_t *out)
{ (void)ctx; if (slot >= 8) return false; *out=17u+slot*257u; return true; }
static void *metadata(void *ctx,size_t bytes)
{ (void)ctx; REQUIRE(!ready && !held,"metadata-context"); return fail_metadata?NULL:malloc(bytes); }
static void release_metadata(void *ctx,void *p) { (void)ctx;free(p); }

static void topology(const char *name)
{
    prepare(64,65536); ready=false;
    mapping=mmap((void *)0x100000,64*PAGE_SIZE,PROT_READ|PROT_WRITE,
                 MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0);
    REQUIRE(mapping==(void *)0x100000,"physical-window");
    for (unsigned n=0;n<4;++n) {
        nodes[n]=(numa_node_t){.domain=17u+n*23u,.cpus=2,.managed_bytes=16*PAGE_SIZE};
        ranges[n]=(numa_range_t){(256+16*n)*PAGE_SIZE,(272+16*n)*PAGE_SIZE,geometry[n]};
        for(unsigned j=0;j<4;++j) distances[n*4+j]=n==j?10:40+j;
    }
    distances[1]=35;distances[2]=21;distances[3]=50;
    if (!strcmp(name,"distance-b")) { distances[1]=21;distances[2]=35; }
    if (!strcmp(name,"memoryless")) {
        ranges[1].node=1;nodes[0].managed_bytes=0;nodes[1].managed_bytes=32*PAGE_SIZE;
    }
    if (!strcmp(name,"unreachable")) distances[1]=distances[2]=distances[3]=255;
    for(unsigned i=0;i<8;++i) identities[i]=i%4;
    plan=(numa_plan_t){.source=NUMA_SRAT,.node_count=4,.range_count=4,.managed_bytes=64*PAGE_SIZE,
        .inputs={.cpus=8,.ceiling=ceiling,.cpu_apic=apic,.allocate=metadata,.release=release_metadata},
        .cpu_nodes=identities,.nodes=nodes,.ranges=ranges,.distances=distances};
    fail_metadata=!strcmp(name,"disabled");
    pmm_numa_prepare_boot(&plan);
    REQUIRE(fail_metadata ? g_numa_reason==NUMA_REASON_ALLOCATION && !g_numa_index.storage :
            g_numa_reason==NUMA_REASON_OK && g_numa_index.storage,"index-active");
    ready=true;
}
static unsigned origin(void *p)
{
    uint32_t node=99;
    REQUIRE(p && pmm_numa_origin((uintptr_t)p,&node),"origin-valid");
    unsigned frame=((uintptr_t)p/PAGE_SIZE)-256;
    REQUIRE(frame<64 && node==ranges[frame/16].node,"physical-provenance");
    return node;
}
static void roundtrip(void *p,unsigned value)
{
    origin(p);
    uint64_t *words=p;
    for(unsigned i=0;i<PAGE_SIZE/8;++i) words[i]=(uint64_t)value*0x100000001u+i;
    for(unsigned i=0;i<PAGE_SIZE/8;++i)
        REQUIRE(words[i]==(uint64_t)value*0x100000001u+i,"physical-data");
}
static void census(void)
{
    PmmNumaNode rows[4];PmmReachability global;
    if (!g_numa_index.storage) { REQUIRE(pmm_get_reachability(&global) && global.eligible_frames==64,"disabled-census");return; }
    REQUIRE(pmm_numa_census(rows,4,&global),"node-census");
    /* Independent address enumeration, after all concurrent producers join. */
    uint64_t free_count[4]={0},cached[4]={0},eligible[4]={0};
    for(unsigned f=256;f<320;++f) {
        unsigned n=ranges[(f-256)/16].node;
        ++eligible[n];free_count[n]+=!bitmap_get(&g_bitmap,f);
    }
    for(unsigned s=0;s<HOBBYOS_MAX_CPUS;++s)for(unsigned i=0;i<CACHE_WIDTH;++i) {
        uintptr_t key=entry_load(&g_frame_lanes[s].entries[i]);
        if((key&CACHE_TAG)==CACHE_RETIRED)++cached[origin((void *)(key&~(uintptr_t)CACHE_TAG))];
    }
    for(unsigned n=0;n<4;++n)
        REQUIRE(rows[n].eligible==eligible[n] && rows[n].global_free==free_count[n] &&
                rows[n].cached==cached[n] && rows[n].clients==eligible[n]-free_count[n]-cached[n],
                "node-cut-exact");
    REQUIRE(global.eligible_frames==64,"global-cut");
}
static void local_case(const char *name)
{
    void *pages[65]={0};unsigned count=0;
    unsigned expected=!strcmp(name,"distance-b")?1:2;
    if(!strcmp(name,"memoryless")) {
        REQUIRE(g_numa_index.order[0]==2,"skip-memoryless");
        pages[count++]=pmm_alloc_frame();REQUIRE(origin(pages[0])==2,"memoryless-distance");
        REQUIRE(!entry_count(&g_frame_lanes[0]),"remote-spares");
    } else {
        for(unsigned i=0;i<16;++i) {
            pages[count++]=pmm_alloc_frame();
            REQUIRE(origin(pages[i])==0,"local-first");roundtrip(pages[i],i+1);
            for(unsigned j=0;j<i;++j)REQUIRE(pages[i]!=pages[j],"unique-delivery");
        }
        pages[count]=pmm_alloc_frame();
        if(!strcmp(name,"unreachable")) {
            REQUIRE(!pages[count],"unreachable-refusal");
            uint64_t constrained=0;
            REQUIRE(pmm_alloc_constrained_frames(1,1,ceiling,&constrained),"global-unreachable-bypass");
            pmm_free_frame((void *)constrained);
        } else {
            REQUIRE(origin(pages[count])==expected,"directed-distance");
            for(unsigned i=0;i<CACHE_WIDTH;++i) {
                uintptr_t key=entry_load(&g_frame_lanes[0].entries[i]);
                REQUIRE(!key || origin((void *)(key&~(uintptr_t)CACHE_TAG))==0,"remote-spares");
            }
            roundtrip(pages[count],99);++count;
        }
        cpu=1;pmm_free_frame(pages[0]);cpu=0;
        pages[0]=pmm_alloc_frame();REQUIRE(origin(pages[0])==0,"local-recovery");
    }
    census();cpu=7;
    for(unsigned i=0;i<count;++i)pmm_free_frame(pages[i]);
}
static void pressure_case(void)
{
    cpu=4;void *peer=pmm_alloc_frame();REQUIRE(origin(peer)==0,"peer-local");
    REQUIRE(entry_count(&g_frame_lanes[4])==3,"peer-spares");cpu=0;
    void *pages[15];
    for(unsigned i=0;i<15;++i) {
        pages[i]=pmm_alloc_frame();REQUIRE(origin(pages[i])==0,"drain-before-remote");
        for(unsigned j=0;j<i;++j)REQUIRE(pages[i]!=pages[j] && pages[i]!=peer,"unique-delivery");
    }
    REQUIRE(!entry_count(&g_frame_lanes[4]),"peer-drained");
    void *remote=pmm_alloc_frame();REQUIRE(origin(remote)==2,"after-drain-distance");
    cpu=3;pmm_free_frame(remote);pmm_free_frame(peer);
    for(unsigned i=0;i<15;++i)pmm_free_frame(pages[i]);
}
static void constrained_case(void)
{
    cpu=3;uint64_t first=0,limit=272*PAGE_SIZE,unchanged=123;
    REQUIRE(pmm_alloc_constrained_frames(1,1,limit,&first) && first<limit && origin((void *)first)==2,
            "constrained-global");
    REQUIRE(!entry_load(&g_frame_lanes[3].entries[0]),"constrained-no-cache");
    REQUIRE(!pmm_test_alloc_range(1,1,first,first+PAGE_SIZE,&unchanged) && unchanged==123,"bounded-oom");
    PmmDmaRun run={0};uint64_t dma=0;
    REQUIRE(pmm_dma_acquire(&run,2,4,limit,&dma) && dma%16384==0 && dma+8192<=limit,"dma-limit");
    pmm_free_frame((void *)dma);REQUIRE(!pmm_is_frame_free(dma),"dma-ownership");
    pmm_dma_release(&run);pmm_free_frame((void *)first);
    void *p=pmm_alloc_contiguous_frames(3);REQUIRE(p && origin(p)==2,"contiguous-global");
    for(unsigned i=0;i<3;++i)pmm_free_frame((char *)p+i*PAGE_SIZE);
    pmm_free_frame((void *)(255*PAGE_SIZE));REQUIRE(g_pmm_hardening.reject_reserved,"reservation");
}
static void oom_case(void)
{
    void *pages[64];
    for(unsigned i=0;i<64;++i) {
        pages[i]=pmm_alloc_frame();REQUIRE(pages[i],"no-premature-oom");roundtrip(pages[i],i+1);
        for(unsigned j=0;j<i;++j)REQUIRE(pages[i]!=pages[j],"unique-delivery");
    }
    REQUIRE(!pmm_alloc_frame(),"true-oom");census();
    for(unsigned i=0;i<64;++i)pmm_free_frame(pages[i]);
}
static void *prefix_writer(void *unused)
{
    (void)unused;cpu=1;
    while(atomic_load(&stage)!=1)sched_yield();
    pmm_free_frame((void *)watch);
    watch=(uintptr_t)pmm_alloc_frame();REQUIRE(origin((void *)watch)==1,"prefix-writer-node");
    atomic_store(&stage,2);return NULL;
}
static void prefix_case(void)
{
    watch=(uintptr_t)pmm_alloc_frame();pthread_t writer;
    assert(!pthread_create(&writer,NULL,prefix_writer,NULL));pause_prefix=true;
    PmmNumaNode rows[4];PmmReachability all;
    REQUIRE(pmm_numa_census(rows,4,&all),"prefix-maintained");
    assert(!pthread_join(writer,NULL));
    REQUIRE(rows[0].clients==0 && rows[1].clients==1,"prefix-node-delta");
    census();pmm_free_frame((void *)watch);
}
static pthread_barrier_t barrier;
static void *exchange[4][4];
static atomic_uint owners[64],done_workers;
static void *traffic_worker(void *arg)
{
    unsigned slot=(uintptr_t)arg;cpu=slot;
    for(unsigned round=0;round<128;++round) {
        for(unsigned i=0;i<4;++i) {
            void *p=pmm_alloc_frame();REQUIRE(p,"concurrent-allocation");origin(p);
            unsigned frame=(uintptr_t)p/PAGE_SIZE-256;
            REQUIRE(atomic_fetch_add(&owners[frame],1)==0,"concurrent-unique");
            roundtrip(p,1+slot*4+i);exchange[slot][i]=p;
        }
        pthread_barrier_wait(&barrier);
        unsigned peer=(slot+1)%4;
        for(unsigned i=0;i<4;++i) {
            void *p=exchange[peer][i];
            REQUIRE(*(uint64_t *)p==(uint64_t)(1+peer*4+i)*0x100000001u,"cross-cpu-data");
            unsigned frame=(uintptr_t)p/PAGE_SIZE-256;
            REQUIRE(atomic_fetch_sub(&owners[frame],1)==1,"cross-cpu-owner");
            pmm_free_frame(p);
        }
        pthread_barrier_wait(&barrier);
    }
    atomic_fetch_add(&done_workers,1);return NULL;
}
static void concurrent_case(void)
{
    pthread_t threads[4];assert(!pthread_barrier_init(&barrier,NULL,4));
    for(unsigned i=0;i<4;++i)assert(!pthread_create(&threads[i],NULL,traffic_worker,(void *)(uintptr_t)i));
    cpu=7;unsigned cuts=0;
    do {
        PmmNumaNode rows[4];PmmReachability all;
        REQUIRE(pmm_numa_census(rows,4,&all),"concurrent-node-cut");++cuts;
    } while(atomic_load(&done_workers)!=4);
    for(unsigned i=0;i<4;++i)assert(!pthread_join(threads[i],NULL));
    assert(!pthread_barrier_destroy(&barrier));REQUIRE(cuts>0,"concurrent-observation");
    census();
}
static void index_case(void)
{
    ready=false;numa_alloc_t copy={0};
    REQUIRE(numa_alloc_build(&copy,&plan,1)==NUMA_REASON_BUDGET && !copy.storage,"index-budget");
    fail_metadata=true;
    REQUIRE(numa_alloc_build(&copy,&plan,NUMA_ALLOC_BYTES)==NUMA_REASON_ALLOCATION && !copy.storage,"metadata-failure");
    fail_metadata=false;
    ranges[1].first=ranges[0].first;
    REQUIRE(numa_alloc_build(&copy,&plan,NUMA_ALLOC_BYTES)==NUMA_REASON_INPUT && !copy.storage,"range-validation");
    ranges[1].first=272*PAGE_SIZE;
    REQUIRE(numa_alloc_build(&copy,&plan,NUMA_ALLOC_BYTES)==NUMA_REASON_OK,"index-build");
    REQUIRE(copy.order[0]==0 && copy.order[1]==2 && copy.order[2]==1,"prepared-order");
    REQUIRE(numa_alloc_origin(&copy,0)==NUMA_NODE_NONE && numa_alloc_cpu(&copy,8)==NUMA_NODE_NONE,"invalid-identity");
    free(copy.storage);ready=true;
}
static bool scale_apic(void *ctx,uint32_t slot,uint32_t *id)
{ (void)ctx;*id=slot*257u+17u;return slot<2048; }
static void scale_case(void)
{
    numa_range_t *spans=calloc(512,sizeof(*spans));
    numa_node_t *domains=calloc(512,sizeof(*domains));
    uint32_t *cpu_nodes=calloc(2048,sizeof(*cpu_nodes));
    REQUIRE(spans && domains && cpu_nodes,"scale-input");
    for(unsigned n=0;n<512;++n) {
        spans[n]=(numa_range_t){(256u+n)*PAGE_SIZE,(257u+n)*PAGE_SIZE,n};
        domains[n]=(numa_node_t){n*257u+17u,4,PAGE_SIZE};
    }
    for(unsigned s=0;s<2048;++s)cpu_nodes[s]=s%512;
    numa_plan_t large={.source=NUMA_SRAT,.node_count=512,.range_count=512,.managed_bytes=512*PAGE_SIZE,
        .inputs={.cpus=2048,.ceiling=768*PAGE_SIZE,.cpu_apic=scale_apic,.allocate=metadata,.release=release_metadata},
        .cpu_nodes=cpu_nodes,.nodes=domains,.ranges=spans};
    numa_alloc_t built={0};ready=false;
    REQUIRE(numa_alloc_build(&built,&large,NUMA_ALLOC_BYTES)==NUMA_REASON_OK && built.bytes<=NUMA_ALLOC_BYTES,"scale-index");
    for(unsigned s=0;s<2048;++s)REQUIRE(numa_alloc_cpu(&built,s)==s%512,"scale-cpus");
    for(unsigned n=0;n<512;++n) {
        REQUIRE(built.order[n*512]==n && numa_alloc_origin(&built,spans[n].first)==n,"scale-order-origin");
        unsigned at=1;
        for(unsigned next=0;next<512;++next)if(next!=n)
            REQUIRE(built.order[n*512+at++]==next,"scale-stable-tie");
    }
    free(built.storage);free(cpu_nodes);free(domains);free(spans);ready=true;
}
int main(int argc,char **argv)
{
    REQUIRE(argc==2,"usage");scenario=argv[1];topology(scenario);
    if(!strcmp(scenario,"index"))index_case();
    else if(!strcmp(scenario,"scale"))scale_case();
    else if(!strcmp(scenario,"cached")) { void *p=pmm_alloc_frame();census();pmm_free_frame(p); }
    else if(!strcmp(scenario,"pressure"))pressure_case();
    else if(!strcmp(scenario,"constrained"))constrained_case();
    else if(!strcmp(scenario,"oom"))oom_case();
    else if(!strcmp(scenario,"prefix"))prefix_case();
    else if(!strcmp(scenario,"concurrent"))concurrent_case();
    else if(!strcmp(scenario,"fallback") || !strcmp(scenario,"disabled")) {
        ready=false;void *a=pmm_alloc_frame();ready=true;cpu=CPU_SLOT_INVALID;void *b=pmm_alloc_frame();
        REQUIRE(a==(void *)0x100000 && b==(void *)0x101000,"global-fallback");
        REQUIRE(!entry_load(&g_frame_lanes[0].entries[0]),"fallback-no-cache");
        cpu=0;pmm_free_frame(a);pmm_free_frame(b);
    }
    else if(!strcmp(scenario,"migration")) {
        migrate=1;void *p=pmm_alloc_frame();REQUIRE(cpu==1 && origin(p)==1,"repin-node");pmm_free_frame(p);
    } else local_case(scenario);
    pmm_cache_drain();census();closed();
    REQUIRE(emulated==0x246 && !held,"irq-restoration");
    free(g_numa_index.storage);assert(!munmap(mapping,64*PAGE_SIZE));
    printf("PASS numa-allocation %s\n",scenario);return 0;
}
