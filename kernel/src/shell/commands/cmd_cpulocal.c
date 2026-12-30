#include "cmd_cpulocal.h"
#include "../../smp/cpu_local.h"
#include "../../core/preempt.h"
#include "../../core/scheduler.h"
#include "../../core/semaphore.h"
#include "../../core/timers.h"
#include "../../core/interrupts.h"
#include "../../core/clock.h"
#include "../../core/panic.h"
#include "../../cpu/cpu_control_snapshot.h"
#include "../../drivers/timer.h"
#include "../../drivers/serial.h"
#include "../../libc/string.h"
#include "../../libc/memory.h"
#include "../../memory/gdt.h"

#ifdef HOBBYOS_SELFTEST
#define LOCAL_TICKS_PER_LEVEL 8u
#define LOCAL_TEST_TIMEOUT_MS 10000u
static uint32_t g_local_busy;
static uint32_t g_local_quarantined;
static semaphore_t g_competitor_start;
static task_handle_t g_competitor, g_subject;
static uint32_t g_subject_done, g_competitor_done, g_subject_ok, g_restore_case;
static scheduler_preempt_sample_t g_samples[5];
static scheduler_preempt_event_t g_event;
static uint32_t g_ready_observed, g_if_observed, g_sample_count;
static uint32_t g_hold_case, g_hold_start, g_hold_entered, g_hold_release;
static uint32_t g_hold_done, g_hold_ok;
static scheduler_preempt_sample_t g_missed;
typedef struct {
    task_handle_t handle;
    uint64_t slots;
    uint32_t samples, errors, done;
} migration_worker_t;
static migration_worker_t g_migration[2*HOBBYOS_MAX_CPUS];
static uint32_t g_migration_release;
static uint32_t g_migration_remaining;
static semaphore_t g_migration_complete;
typedef struct {
    task_handle_t handle, subject;
    uint64_t deadline_ms, begin_ns, witness_ns, end_ns;
    uint32_t origin, holder_slot, resumed_slot;
    uint32_t published, created, entered, released, done, error;
} migration_pressure_t;
static migration_pressure_t g_migration_pressure;
static spinlock_t g_contention_lock = SPINLOCK_INITIALIZER(LOCK_CLASS_LOCAL_CONTENTION);
static uint32_t g_contention_owned, g_contention_done, g_contention_ok;
static uint32_t g_contention_release;
static uint32_t g_contention_owner_slot, g_contention_waiter_slot;
static uint64_t g_contention_ticks;

static bool sample(scheduler_preempt_sample_t *out)
{
    irq_flags_t f = irq_save();
    bool ok = scheduler_preempt_sample(out);
    if (ok) out->caller_if=(f & 512u) != 0;
    irq_restore(f);
    return ok;
}

static int identity_check(void)
{
    const cpu_control_capture_t *capture = cpu_control_snapshot();
    if (!capture) return 1;
    bool ok = capture->complete && !capture->error_mask;
    uint64_t previous = 0;
    for (uint32_t slot=0; slot<g_cpu_count; ++slot) {
        const cpu_control_sample_t *s=&capture->cpus[slot];
        const cpu_local_t *area=cpu_local_remote(slot);
        bool valid = s->local_valid && area && s->gs_base==(uintptr_t)area &&
            s->local_self==s->gs_base && s->local_slot==slot &&
            s->local_apic==g_cpus[slot].apic_id && s->local_active &&
            s->local_first_switch && !(s->gs_base % CPU_LOCAL_ALIGNMENT) &&
            (!slot || s->gs_base-previous==sizeof(cpu_local_t));
        previous=s->gs_base; ok=ok && valid;
        char line[384];
        int n=ksnprintf(line,sizeof(line),
            "[CPU_LOCAL][SAMPLE] generation=%llu slot=%u apic=%u base=0x%llx self=0x%llx raw_slot=%u raw_apic=%u count=%u active=%u first_switch=%llu valid=%u\n",
            (unsigned long long)capture->generation,slot,s->apic_id,
            (unsigned long long)s->gs_base,(unsigned long long)s->local_self,
            s->local_slot,s->local_apic,s->local_count,s->local_active,
            (unsigned long long)s->local_first_switch,valid);
        if (n<0 || (size_t)n>=sizeof(line)) ok=false; else serial_write_all(line);
    }
    cpu_control_snapshot_release();
    serial_write_all(ok ? "[CPU_LOCAL][CHECK] PASS\n" : "[CPU_LOCAL][CHECK] FAIL\n");
    return ok ? 0 : 1;
}

static void competitor(void *unused)
{
    (void)unused;
    if (sem_wait_interruptible(&g_competitor_start)==TASK_WAIT_RESULT_OK)
        __atomic_store_n(&g_competitor_done,1,__ATOMIC_RELEASE);
}

static void scheduler_holder(void *unused)
{
    (void)unused;
    uint64_t deadline=clock_monotonic_ms()+LOCAL_TEST_TIMEOUT_MS;
    while (!__atomic_load_n(&g_hold_start,__ATOMIC_ACQUIRE) &&
           clock_monotonic_ms()<deadline) spin_cpu_relax();
    bool ok=__atomic_load_n(&g_hold_start,__ATOMIC_ACQUIRE) &&
        scheduler_preempt_test_hold(&g_hold_entered,&g_hold_release,deadline,g_samples[0].slot);
    __atomic_store_n(&g_hold_ok,ok,__ATOMIC_RELEASE);
    __atomic_store_n(&g_hold_done,1,__ATOMIC_RELEASE);
}

static bool wait_ticks(uint64_t first, uint32_t ticks, uint64_t deadline,
                       const scheduler_preempt_sample_t *entry)
{
    for (;;) {
        scheduler_preempt_sample_t now;
        if (!irq_is_enabled() || !sample(&now) || now.slot!=entry->slot ||
            now.task!=entry->task || now.lifecycle!=entry->lifecycle ||
            now.sequence!=entry->sequence || now.received!=now.charged+now.pending)
            return false;
        if (now.received-first>=ticks) return true;
        if (clock_monotonic_ms()>=deadline) return false;
        spin_cpu_relax();
    }
}

static void subject(void *unused)
{
    (void)unused;
    bool ok=true;
    uint64_t deadline=clock_monotonic_ms()+LOCAL_TEST_TIMEOUT_MS;
    task_snapshot_t competitor_state;
    while (!scheduler_snapshot_task_by_handle(g_competitor,&competitor_state) ||
           competitor_state.state!=TASK_BLOCKED || competitor_state.on_cpu) {
        if (clock_monotonic_ms()>=deadline) { ok=false; break; }
        timer_sleep(1);
    }
    task_handle_t self;
    if (!scheduler_current_task_handle(&self)) ok=false;
    if (ok) {
        preempt_disable();
        ok=scheduler_preempt_watch(self) && sample(&g_samples[0]) && g_samples[0].count==1;
        (void)sem_signal(&g_competitor_start);
        g_ready_observed=scheduler_snapshot_task_by_handle(g_competitor,&competitor_state) &&
            competitor_state.state==TASK_READY && !competitor_state.on_cpu;
        ok=ok && g_ready_observed;
        preempt_disable(); preempt_disable();
        for (uint32_t level=0; level<3; ++level) {
            bool progressed=wait_ticks(g_samples[0].received,
                (level+1)*LOCAL_TICKS_PER_LEVEL,deadline,&g_samples[0]);
            bool captured=sample(&g_samples[level+1]);
            ++g_sample_count;
            g_if_observed+=irq_is_enabled() ? 1u : 0u;
            ok=ok && progressed && captured && g_samples[level+1].count==3-level &&
                g_samples[level+1].need_resched &&
                g_samples[level+1].charged==g_samples[0].charged;
            if (level!=2) preempt_enable();
        }
        if (g_hold_case) {
            __atomic_store_n(&g_hold_start,1,__ATOMIC_RELEASE);
            while (!__atomic_load_n(&g_hold_entered,__ATOMIC_ACQUIRE) &&
                   clock_monotonic_ms()<deadline) spin_cpu_relax();
            ok=ok && __atomic_load_n(&g_hold_entered,__ATOMIC_ACQUIRE);
            preempt_enable();
            irq_flags_t f=irq_save();
            bool captured=scheduler_preempt_sample(&g_missed);
            ok=ok && captured && !g_missed.count && g_missed.need_resched &&
                g_missed.sequence==g_samples[0].sequence &&
                g_missed.deferred_misses>g_samples[0].deferred_misses &&
                g_missed.charged==g_samples[0].charged;
            __atomic_store_n(&g_hold_release,1,__ATOMIC_RELEASE);
            irq_restore(f);
        } else if (g_restore_case) {
            irq_flags_t f=irq_save();
            preempt_enable();
            bool captured=scheduler_preempt_sample(&g_samples[4]);
            ok=ok && captured && !irq_is_enabled() && !g_samples[4].count &&
                g_samples[4].need_resched &&
                g_samples[4].sequence==g_samples[0].sequence;
            irq_restore(f);
        } else preempt_enable();
        /* A real scheduler trylock miss retains the request. Observe the first
         * subsequent handoff without injecting a yield or sleeping. The watch
         * remains armed across an empty read; a tick-origin switch is accepted
         * only with a witnessed deferred trylock miss after the entry sample. */
        bool event=false;
        do {
            event=scheduler_preempt_watch_result(&g_event,false);
            if (event) break;
            spin_cpu_relax();
        } while (clock_monotonic_ms()<deadline);
        (void)scheduler_preempt_watch_result(&g_event,true);
        bool origin=g_event.reason==3 || (g_event.reason==2 &&
            g_event.misses>g_samples[0].deferred_misses);
        ok=ok && event && origin && g_event.checks>g_samples[0].deferred_checks &&
            g_event.state_locks==2 && g_event.lock_set_verified &&
            g_event.count==g_event.state_locks+1u &&
            g_event.task==self.id && g_event.lifecycle==self.lifecycle_generation &&
            g_event.slot==g_samples[0].slot &&
            g_event.sequence==g_samples[0].sequence+1 &&
            g_event.charged==g_event.received && !g_event.pending &&
            g_event.next_task!=self.id && !preempt_count() && irq_is_enabled();
        while (!__atomic_load_n(&g_competitor_done,__ATOMIC_ACQUIRE) && clock_monotonic_ms()<deadline)
            spin_cpu_relax();
        ok=ok && __atomic_load_n(&g_competitor_done,__ATOMIC_ACQUIRE);
    } else (void)sem_signal(&g_competitor_start);
    __atomic_store_n(&g_subject_ok,ok,__ATOMIC_RELEASE);
    __atomic_store_n(&g_subject_done,1,__ATOMIC_RELEASE);
}

/* While a worker is pinned waiting for a NORMAL peer, a timed wake of
 * the INTERACTIVE supervisor might be published to that very worker.
 * Retain the one millisecond observation interval without requiring the
 * held CPU to drain. Yield only from the blockable supervisor context. */
static void local_supervisor_poll(uint64_t deadline, bool peer_hold)
{
    if (!peer_hold || g_cpu_count==1) {
        timer_sleep(1);
        return;
    }
    uint64_t start=clock_monotonic_ms();
    if (start>=deadline) return;
    do {
        schedule_voluntary();
    } while (clock_monotonic_ms()==start);
}

static int preemption_check(bool restore, bool held)
{
    if (held && g_cpu_count<2) return 1;
    g_subject_done=g_competitor_done=g_subject_ok=0;
    g_ready_observed=g_if_observed=g_sample_count=0;
    g_restore_case=restore;
    g_hold_case=held;
    g_hold_start=g_hold_entered=g_hold_release=g_hold_done=g_hold_ok=0;
    memset(&g_missed,0,sizeof(g_missed));
    memset(g_samples,0,sizeof(g_samples)); memset(&g_event,0,sizeof(g_event));
    sem_init(&g_competitor_start,0);
    cpu_slot_t slot=smp_bsp_cpu_slot();
    task_create_options_t options={.name="local-competitor",.task_class=TASK_CLASS_NORMAL,
        .flags=TASK_FLAG_SYSTEM,.test_cpu_plus_one=slot+1};
    bool made=thread_create_ex_handle(competitor,NULL,&options,&g_competitor);
    options.name="local-preemption";
    if (!made || !thread_create_ex_handle(subject,NULL,&options,&g_subject)) {
        if (made) (void)sem_signal(&g_competitor_start);
        g_local_quarantined=1;
        return 1;
    }
    if (held) {
        options.name="local-scheduler-holder";
        options.test_cpu_plus_one=(slot+1)%g_cpu_count+1;
        if (!thread_create_ex(scheduler_holder,NULL,&options)) {
            g_local_quarantined=1;
            return 1;
        }
    }
    uint64_t deadline=clock_monotonic_ms()+LOCAL_TEST_TIMEOUT_MS;
    while (!__atomic_load_n(&g_subject_done,__ATOMIC_ACQUIRE) && clock_monotonic_ms()<deadline)
        local_supervisor_poll(deadline,held);
    bool ok=__atomic_load_n(&g_subject_done,__ATOMIC_ACQUIRE) &&
        __atomic_load_n(&g_subject_ok,__ATOMIC_ACQUIRE);
    if (held) {
        while (!__atomic_load_n(&g_hold_done,__ATOMIC_ACQUIRE) && clock_monotonic_ms()<deadline)
            local_supervisor_poll(deadline,held);
        ok=ok && __atomic_load_n(&g_hold_done,__ATOMIC_ACQUIRE) &&
            __atomic_load_n(&g_hold_ok,__ATOMIC_ACQUIRE);
    }
    if (!__atomic_load_n(&g_subject_done,__ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&g_competitor_done,__ATOMIC_ACQUIRE) ||
        (held && !__atomic_load_n(&g_hold_done,__ATOMIC_ACQUIRE))) {
        /* Buffers remain owned by the late workers. Never print a racing
         * snapshot or let the next command reuse their state after timeout. */
        g_local_quarantined=1;
        serial_write_all("[CPU_LOCAL][TIMEOUT] state=quarantined\n");
        return 1;
    }
    for (uint32_t i=0;i<5;++i) {
        scheduler_preempt_sample_t *s=&g_samples[i]; char line[512];
        int n=ksnprintf(line,sizeof(line),
            "[CPU_LOCAL][PREEMPT] restore=%u index=%u task=%llu lifecycle=%llu slot=%u apic=%u count=%u if=%u request=%u sequence=%llu received=%llu charged=%llu pending=%llu deferred=%llu checks=%llu misses=%llu quantum=%d\n",
            restore,i,(unsigned long long)s->task,(unsigned long long)s->lifecycle,
            s->slot,s->apic,s->count,s->caller_if,s->need_resched,(unsigned long long)s->sequence,
            (unsigned long long)s->received,(unsigned long long)s->charged,
            (unsigned long long)s->pending,(unsigned long long)s->deferred_ticks,
            (unsigned long long)s->deferred_checks,(unsigned long long)s->deferred_misses,s->quantum);
        if (n<0 || (size_t)n>=sizeof(line)) ok=false; else serial_write_all(line);
    }
    char line[512];
    if (held) {
        int n=ksnprintf(line,sizeof(line),
            "[CPU_LOCAL][SCHED_BUSY] task=%llu slot=%u count=%u request=%u sequence=%llu received=%llu charged=%llu pending=%llu checks=%llu misses=%llu holder=%u\n",
            (unsigned long long)g_missed.task,g_missed.slot,g_missed.count,g_missed.need_resched,
            (unsigned long long)g_missed.sequence,(unsigned long long)g_missed.received,
            (unsigned long long)g_missed.charged,(unsigned long long)g_missed.pending,
            (unsigned long long)g_missed.deferred_checks,(unsigned long long)g_missed.deferred_misses,g_hold_ok);
        if (n<0 || (size_t)n>=sizeof(line)) ok=false;else serial_write_all(line);
    }
    int n=ksnprintf(line,sizeof(line),
        "[CPU_LOCAL][DEFERRED] restore=%u from=%llu lifecycle=%llu next=%llu next_lifecycle=%llu slot=%u apic=%u sequence=%llu received=%llu charged=%llu pending=%llu checks=%llu misses=%llu count=%u reason=%u ready=%u if_samples=%u levels=%u competitor=%u schema=2 state_locks=%u lock_set_verified=%u status=%s\n",
        restore,(unsigned long long)g_event.task,(unsigned long long)g_event.lifecycle,
        (unsigned long long)g_event.next_task,(unsigned long long)g_event.next_lifecycle,
        g_event.slot,g_event.apic,(unsigned long long)g_event.sequence,
        (unsigned long long)g_event.received,(unsigned long long)g_event.charged,
        (unsigned long long)g_event.pending,(unsigned long long)g_event.checks,
        (unsigned long long)g_event.misses,g_event.count,g_event.reason,g_ready_observed,
        g_if_observed,g_sample_count,g_competitor_done,g_event.state_locks,
        g_event.lock_set_verified,ok ? "PASS" : "FAIL");
    if (n<0 || (size_t)n>=sizeof(line)) ok=false; else serial_write_all(line);
    return ok ? 0 : 1;
}

static void locks_expect(bool valid,const char *stage,const char **first_failure)
{
    if (!valid && !*first_failure) *first_failure=stage;
}

static bool locks_running_subject(const task_snapshot_t *value,task_handle_t subject)
{
    return value->schema==TASK_SNAPSHOT_SCHEMA && value->id==subject.id &&
        value->lifecycle_generation==subject.lifecycle_generation &&
        value->state==TASK_RUNNING && value->on_cpu && !value->is_idle &&
        value->current_cpu_slot<g_cpu_count && !value->wait_active &&
        value->wait_kind==TASK_WAIT_NONE && value->queue_membership==TASK_QUEUE_NONE &&
        !value->deferred_ready && value->transition==TASK_TRANSITION_NONE;
}

static int locks_check(void)
{
    spinlock_t a=SPINLOCK_INITIALIZER(LOCK_CLASS_LOCAL_OUTER);
    spinlock_t b=SPINLOCK_INITIALIZER(LOCK_CLASS_LOCAL_INNER);
    const char *first_failure=NULL;
    locks_expect(irq_is_enabled() && !preempt_count(),"entry",&first_failure);
    spin_lock(&a);
    locks_expect(preempt_count()==1 && irq_is_enabled(),"outer-lock",&first_failure);
    spin_lock(&b);
    locks_expect(preempt_count()==2,"inner-lock",&first_failure);
    locks_expect(!spin_trylock(&a) && preempt_count()==2,"try-owned",&first_failure);
    irq_flags_t untouched=0xabc;
    locks_expect(!spin_trylock_irqsave(&a,&untouched) && untouched==0xabc &&
        preempt_count()==2 && irq_is_enabled(),"try-irqsave",&first_failure);
    spin_unlock(&b); locks_expect(preempt_count()==1,"inner-release",&first_failure);
    spin_unlock(&a); locks_expect(!preempt_count(),"outer-release",&first_failure);
    irq_flags_t f=spin_lock_irqsave(&a);
    locks_expect(!irq_is_enabled() && preempt_count()==1,"irqsave",&first_failure);
    spin_unlock_irqrestore(&a,f);
    locks_expect(irq_is_enabled() && !preempt_count(),"irqrestore",&first_failure);
    f=irq_save(); irq_flags_t nested=spin_lock_irqsave(&a);
    spin_unlock_irqrestore(&a,nested);
    locks_expect(!irq_is_enabled() && !preempt_count(),"nested-irqrestore",&first_failure);
    irq_restore(f);
    preempt_disable();
    /* This scope stabilizes only the subject CPU. Other CPUs may prepare waits;
     * the subject's generation detects even a local prepare followed by abort. */
    task_handle_t subject=TASK_HANDLE_INVALID;
    task_snapshot_t before={0},after={0};
    bool identified=scheduler_current_task_handle(&subject);
    bool before_valid=identified && scheduler_snapshot_task_by_handle(subject,&before);
    locks_expect(before_valid && locks_running_subject(&before,subject),
        "subject-before",&first_failure);
    semaphore_t blocked={0}; sem_init(&blocked,0);
    task_wait_result_t semaphore_result=sem_wait_interruptible(&blocked);
    locks_expect(semaphore_result==TASK_WAIT_RESULT_ERROR,"semaphore-admission",&first_failure);
    task_wait_result_t timer_result=timer_sleep_interruptible(1);
    locks_expect(timer_result==TASK_WAIT_RESULT_ERROR,"timer-admission",&first_failure);
    bool after_valid=identified && scheduler_snapshot_task_by_handle(subject,&after);
    locks_expect(after_valid && locks_running_subject(&after,subject),
        "subject-after",&first_failure);
    locks_expect(before_valid && after_valid && before.wait_generation==after.wait_generation,
        "subject-wait-generation",&first_failure);
    locks_expect(before_valid && after_valid && before.schedule_count==after.schedule_count &&
        before.current_cpu_slot==after.current_cpu_slot && before.runqueue_slot==after.runqueue_slot &&
        before.runqueue_generation==after.runqueue_generation,"subject-execution",&first_failure);
    locks_expect(preempt_count()==1 && irq_is_enabled(),"wait-scope",&first_failure);
    preempt_enable();
    lock_validator_retire(&blocked.lock);lock_validator_retire(&b);lock_validator_retire(&a);
    bool ok=first_failure==NULL;
    if (!ok) {
        char line[384];
        int n=ksnprintf(line,sizeof(line),
            "[CPU_LOCAL][LOCKS_FAILURE] schema=1 stage=%s task=%llu lifecycle=%llu before=%u after=%u wait_before=%llu wait_after=%llu semaphore=%u timer=%u\n",
            first_failure,(unsigned long long)subject.id,(unsigned long long)subject.lifecycle_generation,
            before_valid,after_valid,(unsigned long long)before.wait_generation,
            (unsigned long long)after.wait_generation,(unsigned)semaphore_result,(unsigned)timer_result);
        if (n>=0 && (size_t)n<sizeof(line)) serial_write_all(line);
        else serial_write_all("[CPU_LOCAL][LOCKS_FAILURE] schema=1 stage=diagnostic-format\n");
    }
    serial_write_all(ok ? "[CPU_LOCAL][LOCKS] PASS\n" : "[CPU_LOCAL][LOCKS] FAIL\n");
    return ok ? 0 : 1;
}

static void migration_pressure_error(uint32_t error)
{
    uint32_t expected=0;
    (void)__atomic_compare_exchange_n(&g_migration_pressure.error,&expected,error,false,
                                     __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
}

static void migration_pressure_worker(void *unused)
{
    (void)unused;
    migration_pressure_t *pressure=&g_migration_pressure;
    while (!__atomic_load_n(&pressure->published,__ATOMIC_ACQUIRE) &&
           clock_monotonic_ms()<pressure->deadline_ms) schedule_voluntary();
    if (!__atomic_load_n(&pressure->published,__ATOMIC_ACQUIRE)) {
        migration_pressure_error(1);__atomic_store_n(&pressure->done,1,__ATOMIC_RELEASE);return;
    }
    preempt_disable();
    task_handle_t current;cpu_slot_t slot;uint64_t base;
    bool valid=cpu_local_validate_current(&slot,&base) &&
        scheduler_current_task_handle(&current) && current.id==pressure->handle.id &&
        current.lifecycle_generation==pressure->handle.lifecycle_generation &&
        slot==pressure->origin && base==(uintptr_t)cpu_local_self_raw() &&
        preempt_count()==1 && irq_is_enabled();
    if (!valid) migration_pressure_error(2);
    else {
        pressure->holder_slot=slot;pressure->begin_ns=clock_monotonic_ns();
        __atomic_store_n(&pressure->entered,1,__ATOMIC_RELEASE);
        /* Only this laboratory worker keeps its CPU occupied. Interrupts and
         * owner-local accounting continue; no task, queue or object lock is
         * held. The ordinary selector must pull the unbound READY subject. */
        while (!__atomic_load_n(&pressure->released,__ATOMIC_ACQUIRE) &&
               clock_monotonic_ms()<pressure->deadline_ms) spin_cpu_relax();
        pressure->end_ns=clock_monotonic_ns();
        if (!__atomic_load_n(&pressure->released,__ATOMIC_ACQUIRE)) migration_pressure_error(3);
    }
    preempt_enable();
    __atomic_store_n(&pressure->done,1,__ATOMIC_RELEASE);
}

static bool migration_pressure_begin(cpu_slot_t origin, task_handle_t subject)
{
    migration_pressure_t *pressure=&g_migration_pressure;
    pressure->origin=origin;pressure->subject=subject;
    task_create_options_t options={.name="local-migration-pressure",.task_class=TASK_CLASS_NORMAL,
        .flags=TASK_FLAG_SYSTEM,.test_cpu_plus_one=origin+1};
    if (!thread_create_ex_handle(migration_pressure_worker,NULL,&options,&pressure->handle)) {
        migration_pressure_error(4);return false;
    }
    __atomic_store_n(&pressure->created,1,__ATOMIC_RELEASE);
    __atomic_store_n(&pressure->published,1,__ATOMIC_RELEASE);
    while (!__atomic_load_n(&pressure->entered,__ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&pressure->done,__ATOMIC_ACQUIRE) &&
           clock_monotonic_ms()<pressure->deadline_ms) schedule_voluntary();
    if (!__atomic_load_n(&pressure->entered,__ATOMIC_ACQUIRE)) {
        migration_pressure_error(5);__atomic_store_n(&pressure->released,1,__ATOMIC_RELEASE);return false;
    }
    return true;
}

static bool migration_pressure_witness(cpu_slot_t slot, task_handle_t current)
{
    migration_pressure_t *pressure=&g_migration_pressure;
    bool valid=__atomic_load_n(&pressure->entered,__ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&pressure->done,__ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&pressure->error,__ATOMIC_ACQUIRE) && slot!=pressure->origin &&
        current.id==pressure->subject.id &&
        current.lifecycle_generation==pressure->subject.lifecycle_generation;
    pressure->resumed_slot=slot;pressure->witness_ns=clock_monotonic_ns();
    if (!valid) migration_pressure_error(6);
    __atomic_store_n(&pressure->released,1,__ATOMIC_RELEASE);
    return valid;
}

static void migration_alarm(void *unused)
{
    (void)unused;
    (void)sem_signal(&g_migration_complete);
}

static void migration_worker(void *opaque)
{
    migration_worker_t *worker=opaque;
    while (!__atomic_load_n(&g_migration_release,__ATOMIC_ACQUIRE)) schedule_voluntary();
    for (uint32_t i=0;i<128;++i) {
        preempt_disable();
        cpu_local_t *local=cpu_local_self_raw();
        cpu_slot_t independent=CPU_SLOT_INVALID; uint64_t base;
        task_handle_t current=TASK_HANDLE_INVALID;
        bool ok=cpu_local_validate_current(&independent,&base) &&
            scheduler_current_task_handle(&current) &&
            current.id==worker->handle.id && current.lifecycle_generation==worker->handle.lifecycle_generation &&
            independent==local->slot && base==(uintptr_t)local && local->self==local &&
            local==cpu_local_remote(independent) && preempt_count()==1 && irq_is_enabled();
        if (ok) worker->slots|=UINT64_C(1)<<independent; else ++worker->errors;
        ++worker->samples;
        bool subject=worker==&g_migration[0] && g_cpu_count>1;
        if (subject && i==64 && !migration_pressure_witness(independent,current)) ++worker->errors;
        preempt_enable();
        if (subject && i==63 &&
            (!ok || !migration_pressure_begin(independent,worker->handle))) ++worker->errors;
        schedule_voluntary();
    }
    /* The last sampler wakes the supervisor only after the pressure
     * witness. Its done flag also covers the entire signal operation. */
    if (__atomic_sub_fetch(&g_migration_remaining,1,__ATOMIC_ACQ_REL)==0)
        (void)sem_signal(&g_migration_complete);
    __atomic_store_n(&worker->done,1,__ATOMIC_RELEASE);
}

static int migration_check(void)
{
    if (g_cpu_count > 64u) return 2; /* fixed-width laboratory report */
    g_migration_release=0; memset(g_migration,0,sizeof(g_migration));
    memset(&g_migration_pressure,0,sizeof(g_migration_pressure));
    uint64_t deadline=clock_monotonic_ms()+LOCAL_TEST_TIMEOUT_MS;
    g_migration_pressure.deadline_ms=deadline;
    sem_init(&g_migration_complete,0);
    uint32_t made=0, wanted=g_cpu_count*2;
    for (;made<wanted;++made) {
        if (!thread_create_named_handle(migration_worker,&g_migration[made],
                "local-migration",&g_migration[made].handle)) break;
    }
    /* A yielding INTERACTIVE supervisor becomes READY again at finish.
     * While one CPU is held, it can repeatedly preempt the NORMAL worker
     * that must release that CPU. A periodic wake can itself land behind
     * the hold. Block once, with an alarm for the original deadline. */
    timer_handle_t alarm={0};
    uint64_t now=clock_monotonic_ms();
    bool armed=made && now<deadline &&
        timers_add_callback(deadline-now,migration_alarm,NULL,&alarm);
    g_migration_remaining=made;
    __atomic_store_n(&g_migration_release,1,__ATOMIC_RELEASE);
    bool signaled=armed && sem_wait_interruptible(&g_migration_complete)==TASK_WAIT_RESULT_OK;
    bool cancelled=armed && timers_cancel(alarm)==TIMER_CANCELLED;
    /* A claimed callback can still signal. Quarantine the static objects
     * on every ambiguous exit, even if all sampler flags are already set. */
    bool complete=signaled && cancelled &&
        !__atomic_load_n(&g_migration_remaining,__ATOMIC_ACQUIRE);
    uint32_t done=0;
    bool holder_finished=false;
    do {
        done=0; for (uint32_t i=0;i<made;++i) done+=__atomic_load_n(&g_migration[i].done,__ATOMIC_ACQUIRE);
        holder_finished=!__atomic_load_n(&g_migration_pressure.created,__ATOMIC_ACQUIRE) ||
                         __atomic_load_n(&g_migration_pressure.done,__ATOMIC_ACQUIRE);
        if (!complete) break;
        if (done==made && holder_finished) {
            complete=clock_monotonic_ms()<deadline;
            break;
        }
        if (clock_monotonic_ms()>=deadline) break;
        timer_sleep(1);
    } while (true);
    if (!complete || done!=made || !holder_finished) {
        __atomic_store_n(&g_migration_pressure.released,1,__ATOMIC_RELEASE);
        g_local_quarantined=1;
        /* A late worker still owns its rows. Report only acquire observations. */
        char line[224];
        int size=ksnprintf(line,sizeof(line),
            "[CPU_LOCAL][MIGRATION_TIMEOUT] schema=1 made=%u done=%u created=%u entered=%u holder_done=%u error=%u\n",
            made,done,__atomic_load_n(&g_migration_pressure.created,__ATOMIC_ACQUIRE),
            __atomic_load_n(&g_migration_pressure.entered,__ATOMIC_ACQUIRE),
            __atomic_load_n(&g_migration_pressure.done,__ATOMIC_ACQUIRE),
            __atomic_load_n(&g_migration_pressure.error,__ATOMIC_ACQUIRE));
        if (size>0 && (size_t)size<sizeof(line)) serial_write_all(line);
        return 1;
    }
    uint64_t all=0; uint32_t migrated=0; bool ok=made==wanted;
    if (g_cpu_count>1) {
        migration_pressure_t *p=&g_migration_pressure;char line[640];
        bool witness=p->created && p->entered && p->released && p->done && !p->error &&
            p->origin<g_cpu_count && p->holder_slot==p->origin && p->resumed_slot<g_cpu_count &&
            p->resumed_slot!=p->origin && p->handle.id && p->handle.lifecycle_generation &&
            p->handle.id!=g_migration[0].handle.id && p->subject.id==g_migration[0].handle.id &&
            p->subject.lifecycle_generation==g_migration[0].handle.lifecycle_generation &&
            p->begin_ns<=p->witness_ns && p->witness_ns<=p->end_ns;
        int n=ksnprintf(line,sizeof(line),
            "[CPU_LOCAL][MIGRATION_PRESSURE] schema=1 task=%llu lifecycle=%llu holder=%llu holder_lifecycle=%llu origin=%u holder_cpu=%u resumed=%u sample=64 entered=%u released=%u done=%u error=%u begin_ns=%llu witness_ns=%llu end_ns=%llu valid=%u\n",
            (unsigned long long)p->subject.id,(unsigned long long)p->subject.lifecycle_generation,
            (unsigned long long)p->handle.id,(unsigned long long)p->handle.lifecycle_generation,
            p->origin,p->holder_slot,p->resumed_slot,p->entered,p->released,p->done,p->error,
            (unsigned long long)p->begin_ns,(unsigned long long)p->witness_ns,(unsigned long long)p->end_ns,witness);
        if (n<0 || (size_t)n>=sizeof(line)) ok=false;else serial_write_all(line);
        ok=ok && witness;
    }
    for (uint32_t i=0;i<made;++i) {
        migration_worker_t *w=&g_migration[i]; char line[320];
        int n=ksnprintf(line,sizeof(line),
            "[CPU_LOCAL][MIGRATION] index=%u task=%llu lifecycle=%llu slots=0x%llx samples=%u errors=%u\n",
            i,(unsigned long long)w->handle.id,(unsigned long long)w->handle.lifecycle_generation,
            (unsigned long long)w->slots,w->samples,w->errors);
        if (n<0 || (size_t)n>=sizeof(line)) ok=false; else serial_write_all(line);
        all|=w->slots; migrated+=(w->slots && (w->slots&(w->slots-1))) ? 1u : 0u;
        ok=ok && w->samples==128 && !w->errors;
    }
    ok=ok && all==(UINT64_MAX>>(64u-g_cpu_count)) && (g_cpu_count==1 || migrated);
    serial_write_all(ok ? "[CPU_LOCAL][MIGRATION_CHECK] PASS\n" : "[CPU_LOCAL][MIGRATION_CHECK] FAIL\n");
    return ok ? 0 : 1;
}

static void contention_owner(void *unused)
{
    (void)unused;
    while (!__atomic_load_n(&g_contention_release,__ATOMIC_ACQUIRE)) schedule_voluntary();
    spin_lock(&g_contention_lock);
    scheduler_preempt_sample_t start,end;
    bool ok=sample(&start) && start.count==1 && irq_is_enabled();
    g_contention_owner_slot=start.slot;
    __atomic_store_n(&g_contention_owned,1,__ATOMIC_RELEASE);
    uint64_t deadline=clock_monotonic_ms()+LOCAL_TEST_TIMEOUT_MS;
    while (!spinlock_waiter_present(&g_contention_lock) &&
           clock_monotonic_ms()<deadline) spin_cpu_relax();
    ok=ok && spinlock_waiter_present(&g_contention_lock) &&
        wait_ticks(start.received,8,deadline,&start) && sample(&end);
    g_contention_ticks=ok ? end.received-start.received : 0;
    spin_unlock(&g_contention_lock);
    __atomic_fetch_and(&g_contention_ok,ok ? 1u : 0u,__ATOMIC_ACQ_REL);
    __atomic_add_fetch(&g_contention_done,1,__ATOMIC_RELEASE);
}

static void contention_waiter(void *unused)
{
    (void)unused;
    while (!__atomic_load_n(&g_contention_release,__ATOMIC_ACQUIRE)) schedule_voluntary();
    uint64_t deadline=clock_monotonic_ms()+LOCAL_TEST_TIMEOUT_MS;
    while (!__atomic_load_n(&g_contention_owned,__ATOMIC_ACQUIRE) && clock_monotonic_ms()<deadline)
        schedule_voluntary();
    spin_lock(&g_contention_lock);
    g_contention_waiter_slot=cpu_local_slot_raw();
    bool ok=irq_is_enabled() && preempt_count()==1 &&
        g_contention_waiter_slot!=g_contention_owner_slot;
    spin_unlock(&g_contention_lock);
    ok=ok && !preempt_count() && irq_is_enabled();
    __atomic_fetch_and(&g_contention_ok,ok ? 1u : 0u,__ATOMIC_ACQ_REL);
    __atomic_add_fetch(&g_contention_done,1,__ATOMIC_RELEASE);
}

static int contention_check(void)
{
    if (g_cpu_count<2) return 2;
    g_contention_owned=g_contention_done=g_contention_release=0; g_contention_ok=1; g_contention_ticks=0;
    spinlock_init_named(&g_contention_lock, LOCK_CLASS_LOCAL_CONTENTION);
    if (!spinlock_test_observer_begin(&g_contention_lock,1)) return 1;
    cpu_slot_t bsp=smp_bsp_cpu_slot(); task_handle_t a,b;
    task_create_options_t option={.name="local-lock-owner",.task_class=TASK_CLASS_NORMAL,
        .flags=TASK_FLAG_SYSTEM,.test_cpu_plus_one=bsp+1};
    if (!thread_create_ex_handle(contention_owner,NULL,&option,&a)) return 1;
    option.name="local-lock-waiter"; option.test_cpu_plus_one=((bsp+1)%g_cpu_count)+1;
    if (!thread_create_ex_handle(contention_waiter,NULL,&option,&b)) { g_local_quarantined=1;return 1; }
    __atomic_store_n(&g_contention_release,1,__ATOMIC_RELEASE);
    uint64_t deadline=clock_monotonic_ms()+LOCAL_TEST_TIMEOUT_MS;
    while (__atomic_load_n(&g_contention_done,__ATOMIC_ACQUIRE)!=2 && clock_monotonic_ms()<deadline)
        local_supervisor_poll(deadline,true);
    if (g_contention_done!=2) { g_local_quarantined=1;return 1; }
    spinlock_test_observation_t observed;
    bool ok=spinlock_test_observer_end(&g_contention_lock,&observed) && g_contention_ok &&
        observed.observations==2 && observed.contended==1 && observed.unmasked==2 &&
        !observed.preempt_violations && !observed.violations && g_contention_ticks>=8;
    char line[384];
    int n=ksnprintf(line,sizeof(line),
        "[CPU_LOCAL][CONTENTION] owner=%u waiter=%u observations=%llu contended=%llu unmasked=%llu preempt_violations=%llu ticks=%llu status=%s\n",
        g_contention_owner_slot,g_contention_waiter_slot,(unsigned long long)observed.observations,
        (unsigned long long)observed.contended,(unsigned long long)observed.unmasked,
        (unsigned long long)observed.preempt_violations,(unsigned long long)g_contention_ticks,ok ? "PASS" : "FAIL");
    if (n<0 || (size_t)n>=sizeof(line)) ok=false; else serial_write_all(line);
    return ok ? 0 : 1;
}

int cmd_cpulocal(int argc,char **argv)
{
    if (argc!=2) return 2;
    uint32_t expected=0;
    if (!__atomic_compare_exchange_n(&g_local_busy,&expected,1,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) return 1;
    int result=2;
    if (!strcmp(argv[1],"check")) result=identity_check();
    else if (!strcmp(argv[1],"preemption")) result=preemption_check(false,false);
    else if (!strcmp(argv[1],"restore")) result=preemption_check(true,false);
    else if (!strcmp(argv[1],"scheduler-busy")) result=preemption_check(false,true);
    else if (!strcmp(argv[1],"locks")) result=locks_check();
    else if (!strcmp(argv[1],"migration")) result=migration_check();
    else if (!strcmp(argv[1],"contention")) result=contention_check();
    else if (!strcmp(argv[1],"underflow")) preempt_enable();
    else if (!strcmp(argv[1],"overflow")) {
        (void)irq_save();
        cpu_local_self_raw()->preempt_count=UINT32_MAX;
        preempt_disable();
    }
    else if (!strcmp(argv[1],"bad-gs")) {
        (void)irq_save();
        serial_write_all("[CPU_LOCAL][FAULT] kind=bad-gs emergency=nmi\n");
        /* Dedicated terminal fixture. This writer is absent from production. */
        __asm__ volatile("wrmsr" :: "c"(CPU_LOCAL_GS_BASE_MSR),"a"(0u),"d"(0u) : "memory");
        if (cpu_local_validate_current(NULL,NULL))
            kpanic("CPU local: corrupt base accepted");
        __asm__ volatile("int $2" ::: "memory");
        kpanic("CPU local: terminal NMI unexpectedly returned");
    }
    else if (!strcmp(argv[1],"late-gdt")) {
        GdtPtr gdtr;
        __asm__ volatile("sgdt %0" : "=m"(gdtr));
        gdt_flush((uintptr_t)&gdtr);
    }
    if (!g_local_quarantined) __atomic_store_n(&g_local_busy,0,__ATOMIC_RELEASE);
    return result;
}
#endif
