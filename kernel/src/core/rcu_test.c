#include "rcu_test.h"
#include "../shell/commands/cmd_kill.h"
#include "rcu.h"
#include "clock.h"
#include "preempt.h"
#include "scheduler.h"
#include "semaphore.h"
#include "task_registry.h"
#include "timers.h"
#include "../apic/lapic.h"
#include "../drivers/timer.h"
#include "../drivers/serial.h"
#include "../memory/guard_probe.h"
#include "../memory/kernel_stack.h"
#include "../shell/commands/cmd_accounttest.h"
#include "../smp/cpu_local.h"

#define LOAD(x) __atomic_load_n(&(x),__ATOMIC_ACQUIRE)
#define SET(x,n) __atomic_store_n(&(x),(n),__ATOMIC_RELEASE)
#define WIDE(x) ((unsigned long long)(x))
#define BURST (4u*RCU_DISPATCH_BUDGET+1u)
#define READER_LIMIT_NS UINT64_C(15000000000)

typedef struct {
    unsigned slot, apic, depth, irq, failed;
    task_handle_t owner;
    uint64_t rendezvous_ns;
} witness_t;

/* Single use per role. Even after a failed rendezvous every timer target
 * and callback node remains live, independent of the worker's lifetime. */
static struct {
    witness_t rows[HOBBYOS_MAX_CPUS];
    task_handle_t handles[HOBBYOS_MAX_CPUS];
    stack_test_batch_t stacks;
    semaphore_t start, done;
    uint64_t deadline;
    unsigned ready, go, entered, used, hold, release, stalled, calls, errors;
    rcu_head_t burst[BURST];
    unsigned seen[BURST];
} trial;

static bool before_deadline(void) { return clock_monotonic_ns()<trial.deadline; }

static void nested(void *arg)
{
    witness_t *w=arg;
    unsigned pins=preempt_count();
    bool ok=!irq_is_enabled() && pins && cpu_local_slot_raw()==w->slot &&
        lapic_get_id()==w->apic && LOAD(w->depth);
    if (rcu_read_lock()) {
        task_registry_reference_t ref;
        if (task_registry_get(w->owner,&ref)!=TASK_REGISTRY_OK ||
            task_registry_put(&ref)!=TASK_REGISTRY_OK) ok=false;
        if (!rcu_read_unlock() || preempt_count()!=pins || irq_is_enabled()) ok=false;
    } else ok=false;
    SET(w->irq,ok?1:2);
}

static void reader(void *arg)
{
    witness_t *w=arg;
    struct timer_node *reserved=timers_test_reserve();
    bool ok=reserved && scheduler_current_task_handle(&w->owner);
    __atomic_add_fetch(&trial.ready,1,__ATOMIC_RELEASE);
    /* Block through creation. Keep the wakeup path preemptible until
     * the driver has posted the last permit, including its own CPU. */
    sem_wait(&trial.start);
    while (!LOAD(trial.go) && before_deadline()) timer_sleep(1);
    if (ok && LOAD(trial.go)==1 && before_deadline() && rcu_read_lock()) {
        irq_flags_t flags=irq_save();
        w->apic=lapic_get_id();
        ok=cpu_local_slot_raw()==w->slot && w->apic==g_cpus[w->slot].apic_id;
        SET(w->depth,1);
        if (!timers_test_publish_reserved(&reserved,nested,w,NULL)) ok=false;
        irq_restore(flags);
        __atomic_add_fetch(&trial.entered,1,__ATOMIC_ACQ_REL);
        while ((LOAD(trial.entered)!=g_cpu_count || !LOAD(w->irq)) && before_deadline())
            spin_cpu_relax();
        w->rendezvous_ns=clock_monotonic_ns();
        if (LOAD(trial.entered)!=g_cpu_count || LOAD(w->irq)!=1 ||
            !w->rendezvous_ns || w->rendezvous_ns>=trial.deadline) ok=false;
        SET(w->depth,0);
        if (!rcu_read_unlock() || !irq_is_enabled() || preempt_count()) ok=false;
    } else ok=false;
    timers_test_discard(reserved);
    w->failed=!ok;
    sem_signal(&trial.done);
}

static void held_reader(void *arg)
{
    (void)arg;
    if (rcu_read_lock()) {
        SET(trial.hold,1);
        while (!LOAD(trial.release) && before_deadline()) spin_cpu_relax();
        bool released=LOAD(trial.release);
        if (!rcu_read_unlock() || !released) SET(trial.errors,1);
    } else SET(trial.errors,1);
    sem_signal(&trial.done);
}

static bool spawn(unsigned index, unsigned slot, void (*entry)(void *))
{
    cpu_topology_mask_t mask={0};
    if (!smp_add(&mask,slot)) return false;
    task_create_options_t options={.name="rcu-reader",.task_class=TASK_CLASS_NORMAL,
                                  .flags=TASK_FLAG_SYSTEM,.affinity=&mask};
    if (entry==reader) options.test_stack_batch=&trial.stacks;
    trial.rows[index].slot=slot;
    return thread_create_ex_handle(entry,&trial.rows[index],&options,&trial.handles[index]);
}

static bool finish(unsigned made)
{
    for (unsigned i=0;i<made;i++) sem_wait(&trial.done);
    accounttest_worker_quiescence_t quiet={0};
    return made && accounttest_wait_workers_reaped(trial.handles,made,30000,&quiet) &&
        quiet.handles_gone==made && rcu_barrier()==RCU_OK;
}

static void observe(rcu_head_t *head)
{
    unsigned index=head-trial.burst;
    rcu_snapshot_t sample;
    if (!irq_is_enabled() || preempt_count() || index>=BURST ||
        !rcu_snapshot(&sample) || sample.completed<head->target ||
        head->state!=RCU_RUNNING || ++trial.seen[index]!=1 ||
        synchronize_rcu()!=RCU_CONTEXT || rcu_barrier()!=RCU_CONTEXT)
        SET(trial.errors,1);
    __atomic_add_fetch(&trial.calls,1,__ATOMIC_RELEASE);
}

static bool backlog(void)
{
    for (unsigned i=0;i<BURST;i++)
        if (call_rcu(trial.burst+i,observe)!=RCU_OK) return false;
    return true;
}

static bool release_readers(unsigned made,uint64_t run,uint64_t *released)
{
    while (LOAD(trial.ready)<made && before_deadline()) timer_sleep(1);
    for (unsigned i=0;i<made;++i) (void)sem_signal(&trial.start);
    *released=clock_monotonic_ns();
    bool ok=made==g_cpu_count && LOAD(trial.ready)==made &&
        *released>=run && *released<trial.deadline;
    SET(trial.go,ok?1:2);
    return ok;
}

int rcu_test_readers(void)
{
    if (trial.used || trial.stalled || !g_cpu_count || g_cpu_count>HOBBYOS_MAX_CPUS) return 1;
    trial.used=1;
    sem_init(&trial.start,0);
    sem_init(&trial.done,0);
    uint64_t session;
    if (!serial_test_defer_begin(&session)) return 1;
    uint64_t run=clock_monotonic_ns();
    if (!run || run>UINT64_MAX-READER_LIMIT_NS) {
        (void)serial_test_defer_end(session);
        return 1;
    }
    trial.deadline=run+READER_LIMIT_NS;
    unsigned made=0;
    if (kernel_stack_test_batch_prepare(&trial.stacks,g_cpu_count))
        while (made<g_cpu_count && before_deadline() && spawn(made,made,reader)) ++made;
    uint64_t released;
    bool ok=release_readers(made,run,&released);
    kernel_stack_test_batch_close(&trial.stacks);
    if (!finish(made)) ok=false;
    if (!serial_test_defer_end(session)) return 1;
    for (unsigned i=0;i<made;i++) {
        witness_t *w=trial.rows+i;
        stack_handle_t stack=trial.stacks.handles[i];
        if (w->failed || w->rendezvous_ns<released || w->rendezvous_ns>=trial.deadline ||
            !stack_test_emit("[RCU][READER] seq=%u run=%llu slot=%u apic=%u "
            "id=%llu lifetime=%llu irq=%u failed=%u stack=%u generation=%llu rendezvous_ns=%llu\n",
            i+1,WIDE(run),w->slot,w->apic,WIDE(w->owner.id),WIDE(w->owner.lifecycle_generation),
            LOAD(w->irq),w->failed,stack.slot,WIDE(stack.generation),WIDE(w->rendezvous_ns))) ok=false;
    }
    if (!backlog() || rcu_barrier()!=RCU_OK || trial.calls!=BURST || trial.errors ||
        synchronize_rcu()!=RCU_OK) ok=false;
    return !stack_test_emit("[RCU][READERS] seq=%u run=%llu cpus=%u entered=%u callbacks=%u "
        "budget=%u valid=%u ready=%u released_ns=%llu\n",made+1,WIDE(run),g_cpu_count,
        trial.entered,trial.calls,RCU_DISPATCH_BUDGET,ok,LOAD(trial.ready),WIDE(released)) || !ok;
}

int rcu_test_stall(void)
{
    if (trial.used || trial.stalled || g_cpu_count<2 || rcu_barrier()!=RCU_OK ||
        synchronize_rcu()!=RCU_OK) return 1;
    trial.stalled=1;
    sem_init(&trial.done,0);
    uint64_t run=clock_monotonic_ns();
    trial.deadline=run+UINT64_C(10000000000);
    rcu_snapshot_t old,held={0},after={0};
    rcu_cpu_snapshot_t cpu={0};
    unsigned slot=g_cpu_count-1;
    if (!rcu_snapshot(&old) || !spawn(0,slot,held_reader)) return 1;
    while (!LOAD(trial.hold) && before_deadline()) timer_sleep(1);
    bool ok=LOAD(trial.hold) && backlog();
    while (ok && before_deadline()) {
        if (!rcu_snapshot(&held)) { ok=false;break; }
        if (held.warnings!=old.warnings) break;
        timer_sleep(1);
    }
    unsigned prior=LOAD(trial.calls);
    ok=ok && before_deadline() && held.warnings==old.warnings+1 &&
        smp_has(&held.pending_set,slot) && smp_first(&held.pending_set)==slot && held.completed<held.announced &&
        held.age_ns>=RCU_STALL_NS && held.queued>=BURST && !prior &&
        rcu_cpu_snapshot(slot,&cpu) && cpu.depth && cpu.ack<held.announced;
    SET(trial.release,1);
    if (!finish(1) || !rcu_snapshot(&after) || after.completed<held.announced ||
        LOAD(trial.calls)!=BURST || LOAD(trial.errors)) ok=false;
    return !stack_test_emit("[RCU][HELD] seq=1 run=%llu slot=%u apic=%u epoch=%llu "
        "age_ns=%llu warnings=%llu pending=%u depth=%u ack=%llu queued=%u prior=%u "
        "completed=%llu callbacks=%u valid=%u\n",WIDE(run),slot,cpu.apic,WIDE(held.announced),
        WIDE(held.age_ns),WIDE(held.warnings-old.warnings),held.pending,cpu.depth,WIDE(cpu.ack),
        held.queued,prior,WIDE(after.completed),LOAD(trial.calls),ok) || !ok;
}

int rcu_test_report(void)
{
    rcu_snapshot_t s;
    task_reaper_stats_t stats;
    uint64_t run=clock_monotonic_ns();
    scheduler_reaper_stats_snapshot(&stats);
    if (!rcu_snapshot(&s) || !stack_test_emit("[RCU][STATE] schema=1 seq=1 run=%llu "
        "context=task coherence=sampled participants=%u pending=%u announced=%llu "
        "completed=%llu requested=%llu age_ns=%llu warnings=%llu reserved=%u queued=%u running=%u "
        "claimed=%llu retired=%llu freeing=%llu inflight=%llu reaped=%llu refused=%llu\n",
        WIDE(run),s.participants,s.pending,WIDE(s.announced),WIDE(s.completed),WIDE(s.requested),
        WIDE(s.age_ns),WIDE(s.warnings),s.reserved,s.queued,s.running,WIDE(stats.claimed),
        WIDE(stats.retired_pending),WIDE(stats.free_running),WIDE(stats.free_inflight),
        WIDE(stats.reaped),WIDE(stats.reservation_refusals))) return 1;
    /* Schema 1 retains the low 32 bits. These rows share its sampled cut. */
    if (s.participant_count > 32)
        for (unsigned i=0;i<smp_words(s.participant_count);++i)
            if (!stack_test_emit("[RCU][MASK] run=%llu cpus=%u word=%u pending=0x%llx\n",
                    WIDE(run),s.participant_count,i,WIDE(s.pending_set.words[i]))) return 1;
    for (unsigned i=0;i<g_cpu_count;i++) {
        rcu_cpu_snapshot_t row;
        if (!rcu_cpu_snapshot(i,&row) || !stack_test_emit("[RCU][CPU] seq=%u run=%llu "
            "slot=%u apic=%u depth=%u ack=%llu sections=%llu irq=%llu reserved=%u "
            "queued=%u running=%u submitted=%llu completed=%llu refused=%llu\n",i+2,WIDE(run),i,
            row.apic,row.depth,WIDE(row.ack),WIDE(row.sections),WIDE(row.interrupt_sections),
            row.reserved,row.queued,row.running,WIDE(row.submitted),WIDE(row.completed),
            WIDE(row.refused))) return 1;
    }
    return 0;
}

int rcu_test_kill(void)
{
    char *args[]={"kill","1",NULL};
    task_identity_snapshot_t before,after;
    if (task_registry_identity(1,&before)!=TASK_REGISTRY_OK ||
        !(before.flags&TASK_FLAG_IDLE)) return 1;
    int status=cmd_kill(2,args);
    bool ok=status==KILL_CLI_PROTECTED && task_registry_identity(1,&after)==TASK_REGISTRY_OK &&
        before.handle.lifecycle_generation==after.handle.lifecycle_generation && before.flags==after.flags;
    return !stack_test_emit("[RCU][KILL] seq=1 run=%llu pid=1 lifetime=%llu status=%u valid=%u\n",
        WIDE(clock_monotonic_ns()),WIDE(before.handle.lifecycle_generation),(unsigned)status,ok) || !ok;
}
