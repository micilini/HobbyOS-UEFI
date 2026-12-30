#include "image_snapshot_test.h"
#include "image_walk.h"
#include "kernel_stack.h"
#include "guard_probe.h"
#include "../core/scheduler.h"
#include "../drivers/timer.h"
#include "../libc/memory.h"
#include "../smp/cpu_request.h"

/* Permanent storage and handles survive any failed or unfinished worker. */
#define SNAPSHOT_CHILDREN 8u
#define SNAPSHOT_OBSERVATIONS 32u
static struct {
    task_handle_t writer,children[SNAPSHOT_CHILDREN];
    stack_owner_view_t owners[SNAPSHOT_CHILDREN];
    uint32_t owner,armed,opened,created,entered,done,release,failed,retired;
    uint32_t observing,overlap;
    uint64_t deadline,reader_cpus,writer_cpus,child_cpus;
} g_snapshot_test;

static void sample(uint64_t *mask)
{
    scheduler_cpu_pin_t pin={0};
    if (!scheduler_cpu_pin(&pin)) {
        __atomic_store_n(&g_snapshot_test.failed,1,__ATOMIC_RELEASE);return;
    }
    if (pin.slot<64) __atomic_fetch_or(mask,UINT64_C(1)<<pin.slot,__ATOMIC_RELAXED);
    scheduler_cpu_unpin(&pin);
}

static void child(void *argument)
{
    unsigned i=(unsigned)(uintptr_t)argument;
    scheduler_cpu_pin_t pin={0};
    bool ok=i<SNAPSHOT_CHILDREN && scheduler_cpu_pin(&pin);
    if (ok) {
        ok=pin.task && kernel_stack_read(pin.task->stack_owner.slot,&g_snapshot_test.owners[i]) &&
            g_snapshot_test.owners[i].generation==pin.task->stack_owner.generation &&
            g_snapshot_test.owners[i].state==STACK_LIVE;
        scheduler_cpu_unpin(&pin);
    }
    if (!ok) __atomic_store_n(&g_snapshot_test.failed,1,__ATOMIC_RELEASE);
    sample(&g_snapshot_test.child_cpus);
    __atomic_fetch_add(&g_snapshot_test.entered,1,__ATOMIC_RELEASE);
}

static void writer(void *unused)
{
    (void)unused;
    while (!__atomic_load_n(&g_snapshot_test.opened,__ATOMIC_ACQUIRE)) {
        if (timer_get_uptime_ms()>=g_snapshot_test.deadline) goto fail;
        timer_sleep(1);
    }
    for (unsigned i=0;i<SNAPSHOT_CHILDREN;++i) {
        sample(&g_snapshot_test.writer_cpus);
        uint32_t overlapping=__atomic_load_n(&g_snapshot_test.observing,__ATOMIC_ACQUIRE);
        task_create_options_t options={.name="snapshot-child",.task_class=TASK_CLASS_NORMAL,.flags=TASK_FLAG_SYSTEM};
        if (!thread_create_ex_handle(child,(void *)(uintptr_t)i,&options,&g_snapshot_test.children[i])) goto fail;
        if (overlapping && overlapping==__atomic_load_n(&g_snapshot_test.observing,__ATOMIC_ACQUIRE))
            __atomic_fetch_add(&g_snapshot_test.overlap,1,__ATOMIC_RELAXED);
        __atomic_store_n(&g_snapshot_test.created,i+1,__ATOMIC_RELEASE);
        timer_sleep(2);
    }
    while (timer_get_uptime_ms()<g_snapshot_test.deadline) {
        unsigned retired=0;
        if (__atomic_load_n(&g_snapshot_test.entered,__ATOMIC_ACQUIRE)==SNAPSHOT_CHILDREN) {
            for (unsigned i=0;i<SNAPSHOT_CHILDREN;++i) {
                task_snapshot_t task;stack_owner_view_t owner;
                const stack_owner_view_t *before=&g_snapshot_test.owners[i];
                if (!scheduler_snapshot_task_by_handle(g_snapshot_test.children[i],&task) &&
                    kernel_stack_read(before->slot,&owner) && owner.generation>=before->generation &&
                    (owner.generation>before->generation ||
                     (owner.state==STACK_FREE && owner.retirement_generation))) ++retired;
            }
        }
        if (retired==SNAPSHOT_CHILDREN) {
            __atomic_store_n(&g_snapshot_test.retired,retired,__ATOMIC_RELEASE);
            __atomic_store_n(&g_snapshot_test.done,1,__ATOMIC_RELEASE);
            while (!__atomic_load_n(&g_snapshot_test.release,__ATOMIC_ACQUIRE)) {
                if (timer_get_uptime_ms()>=g_snapshot_test.deadline) goto fail;
                timer_sleep(1);
            }
            return;
        }
        timer_sleep(2);
    }
fail:
    __atomic_store_n(&g_snapshot_test.failed,1,__ATOMIC_RELEASE);
    __atomic_store_n(&g_snapshot_test.done,1,__ATOMIC_RELEASE);
}

void image_snapshot_test_checkpoint(void)
{
    uint32_t armed=1;
    if (!__atomic_compare_exchange_n(&g_snapshot_test.armed,&armed,0,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED)) return;
    /* Owner views have been captured. No paging/scheduler lock is held and
     * interrupts remain enabled while a real task publishes a changed owner. */
    __atomic_store_n(&g_snapshot_test.opened,1,__ATOMIC_RELEASE);
    while (!__atomic_load_n(&g_snapshot_test.created,__ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&g_snapshot_test.failed,__ATOMIC_ACQUIRE) &&
           timer_get_uptime_ms()<g_snapshot_test.deadline) timer_sleep(1);
}

int image_snapshot_test_run(void)
{
    uint32_t empty=0;
    if (!cpu_request_context_allowed() || !__atomic_compare_exchange_n(&g_snapshot_test.owner,&empty,1,false,
        __ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) return 1;
    /* A single finite invocation per boot, including a failed invocation. */
    g_snapshot_test.deadline=timer_get_uptime_ms()+60000;
    task_create_options_t options={.name="snapshot-writer",.task_class=TASK_CLASS_NORMAL,.flags=TASK_FLAG_SYSTEM};
    if (!thread_create_ex_handle(writer,NULL,&options,&g_snapshot_test.writer)) return 1;
    __atomic_store_n(&g_snapshot_test.armed,1,__ATOMIC_RELEASE);
    unsigned transient=0,stable=0;bool ok=true;
    image_snapshot_diagnostic_t first={0};
    for (unsigned i=0;i<SNAPSHOT_OBSERVATIONS;++i) {
        image_walk_result_t out,before;image_snapshot_diagnostic_t d;
        memset(&out,0xa5,sizeof(out));before=out;
        sample(&g_snapshot_test.reader_cpus);
        __atomic_store_n(&g_snapshot_test.observing,i+1,__ATOMIC_RELEASE);
        image_snapshot_status_t status=paging_image_observe(&out,NULL,NULL,NULL,&d);
        __atomic_store_n(&g_snapshot_test.observing,0,__ATOMIC_RELEASE);
        if (!i) first=d;
        if (status==IMAGE_SNAPSHOT_TRANSIENT) {++transient;ok&=!memcmp(&out,&before,sizeof(out));}
        else if (status==IMAGE_SNAPSHOT_OK) {++stable;ok&=out.complete;}
        else ok=false;
        timer_sleep(1);
    }
    while (!__atomic_load_n(&g_snapshot_test.done,__ATOMIC_ACQUIRE) &&
           timer_get_uptime_ms()<g_snapshot_test.deadline) timer_sleep(2);
    image_walk_result_t out;image_snapshot_report_t report;
    image_snapshot_status_t final=paging_image_collect(&out,&report);
    bool linked=false;
    for (unsigned i=0;i<SNAPSHOT_CHILDREN;++i) {
        const stack_owner_view_t *v=&g_snapshot_test.owners[i];
        linked|=first.reason==IMAGE_REASON_OWNER_CHANGED && first.slot==v->slot && first.generation<=v->generation;
        ok=stack_test_emit("[IMAGE_SNAPSHOT][CHILD] index=%u task=%llu lifecycle=%llu slot=%u generation=%llu physical=%llx\n",
            i,(unsigned long long)g_snapshot_test.children[i].id,
            (unsigned long long)g_snapshot_test.children[i].lifecycle_generation,v->slot,
            (unsigned long long)v->generation,(unsigned long long)v->physical) && ok;
    }
    ok&=linked && first.status==IMAGE_SNAPSHOT_TRANSIENT &&
        (first.reason==IMAGE_REASON_OWNER_CHANGED || first.consistency==IMAGE_REASON_EPOCH_CHANGED) &&
        transient && __atomic_load_n(&g_snapshot_test.overlap,__ATOMIC_ACQUIRE) &&
        __atomic_load_n(&g_snapshot_test.retired,__ATOMIC_ACQUIRE)==SNAPSHOT_CHILDREN &&
        !__atomic_load_n(&g_snapshot_test.failed,__ATOMIC_ACQUIRE) && final==IMAGE_SNAPSHOT_OK && out.complete;
    __atomic_store_n(&g_snapshot_test.release,1,__ATOMIC_RELEASE);
    task_snapshot_t task;
    while (scheduler_snapshot_task_by_handle(g_snapshot_test.writer,&task) &&
           timer_get_uptime_ms()<g_snapshot_test.deadline) timer_sleep(2);
    ok&=!scheduler_snapshot_task_by_handle(g_snapshot_test.writer,&task);
    ok=stack_test_emit("[IMAGE_SNAPSHOT][TEST] observations=%u children=%u created=%u entered=%u retired=%u overlap=%u transient=%u stable=%u first_status=%u reason=%u consistency=%u slot=%u generation=%llu sequence_before=%llu sequence_after=%llu epoch_before=%llu epoch_after=%llu final=%u attempts=%u reader_cpus=%llx writer_cpus=%llx child_cpus=%llx status=%s\n",
        SNAPSHOT_OBSERVATIONS,SNAPSHOT_CHILDREN,g_snapshot_test.created,g_snapshot_test.entered,g_snapshot_test.retired,
        g_snapshot_test.overlap,transient,stable,first.status,first.reason,first.consistency,first.slot,
        (unsigned long long)first.generation,(unsigned long long)first.sequence_before,(unsigned long long)first.sequence_after,
        (unsigned long long)first.epoch_before,(unsigned long long)first.epoch_after,final,report.attempts,
        (unsigned long long)g_snapshot_test.reader_cpus,(unsigned long long)g_snapshot_test.writer_cpus,
        (unsigned long long)g_snapshot_test.child_cpus,ok ? "PASS" : "FAIL") && ok;
    return ok ? 0 : 1;
}
