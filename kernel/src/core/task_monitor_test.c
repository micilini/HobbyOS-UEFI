#include "task_monitor_test.h"
#include "scheduler.h"
#include "scheduler_balance_test.h"
#include "semaphore.h"
#include "clock.h"
#include "idt.h"
#include "preempt.h"
#include "../apic/lapic.h"
#include "../smp/cpu_local.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../libc/string.h"
#include "../libc/memory.h"
#include "../shell/commands/cmd_accounttest.h"
#include "../shell/commands/cmd_tasktest.h"
#include <stdarg.h>

#ifdef HOBBYOS_SELFTEST

enum { FIXED, MOBILE, SUBJECTS };
enum { START, RUNNING, WAIT, WAIT_LATER, RESUMED, EXITED, CUTS };
enum { PAGE_ROWS=64, FIXED_MASK=1u<<1, MOBILE_MASK=(1u<<2)|(1u<<3) };
#define READ(x) __atomic_load_n(&(x),__ATOMIC_ACQUIRE)
#define STORE(x,v) __atomic_store_n(&(x),(v),__ATOMIC_RELEASE)
#define U(x) ((unsigned long long)(x))

typedef struct {
    uint64_t id, life, sequence, runs, at;
    uint32_t slot, apic;
} execution_t;

typedef struct {
    task_snapshot_t row;
    uint64_t now;
} cut_t;

typedef struct {
    task_handle_t handle;
    semaphore_t gate;
    uint32_t mask, phase, resume, collected;
    execution_t physical[2];
    cut_t cut[CUTS];
    balance_wake_t wake;
} subject_t;

/* No worker retains the observer's stack or a pointer into a live task.
 * A failed retirement keeps this single command's storage reserved. */
static uint32_t busy;
static struct {
    uint64_t start, deadline, occupied, released;
    uint32_t seq, error, retries, holding, release;
    task_handle_t observer, holder;
    semaphore_t finished;
    subject_t subjects[SUBJECTS];
    task_snapshot_t page[PAGE_ROWS];
} test;

static bool fail(uint32_t code)
{
    uint32_t zero=0;
    __atomic_compare_exchange_n(&test.error,&zero,code,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
    return false;
}

static bool active(void)
{
    if (READ(test.error)) return false;
    return clock_monotonic_ns()<test.deadline || fail(1);
}

static bool wait_for_reader(uint64_t started)
{
    if (READ(test.error)) return false;
    return clock_monotonic_ns()-started<UINT64_C(2000000000) || fail(29);
}

static bool create(const char *name, void (*fn)(void *), void *arg, uint32_t mask,
                   bool hold, task_handle_t *out)
{
    cpu_topology_mask_t affinity={.words={mask}};
    task_create_options_t options={.name=name,.task_class=TASK_CLASS_NORMAL,
        .flags=TASK_FLAG_SYSTEM,.affinity=&affinity,.test_reap_hold=hold};
    return thread_create_ex_handle(fn,arg,&options,out);
}

static bool matches(const task_affinity_t *policy, uint32_t mask)
{
    if (!policy->restricted || policy->allowed.words[0]!=mask) return false;
    for (unsigned i=1; i<CPU_TOPOLOGY_MASK_WORDS; ++i)
        if (policy->allowed.words[i]) return false;
    return true;
}

/* Independent of the page reader. Check both the physical APIC and the
 * scheduler's current owner with local IRQs masked for just this copy. */
static bool execution(subject_t *s, execution_t *out)
{
    if (!irq_is_enabled()) return fail(2);
    irq_flags_t flags=irq_save();
    scheduler_preempt_sample_t p;
    cpu_slot_t slot=CPU_SLOT_INVALID;
    task_t *t=get_current_task();
    bool ok=t && cpu_local_current_slot(&slot) && scheduler_preempt_sample(&p) &&
        p.slot==slot && slot<g_cpu_count && p.apic==lapic_get_id() && p.sequence &&
        t->on_cpu && t->current_cpu_slot==slot && p.task==t->id &&
        p.lifecycle==t->lifecycle_generation && !t->test_cpu_plus_one &&
        matches(&t->affinity,s->mask) && (s->mask&(1u<<slot));
    if (ok) *out=(execution_t){p.task,p.lifecycle,p.sequence,t->schedule_count,
                               clock_monotonic_ns(),slot,p.apic};
    irq_restore(flags);
    return ok || fail(3);
}

static void subject(void *arg)
{
    subject_t *s=arg;
    for (unsigned point=0; point<2; ++point) {
        /* Keep execution observable while the reader takes a bounded cut.
         * IRQs stay live. Never sleep or acquire a lock inside this loop. */
        preempt_disable();
        if (execution(s,&s->physical[point])) {
            STORE(s->phase,point+1);
            while (READ(s->resume)<=point && wait_for_reader(s->physical[point].at))
                spin_cpu_relax();
        }
        preempt_enable();
        if (point || !active()) break;
        sem_wait(&s->gate);
    }
}

static void holder(void *arg)
{
    subject_t *s=arg;
    cpu_slot_t slot=CPU_SLOT_INVALID;
    preempt_disable();
    if (!irq_is_enabled() || !cpu_local_current_slot(&slot) || slot!=s->physical[0].slot)
        fail(4);
    test.occupied=clock_monotonic_ns();
    STORE(test.holding,1);
    while (!READ(test.release) && wait_for_reader(test.occupied)) spin_cpu_relax();
    test.released=clock_monotonic_ns();
    preempt_enable();
}

static bool page(task_snapshot_result_t *result)
{
    while (active()) {
        *result=scheduler_snapshot_tasks(test.page,PAGE_ROWS,0);
        if (result->status==TASK_OBSERVE_OK)
            return (result->schema==TASK_SNAPSHOT_SCHEMA && result->sample_time_ns &&
                    !result->truncated && result->written && result->written==result->total)
                   || fail(5);
        if (result->status!=TASK_OBSERVE_CHANGED && result->status!=TASK_OBSERVE_BUSY &&
            result->status!=TASK_OBSERVE_EXHAUSTED) return fail(6);
        ++test.retries;
        timer_sleep(1);
    }
    return false;
}

static bool cut(subject_t *s, unsigned point)
{
    task_snapshot_result_t result;
    bool waiting=point==WAIT || point==WAIT_LATER;
    bool running=!waiting && point!=EXITED;
    execution_t *p=&s->physical[point>=RESUMED];
    while (page(&result)) {
        task_snapshot_t *t=NULL;
        for (uint32_t i=0; i<result.written; ++i) {
            if (test.page[i].id!=s->handle.id) continue;
            if (t) return fail(7);
            t=&test.page[i];
        }
        if (!t || t->lifecycle_generation!=s->handle.lifecycle_generation ||
            t->schema!=TASK_SNAPSHOT_SCHEMA) return fail(8);
        /* Only the switch out to a semaphore or to the reaper can still
         * be pending. A running subject is held at its rendezvous. */
        if (!running && (t->on_cpu || t->state!=(waiting ? TASK_BLOCKED : TASK_ZOMBIE))) {
            timer_sleep(1);
            continue;
        }
        s->cut[point]=(cut_t){*t,result.sample_time_ns};
        s->collected=point+1;
        task_affinity_t affinity;
        bool mobile=s->mask==MOBILE_MASK;
        if (t->affinity_restricted!=1 || t->first_allowed_cpu!=(mobile ? 2 : 1) ||
            t->allowed_count!=(mobile ? 2 : 1) || !scheduler_snapshot_affinity(s->handle,&affinity) ||
            !matches(&affinity,s->mask)) return fail(9);
        if (t->task_class!=TASK_CLASS_NORMAL || t->transition!=TASK_TRANSITION_NONE ||
            t->is_current!=running || t->on_cpu!=running || t->wait_active!=waiting ||
            t->wait_kind!=(waiting ? TASK_WAIT_SEMAPHORE : TASK_WAIT_NONE) ||
            t->wait_object_key!=(waiting ? (uintptr_t)&s->gate : 0) ||
            t->exit_started!=(point==EXITED) ||
            t->exit_reason!=(point==EXITED ? TASK_EXIT_NORMAL : TASK_EXIT_NONE)) return fail(10);
        if (t->current_cpu_slot!=(running ? p->slot : TASK_CPU_SLOT_NONE) ||
            t->current_cpu!=t->current_cpu_slot || (running && t->state!=TASK_RUNNING) ||
            p->id!=t->id || p->life!=t->lifecycle_generation || p->at>result.sample_time_ns ||
            (running && t->schedule_count!=p->runs)) return fail(11);
        if ((t->last_run_end_ns && (t->last_run_slot>=g_cpu_count ||
             !(s->mask&(1u<<t->last_run_slot)) || t->last_run_end_ns>result.sample_time_ns)) ||
            (!t->last_run_end_ns && t->last_run_slot!=TASK_CPU_SLOT_NONE)) return fail(12);
        if (point) {
            cut_t *prev=&s->cut[point-1];
            if (result.sample_time_ns<=prev->now || t->schedule_count<prev->row.schedule_count ||
                t->runtime_ns_total<prev->row.runtime_ns_total ||
                t->last_run_end_ns<prev->row.last_run_end_ns) return fail(13);
            if (!running && (t->last_run_slot!=p->slot ||
                (point!=WAIT_LATER && t->last_run_end_ns<prev->now))) return fail(14);
            if (point==RUNNING && (t->runtime_ns_total-prev->row.runtime_ns_total!=
                result.sample_time_ns-prev->now || t->last_run_end_ns!=prev->row.last_run_end_ns ||
                t->last_run_slot!=prev->row.last_run_slot)) return fail(15);
            if (point>=WAIT && (!t->wait_generation ||
                t->wait_generation!=s->cut[WAIT].row.wait_generation)) return fail(16);
            if (point==WAIT_LATER && (t->schedule_count!=prev->row.schedule_count ||
                t->runtime_ns_total!=prev->row.runtime_ns_total ||
                t->last_run_end_ns!=prev->row.last_run_end_ns)) return fail(17);
            if (point==RESUMED && (t->schedule_count!=prev->row.schedule_count+1 ||
                t->last_run_slot!=prev->row.last_run_slot ||
                t->last_run_end_ns!=prev->row.last_run_end_ns ||
                t->runtime_ns_total<=prev->row.runtime_ns_total)) return fail(18);
        }
        return true;
    }
    return false;
}

static bool gate_has(subject_t *s, unsigned waiters)
{
    semaphore_debug_snapshot_t gate;
    return (semaphore_debug_snapshot(&s->gate,&gate) && gate.waiters==waiters &&
            !gate.count) || fail(19);
}

static bool exercise(unsigned index)
{
    subject_t *s=&test.subjects[index];
    bool mobile=index==MOBILE;
    s->mask=mobile ? MOBILE_MASK : FIXED_MASK;
    if (!create(mobile ? "monitor-mobile" : "monitor-fixed",subject,s,s->mask,true,&s->handle))
        return fail(20);
    while (READ(s->phase)!=1 && active()) timer_sleep(1);
    if (!cut(s,START)) return false;
    timer_sleep(2);
    if (!cut(s,RUNNING)) return false;
    STORE(s->resume,1);
    if (!cut(s,WAIT) || !gate_has(s,1)) return false;
    timer_sleep(2);
    if (!cut(s,WAIT_LATER) || !gate_has(s,1)) return false;

    unsigned origin=s->physical[0].slot;
    unsigned destination=mobile ? origin^1u : origin;
    if (mobile) {
        /* Put real load on the source CPU. The peer is chosen by the
         * unmodified scheduler with the worker's original affinity. */
        if (!create("monitor-holder",holder,s,1u<<origin,false,&test.holder)) return fail(21);
        while (!READ(test.holding) && active()) timer_sleep(1);
    }
    while (!scheduler_load_offer(destination) && active()) timer_sleep(1);
    if (!active()) return false;
    scheduler_load_watch(2,s->handle);
    if (sem_signal_detailed(&s->gate)!=SEM_SIGNAL_WOKE_WAITER) fail(22);
    while (READ(s->phase)!=2 && active()) timer_sleep(1);
    if (mobile) STORE(test.release,1);
    scheduler_load_watch(0,TASK_HANDLE_INVALID);
    s->wake=g_balance_trace.wake[1];
    balance_wake_t *w=&s->wake;
    if (!gate_has(s,0) || !cut(s,RESUMED)) return false;
    if (s->physical[1].slot!=destination || w->owner.id!=s->handle.id ||
        w->owner.lifecycle_generation!=s->handle.lifecycle_generation ||
        w->last!=origin || w->published!=destination || w->target!=destination ||
        w->waker!=0 || w->wait!=s->cut[WAIT].row.wait_generation || w->deliveries!=1 ||
        !w->cell || w->cell!=w->consumed || (mobile && !w->offered)) return fail(23);
    STORE(s->resume,2);
    return cut(s,EXITED);
}

static void observer(void *unused)
{
    (void)unused;
    for (unsigned i=0; i<SUBJECTS && active(); ++i)
        if (!exercise(i)) break;
    STORE(test.release,1);
    for (unsigned i=0; i<SUBJECTS; ++i) {
        subject_t *s=&test.subjects[i];
        if (!s->handle.id) continue;
        if (READ(test.error)) (void)sem_signal(&s->gate);
        if (!scheduler_test_set_reap_grace_hold(s->handle.id,false)) fail(24);
    }
    (void)sem_signal(&test.finished);
}

static bool emit(const char *kind, const char *fmt, ...) __attribute__((format(printf,2,3)));
static bool emit(const char *kind, const char *fmt, ...)
{
    char line[640];
    int n=ksnprintf(line,sizeof(line),"\n[TASK_MONITOR][%s] seq=%u run=%llu ",kind,test.seq,U(test.start));
    if (n<0 || (size_t)n>=sizeof(line)) return false;
    va_list ap;
    va_start(ap,fmt);
    int used=kvsnprintf(line+n,sizeof(line)-(size_t)n,fmt,ap);
    va_end(ap);
    if (used<0 || (size_t)used>=sizeof(line)-(size_t)n) return false;
    n+=used;
    uint32_t crc=tasktest_transport_crc32(line+1,(uint32_t)n-1);
    int end=ksnprintf(line+n,sizeof(line)-(size_t)n," crc=%08x\n",crc);
    if (end<0 || (size_t)end>=sizeof(line)-(size_t)n) return false;
    ++test.seq;
    serial_write_all(line);
    return true;
}

static bool report(unsigned index)
{
    subject_t *s=&test.subjects[index];
    for (unsigned j=0; j<2; ++j) {
        execution_t *p=&s->physical[j];
        if (!emit("EXEC","subject=%u point=%u id=%llu life=%llu mask=%u slot=%u apic=%u "
                  "sequence=%llu at=%llu runs=%llu",index,j,U(p->id),U(p->life),s->mask,
                  p->slot,p->apic,U(p->sequence),U(p->at),U(p->runs))) return false;
    }
    for (unsigned j=0; j<s->collected; ++j) {
        task_snapshot_t *t=&s->cut[j].row;
        if (!emit("ROW","subject=%u point=%u id=%llu life=%llu now=%llu class=%d state=%u "
                  "on=%u cur=%u last=%u end=%llu first=%u count=%u restricted=%u "
                  "runtime=%llu runs=%llu wait=%llu kind=%u active=%u exit=%u reason=%u",
                  index,j,U(t->id),U(t->lifecycle_generation),U(s->cut[j].now),t->task_class,
                  t->state,t->on_cpu,t->current_cpu_slot,t->last_run_slot,U(t->last_run_end_ns),
                  t->first_allowed_cpu,t->allowed_count,t->affinity_restricted,
                  U(t->runtime_ns_total),U(t->schedule_count),U(t->wait_generation),
                  t->wait_kind,t->wait_active,t->exit_started,t->exit_reason)) return false;
    }
    balance_wake_t *w=&s->wake;
    return emit("WAKE","subject=%u id=%llu life=%llu wait=%llu last=%u target=%u published=%u "
                "waker=%u offered=%u deliveries=%u cell=%llu consumed=%llu",index,U(w->owner.id),
                U(w->owner.lifecycle_generation),U(w->wait),w->last,w->target,w->published,
                w->waker,w->offered,w->deliveries,U(w->cell),U(w->consumed));
}

int task_monitor_test_run(void)
{
    if (g_cpu_count!=4 || __atomic_exchange_n(&busy,1,__ATOMIC_ACQ_REL)) return 1;
    memset(&test,0,sizeof(test));
    test.start=clock_monotonic_ns();
    test.deadline=test.start+UINT64_C(20000000000);
    sem_init(&test.finished,0);
    for (unsigned i=0; i<SUBJECTS; ++i) sem_init(&test.subjects[i].gate,0);
    if (!emit("BEGIN","schema=%u cpus=%u",TASK_SNAPSHOT_SCHEMA,g_cpu_count) ||
        !create("monitor-reader",observer,NULL,1,false,&test.observer)) {
        STORE(busy,0);
        return 1;
    }
    sem_wait(&test.finished);

    task_handle_t handles[4]={test.observer};
    unsigned count=1;
    for (unsigned i=0; i<SUBJECTS; ++i)
        if (test.subjects[i].handle.id) handles[count++]=test.subjects[i].handle;
    if (test.holder.id) handles[count++]=test.holder;
    accounttest_worker_quiescence_t q={0};
    if (!accounttest_wait_workers_reaped(handles,count,30000,&q) || q.handles_gone!=count ||
        q.free_inflight) {
        (void)emit("ERROR","code=25 made=%u gone=%u",count,q.handles_gone);
        return 1;
    }
    if (count!=4 || test.occupied>=test.subjects[MOBILE].physical[1].at ||
        test.released<test.subjects[MOBILE].physical[1].at) fail(26);
    task_snapshot_result_t result={0};
    if (page(&result)) {
        for (unsigned i=0; i<count; ++i) {
            task_affinity_t policy;
            if (scheduler_snapshot_affinity(handles[i],&policy)) fail(27);
            for (unsigned j=0; j<result.written; ++j)
                if (test.page[j].id==handles[i].id &&
                    test.page[j].lifecycle_generation==handles[i].lifecycle_generation) fail(28);
        }
    }
    bool ok=report(FIXED) && report(MOBILE) &&
        emit("END","reader=%llu rlife=%llu holder=%llu hlife=%llu occupied=%llu released=%llu "
             "gone=%u inflight=%llu now=%llu retries=%u error=%u",
             U(test.observer.id),U(test.observer.lifecycle_generation),U(test.holder.id),
             U(test.holder.lifecycle_generation),U(test.occupied),U(test.released),q.handles_gone,
             U(q.free_inflight),U(result.sample_time_ns),test.retries,READ(test.error)) &&
        !READ(test.error);
    STORE(busy,0);
    return ok ? 0 : 1;
}
#endif
