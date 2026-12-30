#include "pmem.h"
#include "heap.h"
#include "physical_translation.h"
#include "../acpi/numa_topology.h"
#include "../core/clock.h"
#include "../core/semaphore.h"
#include "../smp/cpu_local.h"
#include "../apic/lapic.h"
#include "../drivers/timer.h"
#include "../drivers/serial.h"
#include "../libc/string.h"
#include "../libc/memory.h"
#include "../shell/commands/cmd_accounttest.h"
#include "../shell/commands/cmd_alloctest.h"
#include "../shell/commands/cmd_tasktest.h"
#include <stdarg.h>

/* A real, affinity-bound client exhausts one node, never a private replacement
 * bitmap. Other nodes remain available to ordinary kernel services. Global OOM
 * is covered by actual-C hosted tests; this guest also proves bounded-range OOM. */
static struct {
    const numa_plan_t *plan;
    void **pages;
    PmmNumaNode *rows;
    task_handle_t handles[2];
    semaphore_t done;
    uint64_t run, deadline, hash, capacity, count, released;
    unsigned busy, ready, go, abort, request_free, peer_done, peer_freed;
    unsigned sequence, local, remote, slots[2], apics[2], errors[2];
    bool recovered;
} test;
#define U64(x) ((unsigned long long)(x))

static bool emit(const char *kind,const char *format,...) __attribute__((format(printf,2,3)));
static bool emit(const char *kind,const char *format,...)
{
    char line[512];
    int prefix=ksnprintf(line,sizeof(line),"\n[NUMA_ALLOC][%s] schema=1 seq=%u run=%llu ",
                        kind,test.sequence,U64(test.run));
    if(prefix<0 || (size_t)prefix>=sizeof(line)) return false;
    va_list args;va_start(args,format);
    int n=kvsnprintf(line+prefix,sizeof(line)-(size_t)prefix,format,args);va_end(args);
    if(n<0 || (size_t)n>=sizeof(line)-(size_t)prefix) return false;
    size_t length=(size_t)prefix+(size_t)n;
    if(length+16u>=sizeof(line)) return false;
    uint32_t crc=tasktest_transport_crc32(line+1,(uint32_t)length-1u);
    for(size_t i=1;i<length;++i) test.hash=(test.hash^(uint8_t)line[i])*UINT64_C(1099511628211);
    test.hash=(test.hash^'\n')*UINT64_C(1099511628211);
    n=ksnprintf(line+length,sizeof(line)-length," crc=%08x\n",crc);
    if(n<0 || (size_t)n>=sizeof(line)-length) return false;
    serial_write_all(line);++test.sequence;return true;
}
static bool timely(void)
{ return !__atomic_load_n(&test.abort,__ATOMIC_ACQUIRE) && clock_monotonic_ns()<test.deadline; }
static bool wait_value(unsigned *value,unsigned target)
{
    while(__atomic_load_n(value,__ATOMIC_ACQUIRE)<target) {
        if(!timely())return false;
        timer_sleep(1);
    }
    return true;
}
static bool identity(unsigned role)
{
    irq_flags_t flags=irq_save();cpu_slot_t slot;
    uint32_t apic=lapic_get_id();
    bool ok=cpu_local_current_slot(&slot) && slot==test.slots[role] &&
        apic==cpu_local_apic_raw() && apic==g_cpus[slot].apic_id;
    irq_restore(flags);test.apics[role]=apic;return ok;
}
static bool data(uint64_t index,bool write)
{
    uint64_t physical=(uintptr_t)test.pages[index];void *pointer;
    if(!physical_pointer_range(physical,PAGE_SIZE,PHYSICAL_RAM,&pointer))return false;
    volatile uint64_t *words=pointer;
    uint64_t pattern=UINT64_C(0xc14ac14a00000000)^test.run^physical^(index<<32);
    for(unsigned i=0;i<PAGE_SIZE/8;++i) {
        if(write)words[i]=pattern^i;
        if(words[i]!=(pattern^i))return false;
    }
    return true;
}
static bool cut(unsigned stage,PmmReachability *global)
{
    if(!pmm_numa_census(test.rows,test.plan->node_count,global))return false;
    if(!emit("CUT","stage=%u eligible=%llu global=%llu cached=%llu clients=%llu",stage,
        U64(global->eligible_frames),U64(global->eligible_free_frames),U64(global->cached_frames),U64(global->client_frames)))return false;
    for(uint32_t n=0;n<test.plan->node_count;++n) {
        PmmNumaNode *r=&test.rows[n];
        if(!emit("NODE","stage=%u node=%u eligible=%llu global=%llu cached=%llu clients=%llu",stage,n,
            U64(r->eligible),U64(r->global_free),U64(r->cached),U64(r->clients)))return false;
    }
    return true;
}
static bool owned(void)
{
    for(uint64_t first=0;first<test.count;) {
        uint64_t length=1;uint32_t node;
        if(!pmm_numa_origin((uintptr_t)test.pages[first],&node))return false;
        while(first+length<test.count &&
              (uintptr_t)test.pages[first+length]==(uintptr_t)test.pages[first]+length*PAGE_SIZE) {
            uint32_t next;
            if(!pmm_numa_origin((uintptr_t)test.pages[first+length],&next) || next!=node)break;
            ++length;
        }
        if(!emit("OWNED","index=%llu first=%llu pages=%llu node=%u",U64(first),
            U64((uintptr_t)test.pages[first]),U64(length),node))return false;
        first+=length;
    }
    return true;
}
static unsigned preferred(void)
{
    unsigned best=NUMA_NODE_NONE;uint8_t distance=255;
    for(unsigned n=0;n<test.plan->node_count;++n) {
        uint8_t d;
        if(!numa_plan_distance(test.plan,test.local,n,&d))return NUMA_NODE_NONE;
        uint64_t available=test.rows[n].global_free+test.rows[n].cached+(n==test.remote);
        if(available && d<distance){best=n;distance=d;}
    }
    return best;
}
static void primary(void)
{
    PmmReachability global;unsigned error=1;
    if(!cut(0,&global))goto finish;
    uint64_t limit=physical_allocation_ceiling();if(limit>UINT64_C(0x100000000))limit=UINT64_C(0x100000000);
    PmmDmaRun dma={0};uint64_t dma_address=0;
    if(!pmm_dma_acquire(&dma,2,4,limit,&dma_address))goto finish;
    bool dma_ok=dma_address%16384u==0 && dma_address<limit && 8192u<=limit-dma_address;
    pmm_dma_release(&dma);
    if(!dma_ok || !emit("DMA","physical=%llu pages=2 alignment=4 limit=%llu",U64(dma_address),U64(limit)))goto finish;
    error=2;
    while(test.count<test.capacity && timely()) {
        if(!identity(0))goto finish;
        void *page=pmm_alloc_frame();if(!page)goto finish;
        test.pages[test.count++]=page;
        uint32_t node;if(!pmm_numa_origin((uintptr_t)page,&node) || !data(test.count-1,true))goto finish;
        if(node!=test.local){test.remote=node;break;}
    }
    error=3;
    if(test.count<2 || test.remote==NUMA_NODE_NONE || !timely() || !cut(1,&global) ||
        test.rows[test.local].global_free || test.rows[test.local].cached || preferred()!=test.remote)goto finish;
    for(uint64_t i=0;i<test.count;++i)if(!data(i,false) || !timely())goto finish;
    if(!owned())goto finish;
    uint64_t original=(uintptr_t)test.pages[0],unchanged=17;
    if(pmm_test_alloc_range(1,1,original,original+PAGE_SIZE,&unchanged) || unchanged!=17 ||
       !emit("BOUND","first=%llu pages=1 returned=0 unchanged=17",U64(original)))goto finish;
    error=4;
    __atomic_store_n(&test.request_free,1,__ATOMIC_RELEASE);
    if(!wait_value(&test.peer_done,1) || !test.peer_freed || test.errors[1])goto finish;
    test.pages[0]=pmm_alloc_frame();test.recovered=test.pages[0]!=NULL;
    uint32_t node;
    if(!test.recovered || (uintptr_t)test.pages[0]!=original ||
        !pmm_numa_origin((uintptr_t)test.pages[0],&node) || node!=test.local || !data(0,true))goto finish;
    if(!emit("RECOVERY","original=%llu recovered=%llu local=%u freed_slot=%u freed_apic=%u checked_words=%llu",U64(original),
        U64((uintptr_t)test.pages[0]),test.local,test.slots[1],test.apics[1],U64(test.count*(PAGE_SIZE/8))))goto finish;
    error=0;
finish:
    if(error)__atomic_store_n(&test.abort,1,__ATOMIC_RELEASE);
    /* Physical completion precedes release even after a test deadline. The
     * collector may refuse a hung guest; a timeout never permits double free. */
    while(!__atomic_load_n(&test.peer_done,__ATOMIC_ACQUIRE))timer_sleep(1);
    for(uint64_t i=0;i<test.count;++i) {
        if(i==0 && test.peer_freed && !test.recovered){++test.released;continue;}
        if(test.pages[i]){pmm_free_frame(test.pages[i]);++test.released;}
    }
    pmm_cache_drain();
    if(!error && (!cut(2,&global) || !pmm_validate_integrity() || test.released!=test.count))error=5;
    test.errors[0]=error;
}
static void worker(void *context)
{
    unsigned role=(uintptr_t)context;
    if(!identity(role))test.errors[role]=10;
    __atomic_add_fetch(&test.ready,1,__ATOMIC_RELEASE);
    if(!wait_value(&test.go,1) || test.errors[role]) {
        test.errors[role]=11;
        __atomic_store_n(&test.abort,1,__ATOMIC_RELEASE);
        if(role)__atomic_store_n(&test.peer_done,1,__ATOMIC_RELEASE);
    } else if(!role) primary();
    else {
        if(!wait_value(&test.request_free,1) || !identity(1) || !data(0,false))test.errors[1]=12;
        else {
            pmm_free_frame(test.pages[0]);
            __atomic_store_n(&test.peer_freed,1,__ATOMIC_RELEASE);
        }
        __atomic_store_n(&test.peer_done,1,__ATOMIC_RELEASE);
    }
    sem_signal(&test.done);
}

int numa_allocation_test(void)
{
    unsigned empty=0;
    if(!__atomic_compare_exchange_n(&test.busy,&empty,1,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return 1;
    const numa_plan_t *plan=numa_topology_view();PmmNumaInfo info=pmm_numa_info();
    if(!plan || plan->node_count<2 || info.reason || info.nodes!=plan->node_count)goto refused;
    test.plan=plan;test.slots[0]=test.slots[1]=CPU_SLOT_INVALID;
    for(unsigned s=0;s<plan->inputs.cpus;++s) {
        uint32_t apic,node;numa_node_t row;
        if(!numa_plan_cpu(plan,s,&apic,&node) || !numa_plan_node(plan,node,&row))goto refused;
        if(test.slots[0]==CPU_SLOT_INVALID && row.managed_bytes){test.slots[0]=s;test.local=node;}
        else if(test.slots[0]!=CPU_SLOT_INVALID && node!=test.local){test.slots[1]=s;break;}
    }
    if(test.slots[1]==CPU_SLOT_INVALID)goto refused;
    numa_node_t row;if(!numa_plan_node(plan,test.local,&row))goto refused;
    test.capacity=row.managed_bytes/PAGE_SIZE+1u;
    if(test.capacity>SIZE_MAX/sizeof(void *))goto refused;
    test.pages=kmalloc(test.capacity*sizeof(void *));test.rows=kmalloc(plan->node_count*sizeof(PmmNumaNode));
    if(!test.pages || !test.rows)goto refused;
    test.count=test.released=0;test.recovered=false;test.remote=NUMA_NODE_NONE;
    test.ready=test.go=test.abort=test.request_free=test.peer_done=test.peer_freed=0;
    test.errors[0]=test.errors[1]=test.sequence=0;
    test.run=clock_monotonic_ns();test.deadline=test.run+UINT64_C(120000000000);
    test.hash=UINT64_C(14695981039346656037);sem_init(&test.done,0);
    if(!emit("BEGIN","nodes=%u cpus=%u local=%u primary=%u peer=%u deadline_ns=120000000000",info.nodes,info.cpus,
        test.local,test.slots[0],test.slots[1]))goto refused;
    unsigned made=0;
    for(;made<2;++made) {
        cpu_topology_mask_t mask={0};mask.words[test.slots[made]/64]=UINT64_C(1)<<(test.slots[made]%64);
        task_create_options_t options={.name="numa-allocator",.task_class=TASK_CLASS_NORMAL,.flags=TASK_FLAG_SYSTEM,.affinity=&mask};
        if(!thread_create_ex_handle(worker,(void *)(uintptr_t)made,&options,&test.handles[made]))break;
    }
    bool ok=made==2 && wait_value(&test.ready,2);
    if(!ok)__atomic_store_n(&test.abort,1,__ATOMIC_RELEASE);
    __atomic_store_n(&test.go,1,__ATOMIC_RELEASE);
    for(unsigned i=0;i<made;++i)sem_wait(&test.done);
    accounttest_worker_quiescence_t q={0};
    if(made && (!accounttest_wait_workers_reaped(test.handles,made,30000,&q) || q.handles_gone!=made))return 1;
    ok=ok && !test.errors[0] && !test.errors[1] && test.count && test.released==test.count && test.recovered;
    for(unsigned i=0;i<made;++i)
        if(!emit("WORKER","role=%u slot=%u apic=%u task=%llu life=%llu error=%u",i,test.slots[i],test.apics[i],
            U64(test.handles[i].id),U64(test.handles[i].lifecycle_generation),test.errors[i]))ok=false;
    uint64_t hash=test.hash;unsigned records=test.sequence;
    if(!emit("END","records=%u hash=%llu held=%llu released=%llu remote=%u reaped=%u rc=%u",records,U64(hash),
        U64(test.count),U64(test.released),test.remote,q.handles_gone,ok?0u:1u))ok=false;
    kfree(test.rows);kfree(test.pages);test.rows=NULL;test.pages=NULL;
    __atomic_store_n(&test.busy,0,__ATOMIC_RELEASE);return ok?0:1;
refused:
    if(test.rows)kfree(test.rows);
    if(test.pages)kfree(test.pages);
    test.rows=NULL;test.pages=NULL;__atomic_store_n(&test.busy,0,__ATOMIC_RELEASE);return 1;
}
