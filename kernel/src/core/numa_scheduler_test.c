#include "numa_scheduler_test.h"
#include "scheduler.h"
#include "scheduler_balance_test.h"
#include "semaphore.h"
#include "clock.h"
#include "preempt.h"
#include "../acpi/numa_topology.h"
#include "../memory/kernel_stack.h"
#include "../apic/lapic.h"
#include "../smp/cpu_local.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../libc/string.h"
#include "../libc/memory.h"
#include "../shell/commands/cmd_accounttest.h"
#include <stdarg.h>

#define R(x) __atomic_load_n(&(x),__ATOMIC_ACQUIRE)
#define W(x,v) __atomic_store_n(&(x),(v),__ATOMIC_RELEASE)
#define U(x) ((unsigned long long)(x))
enum { TRIALS=11 };
typedef struct {
    task_handle_t task;
    uint64_t physical,bytes,hint_life,sequence;
    uint32_t slot,apic,initial,node;
} sample_t;
typedef struct {
    task_handle_t handle;
    uint32_t slot,entered,release,done;
} holder_t;
static struct {
    uint32_t busy,error,seq,trial,phase,started,done,peer[2],node[2],tier;
    uint32_t expected,mask,disabled,missing,busy_local;
    uint64_t run,deadline,hash;
    task_handle_t controller,subject;
    sample_t first,last;
    holder_t holders[2];
    semaphore_t gate,complete;
} test;

static void fail(uint32_t code)
{ uint32_t zero=0;__atomic_compare_exchange_n(&test.error,&zero,code,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE); }
static bool active(void)
{
    if(R(test.error))return false;
    if(clock_monotonic_ns()<test.deadline)return true;
    fail(1);return false;
}
static bool wait_word(const uint32_t *word,uint32_t value)
{
    while(__atomic_load_n(word,__ATOMIC_ACQUIRE)!=value && active())timer_sleep(1);
    return __atomic_load_n(word,__ATOMIC_ACQUIRE)==value;
}
static bool emit(const char *kind,const char *fmt,...) __attribute__((format(printf,2,3)));
static bool emit(const char *kind,const char *fmt,...)
{
    char line[768];
    int n=ksnprintf(line,sizeof(line),"\n[NUMA_SCHED][%s] schema=1 seq=%u run=%llu ",kind,test.seq,U(test.run));
    if(n<0 || (size_t)n>=sizeof(line))return false;
    va_list ap;va_start(ap,fmt);int k=kvsnprintf(line+n,sizeof(line)-(size_t)n,fmt,ap);va_end(ap);
    if(k<0 || (size_t)k>=sizeof(line)-(size_t)n)return false;
    n+=k;
    uint32_t crc=UINT32_MAX;
    for(int i=1;i<n;++i){crc^=(uint8_t)line[i];for(unsigned b=0;b<8;++b)crc=(crc>>1)^(0xedb88320u&-(crc&1u));}
    int end=ksnprintf(line+n,sizeof(line)-(size_t)n," crc=%08x\n",~crc);
    if(end<0 || (size_t)end>=sizeof(line)-(size_t)n)return false;
    for(int i=1;i<n;++i){test.hash^=(uint8_t)line[i];test.hash*=UINT64_C(1099511628211);}
    test.hash^='\n';test.hash*=UINT64_C(1099511628211);
    ++test.seq;serial_write_all(line);return true;
}
static bool observe(sample_t *out)
{
    irq_flags_t f=irq_save();task_t *t=get_current_task();scheduler_preempt_sample_t p;
    bool ok=t && scheduler_preempt_sample(&p) && p.slot<g_cpu_count && p.apic==lapic_get_id() &&
        t->on_cpu && t->current_cpu_slot==p.slot && t->id==p.task && t->lifecycle_generation==p.lifecycle &&
        p.sequence && !t->test_cpu_plus_one && t->affinity.restricted && t->affinity.allowed.words[0]==test.mask;
    sample_t s={0};
    if(ok){s=(sample_t){.task={p.task,p.lifecycle},.slot=p.slot,.apic=p.apic,.sequence=p.sequence,
        .initial=t->test_numa_initial_slot,.node=t->memory_node,.hint_life=t->memory_node_lifecycle,
        .bytes=t->kernel_stack_bytes};
        ok=kernel_stack_physical((uint64_t)(uintptr_t)t->stack_base,s.bytes,&s.physical);}
    irq_restore(f);if(ok)*out=s;else fail(2);return ok;
}
static void holder(void *arg)
{
    holder_t *h=arg;preempt_disable();
    cpu_slot_t slot=CPU_SLOT_INVALID;
    if(!cpu_local_current_slot(&slot) || slot!=h->slot)fail(3);
    W(h->entered,1);
    while(!R(h->release) && active())spin_cpu_relax();
    preempt_enable();W(h->done,1);
}
static void subject(void *unused)
{
    (void)unused;observe(&test.first);W(test.started,1);
    if(test.phase){sem_wait(&test.gate);observe(&test.last);}
    W(test.done,1);
}
static bool create_task(void (*fn)(void *),void *arg,uint32_t mask,uint32_t node,
                        bool disabled,bool missing,task_handle_t *handle)
{
    cpu_topology_mask_t affinity={.words={mask}};
    task_create_options_t options={.name="numa-scheduler",.task_class=TASK_CLASS_NORMAL,
        .flags=TASK_FLAG_SYSTEM,.affinity=&affinity,.test_stack_node_plus_one=node,
        .test_numa_disable=disabled,.test_numa_no_hint=missing};
    return thread_create_ex_handle(fn,arg,&options,handle);
}
static bool reap(task_handle_t *handles,unsigned count)
{
    accounttest_worker_quiescence_t q={0};
    return !count || (accounttest_wait_workers_reaped(handles,count,30000,&q) && q.handles_gone==count);
}
static bool prepare_holders(void)
{
    for(unsigned i=0;i<2;++i){holder_t *h=&test.holders[i];*h=(holder_t){.slot=test.peer[i]};
        if(!create_task(holder,h,1u<<h->slot,0,false,false,&h->handle) || !wait_word(&h->entered,1))return false;}
    return true;
}
static bool close_holders(void)
{
    task_handle_t handles[2];unsigned n=0;
    for(unsigned i=0;i<2;++i)W(test.holders[i].release,1);
    for(unsigned i=0;i<2;++i)if(test.holders[i].handle.id){
        if(!wait_word(&test.holders[i].done,1))return false;
        handles[n++]=test.holders[i].handle;}
    return reap(handles,n);
}
static bool parked(void)
{
    task_snapshot_t s;
    while(active()){
        if(scheduler_snapshot_task_by_handle(test.subject,&s) && s.state==TASK_BLOCKED && !s.on_cpu && s.wait_active)return true;
        timer_sleep(1);
    }
    return false;
}
static bool offers(void)
{
    while(active()){
        bool a=scheduler_load_offer(test.peer[0]),b=scheduler_load_offer(test.peer[1]);
        if(a && (test.busy_local ? !b : b))return true;
        spin_cpu_relax();
    }
    return false;
}
static bool output_trial(unsigned requested)
{
    sample_t *a=&test.first,*b=test.phase?&test.last:&test.first;
    balance_wake_t *wake=&g_balance_trace.wake[1];
    uint32_t target=test.phase?wake->target:a->initial;
    bool ok=a->task.id==test.subject.id && a->task.lifecycle_generation==test.subject.lifecycle_generation &&
        b->task.id==a->task.id && b->task.lifecycle_generation==a->task.lifecycle_generation &&
        target==test.expected && b->slot==test.expected && b->physical==a->physical && b->node==a->node &&
        (test.missing ? a->node==NUMA_NODE_NONE && !a->hint_life : a->node==requested && a->hint_life==a->task.lifecycle_generation);
    if(test.phase)ok=ok && a->slot==0 && wake->owner.id==a->task.id &&
        wake->owner.lifecycle_generation==a->task.lifecycle_generation && wake->offered &&
        wake->published==target && wake->deliveries==1 && wake->cell && wake->consumed==wake->cell;
    if(!ok)fail(4);
    return emit("TRIAL","trial=%u phase=%u task=%llu life=%llu physical=%llu bytes=%llu node=%u hint_life=%llu initial=%u target=%u first=%u first_apic=%u slot=%u apic=%u sequence=%llu mask=%u disabled=%u missing=%u busy=%u requested=%u expected=%u published=%u delivered=%u wait=%llu cell=%llu consumed=%llu last=%u waker=%u offered=%u rc=%u",
        test.trial,test.phase,U(a->task.id),U(a->task.lifecycle_generation),U(a->physical),U(a->bytes),a->node,U(a->hint_life),a->initial,target,
        a->slot,a->apic,b->slot,b->apic,U(b->sequence),test.mask,test.disabled,test.missing,test.busy_local,requested,test.expected,
        test.phase?wake->published:0,test.phase?wake->deliveries:0,U(test.phase?wake->wait:0),
        U(test.phase?wake->cell:0),U(test.phase?wake->consumed:0),test.phase?wake->last:0,
        test.phase?wake->waker:0,test.phase?wake->offered:0,ok?0:1);
}
static void controller(void *unused)
{
    (void)unused;
    for(unsigned trial=0;trial<TRIALS && active();++trial){
        test.trial=trial;test.phase=trial>=5;test.disabled=trial==2 || trial==7;
        test.missing=trial==3 || trial==8;test.busy_local=trial==9;
        bool second=trial!=0 && trial!=5;
        unsigned node=test.node[second];
        test.expected=test.peer[second && !test.disabled && !test.missing && !test.busy_local && trial!=4 && trial!=10];
        test.mask=(1u<<test.peer[0])|(1u<<test.peer[1]);
        if(trial==4 || trial==10)test.mask=1u<<test.peer[0];
        if(test.phase)test.mask|=1u;
        test.started=test.done=0;test.first=(sample_t){0};test.last=(sample_t){0};
        test.subject=TASK_HANDLE_INVALID;sem_init(&test.gate,0);
        if(!prepare_holders()){fail(5);break;}
        if(!create_task(subject,NULL,test.mask,node+1,test.disabled,test.missing,&test.subject)){fail(6);break;}
        if(!test.phase){
            for(unsigned i=0;i<2;++i)if(test.holders[i].slot==test.expected)W(test.holders[i].release,1);
            if(!wait_word(&test.done,1)){fail(7);break;}
        }else{
            if(!wait_word(&test.started,1) || !parked()){fail(8);break;}
            for(unsigned i=0;i<2;++i)if(!test.busy_local || i==0)W(test.holders[i].release,1);
            if(!offers()){fail(9);break;}
            memset(&g_balance_trace.wake[1],0,sizeof(g_balance_trace.wake[1]));
            scheduler_load_watch(2,test.subject);
            /* Keep the waker occupied through the physical resume. Sleeping
             * here would offer CPU 0 to idle pull after the remote enqueue,
             * changing the controlled load before the subject observes it. */
            preempt_disable();
            bool signaled=sem_signal(&test.gate);
            while(signaled && !R(test.done) && active())spin_cpu_relax();
            bool resumed=R(test.done);
            preempt_enable();
            if(!signaled || !resumed){fail(10);break;}
            scheduler_load_watch(0,TASK_HANDLE_INVALID);
        }
        if(!output_trial(node) || !close_holders() || !reap(&test.subject,1)){fail(11);break;}
        if(!emit("REAP","trial=%u tasks=3 complete=1",trial)){fail(12);break;}
    }
    /* Failure still releases every pin and wait before returning. Context is
     * permanent and stays owned until all created handles are gone. */
    for(unsigned i=0;i<2;++i)W(test.holders[i].release,1);
    (void)sem_signal(&test.gate);scheduler_load_watch(0,TASK_HANDLE_INVALID);
    (void)sem_signal(&test.complete);
}
int scheduler_numa_test_run(void)
{
    uint32_t zero=0;
    if(!__atomic_compare_exchange_n(&test.busy,&zero,1,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return 1;
    const numa_plan_t *plan=numa_topology_view();
    test.error=test.seq=0;test.run=clock_monotonic_ns();test.deadline=test.run+UINT64_C(120000000000);
    test.hash=UINT64_C(14695981039346656037);test.controller=test.subject=TASK_HANDLE_INVALID;
    test.holders[0]=(holder_t){0};test.holders[1]=(holder_t){0};sem_init(&test.complete,0);sem_init(&test.gate,0);
    bool found=false;
    if(plan && plan->source==NUMA_SRAT && plan->node_count>1 && g_cpu_count<=32)
        for(unsigned a=1;a<g_cpu_count && !found;++a)for(unsigned b=a+1;b<g_cpu_count && !found;++b){
            uint32_t aa,an,ba,bn,tier;
            if(numa_plan_cpu(plan,a,&aa,&an) && numa_plan_cpu(plan,b,&ba,&bn) && an!=bn &&
                scheduler_numa_test_equivalent(0,a,b,&tier) && tier<CPU_TOPOLOGY_DOMAIN_COUNT){
                test.peer[0]=a;test.peer[1]=b;test.node[0]=an;test.node[1]=bn;test.tier=tier;found=true;}}
    if(!found){W(test.busy,0);return 1;}
    if(!emit("BEGIN","cpus=%u nodes=%u anchor=0 a=%u b=%u node_a=%u node_b=%u tier=%u trials=%u deadline_ns=120000000000",
        g_cpu_count,plan->node_count,test.peer[0],test.peer[1],test.node[0],test.node[1],test.tier,TRIALS) ||
        !create_task(controller,NULL,1,0,false,false,&test.controller)){W(test.busy,0);return 1;}
    sem_wait(&test.complete);
    task_handle_t handles[4];unsigned count=0;
    handles[count++]=test.controller;
    if(test.subject.id)handles[count++]=test.subject;
    for(unsigned i=0;i<2;++i)if(test.holders[i].handle.id)handles[count++]=test.holders[i].handle;
    if(!reap(handles,count))return 1;
    uint64_t hash=test.hash;uint32_t records=test.seq;
    bool ok=!R(test.error) && emit("END","records=%u hash=%llu trials=%u reaped=34 error=%u rc=0",records,U(hash),TRIALS,R(test.error));
    if(!ok)(void)emit("ERROR","code=%u trial=%u",R(test.error),test.trial);
    W(test.busy,0);return ok?0:1;
}
