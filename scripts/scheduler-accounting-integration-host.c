/* Actual scheduler/accounting C. IRQ/GS binding, queue-lock delivery, clock and
 * physical stack exchange are controlled hosted boundaries. No guest credit. */
#define _GNU_SOURCE
#include "rcu-host-runtime.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <asm/prctl.h>
#ifndef SCHEDULER_IMPLEMENTATION
#define SCHEDULER_IMPLEMENTATION "../kernel/src/core/scheduler.c"
#endif
#include SCHEDULER_IMPLEMENTATION

static cpu_local_t host_areas[2];
static bool host_if, host_epilogue=true;
static uint64_t host_now=100, host_acquires, host_tries, host_switches;
static uint64_t host_old_gs;
static task_t *host_expect_reference;
volatile int g_panic_in_progress;
uint32_t g_cpu_count=2;
static task_t host_tasks[4];
static uint8_t host_stacks[4][HOBBYOS_KERNEL_STACK_SIZE] __attribute__((aligned(4096)));

static void bind_slot(unsigned slot)
{
    assert(slot<2 && !host_areas[slot].preempt_count);
    assert(syscall(SYS_arch_prctl,ARCH_SET_GS,&host_areas[slot])==0);
}
irq_flags_t irq_save(void) { irq_flags_t flags=host_if;host_if=false;return flags; }
void irq_restore(irq_flags_t flags) { host_if=flags!=0; }
bool irq_is_enabled(void) { return host_if; }
void preempt_disable(void) { ++cpu_local_self_raw()->preempt_count; }
void preempt_enable(void) { assert(preempt_count());--cpu_local_self_raw()->preempt_count; }
void preempt_enable_no_resched(void) { preempt_enable(); }
uint32_t preempt_count(void) { return cpu_local_self_raw()->preempt_count; }
bool cpu_local_runtime_ready(void) { return true; }
bool cpu_local_current_slot(cpu_slot_t *slot)
{
    assert(!host_if || preempt_count());
    *slot=cpu_local_slot_raw();return true;
}
bool interrupt_context_consume_preempt_epilogue(void) { assert(!host_if);return host_epilogue; }
bool interrupts_reschedule_pending(void) { return cpu_local_self_raw()->need_resched; }
int interrupts_consume_reschedule(void) { bool old=interrupts_reschedule_pending();cpu_local_self_raw()->need_resched=0;return old; }
void interrupts_request_reschedule(void) { cpu_local_self_raw()->need_resched=1; }
uint32_t lapic_get_id(void) { return cpu_local_apic_raw(); }
uint64_t clock_monotonic_ns(void) { return host_now; }
void spinlock_init(spinlock_t *lock) { memset(lock,0,sizeof(*lock)); }
void spin_lock(spinlock_t *lock)
{
    assert(!lock->word && "blocking_scheduler_lock_in_local_accounting");
    if (lock==&g_scheduler_lock && host_expect_reference)
        assert(host_expect_reference->registry_references && "reference_survives_lookup_to_state_lock");
    preempt_disable();lock->word=SPINLOCK_HELD;
    if(lock==&g_scheduler_lock) ++host_acquires;
}
int spin_trylock(spinlock_t *lock)
{
    if(lock==&g_scheduler_lock) ++host_tries;
    if(lock->word) return 0;
    spin_lock(lock);return 1;
}
void spin_unlock(spinlock_t *lock) { assert(lock->word);lock->word=0;preempt_enable_no_resched(); }
irq_flags_t spin_lock_irqsave(spinlock_t *lock) { irq_flags_t flags=irq_save();spin_lock(lock);return flags; }
void spin_unlock_irqrestore(spinlock_t *lock,irq_flags_t flags) { spin_unlock(lock);irq_restore(flags); }
void serial_write_all(const char *text) { (void)text; }
void serial_write_hex64_all(uint64_t value) { (void)value; }
void serial_putc_all(char value) { (void)value; }
void kpanic(const char *message) { fprintf(stderr,"unexpected scheduler panic: %s\n",message);abort(); }
void panic_halt_secondary(void) { abort(); }
void switch_context(task_t *prev,task_t *next,void *state,uint64_t sequence)
{
    scheduler_cpu_state_t *cpu=state;
    assert(prev!=next && !host_if && cpu->handoff.state_pair.count==2 &&
        preempt_count()==cpu->handoff.state_pair.count+1 && g_scheduler_lock.word &&
        task_state_owned(prev) && task_state_owned(next) &&
        cpu->handoff.state_pair.stage==TASK_STATE_PAIR_TRANSFERRING);
    ++host_switches;
    scheduler_finish_switch(state,sequence);
    assert(!g_scheduler_lock.word && !preempt_count());
}

static void initialize(void)
{
    assert(syscall(SYS_arch_prctl,ARCH_GET_GS,&host_old_gs)==0);
    for(unsigned slot=0;slot<2;++slot) {
        host_areas[slot].self=&host_areas[slot];
        host_areas[slot].slot=slot;host_areas[slot].apic_id=slot+8;
        host_areas[slot].scheduler=&g_scheduler_cpus[slot];
    }
    bind_slot(0);
    assert(task_registry_init() && rcu_host_boot(2));
    list_init(&g_interactive_queue);list_init(&g_normal_queue);
    irq_flags_t flags=spin_lock_irqsave(&g_scheduler_lock);
    task_registry_guard_t guard=scheduler_registry_enter();
    for(unsigned i=0;i<4;++i) {
        task_t *t=&host_tasks[i];
        t->state=TASK_READY;t->current_cpu_slot=TASK_CPU_SLOT_NONE;
        t->flags=TASK_FLAG_SYSTEM|TASK_FLAG_KILL_PROTECTED;
        t->quantum=t->quantum_default=DEFAULT_QUANTUM;t->task_class=TASK_CLASS_NORMAL;
        t->stack_base=host_stacks[i];t->kernel_stack_bytes=sizeof(host_stacks[i]);
        t->kernel_stack_guard_bytes=HOBBYOS_KERNEL_STACK_GUARD_BYTES;
        t->kernel_stack_canary=HOBBYOS_KERNEL_STACK_CANARY;t->kernel_stack_guard_valid=1;
        t->rsp=(uintptr_t)(host_stacks[i]+sizeof(host_stacks[i])-56);
        memset(host_stacks[i],0xa5,sizeof(host_stacks[i]));
        list_init(&t->list);list_init(&t->registry_list);
        strcpy(t->name,"integration-task");
        assert(task_registry_identify(&guard,t)==TASK_REGISTRY_OK);
        assert(task_state_init(t)==TASK_STATE_OK);
        assert(task_registry_publish(&guard,t)==TASK_REGISTRY_OK);
    }
    scheduler_registry_leave(&guard);
    for(unsigned slot=0;slot<2;++slot) {
        scheduler_cpu_state_t *cpu=&g_scheduler_cpus[slot];
        cpu->slot=slot;cpu->apic_id=slot+8;
        cpu->initialized=cpu->online=cpu->handoff_complete=cpu->irq_preemption_enabled=1;
        cpu->idle=&host_tasks[slot+2];cpu->idle->flags|=TASK_FLAG_IDLE;
        cpu->idle->last_cpu_slot=slot;
        cpu->current=slot ? cpu->idle : &host_tasks[0];
        cpu->current->state=TASK_RUNNING;cpu->current->on_cpu=1;cpu->current->current_cpu_slot=slot;
        assert(scheduler_accounting_initialize(&cpu->accounting,slot,
            (task_handle_t){cpu->current->id,cpu->current->lifecycle_generation},0,host_now)==SCHED_ACCOUNT_OK);
    }
    spin_unlock_irqrestore(&g_scheduler_lock,flags);
    g_scheduler_boot_state=SCHEDULER_BOOT_STARTED;
    host_acquires=host_tries=0;
}

int main(void)
{
    initialize();
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[0];
    task_t *a=&host_tasks[0], *b=&host_tasks[1];
    host_now=200;
    scheduler_preempt_from_irq(host_now);
    assert(a->runtime_ns_total==100 && cpu->accounting.live.events==1);
    assert(cpu->pending_ticks==1 && cpu->received_ticks==1 && !cpu->charged_ticks);
    assert(!host_acquires && !host_tries && "tick_without_reschedule_uses_no_scheduler_lock");
    preempt_disable();host_now=250;
    scheduler_preempt_from_irq(host_now);
    assert(a->runtime_ns_total==150 && cpu->pending_ticks==2 && cpu->deferred_ticks==1);
    assert(!host_acquires && !host_tries);
    preempt_enable_no_resched();
    /* A remote CPU owns the queue lock. The local accounting transaction must
     * complete before the actual scheduler's nonblocking decision fails. */
    g_scheduler_lock.word=SPINLOCK_HELD;interrupts_request_reschedule();host_now=300;
    scheduler_preempt_from_irq(host_now);
    assert(a->runtime_ns_total==200 && cpu->pending_ticks==3 && !cpu->charged_ticks);
    assert(!host_acquires && host_tries==1 && !preempt_count());
    assert(interrupts_reschedule_pending() && "failed_try_preserves_need_resched");
    g_scheduler_lock.word=0;host_now=400;
    scheduler_preempt_deferred();
    assert(a->runtime_ns_total==300 && cpu->received_ticks==3 && cpu->charged_ticks==3 && !cpu->pending_ticks);
    assert(a->quantum==DEFAULT_QUANTUM-3 && !interrupts_reschedule_pending());
    assert(host_acquires==1 && host_tries==2 && !host_switches);
    /* No tick is fabricated by a second deferred check. */
    scheduler_preempt_deferred();
    assert(cpu->received_ticks==3 && cpu->charged_ticks==3 && a->runtime_ns_total==300);
    scheduler_task_transaction_t transaction=scheduler_task_enter(b);
    assert(enqueue_task_locked(b));
    scheduler_task_leave(&transaction);
    host_now=500;schedule_voluntary();
    assert(cpu->current==b && !a->on_cpu && b->on_cpu && host_switches==1);
    assert(a->runtime_ns_total==400 && b->runtime_ns_total==0);
    assert(cpu->accounting.interval.owner.id==b->id && !cpu->pending_ticks);
    host_now=600;schedule_voluntary();
    assert(cpu->current==a && b->runtime_ns_total==100 && host_switches==2);
    bind_slot(1);host_now=700;schedule_voluntary();
    assert(g_scheduler_cpus[1].current==b && b->current_cpu_slot==1 && b->runtime_ns_total==100);
    host_now=800;scheduler_preempt_from_irq(host_now);
    assert(b->runtime_ns_total==200 && g_scheduler_cpus[1].pending_ticks==1 && !g_scheduler_cpus[1].charged_ticks);
    /* Copy-only task observations project open intervals without a remote
     * accounting write; a stale handle cannot change a byte of output. */
    task_snapshot_t sample,before;
    memset(&sample,0xa5,sizeof(sample));before=sample;
    assert(!scheduler_snapshot_task_by_handle((task_handle_t){b->id,b->lifecycle_generation+1},&sample));
    assert(!memcmp(&sample,&before,sizeof(sample)));
    host_now=850;host_expect_reference=b;
    assert(scheduler_snapshot_task_by_handle((task_handle_t){b->id,b->lifecycle_generation},&sample));
    host_expect_reference=NULL;
    assert(sample.runtime_ns_total==250 && b->runtime_ns_total==200);
    assert(g_scheduler_cpus[1].accounting.live.last_ns==800 && cpu->accounting.live.last_ns==600);
    task_registry_stats_t registry;
    assert(task_registry_stats(&registry)==TASK_REGISTRY_OK);
    assert(!registry.references_current && registry.references_acquired==registry.references_released);
    assert(syscall(SYS_arch_prctl,ARCH_SET_GS,host_old_gs)==0);
    puts("SCHEDULER_ACCOUNTING_INTEGRATION PASS active_irq_calls=4 deferred_without_tick=1 failed_try=1 modeled_switches=3 modeled_migration=1 snapshots=2 physical_stack_exchange=HOSTED");
    return 0;
}
