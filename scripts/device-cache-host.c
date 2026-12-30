/* Real interval, primitive and owned-service algorithms; privileged seams only. */
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include "../kernel/src/memory/cache_alias_history.h"
#include "../kernel/src/memory/mapping_core.h"
#include "../kernel/src/memory/physical_layout.h"
#include "../kernel/src/smp/cpu_request.h"

static unsigned checks, lines, fences;
static uint64_t address, expected_first;
static uint32_t expected_line;
static cpu_request_storage_t request;
static bool in_handler, present = true;
static uint32_t entered, released;
#define C(x) do { ++checks; assert(x); } while (0)
void cpu_cache_test_fence(bool completion)
{
    assert(present);
    assert(completion ? fences == 1 && lines > 0 : fences == 0 && lines == 0);
    if (in_handler) assert(request.publication[0] == (request.spec.generation << 2 | 2));
    ++fences;
}
void cpu_cache_test_line(uint64_t va, cpu_cache_method_t method)
{
    assert(present && fences == 1 && va == expected_first + (uint64_t)lines * expected_line);
    assert(method == CPU_CACHE_CLFLUSH || method == CPU_CACHE_CLFLUSHOPT);
    address = va; ++lines;
}
static void prepare(uint64_t first, uint32_t line)
{ expected_first=first; expected_line=line; lines=fences=0; address=0; }
static void history_cases(void)
{
    static cache_alias_history_t h, copy;
    cpu_cache_capability_t cap={64,CPU_CACHE_CLFLUSHOPT}, none={0};
    cache_alias_plan_t plan;
    C(cache_alias_plan(&h,0x1000,4096,&none,&plan) && plan.method==CACHE_PLAN_GLOBAL_BOOTSTRAP);
    for (unsigned missing=0; missing<4; ++missing)
        C(!cache_alias_seal(&h,missing!=0,missing!=1,missing!=2,missing!=3));
    C(cache_alias_mark(&h,0x2000,0x6000));
    C(cache_alias_seal(&h,true,true,true,true) && h.count==1);
    C(!cache_alias_seal(&h,true,true,true,true));
    C(cache_alias_plan(&h,0x100000,0x10000000,&none,&plan) && plan.method==CACHE_PLAN_NONE && !plan.bytes);
    C(cache_alias_plan(&h,0x3000,0x1000,&cap,&plan) && plan.method==CACHE_PLAN_RANGE && plan.lines==64);
    C(cache_alias_plan(&h,0x2000,0x4000,&cap,&plan) && plan.method==CACHE_PLAN_RANGE && plan.lines==256);
    C(cache_alias_plan(&h,0x2000,0x5000,&cap,&plan) && plan.method==CACHE_PLAN_GLOBAL_SIZE && plan.lines==320);
    C(cache_alias_plan(&h,0x2000,0x1000,&none,&plan) && plan.method==CACHE_PLAN_GLOBAL_CAPABILITY);
    bool retained;
    C(cache_alias_clean(&h,0x4000,0x2000,1,&retained) && !retained && h.count==2);
    C(h.extents[0].first==0x2000 && h.extents[0].end==0x4000 && h.extents[1].first==0x6000 && h.extents[1].end==0x8000);
    C(cache_alias_plan(&h,0x4000,0x2000,&cap,&plan) && !plan.bytes);
    C(cache_alias_mark(&h,0x3000,0x4000) && h.count==1);
    C(cache_alias_clean(&h,0,0x8000,2,&retained) && !h.count);
    C(cache_alias_mark(&h,PHYSICAL_ADDRESS_LIMIT-4096,4096));
    copy=h;
    C(!cache_alias_mark(&h,PHYSICAL_ADDRESS_LIMIT-4096,8192));
    C(!cache_alias_mark(&h,UINT64_MAX,1));
    C(!cache_alias_mark(&h,1,4096));
    C(!cache_alias_mark(&h,4096,0));
    C(!memcmp(&h,&copy,sizeof(h)));
    memset(&h,0,sizeof(h));
    for (unsigned i=0;i<CACHE_ALIAS_CAPACITY;++i) C(cache_alias_mark(&h,0x1000+(uint64_t)i*0x8000,0x3000));
    copy=h;
    C(!cache_alias_mark(&h,0x8000000,4096) && !memcmp(&h,&copy,sizeof(h)));
    C(cache_alias_clean(&h,0x2000,4096,3,&retained) && retained && h.count==CACHE_ALIAS_CAPACITY);
    C(h.extents[0].first==0x1000 && h.extents[0].end==0x4000);
    C(cache_alias_mark(&h,0x4000,0x5000) && h.count==CACHE_ALIAS_CAPACITY-1);
    /* A byte-per-page oracle has no interval union/split implementation. */
    memset(&h,0,sizeof(h)); h.sealed=true;
    bool dirty[128]={0}; uint32_t random=0x347a39u;
    for (unsigned run=0;run<10000;++run) {
        random=random*1664525u+1013904223u; unsigned a=random%128;
        random=random*1664525u+1013904223u; unsigned count=1+random%(128-a);
        random=random*1664525u+1013904223u; bool mark=(random&16)!=0;
        if (mark) C(cache_alias_mark(&h,(uint64_t)a*4096,(uint64_t)count*4096));
        else C(cache_alias_clean(&h,(uint64_t)a*4096,(uint64_t)count*4096,run+1,&retained) && !retained);
        for (unsigned i=a;i<a+count;++i) dirty[i]=mark;
        for (unsigned i=0;i<128;++i) {
            C(cache_alias_plan(&h,(uint64_t)i*4096,4096,&cap,&plan));
            C((plan.bytes==4096)==dirty[i]);
        }
        for (unsigned i=1;i<h.count;++i) C(h.extents[i-1].end<h.extents[i].first);
    }
    mapping_range_t r={0}, old=r;
    C(mapping_range_checked(0x1fff,2,&r) && r.first==0x1000 && r.pages==2 && r.offset==4095);
    C(mapping_range_checked(PHYSICAL_ADDRESS_LIMIT-1,1,&r) && r.pages==1);
    old=r; C(!mapping_range_checked(PHYSICAL_ADDRESS_LIMIT-1,2,&r) && !memcmp(&r,&old,sizeof(r)));
    C(mapping_range_checked(0x1001,1,&r) && r.pages==1 && r.offset==1);
}
static void primitive_cases(void)
{
    const uint64_t va=DEVICE_WINDOW_BASE;
    cpu_cache_capability_t opt=cpu_cache_decode(true,8u<<8,1u<<19,true,1u<<23);
    cpu_cache_capability_t plain=cpu_cache_decode(true,8u<<8,1u<<19,false,0);
    C(opt.method==CPU_CACHE_CLFLUSHOPT && opt.line_bytes==64 && plain.method==CPU_CACHE_CLFLUSH);
    C(cpu_cache_decode(false,8u<<8,1u<<19,true,1u<<23).method==CPU_CACHE_NO_LINES);
    C(cpu_cache_decode(true,8u<<8,0,true,1u<<23).method==CPU_CACHE_NO_LINES);
    C(cpu_cache_decode(true,0,1u<<19,true,1u<<23).method==CPU_CACHE_NO_LINES);
    C(cpu_cache_decode(true,3u<<8,1u<<19,true,1u<<23).method==CPU_CACHE_NO_LINES);
    for (unsigned method=CPU_CACHE_CLFLUSH;method<=CPU_CACHE_CLFLUSHOPT;++method) {
        cpu_cache_capability_t c={64,method};
        prepare(va,64); C(cpu_cache_execute(va,4096,&c,&c) && lines==64 && fences==2 && address==va+4096-64);
        prepare(va,64); C(cpu_cache_execute(va,16384,&c,&c) && lines==256 && fences==2);
        prepare(va,64); C(!cpu_cache_execute(va,20480,&c,&c) && !lines && !fences);
        prepare(UINT64_MAX-4095,64); C(cpu_cache_execute(UINT64_MAX-4095,4096,&c,&c) && address==UINT64_MAX-63);
        prepare(va,64); C(!cpu_cache_execute(va+1,4096,&c,&c) && !fences);
        C(!cpu_cache_execute(0x8000000,4096,&c,&c));
        C(!cpu_cache_execute(UINT64_MAX-4095,8192,&c,&c));
    }
    prepare(va,64); C(!cpu_cache_execute(va,4096,&opt,&plain) && !fences);
    C(cpu_cache_execute(va,4096,&plain,&opt) && lines==64 && fences==2);
}
static bool execute(void *context,const cpu_request_spec_t *spec,cpu_request_sample_t *sample)
{
    (void)sample;
    if (context) {
        __atomic_store_n(&entered,1,__ATOMIC_RELEASE);
        while (!__atomic_load_n(&released,__ATOMIC_ACQUIRE)) sched_yield();
    }
    in_handler=true;
    cpu_cache_capability_t c={64,CPU_CACHE_CLFLUSHOPT};
    bool ok=cpu_cache_execute(spec->interval.first,spec->interval.pages*4096,&c,&c);
    in_handler=false;
    return ok;
}
static void *late(void *unused)
{
    (void)unused;
    assert(cpu_request_handle(&request,0,37,execute,(void *)1));
    return NULL;
}
static void service_cases(void)
{
    cpu_request_spec_t spec={.root=0x12000,.targets=1,.apic={37},.operation=CPU_REQUEST_CACHE_RANGE};
    C(tlb_interval_normalize(DEVICE_WINDOW_BASE,4096,&spec.interval));
    C(cpu_request_admit(&request));
    cpu_request_spec_t bad=spec;bad.root++;
    C(cpu_request_publish(&request,&bad)==CPU_REQUEST_INVALID);
    bad=spec;bad.operation=99;C(cpu_request_publish(&request,&bad)==CPU_REQUEST_INVALID);
    bad=spec;C(tlb_interval_normalize(0x80000,4096,&bad.interval));
    C(cpu_request_publish(&request,&bad)==CPU_REQUEST_INVALID);
    C(cpu_request_publish(&request,&spec)==CPU_REQUEST_OK);
    prepare(DEVICE_WINDOW_BASE,64);
    uint64_t current_generation=request.spec.generation;
    __atomic_store_n(&request.publication[0],((current_generation-1)<<2)|1,__ATOMIC_RELEASE);
    C(!cpu_request_handle(&request,0,37,execute,NULL));
    C(!lines && !fences && request.spec.generation==current_generation);
    __atomic_store_n(&request.publication[0],(current_generation<<2)|1,__ATOMIC_RELEASE);
    C(cpu_request_handle(&request,0,38,execute,NULL));
    C(!lines && !fences);
    cpu_request_result_t result={0};cpu_request_collect(&request,&result);
    C(result.failed==1 && !result.acknowledged);
    C(!cpu_request_retire(&request,false) && request.quarantined);
    C(cpu_request_admit(&request) && cpu_request_publish(&request,&spec)==CPU_REQUEST_QUARANTINED);
    memset(&request,0,sizeof(request));
    C(cpu_request_admit(&request) && cpu_request_publish(&request,&spec)==CPU_REQUEST_OK);
    prepare(DEVICE_WINDOW_BASE,64);pthread_t worker;
    C(!pthread_create(&worker,NULL,late,NULL));
    while (!__atomic_load_n(&entered,__ATOMIC_ACQUIRE)) sched_yield();
    cpu_request_spec_t frozen=request.spec;
    C(!cpu_request_retire(&request,false) && request.quarantined && !request.active);
    C(!memcmp(&frozen,&request.spec,sizeof(frozen)) && present);
    __atomic_store_n(&released,1,__ATOMIC_RELEASE);
    C(!pthread_join(worker,NULL));
    cpu_request_collect(&request,&result);
    C(result.acknowledged==1 && !result.failed && lines==64 && fences==2 && present);
    C(cpu_request_admit(&request) && cpu_request_publish(&request,&spec)==CPU_REQUEST_QUARANTINED);
    C(!cpu_request_handle(&request,0,37,execute,NULL));
    C(!memcmp(&frozen,&request.spec,sizeof(frozen)));
}
int main(void)
{
    history_cases();primitive_cases();service_cases();
    printf("DEVICE_CACHE_HOST checks=%u status=PASS privileged_operations=SUBSTITUTED\n",checks);
    return 0;
}
