#ifdef HOBBYOS_SCHED_NEGATIVE_STALE_SLOT_CAPTURE
#ifndef HOBBYOS_SELFTEST
#error "The stale-entry preparation requires SELFTEST"
#endif
#include "scheduler.h"
#include "preempt.h"
#include "clock.h"
#include "../smp/cpu_local.h"
#include "../smp/smp_boot.h"
#include "../apic/lapic.h"
#include "../drivers/timer.h"
#include "../drivers/serial.h"
#include "../libc/string.h"
/* The former pause-only mutant depended on spontaneous migration between
 * occupied local queues. This single-use subject instead makes an actual
 * INTERACTIVE task eligible remotely while a bounded NORMAL holder occupies
 * its previous CPU. Production placement and class admission are unchanged. */
static struct {
    task_handle_t subject, holder;
    uint64_t deadline_ns, entered_ns, arrived_ns, done_ns;
    uint32_t busy, published, claimed, entered, released, done, error;
    cpu_slot_t source, destination;
    uint32_t source_apic, destination_apic;
} g_stale_entry;

static bool scheduler_stale_entry_online(cpu_slot_t slot)
{
    const SmpCpuInfo *cpu=smp_cpu_by_slot_const(slot);
    return cpu && __atomic_load_n(&cpu->state,__ATOMIC_ACQUIRE)==CPU_STATE_ONLINE &&
        scheduler_cpu_irq_preemption_enabled(slot);
}

static void scheduler_stale_entry_error(uint32_t reason)
{
    uint32_t expected=0;
    (void)__atomic_compare_exchange_n(&g_stale_entry.error,&expected,reason,false,
                                      __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
}

static void scheduler_stale_entry_holder(void *unused)
{
    (void)unused;
    preempt_disable();
    task_handle_t current=TASK_HANDLE_INVALID;
    cpu_slot_t slot=CPU_SLOT_INVALID;
    bool valid=scheduler_current_task_handle(&current) &&
        current.id==g_stale_entry.holder.id &&
        current.lifecycle_generation==g_stale_entry.holder.lifecycle_generation &&
        cpu_local_current_slot(&slot) && slot==g_stale_entry.source &&
        lapic_get_id()==g_stale_entry.source_apic && preempt_count()==1 &&
        irq_is_enabled();
    if (!valid) scheduler_stale_entry_error(1);
    else {
        g_stale_entry.entered_ns=clock_monotonic_ns();
        __atomic_store_n(&g_stale_entry.entered,1,__ATOMIC_RELEASE);
        /* IRQ accounting stays enabled. No T, Q, S or object lock is held. */
        for (uint32_t i=0;i<10000000u;++i) {
            if (__atomic_load_n(&g_stale_entry.released,__ATOMIC_ACQUIRE)) break;
            if (clock_monotonic_ns()>=g_stale_entry.deadline_ns) break;
            spin_cpu_relax();
        }
        if (!__atomic_load_n(&g_stale_entry.released,__ATOMIC_ACQUIRE))
            scheduler_stale_entry_error(2);
    }
    preempt_enable();
    g_stale_entry.done_ns=clock_monotonic_ns();
    __atomic_store_n(&g_stale_entry.done,1,__ATOMIC_RELEASE);
}

bool scheduler_test_stale_slot_subject(void)
{
    if (!__atomic_load_n(&g_stale_entry.published,__ATOMIC_ACQUIRE) ||
        __atomic_load_n(&g_stale_entry.claimed,__ATOMIC_ACQUIRE)) return false;
    preempt_disable();
    task_handle_t current=TASK_HANDLE_INVALID;
    bool match=scheduler_current_task_handle(&current) &&
        current.id==g_stale_entry.subject.id &&
        current.lifecycle_generation==g_stale_entry.subject.lifecycle_generation;
    preempt_enable_no_resched();
    return match;
}

bool scheduler_test_stale_slot_capture(cpu_slot_t before, cpu_slot_t *destination)
{
    __atomic_store_n(&g_stale_entry.claimed,1,__ATOMIC_RELEASE);
    preempt_disable();
    cpu_slot_t fresh=CPU_SLOT_INVALID;
    bool prepared=cpu_local_current_slot(&fresh) && fresh==before &&
        scheduler_stale_entry_online(before) && destination &&
        preempt_count()==1 && irq_is_enabled();
    g_stale_entry.source=before;
    g_stale_entry.source_apic=lapic_get_id();
    task_create_options_t options={.name="stale-entry-holder",
        .task_class=TASK_CLASS_NORMAL,.flags=TASK_FLAG_SYSTEM,
        .test_cpu_plus_one=before+1};
    /* Fresh stack mappings require a blockable task context. The captured
     * source is fixture data; allocation may resume on another CPU. The fault
     * profile publishes the private holder directly on its validated test Q. */
    preempt_enable_no_resched();
    if (prepared) prepared=thread_create_ex_handle(scheduler_stale_entry_holder,NULL,
        &options,&g_stale_entry.holder);
    if (!prepared) scheduler_stale_entry_error(3);
    /* Creation publishes the output identity before releasing its queue.
     * Yield without locks. A sleeping subject might need its own pinned
     * holder to drain the wake. A runnable subject can be selected on
     * another CPU after the original CPU dispatches the holder. */
    if (prepared) {
        for (uint32_t i=0;i<10000000u;++i) {
            if (__atomic_load_n(&g_stale_entry.entered,__ATOMIC_ACQUIRE) ||
                __atomic_load_n(&g_stale_entry.done,__ATOMIC_ACQUIRE)) break;
            if (clock_monotonic_ns()>=g_stale_entry.deadline_ns) break;
            schedule_voluntary();
        }
    }
    irq_flags_t flags=irq_save();
    task_handle_t current=TASK_HANDLE_INVALID;
    cpu_slot_t after=CPU_SLOT_INVALID;
    bool arrived=cpu_local_current_slot(&after) &&
        scheduler_current_task_handle(&current) &&
        current.id==g_stale_entry.subject.id &&
        current.lifecycle_generation==g_stale_entry.subject.lifecycle_generation &&
        scheduler_stale_entry_online(after) && after!=before &&
        smp_cpu_by_slot_const(after)->apic_id==lapic_get_id() && !preempt_count();
    g_stale_entry.destination=after;
    g_stale_entry.destination_apic=lapic_get_id();
    g_stale_entry.arrived_ns=clock_monotonic_ns();
    arrived=arrived && prepared &&
        __atomic_load_n(&g_stale_entry.entered,__ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&g_stale_entry.done,__ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&g_stale_entry.error,__ATOMIC_ACQUIRE) &&
        g_stale_entry.entered_ns<=g_stale_entry.arrived_ns &&
        g_stale_entry.arrived_ns<g_stale_entry.deadline_ns;
    if (!arrived) scheduler_stale_entry_error(4);
    __atomic_store_n(&g_stale_entry.released,1,__ATOMIC_RELEASE);
    irq_restore(flags);
    uint64_t cleanup_deadline=g_stale_entry.deadline_ns+UINT64_C(2000000000);
    for (uint32_t i=0;prepared && i<10000000u;++i) {
        if (__atomic_load_n(&g_stale_entry.done,__ATOMIC_ACQUIRE)) break;
        if (clock_monotonic_ns()>=cleanup_deadline) break;
        timer_sleep(1);
    }
    bool complete=prepared && __atomic_load_n(&g_stale_entry.done,__ATOMIC_ACQUIRE);
    if (!complete) scheduler_stale_entry_error(5);
    bool ok=arrived && complete &&
        !__atomic_load_n(&g_stale_entry.error,__ATOMIC_ACQUIRE) &&
        g_stale_entry.arrived_ns<=g_stale_entry.done_ns;
    char line[640];
    int n=ksnprintf(line,sizeof(line),
        "[SCHED][ENTRY_PRESSURE] schema=1 task=%llu lifecycle=%llu holder=%llu holder_lifecycle=%llu source=%u destination=%u source_apic=%u destination_apic=%u entered=%u released=%u done=%u error=%u entered_ns=%llu arrived_ns=%llu done_ns=%llu status=%s\n",
        (unsigned long long)g_stale_entry.subject.id,
        (unsigned long long)g_stale_entry.subject.lifecycle_generation,
        (unsigned long long)g_stale_entry.holder.id,
        (unsigned long long)g_stale_entry.holder.lifecycle_generation,
        before,after,g_stale_entry.source_apic,g_stale_entry.destination_apic,
        __atomic_load_n(&g_stale_entry.entered,__ATOMIC_ACQUIRE),
        __atomic_load_n(&g_stale_entry.released,__ATOMIC_ACQUIRE),complete,
        __atomic_load_n(&g_stale_entry.error,__ATOMIC_ACQUIRE),
        (unsigned long long)g_stale_entry.entered_ns,
        (unsigned long long)g_stale_entry.arrived_ns,
        (unsigned long long)g_stale_entry.done_ns,ok?"PASS":"FAIL");
    if (n<0 || (size_t)n>=sizeof(line)) ok=false;
    else serial_write_all(line);
    if (ok) *destination=after;
    return ok;
}

static void scheduler_stale_entry_subject(void *unused)
{
    (void)unused;
    while (!__atomic_load_n(&g_stale_entry.published,__ATOMIC_ACQUIRE) &&
           clock_monotonic_ns()<g_stale_entry.deadline_ns) timer_sleep(1);
    if (__atomic_load_n(&g_stale_entry.published,__ATOMIC_ACQUIRE)) schedule_voluntary();
    else serial_write_all("[SCHED][NEGATIVE] STALE_SLOT_MISSED publication\n");
}

bool scheduler_test_stale_slot_start(void)
{
    uint32_t expected=0;
    uint32_t online=0;
    for (cpu_slot_t slot=0;slot<g_cpu_count;++slot)
        online+=scheduler_stale_entry_online(slot)?1u:0u;
    if (online<2 ||
        !__atomic_compare_exchange_n(&g_stale_entry.busy,&expected,1,false,
                                      __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return false;
    g_stale_entry.deadline_ns=clock_monotonic_ns()+UINT64_C(3000000000);
    task_create_options_t options={.name="stale-entry-subject",
        .task_class=TASK_CLASS_INTERACTIVE,.flags=TASK_FLAG_SYSTEM};
    if (!thread_create_ex_handle(scheduler_stale_entry_subject,NULL,&options,
        &g_stale_entry.subject)) return false;
    __atomic_store_n(&g_stale_entry.published,1,__ATOMIC_RELEASE);
    return true;
}
#endif
