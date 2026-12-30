/* Actual RCU and queued locks. Host CPU/IF, clock, scheduling and warning
 * transport only. Each process starts with zeroed permanent storage. */
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include "../kernel/src/smp/cpu_local.h"
#ifndef RCU_SOURCE
#define RCU_SOURCE "../kernel/src/core/rcu.c"
#endif
#include RCU_SOURCE

#define CHECK(cond,why) do { if (!(cond)) { fprintf(stderr,"REJECT %s\n",why); exit(19); } } while (0)
static _Thread_local uint32_t cpu;
static uint32_t local_pins[HOBBYOS_MAX_CPUS];
#define pins local_pins[cpu]
static _Thread_local bool require_pin, enabled=true, in_irq, bad, blocked, dispatcher, waiter;
static atomic_uint delayed, done, entered, permit, calls, count_warn;
static uint64_t fake_time=1;
static smp_mask_t warned_mask;
static rcu_head_t nodes[RCU_QUEUE_LIMIT+2];

void kpanic(const char *s) { fprintf(stderr,"unexpected panic %s\n",s); abort(); }
irq_flags_t irq_save(void) { bool f=enabled; enabled=false; return f; }
void irq_restore(irq_flags_t f) { enabled=!!f; }
bool irq_is_enabled(void) { return enabled; }
void preempt_disable(void) { ++pins; }
void preempt_enable(void) { CHECK(pins,"pin-underflow"); --pins; }
void preempt_enable_no_resched(void) { preempt_enable(); }
uint32_t preempt_count(void) { return pins; }
bool cpu_local_current_slot(cpu_slot_t *slot) { *slot=cpu; return !bad; }
bool rcu_local_identity(uint32_t *slot,uint32_t *apic,bool *irq)
{
    CHECK(!enabled,"identify-before-mask");
    CHECK(!require_pin || pins,"identify-before-pin");
    *slot=cpu; *apic=511+cpu*3; *irq=in_irq;
    return !bad;
}
bool rcu_task_context(bool allow)
{
    return !bad && !in_irq && !blocked && (allow || !dispatcher);
}
uint64_t rcu_time(void) { return fake_time; }
void rcu_delay(void)
{
    CHECK(!pins && enabled && !dispatcher,"wait-held");
    if (waiter) ++delayed;
    sched_yield();
}
void rcu_notify(void) { CHECK(!pins && enabled,"notify-held"); }
void rcu_warn(uint64_t generation,uint64_t age,const smp_mask_t *missing)
{
    CHECK(generation==announced && age>=RCU_STALL_NS && enabled && !pins,"warning-context");
    warned_mask=*missing;
    ++count_warn;
}
static void init(unsigned n)
{
    static uint32_t apics[HOBBYOS_MAX_CPUS];
    CHECK(!rcu_read_lock() && !pins && enabled && !rcu_read_unlock(),"early");
    CHECK(!rcu_start(apics,2) && !rcu_start(apics,HOBBYOS_MAX_CPUS+1),"bad-boot");
    for (unsigned i=0;i<n;i++) apics[i]=511+i*3;
    CHECK(rcu_start(apics,n) && !rcu_start(apics,n),"boot");
}
static void tick(void)
{
    irq_flags_t flags=irq_save();
    rcu_quiescent();
    irq_restore(flags);
}
static void ack_all(unsigned n)
{
    unsigned old=cpu;
    for (cpu=0;cpu<n;cpu++) tick();
    cpu=old;
}
static rcu_work_t pass(void)
{
    dispatcher=true;
    rcu_work_t w=rcu_dispatch();
    dispatcher=false;
    return w;
}
static void complete(rcu_head_t *h)
{
    CHECK(enabled && dispatcher && !pins && !in_irq && h->state==RCU_RUNNING,"callback-context");
    CHECK(h->target<=completed,"early-reuse");
    CHECK(call_rcu(h,complete)==RCU_BUSY,"resubmit-running");
    CHECK(synchronize_rcu()==RCU_CONTEXT && rcu_barrier()==RCU_CONTEXT,"self-wait");
    ++calls;
}
static void nesting(void)
{
    init(1);
    bad=true; CHECK(!rcu_read_lock() && !pins && enabled,"unbound"); bad=false;
    pins=UINT32_MAX; CHECK(!rcu_read_lock() && pins==UINT32_MAX,"pin-overflow"); pins=0;
    readers[0].depth=UINT32_MAX;
    CHECK(!rcu_read_lock() && !pins && enabled,"depth-overflow"); readers[0].depth=0;
    CHECK(rcu_barrier()==RCU_OK && requested==0,"empty-barrier");
    blocked=true; CHECK(synchronize_rcu()==RCU_CONTEXT,"idle"); blocked=false;
    CHECK(call_rcu(nodes,complete)==RCU_OK,"enqueue");
    require_pin=true;
    CHECK(rcu_read_lock() && enabled && pins==1,"outer");
    require_pin=false;
    CHECK(rcu_read_lock() && rcu_read_unlock() && pins==1,"nested");
    CHECK(synchronize_rcu()==RCU_CONTEXT && rcu_barrier()==RCU_CONTEXT,"reader-wait");
    enabled=false; in_irq=true;
    CHECK(!rcu_read_unlock() && pins==1,"irq-steals-task");
    CHECK(rcu_read_lock() && pins==2 && !enabled,"irq-enter");
    CHECK(rcu_read_unlock() && pins==1 && !enabled,"irq-exit");
    in_irq=false;
    CHECK(rcu_read_unlock() && !pins && !enabled && !rcu_read_unlock(),"if-clear");
    CHECK(synchronize_rcu()==RCU_CONTEXT && !enabled,"if-wait");
    enabled=true;
    CHECK(pass()==RCU_DELAY && !calls,"first-pass"); tick();
    CHECK(pass()==RCU_PARK && calls==1 && readers[0].interrupt_sections==1,"up-progress");
}
static void stalled(unsigned n)
{
    init(n);
    smp_mask_t expected={0}; smp_add(&expected,n-1);
    CHECK(call_rcu(nodes,complete)==RCU_OK,"queue");
    cpu=n-1; tick(); CHECK(rcu_read_lock(),"reader");
    cpu=0; CHECK(pass()==RCU_DELAY && !calls,"old-reader");
    ack_all(n-1);
    cpu=n-1; in_irq=true;enabled=false;
    CHECK(rcu_read_lock(),"irq-read"); tick(); CHECK(rcu_read_unlock(),"irq-drop");
    in_irq=false;enabled=true;cpu=0;
    fake_time+=RCU_STALL_NS;
    pass();
    CHECK(!calls && !completed,"missing-cpu");
    CHECK(count_warn==1 && smp_equal(&warned_mask,&expected),"stall-id");
    ++fake_time;pass();CHECK(count_warn==1 && !calls,"rate-limit");
    cpu=n-1;CHECK(rcu_read_unlock(),"drop");CHECK(rcu_read_lock(),"next");
    cpu=0;pass();CHECK(calls==1 && completed==1,"per-cpu-progress");
    CHECK(call_rcu(nodes,complete)==RCU_OK,"node-reuse");
    pass();ack_all(n-1);pass();
    CHECK(completed==1 && calls==1,"stale-ack");
    cpu=n-1;CHECK(rcu_read_unlock(),"release-new");cpu=0;
    pass();CHECK(calls==2,"second");
}
static void pressure(void)
{
    init(2);
    rcu_reservation_t r,old;
    CHECK(rcu_reserve(nodes,complete,&r)==RCU_OK,"reserve");
    old=r;
    CHECK(rcu_cancel(&r)==RCU_OK && rcu_reserve(nodes,complete,&r)==RCU_OK &&
        rcu_publish(&old)==RCU_INVALID,"stale-reservation");
    cpu=1;CHECK(rcu_publish(&r)==RCU_OK && nodes->slot==0,"migration");cpu=0;
    CHECK(call_rcu(nodes,complete)==RCU_BUSY,"duplicate");
    for (unsigned i=1;i<RCU_QUEUE_LIMIT;i++) CHECK(call_rcu(nodes+i,complete)==RCU_OK,"admit");
    CHECK(call_rcu(nodes+RCU_QUEUE_LIMIT,complete)==RCU_FULL,"full-refusal");
    CHECK(!nodes[RCU_QUEUE_LIMIT].state && !calls,"keep-owner");
    pass();ack_all(2);
    CHECK(pass()==RCU_MORE && calls==RCU_DISPATCH_BUDGET,"budget");
    while (pass()!=RCU_PARK) {}
    CHECK(calls==RCU_QUEUE_LIMIT && !queues[0].queued && queues[0].submitted==queues[0].completed,"drain");
    queues[0].leases=UINT64_MAX;CHECK(call_rcu(nodes,complete)==RCU_OVERFLOW,"lease-limit");
    cpu=1;announced=completed=requested=UINT64_MAX-1;
    CHECK(rcu_reserve(nodes,complete,&r)==RCU_OK && synchronize_rcu()==RCU_OVERFLOW &&
        call_rcu(nodes+1,complete)==RCU_OVERFLOW && rcu_publish(&r)==RCU_OK,"gp-limit-credit");
    pass();ack_all(2);pass();
    CHECK(completed==UINT64_MAX && synchronize_rcu()==RCU_OVERFLOW && rcu_barrier()==RCU_OK,"last-gp");
}
static void *wait_barrier(void *arg)
{
    cpu=2;waiter=true;
    CHECK((arg?synchronize_rcu():rcu_barrier())==RCU_OK,"wait-success");
    done=1;
    return NULL;
}
static void hold(rcu_head_t *node)
{
    complete(node);
    entered=1;
    while (!permit) sched_yield();
    CHECK(call_rcu(nodes+2,complete)==RCU_OK,"nested-submit");
}
static void *dispatch_pass(void *arg)
{
    (void)arg;cpu=1;pass();return NULL;
}
static void barrier_case(void)
{
    init(3);
    CHECK(call_rcu(nodes,hold)==RCU_OK,"first");
    cpu=1; CHECK(call_rcu(nodes+1,complete)==RCU_OK,"other-queue");
    pass();ack_all(3);cpu=0;
    pthread_t worker,observer;
    CHECK(!pthread_create(&worker,NULL,dispatch_pass,NULL),"worker");
    while (!entered) sched_yield();
    CHECK(!pthread_create(&observer,NULL,wait_barrier,NULL),"observer");
    while (!delayed && !done) sched_yield();
    CHECK(!done,"barrier-running");
    permit=1;
    pthread_join(worker,NULL);pthread_join(observer,NULL);
    CHECK(done && calls==2 && nodes[2].target==2 && nodes[2].state==RCU_QUEUED,"finite-prefix");
    delayed=done=0;
    pass();CHECK(!nodes[2].next && calls==2,"next-period");
    CHECK(!pthread_create(&observer,NULL,wait_barrier,nodes),"sync");
    while (!delayed && !done) sched_yield();
    CHECK(!done,"sync-waits");
    ack_all(3);pass();CHECK(!done && calls==3,"overlap");
    ack_all(3);pass();pthread_join(observer,NULL);
    CHECK(done && completed==3,"sync");
}
static void alternating(void)
{
    init(2);
    CHECK(call_rcu(nodes,complete)==RCU_OK && rcu_read_lock(),"old");
    cpu=1;pass();CHECK(rcu_read_lock(),"overlap");
    cpu=0;CHECK(rcu_read_unlock() && rcu_read_lock(),"rotate");
    cpu=1;CHECK(rcu_read_unlock(),"rotate-other");
    pass();CHECK(calls==1,"no-global-gap");
    cpu=0;CHECK(rcu_read_unlock(),"drop");
}
#ifdef TEST_REGISTRY
#include "rcu-registry-host.c"
#endif
int main(int argc,char **argv)
{
    CHECK(argc==2,"arguments");
    if (!strcmp(argv[1],"nesting")) nesting();
    else if (!strcmp(argv[1],"stall")) stalled(32);
    else if (!strcmp(argv[1],"wide")) stalled(HOBBYOS_MAX_CPUS);
    else if (!strcmp(argv[1],"pressure")) pressure();
    else if (!strcmp(argv[1],"barrier")) barrier_case();
    else if (!strcmp(argv[1],"alternating")) alternating();
#ifdef TEST_REGISTRY
    else if (registry_case(argv[1])) {}
#endif
    else return 2;
    printf("RCU PASS %s\n",argv[1]);
}
