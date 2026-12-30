#include "remote_wake_test.h"
#include "scheduler.h"
#include "preempt.h"
#include "clock.h"
#include "../apic/lapic.h"
#include "../smp/cpu_local.h"
#include "../drivers/timer.h"
#include "../drivers/serial.h"
#include "../libc/string.h"

/* Single use. A failed run never lends worker storage to another attempt. */
static struct {
    uint32_t busy, start, ready, error, finished, held_ok, resumed;
    uint64_t deadline;
    cpu_slot_t source[2];
    uint32_t apic[2], destination_apic;
    task_handle_t producer[2], holder;
    remote_wake_receipt_t receipt[2];
} test;

static void fail(uint32_t code)
{
    uint32_t clear=0;
    (void)__atomic_compare_exchange_n(&test.error,&clear,code,false,
                                      __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
}

static bool await(uint32_t *word, uint32_t expected)
{
    do {
        if (__atomic_load_n(&test.error,__ATOMIC_ACQUIRE)) return false;
        if (__atomic_load_n(word,__ATOMIC_ACQUIRE)==expected) return true;
        /* A fixture member waiting for a resident peer must not rely on a
         * timer wake routed through a CPU already pinned in this rendezvous. */
        schedule_voluntary();
    } while (clock_monotonic_ns()<test.deadline);
    fail(1);
    return false;
}

static void subject(void *argument)
{
    unsigned i=(uintptr_t)argument;
    scheduler_wait_admission_t admission;
    if (!scheduler_wait_admit(&admission,0)) { fail(2); return; }
    irq_flags_t flags=irq_save();
    task_block_token_t token;
    if (cpu_local_slot_raw()!=g_remote_hold.target ||
        !scheduler_prepare_block(NULL,TASK_BLOCKED,TASK_WAIT_GENERIC,0,&token,&admission))
        fail(3);
    else {
        __atomic_store_n(&g_remote_hold.wait[i],token.wait_generation,__ATOMIC_RELEASE);
        if (__atomic_load_n(&test.error,__ATOMIC_ACQUIRE))
            scheduler_abort_block(&token,TASK_WAKE_CANCELLED);
        else if (scheduler_commit_block(&token)!=TASK_WAIT_RESULT_OK ||
                 !scheduler_remote_test_current(&test.receipt[i])) fail(4);
        else __atomic_fetch_or(&test.resumed,1u<<i,__ATOMIC_RELEASE);
    }
    irq_restore(flags);
}

static void sender(void *argument)
{
    unsigned i=(uintptr_t)argument;
    if (!await(&test.start,1)) return;
    preempt_disable();
    if (!irq_is_enabled() || cpu_local_slot_raw()!=test.source[i] || preempt_count()!=1) fail(5);
    test.apic[i]=lapic_get_id();
    __atomic_fetch_or(&test.ready,1u<<i,__ATOMIC_ACQ_REL);
    for (unsigned n=0;n<10000000u && clock_monotonic_ns()<test.deadline;++n) {
        if (__atomic_load_n(&g_remote_hold.held,__ATOMIC_ACQUIRE)) break;
        if (__atomic_load_n(&test.error,__ATOMIC_ACQUIRE)) break;
        spin_cpu_relax();
    }
    if (!__atomic_load_n(&g_remote_hold.held,__ATOMIC_ACQUIRE)) fail(6);
    else {
        task_handle_t task=g_remote_hold.subject[i];
        irq_flags_t flags=irq_save();
        scheduler_wake_status_t status=scheduler_wake_task_by_identity(task.id,
            task.lifecycle_generation,g_remote_hold.wait[i],TASK_WAKE_SIGNAL);
        if (status!=SCHED_WAKE_WON ||
            !scheduler_ipi_test_publication(g_remote_hold.target,&g_remote_hold.sent[i]) ||
            __atomic_load_n(&g_remote_hold.released,__ATOMIC_ACQUIRE)) fail(7);
        __atomic_fetch_or(&g_remote_hold.returned,1u<<i,__ATOMIC_ACQ_REL);
        irq_restore(flags);
    }
    preempt_enable();
}

static void holder(void *unused)
{
    (void)unused;
    if (await(&test.start,1) && await(&test.ready,3)) {
        test.destination_apic=lapic_get_id();
        if (!scheduler_remote_test_hold()) fail(8);
        else test.held_ok=1;
    }
    __atomic_store_n(&test.finished,1,__ATOMIC_RELEASE);
}

static bool parked(unsigned i)
{
    task_snapshot_t row;
    do {
        uint64_t wait=__atomic_load_n(&g_remote_hold.wait[i],__ATOMIC_ACQUIRE);
        if (wait && scheduler_snapshot_task_by_handle(g_remote_hold.subject[i],&row) &&
            row.wait_generation==wait && row.state==TASK_BLOCKED && !row.on_cpu &&
            row.last_cpu_slot==g_remote_hold.target && row.wake_reason==TASK_WAKE_NONE) return true;
        timer_sleep(1);
    } while (clock_monotonic_ns()<test.deadline && !__atomic_load_n(&test.error,__ATOMIC_ACQUIRE));
    return false;
}

static bool terminal(task_handle_t handle, uint64_t deadline)
{
    if (!handle.id) return true;
    task_snapshot_t row;
    do {
        if (!scheduler_snapshot_task_by_handle(handle,&row) ||
            (row.state==TASK_ZOMBIE && !row.on_cpu && row.cleanup_done &&
             row.lifecycle_notify_completed && !row.wait_active)) return true;
        timer_sleep(1);
    } while (clock_monotonic_ns()<deadline);
    return false;
}

static bool create(void)
{
    task_create_options_t options={.name="remote-subject",.task_class=TASK_CLASS_NORMAL,
        .flags=TASK_FLAG_SYSTEM,.test_cpu_plus_one=g_remote_hold.target+1};
    for (uintptr_t i=0;i<2;++i)
        if (!thread_create_ex_handle(subject,(void *)i,&options,&g_remote_hold.subject[i])) return false;
    for (uintptr_t i=0;i<2;++i) {
        options.name="remote-sender";
        options.test_cpu_plus_one=test.source[i]+1;
        if (!thread_create_ex_handle(sender,(void *)i,&options,&test.producer[i])) return false;
    }
    options.name="remote-holder";
    options.test_cpu_plus_one=g_remote_hold.target+1;
    return thread_create_ex_handle(holder,NULL,&options,&test.holder) && parked(0) && parked(1);
}

static bool report(unsigned i)
{
    remote_wake_hold_t *hold=&g_remote_hold;
    const reschedule_publication_t *p=&hold->sent[i];
    const remote_wake_receipt_t *r=&test.receipt[i];
    bool ok=p->task.id==hold->subject[i].id &&
        p->task.lifecycle_generation==hold->subject[i].lifecycle_generation &&
        p->source==test.source[i] && p->notice.destination==hold->target &&
        p->notice.apic==test.destination_apic && p->wait_generation==hold->wait[i] &&
        p->wake_sequence && p->cell_generation && p->notice.sequence &&
        r->generation==p->cell_generation && r->slot==hold->target && r->ready;
    char line[544];
    int length=ksnprintf(line,sizeof(line),
        "[REMOTE_WAKE][MEMBER] index=%u task=%llu life=%llu wait=%llu wake=%llu producer=%llu producer_life=%llu source=%u source_apic=%u destination=%u apic=%u cell=%u generation=%llu request=%llu action=%u drain=%llu slot=%u ready=%llu status=%s\n",
        i,(unsigned long long)p->task.id,(unsigned long long)p->task.lifecycle_generation,
        (unsigned long long)p->wait_generation,(unsigned long long)p->wake_sequence,
        (unsigned long long)test.producer[i].id,(unsigned long long)test.producer[i].lifecycle_generation,
        p->source,test.apic[i],hold->target,test.destination_apic,p->cell,
        (unsigned long long)p->cell_generation,(unsigned long long)p->notice.sequence,p->notice.action,
        (unsigned long long)r->generation,r->slot,(unsigned long long)r->ready,ok?"PASS":"FAIL");
    if (length<=0 || (size_t)length>=sizeof(line)) return false;
    serial_write_all(line);
    return ok;
}

int scheduler_remote_test_run(void)
{
    uint32_t clear=0;
    if (g_cpu_count<4 || !__atomic_compare_exchange_n(&test.busy,&clear,1,false,
        __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return 1;
    cpu_slot_t bsp=smp_bsp_cpu_slot();
    remote_wake_hold_t *hold=&g_remote_hold;
    hold->target=(bsp+1)%g_cpu_count;
    test.source[0]=(bsp+2)%g_cpu_count;
    test.source[1]=(bsp+3)%g_cpu_count;
    test.deadline=clock_monotonic_ns()+UINT64_C(5000000000);
    if (!create()) fail(9);
    __atomic_store_n(&test.start,1,__ATOMIC_RELEASE);
    uint64_t limit=test.deadline+UINT64_C(3000000000);
    /* Keep the supervising shell asleep for the complete bounded window.
     * A periodic interactive wake to a pinned sender could otherwise block
     * NORMAL admission for the holder until the sender times out. */
    uint64_t now=clock_monotonic_ns();
    if (now<limit && !__atomic_load_n(&test.error,__ATOMIC_ACQUIRE))
        timer_sleep((limit-now+999999u)/1000000u);
    if (!__atomic_load_n(&test.finished,__ATOMIC_ACQUIRE)) fail(10);
    if (__atomic_load_n(&test.error,__ATOMIC_ACQUIRE))
        for (unsigned i=0;i<2;++i) {
            uint64_t wait=__atomic_load_n(&hold->wait[i],__ATOMIC_ACQUIRE);
            if (wait) (void)scheduler_wake_task_by_identity(hold->subject[i].id,
                hold->subject[i].lifecycle_generation,wait,TASK_WAKE_CANCELLED);
        }
    uint64_t cleanup=limit+UINT64_C(5000000000);
    bool ended=terminal(test.holder,cleanup);
    for (unsigned i=0;i<2;++i) {
        if (!terminal(test.producer[i],cleanup)) ended=false;
        if (!terminal(hold->subject[i],cleanup)) ended=false;
    }
    if (!ended) {
        serial_write_all("[REMOTE_WAKE][INCOMPLETE] worker lifetime\n");
        return 1;
    }
    bool first=report(0),second=report(1);
    bool ok=first && second && !hold->error && !test.error && test.held_ok &&
        hold->staged==3 && hold->overlap==3 && hold->returned==3 && test.resumed==3 &&
        hold->released && hold->lease && hold->before==hold->after &&
        hold->sent[0].cell!=hold->sent[1].cell &&
        hold->sent[0].cell_generation!=hold->sent[1].cell_generation &&
        ((hold->sent[0].notice.action==RESCHEDULE_SEND && hold->sent[1].notice.action==RESCHEDULE_COALESCED) ||
         (hold->sent[1].notice.action==RESCHEDULE_SEND && hold->sent[0].notice.action==RESCHEDULE_COALESCED));
    char line[384];
    int length=ksnprintf(line,sizeof(line),
        "[REMOTE_WAKE][RESULT] schema=1 holder=%llu holder_life=%llu lease=%llu staged=%u overlap=%u returned=%u held=%u released=%u before=%llu after=%llu resumed=%u x2=%u error=%u barrier_error=%u status=%s\n",
        (unsigned long long)test.holder.id,(unsigned long long)test.holder.lifecycle_generation,
        (unsigned long long)hold->lease,hold->staged,hold->overlap,hold->returned,test.held_ok,
        hold->released,(unsigned long long)hold->before,(unsigned long long)hold->after,
        test.resumed,lapic_is_x2apic(),test.error,hold->error,ok?"PASS":"FAIL");
    if (length<=0 || (size_t)length>=sizeof(line)) return 1;
    serial_write_all(line);
    return ok?0:1;
}
