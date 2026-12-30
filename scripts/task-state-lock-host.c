/* Actual task-state, registry, ticket, graph, validator and GS preemption C.
 * Only IF, CPU binding, clock and the physical stack boundary are hosted. */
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
#include "../kernel/src/core/task_state.h"
#include "../kernel/src/core/task_registry.h"
#include "../kernel/src/core/preempt.h"
#include "../kernel/src/core/interrupt_context.h"
#include "../kernel/src/core/irq_latency_boundary.h"
#include "../kernel/src/core/lock_validator.c"

#define CHECK(value, property) do { if (!(value)) { \
    fprintf(stderr,"TASK_STATE_ASSERT %s line=%d\n",property,__LINE__); exit(1); \
} } while (0)
#define OK(call) CHECK((call)==TASK_STATE_OK, #call)

static _Thread_local cpu_local_t area;
static _Thread_local unsigned long saved_gs;
static _Thread_local bool host_if = true;
static _Thread_local task_handle_t actor;
static spinlock_t scheduler_lock=SPINLOCK_INITIALIZER(LOCK_CLASS_SCHEDULER);
static spinlock_t object_lock=SPINLOCK_INITIALIZER(LOCK_CLASS_SEMAPHORE);
static task_t tasks[2];
static unsigned cases;
static uint32_t thread_ready, thread_release;
static const char *negative;
volatile int g_panic_in_progress;
SmpCpuInfo g_cpus[HOBBYOS_MAX_CPUS];
uint32_t g_cpu_count=8;

static task_handle_t handle(const task_t *task)
{ return (task_handle_t){task->id,task->lifecycle_generation}; }
static void bind(unsigned slot)
{
    CHECK(!syscall(SYS_arch_prctl,ARCH_GET_GS,&saved_gs),"save_gs");
    area=(cpu_local_t){.self=&area,.slot=slot,.apic_id=slot+16,.bound=1,.preempt_active=1};
    actor=(task_handle_t){1000+slot,1};
    CHECK(!syscall(SYS_arch_prctl,ARCH_SET_GS,&area),"bind_gs");
}
static void unbind(void)
{
    CHECK(!area.preempt_count,"references_balanced");
    CHECK(!syscall(SYS_arch_prctl,ARCH_SET_GS,saved_gs),"restore_gs");
}
bool cpu_local_access_ready(void) { return true; }
bool cpu_local_runtime_ready(void) { return true; }
bool cpu_local_current_slot(cpu_slot_t *out)
{ CHECK(!host_if || preempt_count(),"local_identity_pinned");*out=area.slot;return true; }
bool cpu_local_emergency_slot(cpu_slot_t *out) { *out=area.slot;return true; }
const cpu_local_t *cpu_local_remote(cpu_slot_t slot)
{ CHECK(slot==area.slot,"local_context_only");return &area; }
uint32_t lapic_get_id(void) { return area.apic_id; }
bool irq_is_enabled(void) { return host_if; }
irq_flags_t irq_save(void) { irq_flags_t f=host_if?512:0;host_if=false;return f; }
void irq_latency_restore(uint64_t flags) { host_if=(flags&512)!=0; }
void irq_restore(irq_flags_t flags)
{
    bool bridge=preempt_irq_restore_prepare(flags);irq_latency_restore(flags);
    if(bridge) preempt_enable();else preempt_irq_restore_boundary(flags);
}
bool interrupts_reschedule_pending(void) { return false; }
bool scheduler_cpu_bootstrap_handoff_complete(cpu_slot_t slot) { return slot==area.slot; }
bool interrupt_context_snapshot(cpu_slot_t slot,interrupt_cpu_snapshot_t *out)
{ CHECK(slot==area.slot,"snapshot_slot");*out=(interrupt_cpu_snapshot_t){0};return true; }
void scheduler_preempt_deferred(void) { CHECK(false,"unexpected_host_schedule"); }
void scheduler_lock_validator_identity(uint32_t slot,uint64_t *id,uint64_t *life)
{ CHECK(slot==area.slot,"validator_slot");*id=actor.id;*life=actor.lifecycle_generation; }
void hpet_counter_stats_snapshot(hpet_counter_stats_t *out)
{ *out=(hpet_counter_stats_t){.counter_width_bits=64,.read_mode=HPET_COUNTER_READ_SPLIT64_STABLE}; }
clocksource_id_t clocksource_current(void) { return CLOCKSOURCE_KVM; }
uint64_t clocksource_epoch(void) { return 1; }
bool clocksource_read_local(cpu_slot_t slot,clocksource_sample_t *out)
{ (void)slot;(void)out;CHECK(false,"disabled_clock_read");return false; }
bool hpet_read_clock_sample(hpet_clock_sample_t *out) { (void)out;return false; }
irq_latency_lock_token_t irq_latency_lock_wait(uintptr_t lock)
{ CHECK(!host_if && lock,"wait_if");return (irq_latency_lock_token_t){.active=true}; }
void irq_latency_lock_acquired(uintptr_t lock,irq_latency_lock_token_t token)
{ CHECK(lock && token.active && !host_if && preempt_count(),"acquired_scope"); }
void irq_latency_lock_ticket(uintptr_t lock,uint16_t distance)
{ (void)distance;CHECK(lock && preempt_count(),"ticket_scope"); }
void irq_latency_lock_released(uintptr_t lock) { CHECK(lock && !host_if,"release_if"); }
void panic_halt_secondary(void) { abort(); }
void kpanic(const char *message)
{
    if (negative && !strcmp(message,"LOCK: dependency validation failed")) {
        fprintf(stderr,"TASK_STATE_LOCK_REJECT case=%s error=%u from=%u to=%u\n",
                negative,g_lock_graph.failure.error,g_lock_graph.failure.from,g_lock_graph.failure.to);
        abort();
    }
    fprintf(stderr,"TASK_STATE_UNEXPECTED_PANIC %s error=%u from=%u to=%u\n",
            message,g_lock_graph.failure.error,g_lock_graph.failure.from,g_lock_graph.failure.to);
    abort();
}

static void prepare(task_t *task)
{
    memset(task,0,sizeof(*task));list_init(&task->registry_list);
    strcpy(task->name,"state-host");
    task_registry_guard_t registry;
    CHECK(task_registry_enter(&registry)==TASK_REGISTRY_OK,"identify_guard");
    CHECK(task_registry_identify(&registry,task)==TASK_REGISTRY_OK,"identify");
    CHECK(task_registry_leave(&registry)==TASK_REGISTRY_OK,"identify_leave");
    irq_flags_t flags=irq_save();OK(task_state_init(task));
    task_state_guard_t state;OK(task_state_enter(task,handle(task),false,&state));
    CHECK(task_state_owned(task) && preempt_count()==1,"published_task_has_functional_lock");
    spin_lock(&scheduler_lock);
    CHECK(task_registry_enter(&registry)==TASK_REGISTRY_OK,"publish_guard");
    CHECK(task_registry_publish(&registry,task)==TASK_REGISTRY_OK,"publish");
    CHECK(task_registry_leave(&registry)==TASK_REGISTRY_OK,"publish_leave");
    spin_unlock(&scheduler_lock);OK(task_state_leave(&state));irq_restore(flags);
}

static lock_task_handoff_t transfer_set(task_t *outgoing,task_t *incoming)
{
    return (lock_task_handoff_t){.scheduler=(uintptr_t)&scheduler_lock,
        .scheduler_generation=scheduler_lock.validator_generation,
        .outgoing={(uintptr_t)&outgoing->state_lock,outgoing->state_lock.validator_generation,
                   outgoing->id,outgoing->lifecycle_generation},
        .incoming={(uintptr_t)&incoming->state_lock,incoming->state_lock.validator_generation,
                   incoming->id,incoming->lifecycle_generation}};
}

static void basic(void)
{
    task_state_guard_t output,unchanged;
    memset(&output,0xa5,sizeof(output));unchanged=output;
    CHECK(task_state_enter(&tasks[0],handle(&tasks[0]),false,&output)==TASK_STATE_INVALID,
          "entry_requires_if_masked");
    CHECK(!memcmp(&output,&unchanged,sizeof(output)),"refused_output_intact");++cases;
    irq_flags_t flags=irq_save();
    task_handle_t stale=handle(&tasks[0]);++stale.lifecycle_generation;
    CHECK(task_state_enter(&tasks[0],stale,false,&output)==TASK_STATE_STALE,"stale_lifecycle");
    CHECK(!memcmp(&output,&unchanged,sizeof(output)),"stale_output_intact");++cases;
    CHECK(task_state_init(&tasks[0])==TASK_STATE_LIVE,"no_live_reinitialization");
    CHECK(task_state_destroy(&tasks[0])==TASK_STATE_LIVE,"no_registered_destruction");++cases;
    OK(task_state_enter(&tasks[0],handle(&tasks[0]),false,&output));
    task_state_guard_t duplicate=output;uint32_t count=preempt_count();
    CHECK(task_state_enter(&tasks[0],handle(&tasks[0]),true,&unchanged)==TASK_STATE_BUSY,
          "failed_try_has_no_ownership");
    CHECK(preempt_count()==count && !host_if,"failed_try_restores_local_scope");
    OK(task_state_leave(&output));
    CHECK(task_state_leave(&duplicate)==TASK_STATE_NOT_HELD,"double_release_rejected");++cases;
    task_state_pair_t pair;
    OK(task_state_pair_enter(&tasks[1],&tasks[1],false,&pair));
    CHECK(pair.count==1 && preempt_count()==1,"alias_acquired_once");
    OK(task_state_pair_leave(&pair));++cases;
    OK(task_state_pair_enter(&tasks[0],&tasks[1],false,&pair));
    CHECK(pair.count==2 && pair.guards[0].task==&tasks[1],"identity_not_address_order");
    CHECK(task_state_transfer_begin(&pair,&tasks[0],&tasks[1],7)==TASK_STATE_BAD_TRANSFER,
          "transfer_requires_queue_reference");
    OK(task_state_pair_leave(&pair));irq_restore(flags);++cases;
    flags=irq_save();
    uint64_t previous_lease=tasks[0].state_lock_lease;
    tasks[0].state_lock_lease=UINT64_MAX;
    memset(&output,0xa5,sizeof(output));unchanged=output;
    CHECK(task_state_enter(&tasks[0],handle(&tasks[0]),false,&output)==TASK_STATE_OVERFLOW &&
        !memcmp(&output,&unchanged,sizeof(output)) && !preempt_count() &&
        spinlock_quiescent(&tasks[0].state_lock),"lease_exhaustion_has_no_partial_acquisition");
    tasks[0].state_lock_lease=previous_lease;++cases;
    OK(task_state_enter(&tasks[0],handle(&tasks[0]),false,&output));
    uint32_t held=spinlock_state(&tasks[0].state_lock);
    __atomic_store_n(&tasks[0].state_lock.word,held & ~SPINLOCK_OWNED,__ATOMIC_RELEASE);
    CHECK(!task_state_held(&output),"guard_requires_actual_functional_lock");
    __atomic_store_n(&tasks[0].state_lock.word,held,__ATOMIC_RELEASE);
    OK(task_state_leave(&output));irq_restore(flags);++cases;
}

static void transfer(void)
{
    actor=handle(&tasks[0]);irq_flags_t flags=irq_save();task_state_pair_t pair;
    OK(task_state_pair_enter(&tasks[0],&tasks[1],false,&pair));spin_lock(&scheduler_lock);
    lock_task_handoff_t set=transfer_set(&tasks[0],&tasks[1]);
    OK(task_state_transfer_begin(&pair,&tasks[0],&tasks[1],42));
    lock_validator_task_handoff_begin(&set,42);
    task_state_pair_t before=pair;
    CHECK(task_state_transfer_finish(&pair,&tasks[0],&tasks[1],43)==TASK_STATE_BAD_TRANSFER,
          "wrong_sequence_rejected");
    CHECK(!memcmp(&before,&pair,sizeof(pair)),"rejected_transfer_intact");
    ++area.apic_id;
    CHECK(task_state_transfer_finish(&pair,&tasks[0],&tasks[1],42)==TASK_STATE_BAD_TRANSFER,
          "wrong_apic_rejected");--area.apic_id;
    preempt_disable();
    CHECK(task_state_transfer_finish(&pair,&tasks[0],&tasks[1],42)==TASK_STATE_BAD_TRANSFER,
          "external_reference_rejected");preempt_enable();
    OK(task_state_transfer_finish(&pair,&tasks[0],&tasks[1],42));
    CHECK(task_state_transfer_finish(&pair,&tasks[0],&tasks[1],42)==TASK_STATE_BAD_TRANSFER,
          "transfer_cannot_finish_twice");
    lock_validator_task_handoff_finish(&set,42,false);actor=handle(&tasks[1]);
    spin_unlock(&scheduler_lock);OK(task_state_pair_leave(&pair));irq_restore(flags);
    CHECK(!preempt_count(),"exact_transfer_release");cases+=4;
}

static void *holder(void *unused)
{
    (void)unused;bind(1);irq_flags_t flags=irq_save();task_state_guard_t guard;
    OK(task_state_enter(&tasks[0],handle(&tasks[0]),false,&guard));
    __atomic_store_n(&thread_ready,1,__ATOMIC_RELEASE);
    while(!__atomic_load_n(&thread_release,__ATOMIC_ACQUIRE)) spin_cpu_relax();
    OK(task_state_leave(&guard));irq_restore(flags);unbind();return NULL;
}

static void try_contention(void)
{
    pthread_t thread;CHECK(!pthread_create(&thread,NULL,holder,NULL),"create_holder");
    while(!__atomic_load_n(&thread_ready,__ATOMIC_ACQUIRE)) spin_cpu_relax();
    actor=handle(&tasks[1]);irq_flags_t flags=irq_save();spin_lock(&scheduler_lock);
    task_state_pair_t pair,before;memset(&pair,0xa5,sizeof(pair));before=pair;
    area.need_resched=1;
    CHECK(task_state_pair_try_selected(&scheduler_lock,&tasks[0],&tasks[1],&pair)==TASK_STATE_BUSY,
          "second_try_refuses_without_waiting");
    CHECK(!memcmp(&pair,&before,sizeof(pair)) && preempt_count()==1 && area.need_resched==1,
          "failed_pair_preserves_output_and_request");
    spin_unlock(&scheduler_lock);irq_restore(flags);
    __atomic_store_n(&thread_release,1,__ATOMIC_RELEASE);
    CHECK(!pthread_join(thread,NULL),"join_holder");
    flags=irq_save();spin_lock(&scheduler_lock);
    OK(task_state_pair_try_selected(&scheduler_lock,&tasks[0],&tasks[1],&pair));
    spin_unlock(&scheduler_lock);OK(task_state_pair_leave(&pair));irq_restore(flags);
    CHECK(!preempt_count(),"try_success_release");cases+=2;
}

static void *writer(void *argument)
{
    unsigned slot=(unsigned)(uintptr_t)argument;bind(slot);
    for(unsigned i=0;i<2000;++i) {
        task_registry_reference_t reference;
        CHECK(task_registry_get(handle(&tasks[0]),&reference)==TASK_REGISTRY_OK,"reference_before_state");
        irq_flags_t flags=irq_save();task_state_guard_t guard;
        OK(task_state_enter(reference.task,reference.handle,false,&guard));
        spin_lock(&scheduler_lock);
        ++reference.task->schedule_count;
        reference.task->wake_count=reference.task->schedule_count*3;
        spin_unlock(&scheduler_lock);
        CHECK(reference.task->wake_count==reference.task->schedule_count*3,"state_coherent_with_task_only");
        OK(task_state_leave(&guard));irq_restore(flags);
        CHECK(task_registry_put(&reference)==TASK_REGISTRY_OK,"reference_after_state");
    }
    unbind();return NULL;
}

static void concurrency(void)
{
    pthread_t threads[4];
    for(unsigned i=0;i<4;++i) CHECK(!pthread_create(&threads[i],NULL,writer,(void *)(uintptr_t)(i+1)),"create_writer");
    for(unsigned i=0;i<4;++i) CHECK(!pthread_join(threads[i],NULL),"join_writer");
    CHECK(tasks[0].schedule_count==8000 && tasks[0].wake_count==24000,"independent_transition_sum");
    task_registry_stats_t stats;
    CHECK(task_registry_stats(&stats)==TASK_REGISTRY_OK && stats.references_acquired==8000 &&
          stats.references_released==8000 && !stats.references_current,"reference_conservation");++cases;
}

static void claim_lifetime(void)
{
    task_handle_t old=handle(&tasks[0]);
    task_registry_reference_t owner,reader;
    CHECK(task_registry_get(old,&owner)==TASK_REGISTRY_OK &&
        task_registry_get(old,&reader)==TASK_REGISTRY_OK,"claim_references_admitted");
    task_registry_reference_t unchanged=owner;
    irq_flags_t flags=irq_save();task_state_guard_t state;
    OK(task_state_enter(owner.task,old,false,&state));spin_lock(&scheduler_lock);
    task_registry_guard_t registry;
    CHECK(task_registry_enter(&registry)==TASK_REGISTRY_OK,"claim_guard");
    CHECK(task_registry_claim_reference(&registry,&owner)==TASK_REGISTRY_REFERENCED &&
        !memcmp(&owner,&unchanged,sizeof(owner)) && tasks[0].registry_registered,
        "foreign_reference_prevents_terminal_conversion");
    CHECK(task_registry_leave(&registry)==TASK_REGISTRY_OK,"claim_guard_leave");
    spin_unlock(&scheduler_lock);OK(task_state_leave(&state));irq_restore(flags);++cases;
    CHECK(task_registry_put(&reader)==TASK_REGISTRY_OK,"foreign_reference_release");
    flags=irq_save();OK(task_state_enter(owner.task,old,false,&state));
    task_state_guard_t previous_guard=state;
    spin_lock(&scheduler_lock);
    CHECK(task_registry_enter(&registry)==TASK_REGISTRY_OK,"sole_reference_guard");
    task_registry_reference_t stale=owner;++stale.handle.lifecycle_generation;
    unchanged=stale;
    CHECK(task_registry_claim_reference(&registry,&stale)==TASK_REGISTRY_STALE &&
        !memcmp(&stale,&unchanged,sizeof(stale)),"stale_claim_preserves_reference");++cases;
    CHECK(task_registry_claim_reference(&registry,&owner)==TASK_REGISTRY_OK &&
        !owner.task && tasks[0].reap_claimed && !tasks[0].registry_registered &&
        !tasks[0].registry_references,"sole_reference_converts_to_exclusive_claim");
    CHECK(task_registry_leave(&registry)==TASK_REGISTRY_OK,"exclusive_claim_guard_leave");
    spin_unlock(&scheduler_lock);
    CHECK(task_state_destroy(&tasks[0])==TASK_STATE_BUSY,"release_embedded_lock_before_destroy");
    OK(task_state_leave(&state));
    task_state_guard_t rejected,rejected_before;
    memset(&rejected,0xa5,sizeof(rejected));rejected_before=rejected;
    CHECK(task_state_enter(&tasks[0],old,false,&rejected)==TASK_STATE_CLOSED &&
        !memcmp(&rejected,&rejected_before,sizeof(rejected)),"no_state_admission_after_terminal_claim");++cases;
    uint64_t generation=tasks[0].state_lock.validator_generation;
    OK(task_state_destroy(&tasks[0]));irq_restore(flags);++cases;
    task_registry_reference_t untouched;memset(&untouched,0xa5,sizeof(untouched));unchanged=untouched;
    CHECK(task_registry_get(old,&untouched)==TASK_REGISTRY_NOT_FOUND &&
        !memcmp(&untouched,&unchanged,sizeof(untouched)),"no_admission_after_terminal_claim");++cases;
    prepare(&tasks[0]);
    CHECK(tasks[0].lifecycle_generation!=old.lifecycle_generation &&
        tasks[0].state_lock.validator_generation!=generation,"address_reuse_changes_identity_and_instance");
    flags=irq_save();
    CHECK(task_state_leave(&previous_guard)==TASK_STATE_NOT_HELD,"old_guard_cannot_release_reused_storage");
    irq_restore(flags);++cases;
    task_registry_stats_t stats;
    CHECK(task_registry_stats(&stats)==TASK_REGISTRY_OK && !stats.references_current &&
        stats.references_acquired==8002 && stats.references_released==8002,
        "claim_conversion_preserves_reference_conservation");
}

int main(int argc,char **argv)
{
    CHECK(argc<=2,"arguments");negative=argc==2?argv[1]:NULL;bind(0);
    CHECK(task_registry_init() && rcu_host_boot(g_cpu_count),"registry_init");
    spinlock_init_named(&scheduler_lock,LOCK_CLASS_SCHEDULER);
    spinlock_init_named(&object_lock,LOCK_CLASS_SEMAPHORE);
    prepare(&tasks[1]);prepare(&tasks[0]); /* Identity order opposes address order. */
    if(negative) {
        irq_flags_t flags=irq_save();(void)flags;actor=handle(&tasks[0]);task_state_guard_t guard;
        if(!strcmp(negative,"inverse") || !strcmp(negative,"unscoped-try")) {
            spin_lock(&scheduler_lock);
            (void)task_state_enter(&tasks[0],handle(&tasks[0]),strcmp(negative,"inverse")!=0,&guard);
        } else if(!strcmp(negative,"registry-task")) {
            task_registry_guard_t registry;CHECK(task_registry_enter(&registry)==TASK_REGISTRY_OK,"negative_registry");
            (void)task_state_enter(&tasks[0],handle(&tasks[0]),false,&guard);
        } else if(!strcmp(negative,"identity-order")) {
            OK(task_state_enter(&tasks[0],handle(&tasks[0]),false,&guard));
            task_state_guard_t other;(void)task_state_enter(&tasks[1],handle(&tasks[1]),false,&other);
        } else CHECK(false,"unknown_negative");
        CHECK(false,"negative_was_accepted");
    }
    basic();transfer();try_contention();concurrency();claim_lifetime();
    static lock_statistics_t statistics[LOCK_GRAPH_CLASSES];uint64_t seq,pending,owned;
    CHECK(lock_validator_snapshot(statistics,&seq,&pending,&owned)==LOCK_OK,"statistics_snapshot");
    CHECK(!pending && !owned && statistics[LOCK_CLASS_TASK_STATE].acquired==
          statistics[LOCK_CLASS_TASK_STATE].released,"lock_conservation");
    CHECK(g_lock_graph.edges[LOCK_CLASS_TASK_STATE]&(UINT64_C(1)<<LOCK_CLASS_SCHEDULER),"task_to_queue_edge");
    CHECK(!(g_lock_graph.edges[LOCK_CLASS_SCHEDULER]&(UINT64_C(1)<<LOCK_CLASS_TASK_STATE)),"no_reverse_blocking_edge");
    unbind();printf("TASK_STATE_HOST PASS cases=%u transitions=8000 references=8002\n",cases);return 0;
}
