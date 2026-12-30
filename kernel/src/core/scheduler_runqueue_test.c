#include "scheduler_runqueue_test.h"
#include "preempt.h"
#include "clock.h"
#include "../drivers/timer.h"
#include "../drivers/serial.h"
#include "../libc/string.h"
#include "../libc/memory.h"

static scheduler_queue_test_pair_t pair;
static uint32_t busy;

static void worker(void *argument)
{
    uint32_t member=(uint32_t)(uintptr_t)argument;
    /* The first pinned peer may own the queue needed by a sleeping
     * second peer. Keep both runnable until all mappings are complete. */
    while (!__atomic_load_n(&pair.resources_ready,__ATOMIC_ACQUIRE) &&
           clock_monotonic_ns()<pair.setup_deadline_ns) schedule_voluntary();
    bool ok=false;
    if (__atomic_load_n(&pair.resources_ready,__ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&pair.first_error,__ATOMIC_ACQUIRE)) {
        preempt_disable();
        ok=scheduler_queue_test_member(&pair,member);
        preempt_enable();
    }
    if (!ok) scheduler_queue_test_error(&pair,3);
    __atomic_store_n(&pair.done[member],1,__ATOMIC_RELEASE);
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

int scheduler_runqueue_test_dump(void)
{
    for (uint32_t slot=0;slot<g_cpu_count;++slot) {
        scheduler_queue_snapshot_t row;
        if (!scheduler_queue_snapshot(slot,&row)) return 1;
        char line[512];
        int size=ksnprintf(line,sizeof(line),
            "[RUNQUEUE][CPU] schema=1 slot=%u apic=%u generation=%llu interactive=%u normal=%u reserved=%u enqueued=%llu dequeued=%llu moved_in=%llu moved_out=%llu reservations=%llu committed=%llu cancelled=%llu handoffs=%llu current=%llu current_life=%llu idle=%llu idle_life=%llu\n",
            row.slot,row.apic,(unsigned long long)row.generation,row.interactive,row.normal,row.reserved,
            (unsigned long long)row.enqueued,(unsigned long long)row.dequeued,
            (unsigned long long)row.moved_in,(unsigned long long)row.moved_out,
            (unsigned long long)row.reservations,(unsigned long long)row.committed,
            (unsigned long long)row.cancelled,(unsigned long long)row.handoffs,
            (unsigned long long)row.current.id,(unsigned long long)row.current.lifecycle_generation,
            (unsigned long long)row.idle.id,(unsigned long long)row.idle.lifecycle_generation);
        if (size<0 || (size_t)size>=sizeof(line)) return 1;
        serial_write_all(line);
    }
    serial_write_all("[RUNQUEUE][SUMMARY] schema=1 consistency=PER_QUEUE_LOCKED status=PASS\n");
    return 0;
}

int scheduler_runqueue_test_run(void)
{
    uint32_t expected=0;
    if (g_cpu_count<3 || !__atomic_compare_exchange_n(&busy,&expected,1,false,
            __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return 1;
    memset(&pair,0,sizeof(pair));
    pair.setup_deadline_ns=clock_monotonic_ns()+UINT64_C(5000000000);
    task_handle_t handles[2]={TASK_HANDLE_INVALID,TASK_HANDLE_INVALID};
    task_create_options_t options={.name="queue-observer",.task_class=TASK_CLASS_NORMAL,
                                   .flags=TASK_FLAG_SYSTEM|TASK_FLAG_KILL_PROTECTED};
    bool created=true;
    for (uint32_t i=0;i<2;++i)
        if (!thread_create_ex_handle(worker,(void *)(uintptr_t)i,&options,&handles[i])) {
            created=false;break;
        }
    if (!created) scheduler_queue_test_error(&pair,4);
    pair.deadline_ns=clock_monotonic_ns()+UINT64_C(3000000000);
    __atomic_store_n(&pair.resources_ready,1,__ATOMIC_RELEASE);
    bool finished=true;
    uint64_t cleanup_deadline=clock_monotonic_ns()+UINT64_C(5000000000);
    /* An INTERACTIVE supervisor wake pending on a pinned observer would
     * prevent admission of the other NORMAL observer. Keep the same hold
     * and cleanup limits and poll terminal state only after this interval. */
    uint64_t now=clock_monotonic_ns();
    if (created && now<pair.deadline_ns)
        timer_sleep((pair.deadline_ns-now+999999u)/1000000u);
    for (uint32_t i=0;i<2;++i) finished=terminal(handles[i],cleanup_deadline) && finished;
    bool ok=created && finished && !__atomic_load_n(&pair.first_error,__ATOMIC_ACQUIRE);
    for (uint32_t i=0;i<2;++i) {
        if (!__atomic_load_n(&pair.done[i],__ATOMIC_ACQUIRE)) {ok=false;continue;}
        ok=ok && pair.overlap[i]==1 && pair.operations[i]==32 &&
            pair.generation_after[i]-pair.generation_before[i]==64 && pair.slot[0]!=pair.slot[1];
        char line[256];
        int size=ksnprintf(line,sizeof(line),
            "[RUNQUEUE][INDEPENDENCE] schema=1 member=%u slot=%u task=%llu life=%llu before=%llu after=%llu operations=%u overlap=%u done=%u\n",
            i,pair.slot[i],(unsigned long long)pair.identity[i].id,
            (unsigned long long)pair.identity[i].lifecycle_generation,
            (unsigned long long)pair.generation_before[i],(unsigned long long)pair.generation_after[i],
            pair.operations[i],pair.overlap[i],pair.done[i]);
        if (size<0 || (size_t)size>=sizeof(line)) ok=false;
        else serial_write_all(line);
        size=ksnprintf(line,sizeof(line),
            "[RUNQUEUE][ADMISSION] schema=1 member=%u attempts=%u busy=%u limit=%u\n",
            i,pair.attempts[i],pair.busy[i],SCHEDULER_QUEUE_TEST_ROUNDS);
        if (size<0 || (size_t)size>=sizeof(line)) ok=false;
        else serial_write_all(line);
    }
    char summary[128];
    int size=ksnprintf(summary,sizeof(summary),
        "[RUNQUEUE][INDEPENDENT_RESULT] schema=1 workers=2 error=%u terminal=%u status=%s\n",
        __atomic_load_n(&pair.first_error,__ATOMIC_ACQUIRE),finished,ok?"PASS":"FAIL");
    if (size<0 || (size_t)size>=sizeof(summary)) ok=false;
    else serial_write_all(summary);
    /* A failed fixture remains quarantined; no next invocation may overwrite
     * a worker whose lifetime was not demonstrated terminal. */
    if (ok) __atomic_store_n(&busy,0,__ATOMIC_RELEASE);
    return ok?0:1;
}
