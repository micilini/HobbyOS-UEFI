/* Actual registry, validator, graph, preemption and ticket-lock C. Only CPU/IF
 * binding and timestamp boundaries are hosted; no kernel instruction is copied. */
#define _GNU_SOURCE
#include "rcu-host-runtime.h"
#include <assert.h>
#include <asm/prctl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "../kernel/src/core/task_registry.h"
#include "../kernel/src/core/task_state.h"
#include "../kernel/src/core/preempt.h"
#include "../kernel/src/core/interrupt_context.h"
#include "../kernel/src/core/irq_latency_boundary.h"
#include "../kernel/src/core/lock_validator.c"

static _Thread_local cpu_local_t area;
static _Thread_local unsigned long saved_gs;
static _Thread_local bool host_if=true;
static bool inverse;
static uint32_t publication_ready, consumer_entered;
static spinlock_t scheduler_lock=SPINLOCK_INITIALIZER(LOCK_CLASS_SCHEDULER);
static spinlock_t object_lock=SPINLOCK_INITIALIZER(LOCK_CLASS_SEMAPHORE);
static task_t task;
volatile int g_panic_in_progress;
SmpCpuInfo g_cpus[HOBBYOS_MAX_CPUS];
uint32_t g_cpu_count=3;

static void bind(unsigned slot)
{
    assert(syscall(SYS_arch_prctl,ARCH_GET_GS,&saved_gs)==0);
    area=(cpu_local_t){.self=&area,.slot=slot,.apic_id=slot+8,.bound=1,.preempt_active=1};
    assert(syscall(SYS_arch_prctl,ARCH_SET_GS,&area)==0);
}
static void unbind(void)
{
    assert(!area.preempt_count);
    assert(syscall(SYS_arch_prctl,ARCH_SET_GS,saved_gs)==0);
}
bool cpu_local_access_ready(void) { return true; }
bool cpu_local_runtime_ready(void) { return true; }
bool cpu_local_current_slot(cpu_slot_t *out) { assert(!host_if || preempt_count());*out=area.slot;return true; }
bool cpu_local_emergency_slot(cpu_slot_t *out) { *out=area.slot;return true; }
const cpu_local_t *cpu_local_remote(cpu_slot_t slot) { assert(slot==area.slot);return &area; }
bool irq_is_enabled(void) { return host_if; }
irq_flags_t irq_save(void) { irq_flags_t flags=host_if?512:0;host_if=false;return flags; }
void irq_latency_restore(uint64_t flags) { host_if=(flags&512)!=0; }
void irq_restore(irq_flags_t flags)
{
    bool bridge=preempt_irq_restore_prepare(flags);
    irq_latency_restore(flags);
    if(bridge) preempt_enable();else preempt_irq_restore_boundary(flags);
}
bool interrupts_reschedule_pending(void) { return area.need_resched!=0; }
bool scheduler_cpu_bootstrap_handoff_complete(cpu_slot_t slot) { return slot==area.slot; }
bool interrupt_context_snapshot(cpu_slot_t slot,interrupt_cpu_snapshot_t *out)
{ assert(slot==area.slot);*out=(interrupt_cpu_snapshot_t){0};return true; }
void scheduler_preempt_deferred(void) { assert(!host_if && !preempt_count());area.need_resched=0; }
void scheduler_lock_validator_identity(uint32_t slot,uint64_t *id,uint64_t *life)
{ assert(slot==area.slot);*id=slot+1;*life=1; }
void hpet_counter_stats_snapshot(hpet_counter_stats_t *out)
{ *out=(hpet_counter_stats_t){.counter_width_bits=64,.read_mode=HPET_COUNTER_READ_SPLIT64_STABLE}; }
clocksource_id_t clocksource_current(void) { return CLOCKSOURCE_KVM; }
uint64_t clocksource_epoch(void) { return 1; }
bool clocksource_read_local(cpu_slot_t slot,clocksource_sample_t *out)
{ (void)slot;(void)out;assert(!"disabled timing must not read clock");return false; }
bool hpet_read_clock_sample(hpet_clock_sample_t *out) { (void)out;return false; }
irq_latency_lock_token_t irq_latency_lock_wait(uintptr_t lock)
{ assert(!host_if && lock);return (irq_latency_lock_token_t){.active=true}; }
void irq_latency_lock_acquired(uintptr_t lock,irq_latency_lock_token_t token)
{ assert(lock && token.active && !host_if && preempt_count()); }
void irq_latency_lock_ticket(uintptr_t lock,uint16_t distance)
{ (void)distance;assert(lock && preempt_count()); }
void irq_latency_lock_released(uintptr_t lock) { assert(lock && !host_if); }
void panic_halt_secondary(void) { abort(); }
void kpanic(const char *message)
{
    assert(inverse && !strcmp(message,"LOCK: dependency validation failed"));
    assert(g_lock_graph.failure.error==LOCK_CYCLE &&
           g_lock_graph.failure.from==LOCK_CLASS_TASK_REGISTRY &&
           g_lock_graph.failure.to==LOCK_CLASS_SCHEDULER);
    fprintf(stderr,"REGISTRY_LOCK_CYCLE from=task-registry to=scheduler before_ticket_wait=1\n");
    abort();
}

static void *publisher(void *unused)
{
    (void)unused;bind(1);
    irq_flags_t flags=spin_lock_irqsave(&object_lock);
    spin_lock(&scheduler_lock);
    task_registry_guard_t guard;
    assert(task_registry_enter(&guard)==TASK_REGISTRY_OK);
    assert(preempt_count()==3);
    assert(task_registry_identify(&guard,&task)==TASK_REGISTRY_OK);
    assert(task_state_init(&task)==TASK_STATE_OK);
    assert(task_registry_publish(&guard,&task)==TASK_REGISTRY_OK);
    assert(task_registry_leave(&guard)==TASK_REGISTRY_OK && preempt_count()==2);
    __atomic_store_n(&publication_ready,1,__ATOMIC_RELEASE);
    while (!__atomic_load_n(&consumer_entered,__ATOMIC_ACQUIRE) || inverse) spin_cpu_relax();
    spin_unlock(&scheduler_lock);spin_unlock_irqrestore(&object_lock,flags);
    unbind();return NULL;
}
static void *consumer(void *unused)
{
    (void)unused;bind(2);
    while (!__atomic_load_n(&publication_ready,__ATOMIC_ACQUIRE)) spin_cpu_relax();
    if(inverse) {
        task_registry_guard_t guard;
        assert(task_registry_enter(&guard)==TASK_REGISTRY_OK);
        __atomic_store_n(&consumer_entered,1,__ATOMIC_RELEASE);
        spin_lock(&scheduler_lock);
        assert(!"inverse registry order was accepted");
    }
    task_registry_reference_t reference;
    assert(task_registry_get((task_handle_t){task.id,task.lifecycle_generation},&reference)==TASK_REGISTRY_OK);
    assert(!preempt_count() && host_if);
    __atomic_store_n(&consumer_entered,1,__ATOMIC_RELEASE);
    irq_flags_t flags=spin_lock_irqsave(&scheduler_lock);
    assert(reference.task==&task);
    assert(task_registry_put(&reference)==TASK_REGISTRY_OK);
    spin_unlock_irqrestore(&scheduler_lock,flags);
    unbind();return NULL;
}
int main(int argc,char **argv)
{
    assert(argc==1 || (argc==2 && !strcmp(argv[1],"inverse")));
    inverse=argc==2;bind(0);
    assert(task_registry_init() && rcu_host_boot(3));
    spinlock_init_named(&scheduler_lock,LOCK_CLASS_SCHEDULER);
    spinlock_init_named(&object_lock,LOCK_CLASS_SEMAPHORE);
    list_init(&task.registry_list);strcpy(task.name,"lock-order-worker");
    pthread_t first,second;
    assert(!pthread_create(&first,NULL,publisher,NULL));
    assert(!pthread_create(&second,NULL,consumer,NULL));
    assert(!pthread_join(first,NULL));assert(!pthread_join(second,NULL));
    static lock_statistics_t statistics[LOCK_GRAPH_CLASSES];
    uint64_t sequence,edges,classes;
    assert(lock_validator_snapshot(statistics,&sequence,&edges,&classes)==LOCK_OK);
    assert(g_lock_graph.edges[LOCK_CLASS_SCHEDULER]&(UINT64_C(1)<<LOCK_CLASS_TASK_REGISTRY));
    assert(g_lock_graph.edges[LOCK_CLASS_SEMAPHORE]&(UINT64_C(1)<<LOCK_CLASS_SCHEDULER));
    assert(!(g_lock_graph.reachable[LOCK_CLASS_TASK_REGISTRY]&(UINT64_C(1)<<LOCK_CLASS_SCHEDULER)));
    assert(statistics[LOCK_CLASS_TASK_REGISTRY].acquired==statistics[LOCK_CLASS_TASK_REGISTRY].released);
    assert(!statistics[LOCK_CLASS_TASK_REGISTRY].owned && !statistics[LOCK_CLASS_TASK_REGISTRY].pending);
    unbind();puts("REGISTRY_LOCK_ORDER PASS actual_validator=1 actual_ticket=1 cpu_contexts=3 reference_balanced=1");
    return 0;
}
