/* Same command in the instrumented parent and current SELFTEST. The only
 * difference in the workload is the API for one referenced registry page. */
#ifdef HOBBYOS_REGISTRY_LOCKED_CAPTURE
int registry_test_contention(void);
#else
#include "rcu_test.h"
#endif
#include "lock_validator.h"
#include "task_registry.h"
#include "task_observation.h"
#include "scheduler.h"
#include "semaphore.h"
#include "clock.h"
#include "../drivers/timer.h"
#include "../memory/guard_probe.h"
#include "../shell/commands/cmd_accounttest.h"
#include "../smp/cpu_local.h"
#include "../apic/lapic.h"

#if HOBBYOS_LOCK_VALIDATOR
#define W(x) ((unsigned long long)(x))
#define READ(x) __atomic_load_n(&(x),__ATOMIC_ACQUIRE)
#define WRITE(x,n) __atomic_store_n(&(x),(n),__ATOMIC_RELEASE)
enum { IDS=256, PAGES=32, SNAPSHOTS=32, RENAME=64, CHILDREN=4 };
extern uint64_t registry_test_leases[HOBBYOS_MAX_CPUS];

typedef struct {
    uint64_t start, direct[2];
    unsigned slot, apic, completed[3], refused[3], births, exits, failed;
    task_handle_t task, children[CHILDREN];
    semaphore_t advance, turn, child_exit;
} actor_t;

static struct {
    actor_t actors[HOBBYOS_MAX_CPUS];
    task_handle_t handles[HOBBYOS_MAX_CPUS];
    task_snapshot_t page[64];
    lock_statistics_t counters[LOCK_GRAPH_CLASSES], previous;
    uint64_t run, deadline;
    unsigned failed, phase, ready, issuance, arrived[3], finished[3], done;
    unsigned seq, pages, refused;
} sample;

static bool page_of_four(void)
{
    task_registry_reference_t refs[4];
    task_registry_capture_t page;
#ifdef HOBBYOS_REGISTRY_LOCKED_CAPTURE
    task_registry_guard_t guard;
    if (task_registry_enter(&guard)!=TASK_REGISTRY_OK) return false;
    task_registry_result_t result=task_registry_capture_locked(&guard,refs,4,0,&page);
    if (task_registry_leave(&guard)!=TASK_REGISTRY_OK) return false;
#else
    task_registry_result_t result=task_registry_capture(refs,4,0,&page);
#endif
    if (result==TASK_REGISTRY_STALE || result==TASK_REGISTRY_BUSY) return false;
    if (result!=TASK_REGISTRY_OK) kpanic("registry contention page contract");
    for (unsigned j=0;j<page.count;j++)
        if (task_registry_put(refs+j)!=TASK_REGISTRY_OK) kpanic("registry contention page release");
    return page.count==4;
}

static bool lookup_pair(actor_t *actor)
{
    task_registry_reference_t ref;
    task_identity_snapshot_t copy;
    return task_registry_get_id(actor->task.id,&ref)==TASK_REGISTRY_OK &&
        task_registry_put(&ref)==TASK_REGISTRY_OK &&
        task_registry_get(actor->task,&ref)==TASK_REGISTRY_OK &&
        task_registry_put(&ref)==TASK_REGISTRY_OK &&
        task_registry_identity(actor->task.id,&copy)==TASK_REGISTRY_OK &&
        copy.handle.lifecycle_generation==actor->task.lifecycle_generation;
}

/* The mapping channel also serves the background reaper. An issuer
 * token alone cannot prevent overlap with an earlier child's removal.
 * Keep all child lifetimes open until the last installation is complete. */
static void child(void *arg)
{
    actor_t *a=arg;
    sem_wait(&a->child_exit);
    if (READ(sample.issuance)!=g_cpu_count*CHILDREN) WRITE(sample.failed,1);
    __atomic_add_fetch(&a->exits,1,__ATOMIC_RELEASE);
}

static void release_children(actor_t *a)
{
    for (unsigned j=0;j<CHILDREN;j++)
        if (!sem_signal(&a->child_exit)) kpanic("registry contention child signal");
}

/* Only the coordinator polls. Each actor can consume one phase permit or
 * one creation turn, including a signal which preceded its wait. */
static bool in_time(void)
{
    if (READ(sample.failed)) return false;
    if (clock_monotonic_ns()<sample.deadline) return true;
    WRITE(sample.failed,1);
    return false;
}

static bool await(unsigned *value, unsigned target)
{
    while (READ(*value)<target) {
        if (!in_time()) return false;
        timer_sleep(1);
    }
    return in_time() && READ(*value)==target;
}

static void advance_all(void)
{
    for (unsigned i=0;i<g_cpu_count;i++)
        if (!sem_signal(&sample.actors[i].advance)) kpanic("registry contention phase signal");
}

static bool advance(actor_t *a, unsigned phase)
{
    sem_wait(&a->advance);
    if (!in_time()) return false;
    if (READ(sample.phase)==phase) return true;
    WRITE(sample.failed,1);
    return false;
}

static void worker(void *arg)
{
    actor_t *a=arg;
    if (!scheduler_current_task_handle(&a->task)) WRITE(sample.failed,1);
    __atomic_add_fetch(&sample.ready,1,__ATOMIC_RELEASE);
    for (unsigned phase=0;phase<3;phase++) {
        if (!advance(a,phase+1)) return;
        unsigned rounds=phase==0?IDS:phase==1?PAGES:RENAME;
        for (unsigned i=0;i<rounds;i++) {
            bool ok;
            if (phase<2) {
                /* One operation per excluded interval. This count cannot
                 * include an involuntary switch or a local IRQ acquisition. */
                irq_flags_t f=irq_save();
                a->apic=lapic_get_id();
                uint64_t before=READ(registry_test_leases[a->slot]);
                if (a->slot!=cpu_local_slot_raw() || a->apic!=g_cpus[a->slot].apic_id) a->failed=1;
                ok=phase==0?lookup_pair(a):page_of_four();
                a->direct[phase]+=READ(registry_test_leases[a->slot])-before;
                irq_restore(f);
            } else {
                ok=task_registry_rename(a->task.id,i%2?"rcu-even":"rcu-odd")==TASK_REGISTRY_OK;
                /* The platform has one CPU-request admission channel. Order
                 * only child creation, never lookup, page or rename. */
                unsigned step=RENAME/CHILDREN;
                if ((i+1)%step==0) {
                    unsigned turn=(i/step)*g_cpu_count+a->slot;
                    sem_wait(&a->turn);
                    if (!in_time() || READ(sample.issuance)!=turn ||
                        !thread_create_named_handle(child,a,"rcu-child",a->children+a->births)) {
                        a->failed=1;
                        WRITE(sample.failed,1);
                        return;
                    }
                    ++a->births;
                    WRITE(sample.issuance,turn+1);
                    if (turn+1<CHILDREN*g_cpu_count &&
                        !sem_signal(&sample.actors[(turn+1)%g_cpu_count].turn))
                        kpanic("registry contention creation signal");
                }
            }
            if (ok) ++a->completed[phase];
            else ++a->refused[phase];
            if (!i) {
                __atomic_add_fetch(&sample.arrived[phase],1,__ATOMIC_ACQ_REL);
                if (!advance(a,phase+1)) return;
            }
        }
        __atomic_add_fetch(&sample.finished[phase],1,__ATOMIC_ACQ_REL);
    }
    if (advance(a,4)) __atomic_add_fetch(&sample.done,1,__ATOMIC_RELEASE);
}

static bool counters(lock_statistics_t *out)
{
    uint64_t seq,pending,owned;
    if (lock_validator_snapshot(sample.counters,&seq,&pending,&owned)!=LOCK_OK) return false;
    *out=sample.counters[LOCK_CLASS_TASK_REGISTRY];
    return true;
}

static bool window(unsigned phase)
{
    lock_statistics_t end;
    unsigned n=g_cpu_count;
    for (unsigned i=0;i<n;i++) sample.actors[i].start=READ(registry_test_leases[i]);
    if (!counters(&sample.previous)) return false;
    WRITE(sample.phase,phase+1);
    advance_all();
    /* All CPUs must have done work before any can finish this phase. */
    if (!await(sample.arrived+phase,n)) return false;
    advance_all();
    if (phase==1) {
        for (unsigned i=0;i<SNAPSHOTS;i++) {
            task_snapshot_result_t page=scheduler_snapshot_tasks(sample.page,64,0);
            if (page.status==TASK_OBSERVE_OK && page.written &&
                page.written==(page.total<64?page.total:64)) ++sample.pages;
            else if (page.status==TASK_OBSERVE_CHANGED || page.status==TASK_OBSERVE_BUSY)
                ++sample.refused;
            else return false;
        }
    }
    if (!await(sample.finished+phase,n)) return false;
    if (phase==2) {
        if (READ(sample.issuance)!=n*CHILDREN) return false;
        WRITE(sample.phase,4);
        advance_all();
        if (!await(&sample.done,n)) return false;
        accounttest_worker_quiescence_t q;
        if (!accounttest_wait_workers_reaped(sample.handles,n,30000,&q)) return false;
        for (unsigned i=0;i<n;i++) {
            actor_t *a=sample.actors+i;
            if (a->births!=CHILDREN || READ(a->exits)) return false;
            release_children(a);
            if (!accounttest_wait_workers_reaped(a->children,CHILDREN,30000,&q) ||
                READ(a->exits)!=CHILDREN || READ(sample.failed)) return false;
        }
    }
    if (!counters(&end)) return false;
    for (unsigned i=0;i<n;i++) {
        actor_t *a=sample.actors+i;
        uint64_t total=READ(registry_test_leases[i])-a->start;
        if (!stack_test_emit("[RCU][CONTENTION_CPU] seq=%u run=%llu phase=%u slot=%u apic=%u "
            "ids=%llu life=%llu done=%u refused=%u births=%u exits=%u reader=%llu all=%llu error=%u "
            "child0=%llu life0=%llu child1=%llu life1=%llu child2=%llu life2=%llu child3=%llu life3=%llu\n",
            ++sample.seq,W(sample.run),phase,i,a->apic,W(a->task.id),W(a->task.lifecycle_generation),a->completed[phase],
            a->refused[phase],phase==2?a->births:0,READ(a->exits),
            W(phase<2?a->direct[phase]:0),W(total),a->failed,
            W(a->children[0].id),W(a->children[0].lifecycle_generation),
            W(a->children[1].id),W(a->children[1].lifecycle_generation),
            W(a->children[2].id),W(a->children[2].lifecycle_generation),
            W(a->children[3].id),W(a->children[3].lifecycle_generation))
            || a->failed || (phase!=1 && a->refused[phase])) return false;
    }
    lock_statistics_t *b=&sample.previous;
    return stack_test_emit("[RCU][CONTENTION] seq=%u run=%llu phase=%u attempts=%llu acquired=%llu "
        "released=%llu contended=%llu try_failed=%llu wait_valid=%llu wait_ns=%llu "
        "snapshots=%u refused=%u arrived=%u issued=%u\n",++sample.seq,W(sample.run),phase,W(end.attempts-b->attempts),
        W(end.acquired-b->acquired),W(end.released-b->released),W(end.contended-b->contended),
        W(end.try_failed-b->try_failed),W(end.wait_valid-b->wait_valid),W(end.wait_total-b->wait_total),
        phase==1?sample.pages:0,phase==1?sample.refused:0,
        READ(sample.arrived[phase]),READ(sample.issuance));
}

int registry_test_contention(void)
{
    if (sample.run || !g_cpu_count || g_cpu_count>HOBBYOS_MAX_CPUS) return 1;
    sample.run=clock_monotonic_ns();
    sample.deadline=sample.run+UINT64_C(45000000000);
    for (unsigned i=0;i<g_cpu_count;i++) {
        sem_init(&sample.actors[i].advance,0);
        sem_init(&sample.actors[i].turn,i==0);
        sem_init(&sample.actors[i].child_exit,0);
    }
    for (unsigned i=0;i<g_cpu_count;i++) {
        cpu_topology_mask_t mask={0};
        smp_add(&mask,i);
        task_create_options_t options={.name="rcu-contention",.task_class=TASK_CLASS_NORMAL,
                                      .flags=TASK_FLAG_SYSTEM,.affinity=&mask};
        sample.actors[i].slot=i;
        if (!thread_create_ex_handle(worker,sample.actors+i,&options,sample.handles+i))
            goto failed;
    }
    if (!await(&sample.ready,g_cpu_count)) goto failed;
    for (unsigned i=0;i<3;i++)
        if (!window(i)) goto failed;
    return !sample.pages;
failed:
    /* No subsequent invocation can reuse the static sample. Release every
     * possible wait, including a peer just about to park on its own turn. */
    WRITE(sample.failed,1);
    advance_all();
    for (unsigned i=0;i<g_cpu_count;i++) {
        if (!sem_signal(&sample.actors[i].turn)) kpanic("registry contention exit signal");
        release_children(sample.actors+i);
    }
    return 1;
}
#else
int registry_test_contention(void) { return 1; }
#endif
