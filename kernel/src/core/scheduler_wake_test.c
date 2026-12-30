#include "scheduler.h"
#include "preempt.h"
#include "clock.h"
#include "../smp/cpu_local.h"
#include "../drivers/timer.h"
#include "../drivers/serial.h"
#include "../libc/string.h"

/* Persistent storage is quarantined after any incomplete worker lifetime. */
static struct {
    task_handle_t subject, observer;
    task_snapshot_t departure, completion, resumed;
    uint64_t deadline_ns;
    uint32_t busy, ready, observer_running, done[2], error, waker;
    scheduler_wake_status_t first, duplicate;
    task_wait_result_t result;
} fixture;

static void fail(uint32_t reason)
{
    uint32_t expected=0;
    (void)__atomic_compare_exchange_n(&fixture.error,&expected,reason,false,
                                      __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
}

static bool phase(uint32_t expected)
{
    for (uint32_t attempt=0;attempt<10000000u;++attempt) {
        if (scheduler_wake_test_phase()==expected) return true;
        if (clock_monotonic_ns()>=fixture.deadline_ns) break;
        spin_cpu_relax();
    }
    fail(10+expected);return false;
}

static bool ready(void)
{
    /* A timer wake for either worker can target the observer after it
     * pins. Keep both workers schedulable through the rendezvous. */
    while (!__atomic_load_n(&fixture.ready,__ATOMIC_ACQUIRE) &&
        clock_monotonic_ns()<fixture.deadline_ns) schedule_voluntary();
    return __atomic_load_n(&fixture.ready,__ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&fixture.error,__ATOMIC_ACQUIRE);
}

static void subject(void *unused)
{
    (void)unused;
    if (ready()) {
        /* The hold may run on the sole BSP clockevent CPU. Establish a
         * resident peer before masking interrupts; a sleeping peer would
         * otherwise depend on the clockevent that this fixture holds. */
        while (!__atomic_load_n(&fixture.observer_running,__ATOMIC_ACQUIRE) &&
               clock_monotonic_ns()<fixture.deadline_ns) schedule_voluntary();
        if (!__atomic_load_n(&fixture.observer_running,__ATOMIC_ACQUIRE)) {
            fail(9);
            __atomic_store_n(&fixture.done[0],1,__ATOMIC_RELEASE);
            return;
        }
        scheduler_wait_admission_t admission;
        if (!scheduler_wake_test_arm(fixture.subject,fixture.deadline_ns) ||
            !scheduler_wait_admit(&admission,0)) fail(1);
        else {
            irq_flags_t flags=irq_save();task_block_token_t token;
            if (!scheduler_prepare_block(NULL,TASK_BLOCKED,TASK_WAIT_GENERIC,0,&token,&admission)) fail(2);
            else fixture.result=scheduler_commit_block(&token);
            irq_restore(flags);
            if (!scheduler_snapshot_task_by_handle(fixture.subject,&fixture.resumed)) fail(3);
        }
    }
    __atomic_store_n(&fixture.done[0],1,__ATOMIC_RELEASE);
}

static void observer(void *unused)
{
    (void)unused;
    if (ready()) {
        /* Preserve observer progress while the causal completion hold makes
         * INTERACTIVE eligible. IRQ accounting remains enabled. */
        preempt_disable();fixture.waker=cpu_local_slot_raw();
        __atomic_store_n(&fixture.observer_running,1,__ATOMIC_RELEASE);
        if (phase(1) && scheduler_snapshot_task_by_handle(fixture.subject,&fixture.departure)) {
            task_snapshot_t *row=&fixture.departure;
            if (!row->on_cpu || row->state!=TASK_BLOCKED || row->wake_reason!=TASK_WAKE_NONE ||
                row->current_cpu_slot==fixture.waker) fail(4);
            fixture.first=scheduler_wake_task_by_identity(row->id,row->lifecycle_generation,
                row->wait_generation,TASK_WAKE_SIGNAL);
            fixture.duplicate=scheduler_wake_task_by_identity(row->id,row->lifecycle_generation,
                row->wait_generation,TASK_WAKE_TIMEOUT);
        } else fail(5);
        scheduler_wake_test_release(1);
        if (!phase(2) || !scheduler_snapshot_task_by_handle(fixture.subject,&fixture.completion)) fail(6);
        else {
            task_snapshot_t *row=&fixture.completion;
            if (row->on_cpu || row->state!=TASK_BLOCKED || row->transition!=TASK_TRANSITION_WAKE ||
                row->wake_intent.stage!=TASK_WAKE_INTENT_COMPLETION ||
                row->wake_intent.destination_slot!=fixture.waker || !row->deferred_ready ||
                row->queue_membership!=TASK_QUEUE_NONE || row->wake_reason!=TASK_WAKE_SIGNAL) fail(7);
        }
        scheduler_wake_test_release(2);preempt_enable();
    }
    __atomic_store_n(&fixture.done[1],1,__ATOMIC_RELEASE);
}

static bool terminal(task_handle_t handle,uint64_t deadline)
{
    if (!handle.id) return true;
    do {
        task_snapshot_t row;
        if (!scheduler_snapshot_task_by_handle(handle,&row) ||
            (row.state==TASK_ZOMBIE && !row.on_cpu && row.cleanup_done &&
             row.lifecycle_notify_completed && !row.wait_active)) return true;
        timer_sleep(1);
    } while (clock_monotonic_ns()<deadline);
    return false;
}

int scheduler_wake_test_run(void)
{
    uint32_t expected=0;
    if (g_cpu_count<3 || !__atomic_compare_exchange_n(&fixture.busy,&expected,1,false,
        __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return 1;
    fixture.deadline_ns=clock_monotonic_ns()+UINT64_C(3000000000);
    /* Both real workers share two allowed slots. The resident observer
     * and departing owner must occupy different slots. Extra idle cache
     * peers cannot turn this waker-specific proof into a different trial. */
    cpu_topology_mask_t pair={0};
    task_mask_add(&pair,0);
    task_mask_add(&pair,1);
    task_create_options_t options={.name="wake-subject",.task_class=TASK_CLASS_INTERACTIVE,
                                   .affinity=&pair,
                                   .flags=TASK_FLAG_SYSTEM|TASK_FLAG_KILL_PROTECTED};
    bool created=thread_create_ex_handle(subject,NULL,&options,&fixture.subject);
    options.name="wake-observer";options.task_class=TASK_CLASS_NORMAL;
    created=created && thread_create_ex_handle(observer,NULL,&options,&fixture.observer);
    if (!created) fail(8);
    __atomic_store_n(&fixture.ready,1,__ATOMIC_RELEASE);
    uint64_t cleanup_deadline=fixture.deadline_ns+UINT64_C(5000000000);
    bool finished=terminal(fixture.subject,cleanup_deadline);
    finished=terminal(fixture.observer,cleanup_deadline) && finished;
    bool ok=created && finished && __atomic_load_n(&fixture.done[0],__ATOMIC_ACQUIRE) &&
        __atomic_load_n(&fixture.done[1],__ATOMIC_ACQUIRE) && !__atomic_load_n(&fixture.error,__ATOMIC_ACQUIRE) &&
        fixture.first==SCHED_WAKE_WON && fixture.duplicate==SCHED_WAKE_NO_MATCH &&
        fixture.result==TASK_WAIT_RESULT_OK && fixture.resumed.on_cpu &&
        fixture.resumed.wake_intent.stage==TASK_WAKE_INTENT_NONE &&
        fixture.resumed.wake_intent.sequence==fixture.completion.wake_intent.sequence &&
        fixture.resumed.wake_intent.destination_slot==fixture.waker &&
        fixture.completion.wake_intent.source_slot==fixture.departure.current_cpu_slot;
    uint32_t boundary_error=scheduler_wake_test_error();
    ok=ok && !boundary_error && __atomic_load_n(&fixture.observer_running,__ATOMIC_ACQUIRE);
    if (ok) ok=scheduler_wake_test_disarm();
    char line[640];
    int size=ksnprintf(line,sizeof(line),
        "[WAKE][RESULT] schema=2 task=%llu life=%llu wait=%llu sequence=%llu source=%u destination=%u waker=%u winner=%u duplicate=%u departure_on_cpu=%u completion_on_cpu=%u completion_stage=%u resumed_slot=%u consumed=%u terminal=%u observer_ready=%u boundary_error=%u error=%u status=%s\n",
        (unsigned long long)fixture.subject.id,(unsigned long long)fixture.subject.lifecycle_generation,
        (unsigned long long)fixture.completion.wait_generation,
        (unsigned long long)fixture.completion.wake_intent.sequence,
        fixture.completion.wake_intent.source_slot,fixture.completion.wake_intent.destination_slot,
        fixture.waker,fixture.first,fixture.duplicate,fixture.departure.on_cpu,fixture.completion.on_cpu,
        fixture.completion.wake_intent.stage,fixture.resumed.current_cpu_slot,
        fixture.resumed.wake_intent.stage==TASK_WAKE_INTENT_NONE,finished,
        __atomic_load_n(&fixture.observer_running,__ATOMIC_ACQUIRE),boundary_error,
        __atomic_load_n(&fixture.error,__ATOMIC_ACQUIRE),ok?"PASS":"FAIL");
    if (size<0 || (size_t)size>=sizeof(line)) ok=false;
    else serial_write_all(line);
    /* One finite invocation per boot. Even success does not rearm implicitly. */
    return ok?0:1;
}
