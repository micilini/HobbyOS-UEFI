/* Production registry/accounting algorithms and ticket lock. Only CPU identity,
 * IF/preemption and scheduling boundaries are hosted. No full scheduler claim. */
#include "rcu-host-runtime.h"
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef TASK_REGISTRY_IMPLEMENTATION
#define TASK_REGISTRY_IMPLEMENTATION "../kernel/src/core/task_registry.c"
#endif
#include TASK_REGISTRY_IMPLEMENTATION
#include "../kernel/src/core/scheduler_accounting.h"
#include "../kernel/src/core/task_state.h"

static _Thread_local uint32_t host_slot, host_preempt;
static _Thread_local bool host_if = true;
static uint64_t cases;
void kpanic(const char *message) { fprintf(stderr,"%s\n",message); abort(); }

irq_flags_t irq_save(void) { irq_flags_t old=host_if; host_if=false; return old; }
void irq_restore(irq_flags_t flags) { host_if=flags!=0; }
bool irq_is_enabled(void) { return host_if; }
void preempt_disable(void) { assert(host_preempt!=UINT32_MAX); ++host_preempt; }
void preempt_enable(void) { assert(host_preempt); --host_preempt; }
void preempt_enable_no_resched(void) { preempt_enable(); }
uint32_t preempt_count(void) { return host_preempt; }
bool cpu_local_current_slot(cpu_slot_t *slot) { *slot=host_slot; return true; }

static task_registry_guard_t host_registry_enter(void)
{
    task_registry_guard_t guard;
    assert(task_registry_enter(&guard)==TASK_REGISTRY_OK);
    assert(!host_if && host_preempt==1);
    return guard;
}

static void leave(task_registry_guard_t *guard)
{
    assert(task_registry_leave(guard)==TASK_REGISTRY_OK);
    assert(host_if && !host_preempt && !guard->active);
}

static void prepare(task_t *task)
{
    memset(task,0,sizeof(*task));
    list_init(&task->registry_list);
    strcpy(task->name,"registry-worker");
    task_registry_guard_t guard=host_registry_enter();
    assert(task_registry_identify(&guard,task)==TASK_REGISTRY_OK);
    assert(task_state_init(task)==TASK_STATE_OK);
    assert(task_registry_publish(&guard,task)==TASK_REGISTRY_OK);
    leave(&guard);
}

static void registry_cases(void)
{
    assert(task_registry_init() && rcu_host_boot(5)); assert(!task_registry_init());
    task_t task;
    prepare(&task); ++cases;
    task_handle_t old={task.id,task.lifecycle_generation};
    task_registry_reference_t first={0}, second={0}, untouched={0};
    assert(task_registry_get(old,&first)==TASK_REGISTRY_OK);
    assert(task_registry_get_id(task.id,&second)==TASK_REGISTRY_OK);
    assert(first.task==&task && second.task==&task);
    assert(task_registry_get((task_handle_t){task.id,task.lifecycle_generation+1},
                             &untouched)==TASK_REGISTRY_STALE);
    assert(!memcmp(&untouched,&(task_registry_reference_t){0},sizeof(untouched)));
    task_registry_guard_t guard=host_registry_enter();
    assert(task_registry_claim(&guard,&task)==TASK_REGISTRY_REFERENCED);
    assert(task.registry_registered && !task.reap_claimed);
    leave(&guard);
    assert(task_registry_put(&first)==TASK_REGISTRY_OK);
    assert(task_registry_put(&first)==TASK_REGISTRY_INVALID);
    guard=host_registry_enter();
    assert(task_registry_claim(&guard,&task)==TASK_REGISTRY_REFERENCED);
    leave(&guard);
    assert(task_registry_put(&second)==TASK_REGISTRY_OK);
    guard=host_registry_enter();
    assert(task.registry_ref_acquires==2 && task.registry_ref_releases==2);
    assert(task_registry_claim(&guard,&task)==TASK_REGISTRY_OK);
    assert(task_state_destroy(&task)==TASK_STATE_OK);
    assert(task.reap_claimed && !task.registry_registered);
    assert(task_registry_publish(&guard,&task)==TASK_REGISTRY_INVALID);
    leave(&guard);
    assert(task_registry_get(old,&first)==TASK_REGISTRY_NOT_FOUND);
    prepare(&task); ++cases; /* Exact address reuse, different identity. */
    assert(task.id!=old.id && task.lifecycle_generation!=old.lifecycle_generation);
    assert(task_registry_get(old,&first)==TASK_REGISTRY_NOT_FOUND);
    task_identity_snapshot_t identity;
    assert(task_registry_identity(task.id,&identity)==TASK_REGISTRY_OK);
    assert(identity.handle.id==task.id && !strcmp(identity.name,"registry-worker"));
    assert(task_registry_rename(task.id,"renamed")==TASK_REGISTRY_OK);
    assert(task_registry_identity(task.id,&identity)==TASK_REGISTRY_OK);
    assert(!strcmp(identity.name,"renamed"));
    guard=host_registry_enter();
    task.reap_claimed=1; /* Controlled terminal gate, before unlink. */
    leave(&guard);
    assert(task_registry_get_id(task.id,&first)==TASK_REGISTRY_NOT_FOUND && !first.task);
    guard=host_registry_enter();task.reap_claimed=0;
    host_slot=1;
    assert(task_registry_stats_locked(&guard,&(task_registry_stats_t){0})==TASK_REGISTRY_NOT_HELD);
    host_slot=0;leave(&guard);
    ++cases;
    task_registry_guard_t invalid={0};
    assert(task_registry_unpublish(&invalid,&task)==TASK_REGISTRY_NOT_HELD);
    assert(!task_registry_head(&invalid));
    guard=host_registry_enter();
    uint64_t generation=g_task_registry_generation;
    g_task_registry_generation=UINT64_MAX;
    assert(task_registry_claim(&guard,&task)==TASK_REGISTRY_OVERFLOW);
    assert(task.registry_registered && !task.reap_claimed);
    g_task_registry_generation=generation;
    task.registry_references=UINT32_MAX;
    leave(&guard);
    assert(task_registry_get_id(task.id,&first)==TASK_REGISTRY_OVERFLOW);
    guard=host_registry_enter(); task.registry_references=0;
    assert(task_registry_claim(&guard,&task)==TASK_REGISTRY_OK);
    assert(task_state_destroy(&task)==TASK_STATE_OK);
    leave(&guard);
    ++cases;
    guard=host_registry_enter();
    uint64_t next=g_next_task_id, life=g_next_lifecycle_generation;
    g_next_task_id=g_next_lifecycle_generation=UINT64_MAX;
    memset(&task,0,sizeof(task)); list_init(&task.registry_list);
    assert(task_registry_identify(&guard,&task)==TASK_REGISTRY_OK);
    assert(task.id==UINT64_MAX && task.lifecycle_generation==UINT64_MAX);
    memset(&task,0,sizeof(task));
    assert(task_registry_identify(&guard,&task)==TASK_REGISTRY_OVERFLOW);
    assert(!task.id && !task.lifecycle_generation);
    g_next_task_id=next; g_next_lifecycle_generation=life;
    leave(&guard); ++cases;
    guard=host_registry_enter();
    task_t capacity={0};list_init(&capacity.registry_list);
    assert(task_registry_identify(&guard,&capacity)==TASK_REGISTRY_OK);
    assert(task_state_init(&capacity)==TASK_STATE_OK);
    uint32_t count=g_all_tasks_count;g_all_tasks_count=UINT32_MAX;
    assert(task_registry_publish(&guard,&capacity)==TASK_REGISTRY_CAPACITY);
    assert(!capacity.registry_registered && capacity.registry_list.next==&capacity.registry_list);
    g_all_tasks_count=count;
    assert(task_state_destroy(&capacity)==TASK_STATE_OK);
    leave(&guard);++cases;
    uint64_t lease=g_registry_lease;
    __atomic_store_n(&g_registry_lease,UINT64_MAX,__ATOMIC_RELEASE);
    task_registry_guard_t unchanged_guard={0}, rejected=unchanged_guard;
    assert(task_registry_enter(&rejected)==TASK_REGISTRY_OVERFLOW);
    assert(!memcmp(&rejected,&unchanged_guard,sizeof(rejected)) && host_if && !host_preempt);
    __atomic_store_n(&g_registry_lease,lease,__ATOMIC_RELEASE);
    ++cases;
}

enum { READERS=4, REGISTRY_ROUNDS=2000 };
static pthread_barrier_t registry_barrier;
static task_handle_t concurrent_identity;
static uint64_t concurrent_acquires[READERS];

static void barrier(pthread_barrier_t *b)
{
    int result=pthread_barrier_wait(b);
    assert(result==0 || result==PTHREAD_BARRIER_SERIAL_THREAD);
}

static void *reference_reader(void *argument)
{
    unsigned index=(unsigned)(uintptr_t)argument; host_slot=index+1;
    for (unsigned round=0;round<REGISTRY_ROUNDS;++round) {
        barrier(&registry_barrier);
        task_registry_reference_t reference={0};
        assert(task_registry_get(concurrent_identity,&reference)==TASK_REGISTRY_OK);
        assert(reference.task->id==concurrent_identity.id &&
               reference.task->lifecycle_generation==concurrent_identity.lifecycle_generation);
        ++concurrent_acquires[index];
        barrier(&registry_barrier);
        barrier(&registry_barrier);
        assert(!strcmp(reference.task->name,"registry-worker"));
        assert(task_registry_put(&reference)==TASK_REGISTRY_OK);
        barrier(&registry_barrier);
        barrier(&registry_barrier);
    }
    return NULL;
}

static void registry_threads(void)
{
    pthread_t threads[READERS];
    assert(!pthread_barrier_init(&registry_barrier,NULL,READERS+1));
    for (unsigned i=0;i<READERS;++i)
        assert(!pthread_create(&threads[i],NULL,reference_reader,(void *)(uintptr_t)i));
    for (unsigned round=0;round<REGISTRY_ROUNDS;++round) {
        task_t *task=malloc(sizeof(*task)); assert(task); prepare(task);
        concurrent_identity=(task_handle_t){task->id,task->lifecycle_generation};
        barrier(&registry_barrier);
        barrier(&registry_barrier);
        task_registry_guard_t guard=host_registry_enter();
        assert(task->registry_references==READERS);
        assert(task_registry_claim(&guard,task)==TASK_REGISTRY_REFERENCED);
        leave(&guard);
        barrier(&registry_barrier);
        barrier(&registry_barrier);
        guard=host_registry_enter();
        assert(!task->registry_references && task->registry_ref_acquires==READERS &&
               task->registry_ref_releases==READERS);
        assert(task_registry_claim(&guard,task)==TASK_REGISTRY_OK);
        assert(task_state_destroy(task)==TASK_STATE_OK);
        leave(&guard);
        free(task);
        barrier(&registry_barrier);
    }
    for (unsigned i=0;i<READERS;++i) {
        assert(!pthread_join(threads[i],NULL));
        assert(concurrent_acquires[i]==REGISTRY_ROUNDS);
    }
    assert(!pthread_barrier_destroy(&registry_barrier));
    task_registry_stats_t stats;
    assert(task_registry_stats(&stats)==TASK_REGISTRY_OK);
    assert(!stats.count && !stats.references_current &&
           stats.references_acquired==stats.references_released &&
           stats.references_acquired==READERS*REGISTRY_ROUNDS+2 &&
           stats.publications==stats.removals);
    ++cases;
}

static void accounting_cases(void)
{
    scheduler_accounting_t missing={0};
    scheduler_accounting_sample_t missing_out, missing_before;
    memset(&missing_out,0xa5,sizeof(missing_out));missing_before=missing_out;
    assert(scheduler_accounting_read(&missing,&missing_out)==SCHED_ACCOUNT_NOT_READY);
    assert(!memcmp(&missing_out,&missing_before,sizeof(missing_out)));
    assert(scheduler_accounting_initialize(&missing,HOBBYOS_MAX_CPUS,(task_handle_t){1,2},0,100)==SCHED_ACCOUNT_INVALID);
    assert(!missing.ready);
    ++cases;
    scheduler_accounting_t cpu[2]={0};
    task_handle_t a={100,200}, idle0={101,201}, idle1={102,202};
    uint64_t total=0, other=0, projected=UINT64_MAX;
    assert(scheduler_accounting_initialize(&cpu[0],0,a,0,100)==SCHED_ACCOUNT_OK);
    assert(scheduler_accounting_initialize(&cpu[1],1,idle1,0,100)==SCHED_ACCOUNT_OK);
    assert(scheduler_accounting_charge(&cpu[0],a,&total,100)==SCHED_ACCOUNT_OK && !total);
    assert(scheduler_accounting_charge(&cpu[0],a,&total,150)==SCHED_ACCOUNT_OK && total==50);
    assert(scheduler_accounting_project(&cpu[0],a,170,&projected)==SCHED_ACCOUNT_OK);
    assert(projected==70 && total==50);
    assert(scheduler_accounting_switch(&cpu[0],a,&total,idle0,0,200)==SCHED_ACCOUNT_OK);
    assert(total==100);
    assert(scheduler_accounting_switch(&cpu[1],idle1,&other,a,total,200)==SCHED_ACCOUNT_OK);
    assert(other==100);
    assert(scheduler_accounting_charge(&cpu[1],a,&total,250)==SCHED_ACCOUNT_OK && total==150);
    assert(scheduler_accounting_project(&cpu[1],a,300,&projected)==SCHED_ACCOUNT_OK && projected==200);
    assert(scheduler_accounting_stop(&cpu[1],a,&total,300)==SCHED_ACCOUNT_OK && total==200);
    assert(scheduler_accounting_charge(&cpu[1],a,&total,350)==SCHED_ACCOUNT_OK && total==200);
    assert(scheduler_accounting_project(&cpu[1],a,400,&projected)==SCHED_ACCOUNT_OK && projected==200);
    scheduler_accounting_sample_t sample;
    assert(scheduler_accounting_read(&cpu[1],&sample)==SCHED_ACCOUNT_OK);
    assert(sample.cpu_total_ns==200 && sample.task_total_ns==200 && !sample.active && sample.end_ns==300);
    ++cases;
    scheduler_accounting_t skipped={0}; total=0;
    assert(scheduler_accounting_initialize(&skipped,0,a,0,1)==SCHED_ACCOUNT_OK);
    assert(scheduler_accounting_charge(&skipped,a,&total,1000001)==SCHED_ACCOUNT_OK);
    assert(total==1000000);
    assert(scheduler_accounting_charge(&skipped,a,&total,1000000)==SCHED_ACCOUNT_REGRESSION);
    assert(total==1000000);
    scheduler_accounting_sample_t unchanged; memset(&unchanged,0xa5,sizeof(unchanged));
    sample=unchanged;
    assert(scheduler_accounting_read(&skipped,&sample)==SCHED_ACCOUNT_REGRESSION);
    assert(!memcmp(&sample,&unchanged,sizeof(sample)));
    projected=19;
    assert(scheduler_accounting_project(&skipped,a,1000010,&projected)==SCHED_ACCOUNT_REGRESSION && projected==19);
    ++cases;
    scheduler_accounting_t overflow={0}; total=UINT64_MAX-5;
    assert(scheduler_accounting_initialize(&overflow,0,a,total,100)==SCHED_ACCOUNT_OK);
    assert(scheduler_accounting_charge(&overflow,a,&total,105)==SCHED_ACCOUNT_OK && total==UINT64_MAX);
    assert(scheduler_accounting_charge(&overflow,a,&total,106)==SCHED_ACCOUNT_OVERFLOW && total==UINT64_MAX);
    assert(scheduler_accounting_read(&overflow,&sample)==SCHED_ACCOUNT_OVERFLOW);
    assert(!memcmp(&sample,&unchanged,sizeof(sample)));
    ++cases;
    scheduler_accounting_t unstable={0};
    assert(scheduler_accounting_initialize(&unstable,0,a,0,100)==SCHED_ACCOUNT_OK);
    __atomic_store_n(&unstable.reader_gate,1,__ATOMIC_RELEASE);
    assert(scheduler_accounting_read(&unstable,&sample)==SCHED_ACCOUNT_EXHAUSTED);
    assert(!memcmp(&sample,&unchanged,sizeof(sample)));
    __atomic_store_n(&unstable.reader_gate,0,__ATOMIC_RELEASE);
    assert(scheduler_accounting_read(&unstable,&sample)==SCHED_ACCOUNT_OK);
    assert(sample.task_id==a.id && sample.lifecycle==a.lifecycle_generation);
    /* A paused writer may have partly filled its private next buffer. Readers
     * must retain the preceding complete publication, without waiting for it. */
    scheduler_accounting_sample_t private_before=unstable.live;
    unstable.live.task_id=999; /* Controlled partial private writer record. */
    unstable.buffers[unstable.write_index].task_id=999;
    unstable.buffers[unstable.write_index].task_total_ns=UINT64_MAX;
    for (unsigned i=0;i<8;++i) {
        assert(scheduler_accounting_read(&unstable,&sample)==SCHED_ACCOUNT_OK);
        assert(sample.task_id==a.id && sample.task_total_ns==0 && sample.last_ns==100);
    }
    unstable.live=private_before;
    total=0;
    assert(scheduler_accounting_charge(&unstable,a,&total,101)==SCHED_ACCOUNT_OK);
    assert(scheduler_accounting_read(&unstable,&sample)==SCHED_ACCOUNT_OK);
    assert(sample.task_total_ns==1 && sample.last_ns==101);
    projected=19;
    assert(scheduler_accounting_project(&unstable,(task_handle_t){a.id,a.lifecycle_generation+1},100,&projected)==SCHED_ACCOUNT_IDENTITY);
    assert(projected==19);
    ++cases;
}

static scheduler_accounting_t publication;
static uint64_t publication_total;
static uint32_t publication_started, publication_done;
static uint64_t accepted[2], refused[2];

static void *account_writer(void *unused)
{
    (void)unused;
    __atomic_store_n(&publication_started,1,__ATOMIC_RELEASE);
    for (uint64_t i=1;i<=200000;++i)
        assert(scheduler_accounting_charge(&publication,(task_handle_t){1,2},
                                           &publication_total,100+i*11)==SCHED_ACCOUNT_OK);
    __atomic_store_n(&publication_done,1,__ATOMIC_RELEASE);
    return NULL;
}

static void *account_reader(void *argument)
{
    unsigned index=(unsigned)(uintptr_t)argument;
    while (!__atomic_load_n(&publication_started,__ATOMIC_ACQUIRE)) sched_yield();
    do {
        scheduler_accounting_sample_t sample, before;
        memset(&sample,0xa5,sizeof(sample)); before=sample;
        scheduler_accounting_result_t result=scheduler_accounting_read(&publication,&sample);
        if (result==SCHED_ACCOUNT_EXHAUSTED) {
            ++refused[index]; assert(!memcmp(&sample,&before,sizeof(sample)));
        } else {
            assert(result==SCHED_ACCOUNT_OK);
            assert(sample.task_id==1 && sample.lifecycle==2 && sample.start_ns==100);
            assert(sample.task_total_ns==sample.last_ns-100 &&
                   sample.cpu_total_ns==sample.task_total_ns &&
                   sample.task_total_ns==sample.events*11);
            ++accepted[index];
        }
    } while (!__atomic_load_n(&publication_done,__ATOMIC_ACQUIRE));
    return NULL;
}

static void accounting_threads(void)
{
    pthread_t writer, readers[2];
    assert(scheduler_accounting_initialize(&publication,0,(task_handle_t){1,2},0,100)==SCHED_ACCOUNT_OK);
    for (unsigned i=0;i<2;++i)
        assert(!pthread_create(&readers[i],NULL,account_reader,(void *)(uintptr_t)i));
    assert(!pthread_create(&writer,NULL,account_writer,NULL));
    assert(!pthread_join(writer,NULL));
    for (unsigned i=0;i<2;++i) {
        assert(!pthread_join(readers[i],NULL));
        assert(accepted[i]);
    }
    assert(publication_total==2200000);
    ++cases;
}

int main(void)
{
    registry_cases(); registry_threads(); accounting_cases(); accounting_threads();
    printf("REGISTRY_ACCOUNTING_HOST status=PASS cases=%llu registry_rounds=%u readers=%u references=%u accounting_intervals=200000 accepted=%llu refused=%llu scheduler=NOT_EMULATED\n",
        (unsigned long long)cases,REGISTRY_ROUNDS,READERS,REGISTRY_ROUNDS*READERS,
        (unsigned long long)(accepted[0]+accepted[1]),
        (unsigned long long)(refused[0]+refused[1]));
    return 0;
}
