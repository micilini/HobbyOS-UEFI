/* Actual scheduler transactions, registry, task locks, ticket algorithm, lock
 * validator and GS preemption. Host IF/clock/stack delivery and storage replace
 * privileged boundaries. This is not a guest stack-switch or CPU proof. */
#define _GNU_SOURCE
#include "rcu-host-runtime.h"
#include <assert.h>
#include <asm/prctl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#ifndef SCHEDULER_IMPLEMENTATION
#define SCHEDULER_IMPLEMENTATION "../kernel/src/core/scheduler.c"
#endif
#include SCHEDULER_IMPLEMENTATION
#include "../kernel/src/core/irq_latency_boundary.h"
#include "../kernel/src/core/lock_validator.c"

#define CHECK(x, why) do { if (!(x)) { fprintf(stderr,"TASK_SCHED_ASSERT %s line=%d\n",why,__LINE__); abort(); } } while(0)
#define OK(x) CHECK((x)==TASK_STATE_OK,#x)
enum { HOST_CPUS=4, HOST_TASKS=7, RUNNER=4, NORMAL=5, INTERACTIVE=6 };
static cpu_local_t areas[HOST_CPUS];
static task_t tasks[HOST_TASKS];
static uint8_t stacks[HOST_TASKS][HOBBYOS_KERNEL_STACK_SIZE] __attribute__((aligned(4096)));
static _Thread_local unsigned long saved_gs;
static _Thread_local bool host_if=true;
static _Thread_local bool accounting_only;
static uint64_t host_now=10000000000ULL;
static uint32_t ready,release_holder,remote_done,attempt_wake;
static uint32_t wake_results[3];
static uint64_t switches[HOST_CPUS];
static const char *mode;
static bool wait_switch;
static task_handle_t waiting_handle;
static uint64_t waiting_generation;
static task_t *retirement_task;
enum { HOST_REAP_POPULATION=TASK_REAPER_BATCH_MAX+2 };
static task_t *retirement_tasks[HOST_REAP_POPULATION], *retirement_probe;
static task_handle_t retirement_handles[HOST_REAP_POPULATION];
static uint32_t retired_stacks,freed_tasks;
static uint32_t fault_outgoing_released,fault_caller_resumed,fault_finish_continue;
static scheduler_cpu_state_t *fault_finish_cpu;
static uint64_t fault_finish_sequence;
static bool drain_budget_active;
static unsigned drain_clock_reads;
volatile int g_panic_in_progress;
SmpCpuInfo g_cpus[HOBBYOS_MAX_CPUS];
uint32_t g_cpu_count=HOST_CPUS;

static void bind(unsigned slot)
{
    CHECK(slot<HOST_CPUS,"host_cpu_limit");
    CHECK(!syscall(SYS_arch_prctl,ARCH_GET_GS,&saved_gs),"save_gs");
    CHECK(!syscall(SYS_arch_prctl,ARCH_SET_GS,&areas[slot]),"bind_gs");
}
static void unbind(void)
{
    CHECK(!preempt_count(),"balanced_thread_references");
    CHECK(!syscall(SYS_arch_prctl,ARCH_SET_GS,saved_gs),"restore_gs");
}
static uint64_t host_deadline(void)
{
    struct timespec now;CHECK(!clock_gettime(CLOCK_MONOTONIC,&now),"host_clock");
    return (uint64_t)now.tv_sec*1000000000ULL+(uint64_t)now.tv_nsec;
}
static void wait_flag(const uint32_t *flag)
{
    uint64_t end=host_deadline()+10000000000ULL;
    while (!__atomic_load_n(flag,__ATOMIC_ACQUIRE)) {
        CHECK(host_deadline()<end,"host_control_boundary_deadline");
        sched_yield();
    }
}
bool cpu_local_access_ready(void) { return true; }
bool cpu_local_runtime_ready(void) { return true; }
bool cpu_local_current_slot(cpu_slot_t *out)
{
    CHECK(!host_if || preempt_count(),"cpu_identity_is_stable");
    *out=cpu_local_slot_raw();return *out<HOST_CPUS;
}
bool cpu_local_emergency_slot(cpu_slot_t *out) { *out=cpu_local_slot_raw();return *out<HOST_CPUS; }
const cpu_local_t *cpu_local_remote(cpu_slot_t slot) { return slot<HOST_CPUS ? &areas[slot] : NULL; }
uint32_t lapic_get_id(void) { return cpu_local_apic_raw(); }
bool irq_is_enabled(void) { return host_if; }
irq_flags_t irq_save(void) { irq_flags_t f=host_if?512:0;host_if=false;return f; }
void irq_latency_restore(uint64_t flags) { host_if=(flags&512)!=0; }
void irq_restore(irq_flags_t flags)
{
    /* Delivery is controlled by the test, including the exact deferred entry.
     * No host signal is used to impersonate a guest maskable interrupt. */
    lock_validator_irqs_enabling(flags);irq_latency_restore(flags);
    if (!strcmp(mode,"fault-return-race") && cpu_local_slot_raw()==0 && !preempt_count() &&
        g_scheduler_cpus[0].handoff.finished_count &&
        !spinlock_owned(&tasks[RUNNER].state_lock)) {
        __atomic_store_n(&fault_outgoing_released,1,__ATOMIC_RELEASE);
        wait_flag(&fault_finish_continue);
    }
}
bool interrupts_reschedule_pending(void) { return cpu_local_self_raw()->need_resched!=0; }
int interrupts_consume_reschedule(void) { int old=interrupts_reschedule_pending();cpu_local_self_raw()->need_resched=0;return old; }
void interrupts_request_reschedule(void) { cpu_local_self_raw()->need_resched=1; }
bool interrupt_context_snapshot(cpu_slot_t slot,interrupt_cpu_snapshot_t *out)
{ CHECK(slot==cpu_local_slot_raw(),"local_interrupt_snapshot");*out=(interrupt_cpu_snapshot_t){0};return true; }
bool interrupt_context_consume_preempt_epilogue(void) { CHECK(!host_if,"irq_delivery_masked");return true; }
uint64_t clock_monotonic_ns(void)
{
    if (drain_budget_active) {
        CHECK(host_if && !preempt_count(),"drain_budget_keeps_progress_context");
        ++drain_clock_reads;
        CHECK(drain_clock_reads<=5,"drain_observation_is_bounded");
        return 10000000000ULL+250000000ULL*(drain_clock_reads-1);
    }
    if (__atomic_load_n(&fault_caller_resumed,__ATOMIC_ACQUIRE)) {
        CHECK(host_if && !preempt_count(),"terminal_drain_allows_finisher_progress");
        __atomic_store_n(&fault_finish_continue,1,__ATOMIC_RELEASE);
        return host_deadline();
    }
    return __atomic_load_n(&host_now,__ATOMIC_ACQUIRE);
}
uint64_t clock_monotonic_ms(void) { return clock_monotonic_ns()/1000000; }
uint64_t timer_get_uptime_ms(void) { return clock_monotonic_ms(); }
void hpet_counter_stats_snapshot(hpet_counter_stats_t *out)
{ *out=(hpet_counter_stats_t){.counter_width_bits=64,.read_mode=HPET_COUNTER_READ_SPLIT64_STABLE}; }
clocksource_id_t clocksource_current(void) { return CLOCKSOURCE_KVM; }
uint64_t clocksource_epoch(void) { return 1; }
bool clocksource_read_local(cpu_slot_t slot,clocksource_sample_t *out)
{ (void)slot;(void)out;CHECK(false,"timing_disabled");return false; }
bool hpet_read_clock_sample(hpet_clock_sample_t *out) { (void)out;return false; }
irq_latency_lock_token_t irq_latency_lock_wait(uintptr_t lock)
{ CHECK(!accounting_only,"accounting_path_has_no_instrumented_lock");CHECK(!host_if && lock,"lock_wait_masks_local_irq");return (irq_latency_lock_token_t){.active=true}; }
void irq_latency_lock_acquired(uintptr_t lock,irq_latency_lock_token_t token)
{ CHECK(lock && token.active && !host_if && preempt_count(),"lock_acquisition_scope"); }
void irq_latency_lock_ticket(uintptr_t lock,uint16_t distance)
{
    (void)distance;
    CHECK(!accounting_only,"accounting_path_has_no_instrumented_lock");
    if (retirement_probe && lock==(uintptr_t)&retirement_probe->state_lock)
        CHECK(freed_tasks>=TASK_REAPER_BATCH_MAX,
              "full_reap_batch_is_freed_before_next_task_ticket");
    CHECK(lock && preempt_count(),"ticket_scope");
}
void irq_latency_lock_released(uintptr_t lock)
{
    CHECK(lock && !host_if,"lock_release_scope");
}
void serial_write_all(const char *text)
{ if (!strcmp(mode,"fault-return-race")) fputs(text,stderr); }
void serial_write_hex64_all(uint64_t value)
{ if (!strcmp(mode,"fault-return-race")) fprintf(stderr,"%016llX",(unsigned long long)value); }
void serial_putc_all(char value) { (void)value; }
void panic_halt_secondary(void) { abort(); }
void kpanic(const char *text)
{
    fprintf(stderr,"TASK_SCHED_PANIC case=%s text=%s graph=%u from=%u to=%u\n",
        mode,text,g_lock_graph.failure.error,g_lock_graph.failure.from,g_lock_graph.failure.to);
    abort();
}

void kernel_stack_retire(stack_handle_t owner,uint64_t id,uint64_t lifecycle)
{
    (void)owner;
    if (!strcmp(mode,"reap-batch-progress")) {
        retirement_task=NULL;
        for (unsigned i=0;i<HOST_REAP_POPULATION;++i)
            if (retirement_tasks[i] && retirement_tasks[i]->id==id)
                retirement_task=retirement_tasks[i];
    }
    CHECK(retirement_task && retirement_task->id==id &&
        retirement_task->lifecycle_generation==lifecycle && !preempt_count() &&
        !retirement_task->state_lock_ready && !retirement_task->registry_registered &&
        !retirement_task->registry_references && retirement_task->reap_claimed,
        "stack_retirement_follows_exclusive_claim_and_lock_destruction");
    free(retirement_task->stack_base);retirement_task->stack_base=NULL;++retired_stacks;
}
void kfree(void *pointer)
{
    CHECK(pointer==retirement_task && retired_stacks==freed_tasks+1 &&
        !retirement_task->state_lock_ready && !preempt_count(),"free_never_destroys_held_lock");
    if (!strcmp(mode,"reap-batch-progress")) {
        for (unsigned i=0;i<HOST_REAP_POPULATION;++i)
            if (retirement_tasks[i]==pointer) retirement_tasks[i]=NULL;
        if (retirement_probe==pointer) retirement_probe=NULL;
    }
    free(pointer);retirement_task=NULL;++freed_tasks;
}

static void initialize(void)
{
    for (unsigned i=0;i<HOST_CPUS;++i) {
        areas[i]=(cpu_local_t){.self=&areas[i],.slot=i,.apic_id=512+i,.bound=1,
            .scheduler=&g_scheduler_cpus[i]};
        g_cpus[i].slot=i;g_cpus[i].apic_id=512+i;
    }
    bind(0);
    CHECK(task_registry_init() && rcu_host_boot(4),"registry_initialization");
    list_init(&g_interactive_queue);list_init(&g_normal_queue);
    spinlock_init_named(&g_scheduler_lock,LOCK_CLASS_SCHEDULER);
    irq_flags_t flags=irq_save();
    for (unsigned i=0;i<HOST_TASKS;++i) {
        task_t *task=&tasks[i];
        task->state=TASK_READY;task->current_cpu_slot=TASK_CPU_SLOT_NONE;
        task->last_cpu_slot=i<HOST_CPUS?i:TASK_CPU_SLOT_NONE;
        task->flags=TASK_FLAG_SYSTEM|(i<HOST_CPUS?TASK_FLAG_IDLE|TASK_FLAG_KILL_PROTECTED:0);
        task->task_class=i==INTERACTIVE?TASK_CLASS_INTERACTIVE:TASK_CLASS_NORMAL;
        task->quantum=task->quantum_default=i==INTERACTIVE?INTERACTIVE_QUANTUM:DEFAULT_QUANTUM;
        task->stack_base=stacks[i];task->kernel_stack_bytes=sizeof(stacks[i]);
        task->kernel_stack_guard_bytes=HOBBYOS_KERNEL_STACK_GUARD_BYTES;
        task->kernel_stack_canary=HOBBYOS_KERNEL_STACK_CANARY;task->kernel_stack_guard_valid=1;
        task->rsp=(uintptr_t)(stacks[i]+sizeof(stacks[i])-56);
        memset(stacks[i],0xa5,sizeof(stacks[i]));
        list_init(&task->list);list_init(&task->registry_list);
        strcpy(task->name,"task-state-scheduler-host");
        task_registry_guard_t registry=scheduler_registry_enter();
        CHECK(task_registry_identify(&registry,task)==TASK_REGISTRY_OK,"private_identity");
        scheduler_registry_leave(&registry);
        OK(task_state_init(task));
        scheduler_task_transaction_t transaction=scheduler_task_enter(task);
        if (i<HOST_CPUS && i) {
            task->state=TASK_RUNNING;task->on_cpu=1;task->current_cpu_slot=i;
        } else if (i==RUNNER) {
            task->state=TASK_RUNNING;task->on_cpu=1;task->current_cpu_slot=0;
        } else if (i==INTERACTIVE) {
            task->state=TASK_BLOCKED;task->wait_active=1;task->wait_generation=1;
            task->wait_kind=TASK_WAIT_GENERIC;
        }
        registry=scheduler_registry_enter();
        CHECK(task_registry_publish(&registry,task)==TASK_REGISTRY_OK,"publish_after_lock_ready");
        scheduler_registry_leave(&registry);
        if (i==NORMAL) CHECK(enqueue_task_locked(task),"initial_ready_membership");
        scheduler_task_leave(&transaction);
    }
    for (unsigned i=0;i<HOST_CPUS;++i) {
        scheduler_cpu_state_t *cpu=&g_scheduler_cpus[i];
        cpu->slot=i;cpu->apic_id=512+i;cpu->idle=&tasks[i];
        cpu->current=i?&tasks[i]:&tasks[RUNNER];
        cpu->initialized=cpu->online=cpu->handoff_complete=cpu->bootstrap_attached=1;
        cpu->irq_preemption_enabled=1;
        CHECK(scheduler_accounting_initialize(&cpu->accounting,i,
            scheduler_task_identity(cpu->current),0,host_now)==SCHED_ACCOUNT_OK,"accounting_initialization");
        g_lock_identity_ready[i]=1;
    }
    g_scheduler_boot_state=SCHEDULER_BOOT_STARTED;
    irq_restore(flags);
}

static void balance(void)
{
    task_registry_stats_t registry;
    CHECK(task_registry_stats(&registry)==TASK_REGISTRY_OK,"registry_statistics");
    CHECK(!registry.references_current && registry.references_acquired==registry.references_released,
          "all_synchronous_references_reconciled");
    CHECK(!preempt_count() && !g_lock_graph.count[cpu_local_slot_raw()],"all_local_lock_ownership_released");
    for (unsigned slot=0;slot<HOST_CPUS;++slot) {
        CHECK(!g_scheduler_cpus[slot].selection.active,"no_reservation_survives_decision");
        CHECK(!g_scheduler_cpus[slot].handoff.active &&
            g_scheduler_cpus[slot].handoff.started_count==g_scheduler_cpus[slot].handoff.finished_count,
            "physical_transfer_population_reconciled");
    }
}

static void *deferred_fault_finish(void *argument)
{
    (void)argument;bind(0);host_if=false;
    scheduler_finish_switch(fault_finish_cpu,fault_finish_sequence);
    CHECK(false,"duplicate_finish_must_be_terminal");return NULL;
}

void switch_context(task_t *prev,task_t *next,void *state,uint64_t sequence)
{
    scheduler_cpu_state_t *cpu=state;
    CHECK(prev!=next && !host_if && task_state_owned(prev) && task_state_owned(next),"both_states_stabilized_before_switch");
    CHECK(cpu->handoff.state_pair.count==2 && preempt_count()==3 &&
        cpu->handoff.state_pair.stage==TASK_STATE_PAIR_TRANSFERRING,"exact_transferred_set");
    ++switches[cpu_local_slot_raw()];
    if (!strcmp(mode,"fault-return-race") && cpu==&g_scheduler_cpus[0]) {
        /* Controlled physical-switch boundary: CPU 0 finishes on a second
         * thread. The outgoing task becomes selectable on CPU 1 as soon as
         * its real ticket is released, before CPU 0 executes its tail. */
        fault_finish_cpu=cpu;fault_finish_sequence=sequence;
        pthread_t finisher;CHECK(!pthread_create(&finisher,NULL,deferred_fault_finish,NULL),"create_original_cpu_finisher");
        CHECK(!syscall(SYS_arch_prctl,ARCH_SET_GS,&areas[1]),"resume_on_other_cpu");
        wait_flag(&fault_outgoing_released);
        schedule_voluntary();
        CHECK(g_scheduler_cpus[1].current==prev && !preempt_count(),"outgoing_can_resume_before_original_finish_tail");
        __atomic_store_n(&fault_caller_resumed,1,__ATOMIC_RELEASE);
        return;
    }
    if (!strcmp(mode,"missing-state-lock")) {
        /* Deliberately corrupt the functional token, without disguising a
         * normal lock release as a valid transferred operation. */
        cpu->handoff.state_pair.guards[0].active=0;
    } else if (!strcmp(mode,"wrong-state-lifecycle")) {
        ++cpu->handoff.state_pair.incoming.lifecycle_generation;
    } else if (!strcmp(mode,"extra-reference")) preempt_disable();
    else if (!strcmp(mode,"wrong-task-lock")) cpu->handoff.state_pair.guards[0].task=&tasks[INTERACTIVE];
    if (wait_switch) {
        __atomic_store_n(&attempt_wake,1,__ATOMIC_RELEASE);
        uint64_t end=host_deadline()+10000000000ULL;
        while (1) {
            if (spinlock_waiter_present(&prev->state_lock)) break;
            CHECK(host_deadline()<end,"wake_attempt_reaches_transferred_lock");sched_yield();
        }
    }
    scheduler_finish_switch(state,sequence);
    CHECK(!preempt_count(),"handoff_balances_exact_set");
    if (!strcmp(mode,"double-finish")) scheduler_finish_switch(state,sequence);
    if (wait_switch) {
        wait_switch=false;
        wait_flag(&remote_done);
        /* Hosted delivery resumes the waiting logical task only after a second
         * actual scheduler decision/handoff. It does not claim a stack swap. */
        schedule_voluntary();
        CHECK(g_scheduler_cpus[cpu_local_slot_raw()].current==prev,"wait_resumes_original_identity");
    }
}

static void *promotion_peer(void *unused)
{
    (void)unused;bind(1);
    task_registry_reference_t reference;
    CHECK(task_registry_get(scheduler_task_identity(&tasks[NORMAL]),&reference)==TASK_REGISTRY_OK,"pin_before_waiting_for_lock");
    irq_flags_t flags=irq_save();task_state_guard_t guard;
    OK(task_state_enter(reference.task,reference.handle,false,&guard));
    __atomic_store_n(&ready,1,__ATOMIC_RELEASE);
    uint64_t end=host_deadline()+10000000000ULL;
    for (;;) {
        spin_lock(&g_scheduler_lock);
        bool reserved=g_scheduler_cpus[0].selection.active;
        if (reserved) CHECK(g_scheduler_cpus[0].selection.candidate==&tasks[NORMAL],"initial_normal_reservation");
        spin_unlock(&g_scheduler_lock);
        if (reserved) break;
        CHECK(host_deadline()<end,"selection_reaches_reservation");sched_yield();
    }
    CHECK(scheduler_wake_task_by_identity(tasks[INTERACTIVE].id,tasks[INTERACTIVE].lifecycle_generation,
        1,TASK_WAKE_SIGNAL)==SCHED_WAKE_WON,"new_interactive_wake_wins");
    OK(task_state_leave(&guard));CHECK(task_registry_put(&reference)==TASK_REGISTRY_OK,"release_candidate_reference");
    irq_restore(flags);unbind();return NULL;
}

static void promotion(void)
{
    pthread_t peer;CHECK(!pthread_create(&peer,NULL,promotion_peer,NULL),"create_promotion_peer");
    wait_flag(&ready);schedule_voluntary();CHECK(!pthread_join(peer,NULL),"join_promotion_peer");
    CHECK(g_scheduler_cpus[0].current==&tasks[INTERACTIVE] &&
        tasks[NORMAL].state==TASK_READY && !tasks[NORMAL].on_cpu &&
        tasks[NORMAL].queue_membership==TASK_QUEUE_RUNQ_NORMAL,"interactive_priority_revalidated_before_commit");
    CHECK(switches[0]==1 && tasks[RUNNER].state==TASK_READY,"one_physical_commit");
}

static void *competing_selector(void *unused)
{
    (void)unused;bind(1);
    irq_flags_t flags=spin_lock_irqsave(&g_scheduler_lock);
    scheduler_selection_rank_t rank;
    CHECK(runqueue_preview_locked(1,&rank)==&tasks[1] && rank==SCHED_SELECT_IDLE,
        "reserved_task_is_not_candidate_on_other_cpu");
    spin_unlock_irqrestore(&g_scheduler_lock,flags);
    schedule_voluntary();
    CHECK(g_scheduler_cpus[1].current==&tasks[1] && !switches[1],
        "reserved_task_is_not_selected_by_two_cpus");
    unbind();return NULL;
}
static void *reservation_holder(void *unused)
{
    (void)unused;bind(2);task_registry_reference_t reference;
    CHECK(task_registry_get(scheduler_task_identity(&tasks[NORMAL]),&reference)==TASK_REGISTRY_OK,"reservation_holder_reference");
    irq_flags_t flags=irq_save();task_state_guard_t state;
    OK(task_state_enter(reference.task,reference.handle,false,&state));
    __atomic_store_n(&ready,1,__ATOMIC_RELEASE);
    uint64_t end=host_deadline()+10000000000ULL;
    for (;;) {
        spin_lock(&g_scheduler_lock);
        bool reserved=g_scheduler_cpus[0].selection.active;
        spin_unlock(&g_scheduler_lock);
        if (reserved) break;
        CHECK(host_deadline()<end,"reservation_published_before_competing_selector");sched_yield();
    }
    pthread_t other;
    CHECK(!pthread_create(&other,NULL,competing_selector,NULL),"create_competing_selector");
    CHECK(!pthread_join(other,NULL),"join_competing_selector");
    OK(task_state_leave(&state));CHECK(task_registry_put(&reference)==TASK_REGISTRY_OK,"reservation_holder_put");
    irq_restore(flags);unbind();return NULL;
}
static void competing_selection(void)
{
    pthread_t holder_thread;
    CHECK(!pthread_create(&holder_thread,NULL,reservation_holder,NULL),"create_reservation_holder");
    wait_flag(&ready);schedule_voluntary();
    CHECK(!pthread_join(holder_thread,NULL),"join_reservation_holder");
    CHECK(g_scheduler_cpus[0].current==&tasks[NORMAL] &&
        g_scheduler_cpus[1].current==&tasks[1] && tasks[NORMAL].current_cpu_slot==0 &&
        switches[0]==1 && switches[1]==0,"unique_execution_after_competing_selections");
}

static void *holder(void *argument)
{
    task_t *task=argument;bind(1);task_registry_reference_t reference;
    CHECK(task_registry_get(scheduler_task_identity(task),&reference)==TASK_REGISTRY_OK,"holder_reference");
    irq_flags_t flags=irq_save();task_state_guard_t guard;
    OK(task_state_enter(task,reference.handle,false,&guard));
    __atomic_store_n(&ready,1,__ATOMIC_RELEASE);wait_flag(&release_holder);
    OK(task_state_leave(&guard));CHECK(task_registry_put(&reference)==TASK_REGISTRY_OK,"holder_put");
    irq_restore(flags);unbind();return NULL;
}

static void busy(void)
{
    pthread_t peer;
    task_t *target=!strcmp(mode,"first-busy")?&tasks[RUNNER]:&tasks[NORMAL];
    CHECK(!pthread_create(&peer,NULL,holder,target),"create_holder");wait_flag(&ready);
    irq_flags_t flags=irq_save();scheduler_cpu_state_t *cpu=&g_scheduler_cpus[0];
    __atomic_add_fetch(&host_now,1000,__ATOMIC_RELEASE);
    accounting_only=true;scheduler_account_time(host_now);accounting_only=false;
    for (unsigned tick=1;tick<=8;++tick) {
        __atomic_add_fetch(&host_now,1000,__ATOMIC_RELEASE);
        interrupts_request_reschedule();scheduler_preempt_from_irq(host_now);
        CHECK(cpu->current==&tasks[RUNNER] && !cpu->charged_ticks && cpu->pending_ticks==tick,
              "failed_state_try_preserves_task_and_debt");
        CHECK(interrupts_reschedule_pending() && !preempt_count() &&
            g_lock_graph.count[0]==0 && spinlock_quiescent(&g_scheduler_lock),"failed_state_try_restores_ownership_and_request");
        CHECK(tasks[RUNNER].runtime_ns_total==(tick+1)*1000 && cpu->accounting.live.events==tick+1,
              "tick_accounting_uses_no_task_or_queue_lock");
    }
    __atomic_store_n(&release_holder,1,__ATOMIC_RELEASE);CHECK(!pthread_join(peer,NULL),"join_holder");
    scheduler_preempt_deferred();
    CHECK(!cpu->pending_ticks && cpu->charged_ticks==8 && !interrupts_reschedule_pending(),"debt_charged_once_after_contention");
    irq_restore(flags);
}

static void *wake_peer(void *unused)
{
    (void)unused;bind(1);wait_flag(&attempt_wake);
    CHECK(scheduler_wake_task_by_identity(waiting_handle.id,waiting_handle.lifecycle_generation,
        waiting_generation,TASK_WAKE_SIGNAL)==SCHED_WAKE_WON,"wake_during_transfer_wins_once");
    __atomic_store_n(&remote_done,1,__ATOMIC_RELEASE);unbind();return NULL;
}

static void wait_handoff(void)
{
    scheduler_wait_admission_t admission;
    CHECK(scheduler_wait_admit(&admission,1),"wait_admission_before_object");
    spinlock_t object=SPINLOCK_INITIALIZER(LOCK_CLASS_SEMAPHORE);
    wait_queue_t queue;wait_queue_init(&queue);
    irq_flags_t flags=spin_lock_irqsave(&object);
    task_block_token_t token;
    CHECK(scheduler_prepare_block(&queue,TASK_BLOCKED,TASK_WAIT_GENERIC,(uintptr_t)&object,&token,&admission),"prepare_under_object_task_scheduler");
    waiting_handle=scheduler_task_identity(token.task);waiting_generation=token.wait_generation;
    CHECK(preempt_count()==3 && task_state_held(&token.state_guard),"prepared_token_owns_exact_protections");
    spin_unlock(&object);
    CHECK(preempt_count()==2 && task_state_held(&token.state_guard),"object_non_lifo_release_preserves_token");
    pthread_t peer;CHECK(!pthread_create(&peer,NULL,wake_peer,NULL),"create_wake_peer");
    wait_switch=true;
    CHECK(scheduler_commit_block(&token)==TASK_WAIT_RESULT_OK,"wait_result_after_physical_transfer");
    CHECK(!pthread_join(peer,NULL),"join_wake_peer");
    CHECK(!token.prepared && !token.task && !tasks[RUNNER].wait_active &&
        tasks[RUNNER].wait_kind==TASK_WAIT_NONE && tasks[RUNNER].state==TASK_RUNNING &&
        switches[0]==2 && list_empty(&queue.head),"wait_handoff_and_resume_conservation");
    irq_restore(flags);lock_validator_retire(&object);
}

static void wait_observation(void)
{
    scheduler_wait_admission_t admission;
    CHECK(scheduler_wait_admit(&admission,1),"observation_wait_admission");
    spinlock_t object=SPINLOCK_INITIALIZER(LOCK_CLASS_SEMAPHORE);
    wait_queue_t queue;wait_queue_init(&queue);
    irq_flags_t flags=spin_lock_irqsave(&object);
    task_block_token_t token;
    CHECK(scheduler_prepare_block(&queue,TASK_BLOCKED,TASK_WAIT_GENERIC,(uintptr_t)&object,&token,&admission),"observation_prepare");
    spin_unlock(&object);
    cpu_slot_t departed=scheduler_begin_wait_selection(&token);
    CHECK(departed==0 && !preempt_count(),"actual_wait_selection_boundary");
    task_snapshot_t snapshot;
    task_handle_t handle=scheduler_task_identity(&tasks[RUNNER]);
    CHECK(scheduler_snapshot_task_by_handle(handle,&snapshot) &&
        snapshot.schema==TASK_SNAPSHOT_SCHEMA && snapshot.transition==TASK_TRANSITION_WAIT &&
        snapshot.transition_generation==token.wait_generation && snapshot.wait_active &&
        snapshot.on_cpu && snapshot.state==TASK_BLOCKED &&
        snapshot.queue_membership==TASK_QUEUE_WAIT,"coherent_prepared_wait_observation");
    scheduler_runtime_stats_t statistics;
    CHECK(scheduler_validate_runtime_invariants(&statistics),"certified_wait_window_is_not_corruption");
    CHECK(scheduler_wake_task_by_identity(handle.id,handle.lifecycle_generation,
        token.wait_generation+1,TASK_WAKE_SIGNAL)==SCHED_WAKE_NO_MATCH &&
        tasks[RUNNER].wake_reason==TASK_WAKE_NONE && !tasks[RUNNER].deferred_ready,
        "stale_wait_generation_cannot_win");
    spin_lock(&g_scheduler_lock);
    ++g_scheduler_cpus[0].transition_owner.lifecycle_generation;
    spin_unlock(&g_scheduler_lock);
    CHECK(scheduler_snapshot_task_by_handle(handle,&snapshot) &&
        snapshot.transition==TASK_TRANSITION_INVALID &&
        !scheduler_validate_runtime_invariants(&statistics),"foreign_transition_token_is_not_accepted");
    spin_lock(&g_scheduler_lock);
    --g_scheduler_cpus[0].transition_owner.lifecycle_generation;
    spin_unlock(&g_scheduler_lock);
    CHECK(scheduler_wake_task_by_identity(handle.id,handle.lifecycle_generation,
        token.wait_generation,TASK_WAKE_SIGNAL)==SCHED_WAKE_WON,"wake_before_physical_handoff");
    CHECK(scheduler_wake_task_by_identity(handle.id,handle.lifecycle_generation,
        token.wait_generation,TASK_WAKE_TIMEOUT)==SCHED_WAKE_NO_MATCH &&
        tasks[RUNNER].wake_count==1 && tasks[RUNNER].wake_reason==TASK_WAKE_SIGNAL,
        "already_won_on_cpu_wait_cannot_win_again");
    CHECK(scheduler_snapshot_task_by_handle(handle,&snapshot) &&
        snapshot.transition==TASK_TRANSITION_WAIT && snapshot.deferred_ready &&
        snapshot.on_cpu && snapshot.wake_reason==TASK_WAKE_SIGNAL &&
        snapshot.queue_membership==TASK_QUEUE_NONE,"deferred_wake_keeps_one_current_owner");
    spin_lock(&g_scheduler_lock);task_state_pair_t pair;
    task_t *next=scheduler_select_pair_locked(departed,true,&pair);
    CHECK(scheduler_switch_locked(departed,next,&pair),"waiting_task_departs_original_cpu");
    /* Controlled CPU delivery, with no old local pointer or held lock. The
     * destination makes a real global-queue choice; no affinity is assigned. */
    CHECK(!syscall(SYS_arch_prctl,ARCH_SET_GS,&areas[1]),"deliver_resumption_on_another_cpu");
    schedule_voluntary();
    CHECK(g_scheduler_cpus[1].current==&tasks[RUNNER] &&
        tasks[RUNNER].current_cpu_slot==1 && g_scheduler_cpus[0].current==&tasks[NORMAL],
        "global_queue_handoff_migrates_waiting_task");
    CHECK(scheduler_complete_wait(&token)==TASK_WAIT_RESULT_OK && !token.prepared &&
        !tasks[RUNNER].wait_active && !preempt_count(),"wait_completion_uses_resumed_cpu_identity");
    irq_restore(flags);lock_validator_retire(&object);
}

static void wait_abort(void)
{
    scheduler_wait_admission_t admission;
    CHECK(scheduler_wait_admit(&admission,1),"abort_admission");
    spinlock_t object=SPINLOCK_INITIALIZER(LOCK_CLASS_SEMAPHORE);
    wait_queue_t queue;wait_queue_init(&queue);
    irq_flags_t flags=spin_lock_irqsave(&object);task_block_token_t token;
    CHECK(scheduler_prepare_block(&queue,TASK_BLOCKED,TASK_WAIT_GENERIC,(uintptr_t)&object,&token,&admission),"abort_preparation");
    scheduler_abort_block(&token,TASK_WAKE_ERROR);
    CHECK(preempt_count()==1 && !token.prepared && !token.task && list_empty(&queue.head) &&
        tasks[RUNNER].state==TASK_RUNNING && !tasks[RUNNER].wait_active &&
        !g_scheduler_cpus[0].transition_kind,"abort_preserves_object_and_removes_internal_protections");
    scheduler_abort_block(&token,TASK_WAKE_ERROR);
    CHECK(preempt_count()==1 && g_waits_aborted==1,"inactive_abort_has_no_second_release");
    spin_unlock_irqrestore(&object,flags);lock_validator_retire(&object);
}

static void *racing_wake(void *argument)
{
    unsigned index=(unsigned)(uintptr_t)argument;bind(index+1);wait_flag(&ready);
    task_wake_reason_t reasons[3]={TASK_WAKE_SIGNAL,TASK_WAKE_TIMEOUT,TASK_WAKE_CANCELLED};
    wake_results[index]=scheduler_wake_task_by_identity(tasks[INTERACTIVE].id,
        tasks[INTERACTIVE].lifecycle_generation,1,reasons[index]);
    unbind();return NULL;
}
static void wake_race(void)
{
    pthread_t peers[3];
    for (unsigned i=0;i<3;++i) CHECK(!pthread_create(&peers[i],NULL,racing_wake,(void *)(uintptr_t)i),"create_racing_wake");
    __atomic_store_n(&ready,1,__ATOMIC_RELEASE);
    for (unsigned i=0;i<3;++i) CHECK(!pthread_join(peers[i],NULL),"join_racing_wake");
    unsigned won=0,stale=0;
    for (unsigned i=0;i<3;++i) {won+=wake_results[i]==SCHED_WAKE_WON;stale+=wake_results[i]==SCHED_WAKE_NO_MATCH;}
    CHECK(won==1 && stale==2 && tasks[INTERACTIVE].wake_count==1 &&
        tasks[INTERACTIVE].duplicate_wake_count==2 && g_wakes_signal+g_wakes_timeout+g_wakes_cancelled==1 &&
        g_stale_wakes==2,"one_wake_winner_two_obsolete_results");
    CHECK(tasks[INTERACTIVE].state==TASK_READY && !tasks[INTERACTIVE].on_cpu &&
        tasks[INTERACTIVE].queue_membership==TASK_QUEUE_RUNQ_INTERACTIVE,"one_ready_queue_membership");
}

static void *retirement_reader(void *unused)
{
    (void)unused;bind(1);task_registry_reference_t reference;
    CHECK(task_registry_get(waiting_handle,&reference)==TASK_REGISTRY_OK,"retirement_reader_admitted");
    __atomic_store_n(&ready,1,__ATOMIC_RELEASE);wait_flag(&release_holder);
    CHECK(reference.task->id==waiting_handle.id &&
        reference.task->lifecycle_generation==waiting_handle.lifecycle_generation,
        "reference_keeps_retired_candidate_alive");
    CHECK(task_registry_put(&reference)==TASK_REGISTRY_OK,"retirement_reader_put");
    unbind();return NULL;
}
static unsigned reap_and_drain(uint64_t grace)
{
    unsigned n=scheduler_reap_zombies(grace);
    if (n) {
        CHECK(g_reaper_stats.free_inflight>=n && g_reaper_stats.retired_pending>=n,
              "new_claims_await_dispatch");
        rcu_host_drain();
    }
    return n;
}
static void reap_reference(void)
{
    task_t *task=calloc(1,sizeof(*task));CHECK(task,"allocate_host_task");
    task->stack_base=malloc(HOBBYOS_KERNEL_STACK_SIZE);CHECK(task->stack_base,"allocate_host_stack");
    memset(task->stack_base,0xa5,HOBBYOS_KERNEL_STACK_SIZE);
    task->kernel_stack_bytes=HOBBYOS_KERNEL_STACK_SIZE;
    task->kernel_stack_guard_bytes=HOBBYOS_KERNEL_STACK_GUARD_BYTES;
    task->rsp=(uintptr_t)task->stack_base+HOBBYOS_KERNEL_STACK_SIZE-56;
    task->state=TASK_ZOMBIE;task->current_cpu_slot=TASK_CPU_SLOT_NONE;
    task->flags=TASK_FLAG_SYSTEM;task->exit_started=task->cleanup_started=task->cleanup_done=1;
    task->lifecycle_notify_started=task->lifecycle_notify_completed=1;
    task->exit_reason=TASK_EXIT_NORMAL;task->zombie_generation=1;
    task->exit_started_ns=1000000000;task->cleanup_completed_ns=2000000000;
    task->zombie_entered_ns=3000000000;task->zombie_since_ms=3000;
    list_init(&task->list);list_init(&task->registry_list);strcpy(task->name,"host-retirement");
    irq_flags_t flags=irq_save();task_registry_guard_t registry=scheduler_registry_enter();
    CHECK(task_registry_identify(&registry,task)==TASK_REGISTRY_OK,"retirement_identity");
    scheduler_registry_leave(&registry);OK(task_state_init(task));
    scheduler_task_transaction_t transaction=scheduler_task_enter(task);
    registry=scheduler_registry_enter();CHECK(task_registry_publish(&registry,task)==TASK_REGISTRY_OK,"retirement_publication");
    scheduler_registry_leave(&registry);scheduler_task_leave(&transaction);irq_restore(flags);
    retirement_task=task;waiting_handle=scheduler_task_identity(task);
    pthread_t reader;CHECK(!pthread_create(&reader,NULL,retirement_reader,NULL),"create_retirement_reader");
    wait_flag(&ready);
    CHECK(scheduler_reap_zombies(0)==0 && !freed_tasks && !retired_stacks &&
        task->registry_registered && !task->reap_claimed && g_reaper_stats.deferred_registry_ref==1,
        "foreign_reference_blocks_actual_reaper");
    __atomic_store_n(&release_holder,1,__ATOMIC_RELEASE);CHECK(!pthread_join(reader,NULL),"join_retirement_reader");
    CHECK(reap_and_drain(0)==1 && freed_tasks==1 && retired_stacks==1 &&
        !g_reaper_stats.free_inflight && g_reaper_stats.reaped==1 &&
        !g_reaper_stats.claim_failures && !g_reaper_stats.invariant_failures,
        "reaper_converts_own_reference_then_releases_lock_before_free");
    task_snapshot_t output,before;memset(&output,0xa5,sizeof(output));before=output;
    CHECK(!scheduler_snapshot_task_by_handle(waiting_handle,&output) &&
        !memcmp(&output,&before,sizeof(output)),"retired_snapshot_has_no_dereference_or_partial_output");
}


static void reap_batch_progress(void)
{
    for (unsigned i=0;i<HOST_REAP_POPULATION;++i) {
        task_t *task=calloc(1,sizeof(*task));CHECK(task,"allocate_reap_population_task");
        task->stack_owner=(stack_handle_t){1,STACK_CPU_SLOTS+HOST_TASKS+i};
        task->stack_base=malloc(HOBBYOS_KERNEL_STACK_SIZE);CHECK(task->stack_base,"allocate_reap_population_stack");
        memset(task->stack_base,0xa5,HOBBYOS_KERNEL_STACK_SIZE);
        task->kernel_stack_bytes=HOBBYOS_KERNEL_STACK_SIZE;
        task->kernel_stack_guard_bytes=HOBBYOS_KERNEL_STACK_GUARD_BYTES;
        task->rsp=(uintptr_t)task->stack_base+HOBBYOS_KERNEL_STACK_SIZE-56;
        task->state=TASK_ZOMBIE;task->current_cpu_slot=TASK_CPU_SLOT_NONE;
        task->flags=TASK_FLAG_SYSTEM;task->exit_started=task->cleanup_started=task->cleanup_done=1;
        task->lifecycle_notify_started=task->lifecycle_notify_completed=1;
        task->exit_reason=TASK_EXIT_NORMAL;task->zombie_generation=1;
        task->exit_started_ns=1000000000;task->cleanup_completed_ns=2000000000;
        task->zombie_entered_ns=3000000000;task->zombie_since_ms=3000;
        list_init(&task->list);list_init(&task->registry_list);strcpy(task->name,"host-reap-population");
        irq_flags_t flags=irq_save();task_registry_guard_t registry=scheduler_registry_enter();
        CHECK(task_registry_identify(&registry,task)==TASK_REGISTRY_OK,"reap_population_identity");
        scheduler_registry_leave(&registry);OK(task_state_init(task));
        scheduler_task_transaction_t transaction=scheduler_task_enter(task);
        registry=scheduler_registry_enter();CHECK(task_registry_publish(&registry,task)==TASK_REGISTRY_OK,"reap_population_publication");
        scheduler_registry_leave(&registry);scheduler_task_leave(&transaction);irq_restore(flags);
        retirement_tasks[i]=task;retirement_handles[i]=scheduler_task_identity(task);
    }
    task_registry_reference_t foreign;
    CHECK(task_registry_get(retirement_handles[HOST_REAP_POPULATION-1],&foreign)==TASK_REGISTRY_OK,
          "batch_foreign_reference_admitted");
    retirement_probe=retirement_tasks[TASK_REAPER_BATCH_MAX];
    CHECK(reap_and_drain(0)==TASK_REAPER_BATCH_MAX &&
          freed_tasks==TASK_REAPER_BATCH_MAX && retired_stacks==freed_tasks &&
          !g_reaper_stats.free_inflight,"complete_batch_frees_before_another_admission");
    CHECK(g_reaper_stats.current_zombies==2 && g_reaper_stats.max_zombie_backlog>=2,
          "unexamined_backlog_remains_visible");
    CHECK(reap_and_drain(0)==1 && freed_tasks==HOST_REAP_POPULATION-1 &&
          g_reaper_stats.current_zombies==1 && g_reaper_stats.deferred_registry_ref,
          "batch_tail_still_obeys_foreign_lifetime_reference");
    CHECK(task_registry_put(&foreign)==TASK_REGISTRY_OK,"batch_foreign_reference_put");
    CHECK(reap_and_drain(0)==1 && freed_tasks==HOST_REAP_POPULATION &&
          retired_stacks==HOST_REAP_POPULATION && !g_reaper_stats.current_zombies &&
          !g_reaper_stats.free_inflight && !g_reaper_stats.claim_failures &&
          !g_reaper_stats.invariant_failures,"all_batch_lifetimes_reconciled");
    for (unsigned i=0;i<HOST_REAP_POPULATION;++i) {
        task_snapshot_t output,before;memset(&output,0xa5,sizeof(output));before=output;
        CHECK(!retirement_tasks[i] &&
              !scheduler_snapshot_task_by_handle(retirement_handles[i],&output) &&
              !memcmp(&output,&before,sizeof(output)),"batch_retired_output_intact");
    }
}

int main(int argc,char **argv)
{
    CHECK(argc==2,"one_finite_scenario_required");mode=argv[1];initialize();
    if (!strcmp(mode,"promotion")) promotion();
    else if (!strcmp(mode,"competing-selection")) competing_selection();
    else if (!strcmp(mode,"first-busy") || !strcmp(mode,"second-busy")) busy();
    else if (!strcmp(mode,"wait-handoff")) wait_handoff();
    else if (!strcmp(mode,"wait-observation")) wait_observation();
    else if (!strcmp(mode,"wait-abort")) wait_abort();
    else if (!strcmp(mode,"wake-race")) wake_race();
    else if (!strcmp(mode,"reap-reference")) reap_reference();
    else if (!strcmp(mode,"reap-batch-progress")) reap_batch_progress();
    else if (!strcmp(mode,"boot-fixtures")) CHECK(task_identity_selftests(),"boot_fixtures_use_real_state_protocol");
    else if (!strcmp(mode,"fault-return-race")) scheduler_task_state_test_fault(TASK_STATE_TEST_DOUBLE_FINISH);
    else if (!strcmp(mode,"fault-drain-budget")) {
        drain_budget_active=true;scheduler_test_finish_drain();drain_budget_active=false;
        CHECK(drain_clock_reads==5,"drain_uses_fixed_unextended_deadline");
    }
    else if (!strcmp(mode,"unlocked-transition")) {
        irq_flags_t flags=spin_lock_irqsave(&g_scheduler_lock);(void)flags;
        (void)queue_detach_locked(&tasks[NORMAL]);
        CHECK(false,"unprotected_state_transition_was_accepted");
    }
    else if (!strcmp(mode,"missing-state-lock") || !strcmp(mode,"wrong-state-lifecycle") ||
        !strcmp(mode,"extra-reference") || !strcmp(mode,"wrong-task-lock") || !strcmp(mode,"double-finish")) {
        schedule_voluntary();CHECK(false,"invalid_transfer_must_be_terminal");
    } else CHECK(false,"unknown_scenario");
    balance();unbind();
    printf("TASK_STATE_SCHEDULER PASS case=%s guest_boots=0\n",mode);
    return 0;
}
