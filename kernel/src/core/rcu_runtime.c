#include "rcu_internal.h"
#include "clock.h"
#include "interrupt_context.h"
#include "irq_bootstrap.h"
#include "scheduler.h"
#include "semaphore.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../libc/string.h"
#include "../smp/cpu_local.h"
#include "../smp/smp_boot.h"

static task_handle_t dispatcher;
static semaphore_t work;

bool rcu_local_identity(uint32_t *slot, uint32_t *apic, bool *in_irq)
{
    interrupt_cpu_snapshot_t context;
    if (!cpu_local_current_slot(slot) || cpu_local_self_raw()->exception_depth ||
        !interrupt_context_snapshot(*slot,&context)) return false;
    *apic=cpu_local_apic_raw();
    *in_irq=context.depth || context.preempt_epilogue;
    return true;
}

bool rcu_task_context(bool allow_dispatcher)
{
    task_handle_t owner;
    if (!scheduler_current_context_can_block() ||
        !scheduler_current_task_handle(&owner)) return false;
    irq_flags_t flags=irq_save();
    cpu_slot_t slot;
    bool ready=cpu_local_current_slot(&slot) && irq_bootstrap_cpu_irq_ready(slot);
    irq_restore(flags);
    return ready && (allow_dispatcher || owner.id!=dispatcher.id);
}

uint64_t rcu_time(void) { return clock_monotonic_ns(); }

void rcu_delay(void)
{
    /* A cancelled task still owes its wait. OOM cannot discard the GP. */
    task_wait_result_t result=timer_sleep_interruptible(1);
    if (result!=TASK_WAIT_RESULT_TIMEOUT && result!=TASK_WAIT_RESULT_OK)
        schedule_voluntary();
}

void rcu_notify(void)
{
    if (!sem_signal(&work)) kpanic("RCU notification failed");
}

void rcu_warn(uint64_t epoch, uint64_t age, const smp_mask_t *pending)
{
    for (uint32_t slot=0;slot<HOBBYOS_MAX_CPUS;slot++) {
        if (!smp_has(pending,slot)) continue;
        rcu_cpu_snapshot_t row;
        if (!rcu_cpu_snapshot(slot,&row)) kpanic("RCU missing participant");
        char line[224];
        ksnprintf(line,sizeof(line),
            "[RCU][STALL] schema=1 generation=%llu age_ns=%llu pending=%u slot=%u apic=%u\n",
            (unsigned long long)epoch,(unsigned long long)age,(uint32_t)(pending->words[slot/64] >> (slot%64/32*32)),slot,row.apic);
        serial_write_all(line);
    }
}

static void rcu_worker(void *arg)
{
    (void)arg;
    for (;;) {
        switch (rcu_dispatch()) {
        case RCU_PARK: sem_wait(&work); break;
        case RCU_DELAY: rcu_delay(); break;
        case RCU_MORE: schedule_voluntary(); break;
        }
    }
}

bool rcu_boot(void)
{
    static uint32_t apics[HOBBYOS_MAX_CPUS];
    if (irq_is_enabled() || !cpu_local_runtime_ready() || scheduler_is_started() ||
        !g_cpu_count || g_cpu_count>HOBBYOS_MAX_CPUS || smp_online_cpu_count()!=g_cpu_count)
        return false;
    for (uint32_t i=0;i<g_cpu_count;i++) {
        const cpu_local_t *area=cpu_local_remote(i);
        const SmpCpuInfo *cpu=smp_cpu_by_slot_const(i);
        if (!cpu || !area || !area->bound || area->slot!=i || cpu->slot!=i ||
            cpu->apic_id!=area->apic_id || !scheduler_cpu_is_ready(i) ||
            __atomic_load_n(&cpu->state,__ATOMIC_ACQUIRE)!=CPU_STATE_ONLINE)
            return false;
        apics[i]=cpu->apic_id;
    }
    sem_init(&work,0);
    if (!thread_create_named_with_class_flags_handle(rcu_worker,NULL,TASK_CLASS_NORMAL,
            "rcu",TASK_FLAG_SYSTEM|TASK_FLAG_KILL_PROTECTED,&dispatcher))
        return false;
    return rcu_start(apics,g_cpu_count);
}
