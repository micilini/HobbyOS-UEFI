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
#include <sys/mman.h>
#ifndef SCHEDULER_IMPLEMENTATION
#define SCHEDULER_IMPLEMENTATION "../kernel/src/core/scheduler.c"
#endif
#include "../kernel/src/core/task_observation_cut.h"

/* Record the actual workspace decision independently of the result returned
 * by the scheduler. Queue movement cannot change registry membership. */
static _Thread_local unsigned movement_prepares, movement_busy;
static _Thread_local bool movement_record;
static task_observation_status_t movement_prepare(task_observation_cut_t *cut,
    const task_registry_reference_t *references, uint32_t count, uint64_t *sequence)
{
    task_observation_status_t status=task_observation_cut_prepare(cut,references,count,sequence);
    if (movement_record) {
        ++movement_prepares;
        if (status==TASK_OBSERVE_BUSY) ++movement_busy;
    }
    return status;
}
#define task_observation_cut_prepare movement_prepare
#include "../kernel/src/libc/string.h"
#define ksnprintf snprintf
#include SCHEDULER_IMPLEMENTATION
#undef ksnprintf
#undef task_observation_cut_prepare
#ifndef RESCHEDULE_IPI_IMPLEMENTATION
#define RESCHEDULE_IPI_IMPLEMENTATION "../kernel/src/core/reschedule_ipi.c"
#endif
#include RESCHEDULE_IPI_IMPLEMENTATION
#include "../kernel/src/core/irq_latency_boundary.h"
#include "../kernel/src/core/lock_validator.c"
#ifdef HOBBYOS_SELFTEST
/* Private mapped stacks are exercised by the stack runtime fixture. */
bool kernel_stack_test_batch_take(struct stack_test_batch *batch,stack_handle_t *owner,void **base)
{ (void)batch;(void)owner;(void)base;return false; }
#endif
#ifndef HOBBYOS_NUMA_SCHED_HOST
/* Historical roles lack firmware/physical provenance and keep absent hints. */
bool kernel_stack_physical(uint64_t address,uint64_t bytes,uint64_t *physical)
{ (void)address;(void)bytes;(void)physical;return false; }
bool kernel_stack_test_acquire_node(uint32_t node,stack_handle_t *owner,void **base)
{ (void)node;(void)owner;(void)base;return false; }
#endif


#define CHECK(x, why) do { if (!(x)) { fprintf(stderr,"TASK_SCHED_ASSERT %s line=%d\n",why,__LINE__); abort(); } } while(0)
#define OK(x) CHECK((x)==TASK_STATE_OK,#x)
enum { HOST_CPUS=4, HOST_TASKS=7, RUNNER=4, NORMAL=5, INTERACTIVE=6 };
static cpu_local_t areas[HOST_CPUS];
static task_t tasks[HOST_TASKS];
static uint8_t stacks[HOST_TASKS][HOBBYOS_KERNEL_STACK_SIZE] __attribute__((aligned(4096)));
static _Thread_local unsigned long saved_gs;
static _Thread_local bool host_if=true;
static bool host_runtime_ready=true;
static _Thread_local bool accounting_only;
static _Thread_local bool departure_invalidation_active,departure_invalidated;
static _Thread_local bool normal_mutation;
static _Thread_local bool coordination_probe;
static _Thread_local bool fast_priority_active;
static _Thread_local bool precheck_active, precheck_acquired;
static uint32_t precheck_window;
static _Thread_local uint32_t physical_reads, physical_bias;
#ifndef EXPECT_COORDINATION
#define EXPECT_COORDINATION 1u
#endif
#ifndef EXPECT_PHYSICAL_READS
#define EXPECT_PHYSICAL_READS 2u
#endif
static uint32_t fast_priority_window;
static uint32_t commit_window;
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
static bool snapshot_irq_active;
static _Thread_local bool movement_rename;
static _Thread_local uint64_t movement_epoch;
static _Thread_local unsigned movement_renames;
static unsigned snapshot_irq_count;
static bool idle_irq_active;
static uint32_t idle_request,idle_completed,idle_stop,idle_ready;
static _Thread_local bool observation_delivery;
static void observation_irq_boundary(void);
#ifdef HOBBYOS_REAP_SNAPSHOT_HOST
void reap_snapshot_test_irq_restored(void);
#endif
static scheduler_queue_test_pair_t fixture_pair;
static uint32_t fixture_holder_go,fixture_holder_ready,fixture_holder_release,fixture_holder_done;
static uint32_t fixture_injected,fixture_results[2];
static bool fixture_active;
static uint32_t fixture_irq_started, fixture_irq_wakes;
static bool fixture_irq_entry, fixture_irq_refusal;
static uint32_t fixture_peer_sampled;
static bool fixture_masked_before_ownership, fixture_restored_after_release;
volatile int g_panic_in_progress;
SmpCpuInfo g_cpus[HOBBYOS_MAX_CPUS];
uint32_t g_cpu_count=HOST_CPUS;
static uint32_t host_ipi_submissions[HOST_CPUS];
static bool host_irq_ready[HOST_CPUS] = {true, true, true, true};
static lapic_delivery_result_t (*host_ipi_transport)(cpu_slot_t, uint32_t);

bool irq_bootstrap_cpu_irq_ready(cpu_slot_t slot)
{
    return slot < HOST_CPUS && host_irq_ready[slot];
}

lapic_delivery_result_t lapic_send_ipi(uint32_t apic, uint32_t vector)
{
    CHECK(!host_if && vector == INT_VECTOR_RESCHEDULE, "host_reschedule_vector_and_if");
    for (cpu_slot_t slot = 0; slot < HOST_CPUS; ++slot) {
        if (g_cpus[slot].apic_id == apic) {
            __atomic_add_fetch(&host_ipi_submissions[slot], 1, __ATOMIC_RELAXED);
            if (host_ipi_transport) return host_ipi_transport(slot, vector);
            return LAPIC_DELIVERY_SUBMITTED;
        }
    }
    return LAPIC_DELIVERY_DESTINATION;
}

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
bool cpu_local_runtime_ready(void) { return host_runtime_ready; }
bool cpu_local_current_slot(cpu_slot_t *out)
{
    CHECK(!host_if || preempt_count(),"cpu_identity_is_stable");
    *out=cpu_local_slot_raw();return *out<HOST_CPUS;
}
bool cpu_local_emergency_slot(cpu_slot_t *out) { *out=cpu_local_slot_raw();return *out<HOST_CPUS; }
const cpu_local_t *cpu_local_remote(cpu_slot_t slot) { return slot<HOST_CPUS ? &areas[slot] : NULL; }
uint32_t lapic_get_id(void) { ++physical_reads; return cpu_local_apic_raw()+physical_bias; }
bool irq_is_enabled(void) { return host_if; }
irq_flags_t irq_save(void) { irq_flags_t f=host_if?512:0;host_if=false;return f; }
void irq_latency_restore(uint64_t flags)
{
    host_if=(flags&512)!=0;
    /* A controlled stale token between observation and commit must be refused
     * before any membership or physical handoff is published. */
    if (departure_invalidation_active && !departure_invalidated && !host_if &&
        cpu_local_slot_raw()==0 && preempt_count()==3 && g_lock_graph.count[0]==3 &&
        g_lock_graph.held[0][0].state==LOCK_HELD &&
        g_lock_graph.held[0][1].state==LOCK_HELD &&
        g_lock_graph.held[0][2].state==LOCK_HELD) {
        ++g_scheduler_cpus[0].handoff.sequence;departure_invalidated=true;
    }
    /* Controlled peer delivery after an actual nonempty queue hint, before
     * the first ticket is taken. No task/queue is held across the rendezvous. */
    if (precheck_active && cpu_local_slot_raw()==0 && !host_if &&
        !__atomic_load_n(&precheck_window,__ATOMIC_ACQUIRE) &&
        g_lock_graph.count[0]==1 && g_lock_graph.held[0][0].state==LOCK_ATTEMPT &&
        g_lock_graph.instances[g_lock_graph.held[0][0].instance].address==
            (uintptr_t)&g_scheduler_cpus[0].runqueue.lock) {
        precheck_acquired=true;
        __atomic_store_n(&precheck_window,1,__ATOMIC_RELEASE);
        wait_flag(&remote_done);
    }
    /* A remote publication after Q/T/T succeeds but before S admission must
     * still invalidate NORMAL. The peer owns a different queue; this seam
     * controls delivery, without replacing any lock or scheduling decision. */
    if (fast_priority_active && cpu_local_slot_raw()==0 && !host_if &&
        g_lock_graph.count[0]==3 &&
        !__atomic_load_n(&fast_priority_window,__ATOMIC_ACQUIRE)) {
        __atomic_store_n(&fast_priority_window,1,__ATOMIC_RELEASE);
        wait_flag(&remote_done);
    }
    /* Deliver the peer immediately after the selected Q/T/T acquisition,
     * outside the validator's metadata lock. This controls event delivery,
     * not the scheduler's class/debt decision. */
    if (coordination_probe && cpu_local_slot_raw()==0 && !host_if &&
        g_lock_graph.count[0]==3 && !__atomic_load_n(&commit_window,__ATOMIC_ACQUIRE)) {
        __atomic_store_n(&commit_window,1,__ATOMIC_RELEASE);wait_flag(&ready);
    }
}
void irq_restore(irq_flags_t flags)
{
    /* Delivery is controlled by the test, including the exact deferred entry.
     * No host signal is used to impersonate a guest maskable interrupt. */
    lock_validator_irqs_enabling(flags);irq_latency_restore(flags);
    observation_irq_boundary();
#ifdef HOBBYOS_REAP_SNAPSHOT_HOST
    reap_snapshot_test_irq_restored();
#endif
    if (fixture_active && cpu_local_slot_raw()==1 && host_if &&
        __atomic_load_n(&fixture_injected,__ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&fixture_holder_release,__ATOMIC_ACQUIRE)) {
#ifdef FIXTURE_RENDEZVOUS_EXPECT_ENTRY
        bool release=__atomic_load_n(&fixture_pair.first_error,__ATOMIC_ACQUIRE)!=0;
#else
        bool release=fixture_pair.busy[1] &&
            (strcmp(mode,"fixture-exhaustion") || fixture_pair.attempts[1]==SCHEDULER_QUEUE_TEST_ROUNDS);
#endif
        if (release) {
            CHECK(preempt_count()==1 && !g_lock_graph.count[1],
                  "fixture_busy_round_releases_all_protection_before_peer_progress");
            __atomic_store_n(&fixture_holder_release,1,__ATOMIC_RELEASE);
            wait_flag(&fixture_holder_done);
            if (fixture_irq_refusal) {
                /* A remote wake can succeed even when the refused member
                 * restores IF early. Sample the actual restore boundary. */
                uint32_t round=fixture_pair.attempts[1];
                fixture_restored_after_release=host_if && round &&
                    __atomic_load_n(&fixture_pair.released[0],__ATOMIC_ACQUIRE)>=round &&
                    __atomic_load_n(&fixture_pair.released[1],__ATOMIC_ACQUIRE)>=round;
                irq_flags_t delivered=irq_save();
                CHECK(scheduler_wake_task_by_identity(tasks[INTERACTIVE].id,
                    tasks[INTERACTIVE].lifecycle_generation,1,TASK_WAKE_SIGNAL)==SCHED_WAKE_WON,
                    "fixture_refused_irq_uses_actual_identity_wake");
                ++fixture_irq_wakes;irq_restore(delivered);
            }
        }
    }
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
{
    CHECK(slot==cpu_local_slot_raw(),"local_interrupt_snapshot");
    *out=(interrupt_cpu_snapshot_t){0};
#ifdef HOBBYOS_IDLE_PULL_HOST_TEST
    out->depth=host_irq_depth;
    out->preempt_epilogue=host_in_epilogue;
#endif
    return true;
}
bool interrupt_context_consume_preempt_epilogue(void) { CHECK(!host_if,"irq_delivery_masked");return true; }
static void observation_irq_boundary(void)
{
    if (observation_delivery || !__atomic_load_n(&g_task_observation_cut.active,__ATOMIC_SEQ_CST) ||
        !host_if || cpu_local_slot_raw()!=0) return;
    observation_delivery=true;
    if (movement_rename) {
        uint64_t epoch=__atomic_load_n(&g_task_observation_cut.active,__ATOMIC_SEQ_CST);
        if (epoch!=movement_epoch) {
            CHECK(epoch && !g_lock_graph.count[0],"rename_after_marker_release");
            movement_epoch=epoch;
            CHECK(task_registry_rename(tasks[NORMAL].id,
                ++movement_renames%2 ? "moving" : "task-state-scheduler-host")==TASK_REGISTRY_OK,
                "real_registry_change_after_capture");
        }
    }
    if (idle_irq_active) {
        uint32_t sequence=__atomic_add_fetch(&idle_request,1,__ATOMIC_RELEASE);
        uint64_t deadline=host_deadline()+10000000000ULL;
        while (__atomic_load_n(&idle_completed,__ATOMIC_ACQUIRE)<sequence) {
            CHECK(host_deadline()<deadline,"remote_idle_irq_progress");sched_yield();
        }
    }
    if (snapshot_irq_active) {
        /* The cut now precedes row copying. Deliver a real local IRQ at a
         * restored-IF boundary during collection, never under the marker. */
        irq_flags_t flags=irq_save();
        uint64_t tick=__atomic_add_fetch(&host_now,1000000,__ATOMIC_SEQ_CST);
        interrupts_request_reschedule();scheduler_preempt_from_irq(tick);
        irq_restore(flags);++snapshot_irq_count;
    }
    observation_delivery=false;
}
#ifndef HOBBYOS_MARKER_CLOCK_HOST
uint64_t clock_monotonic_ns(void)
{
    if (fixture_irq_entry || fixture_irq_refusal) {
        /* Peer zero is delivering an IRQ. Sample peer one from its actual
         * barrier loop, including IF, pin, validator and physical Q holder.
         * Without the rendezvous it reaches the attempted barrier under T/Q. */
        if (fixture_irq_entry && cpu_local_slot_raw()==1 &&
            !__atomic_load_n(&fixture_peer_sampled,__ATOMIC_ACQUIRE) &&
            (__atomic_load_n(&fixture_pair.irq_ready[1],__ATOMIC_ACQUIRE) ||
             __atomic_load_n(&fixture_pair.entered[1],__ATOMIC_ACQUIRE))) {
            fixture_masked_before_ownership=!host_if && preempt_count()==1 &&
                !g_lock_graph.count[1] &&
                __atomic_load_n(&g_scheduler_cpus[1].runqueue.holder,__ATOMIC_ACQUIRE)==TASK_CPU_SLOT_NONE;
            __atomic_store_n(&fixture_peer_sampled,1,__ATOMIC_RELEASE);
        }
        if (fixture_irq_entry && cpu_local_slot_raw()==0 &&
            __atomic_load_n(&fixture_pair.prepared[0],__ATOMIC_ACQUIRE) &&
            !__atomic_load_n(&fixture_irq_started,__ATOMIC_ACQUIRE)) {
            CHECK(host_if && preempt_count()==1 && !g_lock_graph.count[0],
                  "fixture_irq_delivery_starts_without_scheduler_locks");
            __atomic_store_n(&fixture_irq_started,1,__ATOMIC_RELEASE);
            uint64_t end=host_deadline()+UINT64_C(10000000000);
            while (!__atomic_load_n(&fixture_peer_sampled,__ATOMIC_ACQUIRE)) {
                CHECK(host_deadline()<end,"fixture_peer_reaches_delivery_boundary");
                sched_yield();
            }
            irq_flags_t flags=irq_save();
            CHECK(scheduler_wake_task_by_identity(tasks[INTERACTIVE].id,
                tasks[INTERACTIVE].lifecycle_generation,1,TASK_WAKE_SIGNAL)==SCHED_WAKE_WON,
                "fixture_irq_uses_actual_identity_wake");
            ++fixture_irq_wakes;irq_restore(flags);
        }
        return host_deadline();
    }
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
#endif
irq_latency_lock_token_t irq_latency_lock_wait(uintptr_t lock)
{ CHECK(!accounting_only,"accounting_path_has_no_instrumented_lock");CHECK(!host_if && lock,"lock_wait_masks_local_irq");return (irq_latency_lock_token_t){.active=true}; }
void irq_latency_lock_acquired(uintptr_t lock,irq_latency_lock_token_t token)
{
    CHECK(lock && token.active && !host_if && preempt_count(),"lock_acquisition_scope");
}
static void fixture_ticket_delivery(uintptr_t lock)
{
    if (fixture_active && cpu_local_slot_raw()==1 &&
        lock==(uintptr_t)&g_queue_test_members[1].state_lock &&
        __atomic_load_n(&fixture_pair.prepared[1],__ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&fixture_injected,__ATOMIC_ACQUIRE)) {
        wait_flag(&fixture_pair.entered[0]);
        __atomic_store_n(&fixture_holder_go,1,__ATOMIC_RELEASE);
        wait_flag(&fixture_holder_ready);
        __atomic_store_n(&fixture_injected,1,__ATOMIC_RELEASE);
    }
}
void irq_latency_lock_ticket(uintptr_t lock,uint16_t distance)
{
    (void)distance;
#ifdef HOBBYOS_REMOTE_WAKE_HOST_TEST
    extern void remote_wake_host_ticket(uintptr_t);
    remote_wake_host_ticket(lock);
#endif
    fixture_ticket_delivery(lock);
    CHECK(!accounting_only,"accounting_path_has_no_instrumented_lock");
    CHECK(!normal_mutation || lock!=(uintptr_t)&g_scheduler_lock,
          "normal_membership_does_not_acquire_coordination");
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
    if (!strcmp(mode,"stale-departure-sequence")) {
        CHECK(departure_invalidated && !g_scheduler_cpus[0].handoff.active &&
            !switches[0] && tasks[NORMAL].state==TASK_READY && !tasks[NORMAL].on_cpu &&
            tasks[NORMAL].queue_membership==TASK_QUEUE_RUNQ_NORMAL &&
            tasks[NORMAL].runqueue_slot==0,
            "stale_departure_refused_before_membership_and_handoff_commit");
    }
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
void *kmalloc(size_t size) { CHECK(!preempt_count(),"workspace_allocation_outside_locks");return malloc(size); }
void kfree(void *pointer)
{
    bool task_storage=pointer==retirement_task;
    if (!strcmp(mode,"reap-batch-progress"))
        for (unsigned i=0;i<HOST_REAP_POPULATION;++i) task_storage|=pointer==retirement_tasks[i];
    if (!task_storage) {CHECK(!preempt_count(),"workspace_release_outside_locks");free(pointer);return;}
    CHECK(pointer==retirement_task && retired_stacks==freed_tasks+1 &&
        !retirement_task->state_lock_ready && !preempt_count(),"free_never_destroys_held_lock");
    if (!strcmp(mode,"reap-batch-progress")) {
        for (unsigned i=0;i<HOST_REAP_POPULATION;++i)
            if (retirement_tasks[i]==pointer) retirement_tasks[i]=NULL;
        if (retirement_probe==pointer) retirement_probe=NULL;
    }
    free(pointer);retirement_task=NULL;++freed_tasks;
}

static scheduler_task_transaction_t private_domain(task_t *task,unsigned slot)
{
    scheduler_task_transaction_t transaction={.flags=irq_save()};
    OK(task_state_enter(task,scheduler_task_identity(task),false,&transaction.state));
    CHECK(scheduler_runqueue_enter(&g_scheduler_cpus[slot].runqueue,false,&transaction.queue)==SCHED_RUNQ_OK,"fixture_queue_acquired");
    CHECK(scheduler_runqueue_bind_private(&g_scheduler_cpus[slot].runqueue,task)==SCHED_RUNQ_OK,"fixture_bound_before_publication");
    scheduler_coordination_lock();transaction.coordinated=true;
    return transaction;
}
/* Move the hosted GS boundary only when the target has no live peer.
 * Run the actual nonblocking drain and restore the exact prior context. */
static inline void host_drain(unsigned target)
{
    irq_flags_t flags=irq_save();
    cpu_slot_t origin=cpu_local_slot_raw();
    CHECK(!preempt_count() && !syscall(SYS_arch_prctl,ARCH_SET_GS,&areas[target]),
          "deliver_to_unowned_host_cpu");
    uint8_t active=areas[target].preempt_active;
    areas[target].preempt_active=1;
    scheduler_remote_drain(&g_scheduler_cpus[target]);
    areas[target].preempt_active=active;
    CHECK(!preempt_count() && !syscall(SYS_arch_prctl,ARCH_SET_GS,&areas[origin]),
          "restore_after_inbox_delivery");
    irq_restore(flags);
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
    spinlock_init_named(&g_scheduler_lock,LOCK_CLASS_SCHEDULER);
    irq_flags_t flags=irq_save();
    for (unsigned i=0;i<HOST_CPUS;++i)
        CHECK(scheduler_runqueue_init(&g_scheduler_cpus[i].runqueue,i)==SCHED_RUNQ_OK,"queue_initialized_before_task");
    g_scheduler_online_count=HOST_CPUS;
    for (unsigned i=0;i<HOST_TASKS;++i) {
        task_t *task=&tasks[i];
        task->state=TASK_READY;task->current_cpu_slot=TASK_CPU_SLOT_NONE;
        task->last_cpu_slot=i<HOST_CPUS?i:TASK_CPU_SLOT_NONE;
        task->flags=TASK_FLAG_SYSTEM|(i<HOST_CPUS?TASK_FLAG_IDLE|TASK_FLAG_KILL_PROTECTED:0);
        task->task_class=i==INTERACTIVE?TASK_CLASS_INTERACTIVE:TASK_CLASS_NORMAL;
        task->quantum=task->quantum_default=i==INTERACTIVE?INTERACTIVE_QUANTUM:DEFAULT_QUANTUM;
        task->stack_owner=(stack_handle_t){1,STACK_CPU_SLOTS+i};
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
        scheduler_task_transaction_t transaction=private_domain(task,(task->flags&TASK_FLAG_IDLE)?task->last_cpu_slot:
            (((!strcmp(mode,"remote-promotion") || !strcmp(mode,"fast-priority")) &&
                task==&tasks[INTERACTIVE])?2:0));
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

/* Optional hosted boundary observer; never compiled into the kernel. */
static void (*host_switch_observer)(task_t *, task_t *, void *, uint64_t);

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
    if (!strcmp(mode,"wrong-owner-apic")) ++cpu->handoff.owner_apic_id;
    else if (!strcmp(mode,"wrong-pair-apic")) ++cpu->handoff.state_pair.apic;
    else if (!strcmp(mode,"wrong-both-apic")) {
        ++cpu->handoff.owner_apic_id;++cpu->handoff.state_pair.apic;
    } else if (!strcmp(mode,"wrong-physical-apic")) physical_bias=1;
    if (host_switch_observer) host_switch_observer(prev,next,state,sequence);
    scheduler_finish_switch(state,sequence);
#ifdef HOBBYOS_IDLE_PULL_HOST_TEST
    idle_pull_host_return();
#endif
    if (!strncmp(mode,"wrong-",6) && strstr(mode,"-apic"))
        CHECK(false,"physical_or_token_mismatch_must_be_terminal");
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
        scheduler_runqueue_guard_t queue;
        CHECK(scheduler_runqueue_enter(&g_scheduler_cpus[0].runqueue,false,&queue)==SCHED_RUNQ_OK,"reservation_queue_acquired");
        bool reserved=g_scheduler_cpus[0].selection.active;
        if (reserved) CHECK(g_scheduler_cpus[0].selection.candidate==&tasks[NORMAL],"initial_normal_reservation");
        CHECK(scheduler_runqueue_leave(&queue)==SCHED_RUNQ_OK,"reservation_queue_released");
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

static void fast_selection(void)
{
    unsigned slot=!strcmp(mode,"fast-remote");
    if (slot) { unbind();bind(slot); }
    task_registry_stats_t before,after;
    CHECK(task_registry_stats(&before)==TASK_REGISTRY_OK,"fast_selection_registry_before");
    uint64_t local_lease=g_scheduler_cpus[slot].runqueue.lease;
    uint64_t source_lease=g_scheduler_cpus[0].runqueue.lease;
    uint64_t reservations=g_scheduler_cpus[0].runqueue.reservations;
    uint32_t physical_before=physical_reads;
    lock_statistics_t coordination_before=g_lock_graph.statistics[LOCK_CLASS_SCHEDULER];
    schedule_voluntary();
    lock_statistics_t coordination_after=g_lock_graph.statistics[LOCK_CLASS_SCHEDULER];
    CHECK(task_registry_stats(&after)==TASK_REGISTRY_OK,"fast_selection_registry_after");
    CHECK(g_scheduler_cpus[slot].current==&tasks[NORMAL] && tasks[NORMAL].on_cpu &&
          tasks[NORMAL].current_cpu_slot==slot && tasks[NORMAL].runqueue_slot==slot &&
          switches[slot]==1,"fast_selection_has_one_exact_physical_handoff");
    CHECK(after.references_acquired==before.references_acquired &&
          after.references_released==before.references_released &&
          g_scheduler_cpus[0].runqueue.reservations==reservations,
          "uncontended_selection_needs_no_lifetime_gap_or_reservation");
    CHECK(g_scheduler_cpus[slot].runqueue.lease==local_lease+1 &&
          g_scheduler_cpus[0].runqueue.lease==source_lease+1,
          "uncontended_selection_retains_each_queue_once");
    CHECK(coordination_after.acquired-coordination_before.acquired==EXPECT_COORDINATION &&
          (coordination_after.released-coordination_before.released)==EXPECT_COORDINATION,
          "preview_uses_hints_and_exact_commit_once");
    CHECK(physical_reads-physical_before==EXPECT_PHYSICAL_READS,"physical_witness_sampled_once_per_boundary");
    printf("OBSERVATIONS coordination=%u physical=%u\n",(unsigned)(coordination_after.released-coordination_before.released),physical_reads-physical_before);
    if (slot) { unbind();bind(0); }
}

static void *fast_priority_peer(void *unused)
{
    (void)unused;bind(1);wait_flag(&fast_priority_window);
    CHECK(scheduler_wake_task_by_identity(tasks[INTERACTIVE].id,
        tasks[INTERACTIVE].lifecycle_generation,1,TASK_WAKE_SIGNAL)==SCHED_WAKE_WON,
        "remote_interactive_published_after_successful_try");
    __atomic_store_n(&remote_done,1,__ATOMIC_RELEASE);unbind();return NULL;
}

static void fast_priority(void)
{
    pthread_t peer;
    CHECK(!pthread_create(&peer,NULL,fast_priority_peer,NULL),"create_fast_priority_peer");
    fast_priority_active=true;schedule_voluntary();fast_priority_active=false;
    CHECK(!pthread_join(peer,NULL),"join_fast_priority_peer");
    CHECK(fast_priority_window && remote_done &&
          g_scheduler_cpus[0].current==&tasks[INTERACTIVE] &&
          tasks[NORMAL].state==TASK_READY && !tasks[NORMAL].on_cpu &&
          tasks[NORMAL].queue_membership==TASK_QUEUE_RUNQ_NORMAL && switches[0]==1,
          "successful_try_still_revalidates_global_interactive_admission");
}

static void *precheck_peer(void *unused)
{
    (void)unused;bind(1);wait_flag(&precheck_window);
    schedule_voluntary();
    CHECK(g_scheduler_cpus[1].current==&tasks[INTERACTIVE] &&
          tasks[INTERACTIVE].on_cpu && switches[1]==1,
          "peer_physically_assigns_prechecked_interactive");
    __atomic_store_n(&remote_done,1,__ATOMIC_RELEASE);unbind();return NULL;
}

static void precheck_drained(void)
{
    CHECK(scheduler_wake_task_by_identity(tasks[INTERACTIVE].id,
        tasks[INTERACTIVE].lifecycle_generation,1,TASK_WAKE_SIGNAL)==SCHED_WAKE_WON,
        "interactive_ready_before_class_precheck");
    pthread_t peer;CHECK(!pthread_create(&peer,NULL,precheck_peer,NULL),"create_precheck_peer");
    precheck_active=true;schedule_voluntary();precheck_active=false;
    CHECK(!pthread_join(peer,NULL),"join_precheck_peer");
    CHECK(precheck_acquired && precheck_window && remote_done &&
          g_scheduler_cpus[0].current==&tasks[NORMAL] &&
          g_scheduler_cpus[1].current==&tasks[INTERACTIVE] && switches[0]==1 &&
          !g_interactive_available,
          "drained_interactive_precheck_is_refreshed_before_normal_scan");
}

static void preemption_observation(void)
{
    bool voluntary=!strcmp(mode,"watch-voluntary");
    bool deferred=!strcmp(mode,"watch-deferred");
    bool stale=!strcmp(mode,"watch-stale");
    task_handle_t target=scheduler_task_identity(&tasks[RUNNER]);
    if (stale) ++target.lifecycle_generation;
    if (!voluntary) {
        scheduler_task_transaction_t transaction=scheduler_task_enter(&tasks[RUNNER]);
        tasks[RUNNER].quantum=0;scheduler_task_leave(&transaction);
    }
    CHECK(scheduler_preempt_watch(target),"preemption_watch_armed");
    lock_statistics_t before=g_lock_graph.statistics[LOCK_CLASS_SCHEDULER];
    if (voluntary) schedule_voluntary();
    else {
        irq_flags_t flags=irq_save();interrupts_request_reschedule();
        if (deferred) scheduler_preempt_deferred();
        else scheduler_preempt_from_irq(__atomic_add_fetch(&host_now,1000,__ATOMIC_SEQ_CST));
        irq_restore(flags);
    }
    lock_statistics_t after=g_lock_graph.statistics[LOCK_CLASS_SCHEDULER];
    unsigned expected=voluntary?EXPECT_COORDINATION:EXPECT_COORDINATION+1u;
    CHECK(after.acquired-before.acquired==expected &&
          (after.released-before.released)==expected,
          "voluntary_handoff_does_not_acquire_unreachable_watch_coordination");
    CHECK(!g_preempt_switch_reason[0] && g_scheduler_cpus[0].current==&tasks[NORMAL] &&
          switches[0]==1,"watch_paths_clear_local_reason_after_physical_handoff");
    scheduler_preempt_event_t event;
    bool reported=scheduler_preempt_watch_result(&event,true);
    CHECK(reported==(!voluntary && !stale),"only_matching_preemption_handoff_is_observed");
    if (reported) CHECK(event.task==tasks[RUNNER].id &&
        event.lifecycle==tasks[RUNNER].lifecycle_generation && event.next_task==tasks[NORMAL].id &&
        event.next_lifecycle==tasks[NORMAL].lifecycle_generation &&
        event.sequence==g_scheduler_cpus[0].handoff.sequence && event.slot==0 && event.apic==512 &&
        event.reason==(deferred?3u:2u) && event.count==3 && event.state_locks==2 &&
        event.lock_set_verified,"preemption_observation_keeps_exact_physical_transfer");
}

static void *competing_selector(void *unused)
{
    (void)unused;bind(1);
    irq_flags_t flags=irq_save();scheduler_runqueue_guard_t queue;
    CHECK(scheduler_runqueue_enter(&g_scheduler_cpus[0].runqueue,false,&queue)==SCHED_RUNQ_OK,"source_queue_preview");
    CHECK(!scheduler_queue_first(&g_scheduler_cpus[0].runqueue,
        !strcmp(mode,"competing-interactive")?SCHED_SELECT_INTERACTIVE:SCHED_SELECT_NORMAL,1,0),
        "reserved_task_is_not_candidate_on_other_cpu");
    CHECK(scheduler_runqueue_leave(&queue)==SCHED_RUNQ_OK,"source_queue_preview_released");irq_restore(flags);
    schedule_voluntary();
    CHECK(g_scheduler_cpus[1].current==&tasks[1] && !switches[1],
        !strcmp(mode,"competing-interactive")?"unassigned_interactive_not_hidden_by_reservation":
        "reserved_task_is_not_selected_by_two_cpus");
    unbind();return NULL;
}
static void *reservation_holder(void *unused)
{
    (void)unused;bind(2);task_registry_reference_t reference;
    task_t *candidate=&tasks[!strcmp(mode,"competing-interactive")?INTERACTIVE:NORMAL];
    CHECK(task_registry_get(scheduler_task_identity(candidate),&reference)==TASK_REGISTRY_OK,"reservation_holder_reference");
    irq_flags_t flags=irq_save();task_state_guard_t state;
    OK(task_state_enter(reference.task,reference.handle,false,&state));
    __atomic_store_n(&ready,1,__ATOMIC_RELEASE);
    uint64_t end=host_deadline()+10000000000ULL;
    for (;;) {
        scheduler_runqueue_guard_t queue;
        CHECK(scheduler_runqueue_enter(&g_scheduler_cpus[0].runqueue,false,&queue)==SCHED_RUNQ_OK,"reservation_queue_acquired");
        bool reserved=g_scheduler_cpus[0].selection.active;
        CHECK(scheduler_runqueue_leave(&queue)==SCHED_RUNQ_OK,"reservation_queue_released");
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
    bool interactive=!strcmp(mode,"competing-interactive");
    if(interactive) CHECK(scheduler_wake_task_by_identity(tasks[INTERACTIVE].id,
        tasks[INTERACTIVE].lifecycle_generation,1,TASK_WAKE_SIGNAL)==SCHED_WAKE_WON,"competing_interactive_wake");
    pthread_t holder_thread;
    CHECK(!pthread_create(&holder_thread,NULL,reservation_holder,NULL),"create_reservation_holder");
    wait_flag(&ready);schedule_voluntary();
    CHECK(!pthread_join(holder_thread,NULL),"join_reservation_holder");
    task_t *candidate=&tasks[interactive?INTERACTIVE:NORMAL];
    CHECK(g_scheduler_cpus[0].current==candidate &&
        g_scheduler_cpus[1].current==&tasks[1] && candidate->current_cpu_slot==0 &&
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

static void *late_coordination_holder(void *unused)
{
    (void)unused;bind(1);wait_flag(&commit_window);
    irq_flags_t flags=irq_save();scheduler_coordination_lock();
    __atomic_store_n(&ready,1,__ATOMIC_RELEASE);wait_flag(&release_holder);
    scheduler_coordination_unlock();irq_restore(flags);unbind();return NULL;
}
static void coordination_contention(void)
{
    pthread_t peer;CHECK(!pthread_create(&peer,NULL,late_coordination_holder,NULL),"create_coordination_holder");
    coordination_probe=true;
    irq_flags_t flags=irq_save();scheduler_cpu_state_t *cpu=&g_scheduler_cpus[0];
    for (unsigned tick=1;tick<=8;++tick) {
        __atomic_add_fetch(&host_now,1000,__ATOMIC_RELEASE);
        interrupts_request_reschedule();scheduler_preempt_from_irq(host_now);
        CHECK(cpu->current==&tasks[RUNNER] && cpu->pending_ticks==tick && !cpu->charged_ticks &&
              interrupts_reschedule_pending() && !preempt_count() && !g_lock_graph.count[0],
              "late_coordination_refusal_preserves_debt_request_and_locks");
        CHECK(tasks[RUNNER].runtime_ns_total==tick*1000,
              "accounting_progresses_while_coordination_is_busy");
    }
    coordination_probe=false;
    __atomic_store_n(&release_holder,1,__ATOMIC_RELEASE);CHECK(!pthread_join(peer,NULL),"join_coordination_holder");
    scheduler_preempt_deferred();
    CHECK(!cpu->pending_ticks && cpu->charged_ticks==8 && !interrupts_reschedule_pending(),
          "coordination_refusal_debt_consumed_once");irq_restore(flags);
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
    scheduler_task_transaction_t corrupt=scheduler_task_enter(&tasks[RUNNER]);
    ++g_scheduler_cpus[0].transition_owner.lifecycle_generation;
    scheduler_task_leave(&corrupt);
    CHECK(scheduler_snapshot_task_by_handle(handle,&snapshot) &&
        snapshot.transition==TASK_TRANSITION_INVALID &&
        !scheduler_validate_runtime_invariants(&statistics),"foreign_transition_token_is_not_accepted");
    corrupt=scheduler_task_enter(&tasks[RUNNER]);
    --g_scheduler_cpus[0].transition_owner.lifecycle_generation;
    scheduler_task_leave(&corrupt);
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
    (void)departed;
    CHECK(schedule_impl_at(1,0,true),"waiting_task_departs_original_cpu");
    /* Controlled CPU delivery, with no old local pointer or held lock. The
     * destination makes a real bounded cross-queue choice; no affinity is assigned. */
    CHECK(!syscall(SYS_arch_prctl,ARCH_SET_GS,&areas[1]),"deliver_resumption_on_another_cpu");
    schedule_voluntary();
    CHECK(g_scheduler_cpus[1].current==&tasks[RUNNER] &&
        tasks[RUNNER].current_cpu_slot==1 && g_scheduler_cpus[0].current==&tasks[NORMAL],
        "cross_queue_handoff_migrates_waiting_task");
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
    scheduler_task_transaction_t transaction=private_domain(task,(task->flags&TASK_FLAG_IDLE)?task->last_cpu_slot:0);
    registry=scheduler_registry_enter();CHECK(task_registry_publish(&registry,task)==TASK_REGISTRY_OK,"retirement_publication");
    scheduler_registry_leave(&registry);++g_reaper_stats.current_zombies;scheduler_task_leave(&transaction);irq_restore(flags);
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
        scheduler_task_transaction_t transaction=private_domain(task,(task->flags&TASK_FLAG_IDLE)?task->last_cpu_slot:0);
        registry=scheduler_registry_enter();CHECK(task_registry_publish(&registry,task)==TASK_REGISTRY_OK,"reap_population_publication");
        scheduler_registry_leave(&registry);++g_reaper_stats.current_zombies;scheduler_task_leave(&transaction);irq_restore(flags);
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

static void *queue_holder(void *argument)
{
    unsigned target=(unsigned)(uintptr_t)argument;
    bind(1);irq_flags_t flags=irq_save();scheduler_runqueue_guard_t queue;
    CHECK(scheduler_runqueue_enter(&g_scheduler_cpus[target].runqueue,false,&queue)==SCHED_RUNQ_OK,"queue_holder_owns_target");
    __atomic_store_n(&ready,1,__ATOMIC_RELEASE);wait_flag(&release_holder);
    CHECK(scheduler_runqueue_leave(&queue)==SCHED_RUNQ_OK,"queue_holder_release");
    irq_restore(flags);unbind();return NULL;
}

static void queue_contention(bool unrelated)
{
    pthread_t peer;
    CHECK(!pthread_create(&peer,NULL,queue_holder,(void *)(uintptr_t)(unrelated?2:0)),"create_queue_holder");
    wait_flag(&ready);
    irq_flags_t flags=irq_save();scheduler_cpu_state_t *cpu=&g_scheduler_cpus[0];
    if (unrelated) {
        CHECK(schedule_impl_at(1,0,false) && cpu->current==&tasks[NORMAL] && switches[0]==1,
              "local_dispatch_progresses_while_unrelated_queue_is_held");
        CHECK(g_scheduler_cpus[2].runqueue.holder==1,"other_queue_still_owned_during_dispatch");
    } else {
        for (unsigned tick=1;tick<=8;++tick) {
            __atomic_add_fetch(&host_now,1000,__ATOMIC_RELEASE);interrupts_request_reschedule();
            scheduler_preempt_from_irq(host_now);
            CHECK(cpu->current==&tasks[RUNNER] && cpu->pending_ticks==tick && !cpu->charged_ticks &&
                  interrupts_reschedule_pending() && !preempt_count(),"busy_queue_retains_identity_debt_and_request");
            CHECK(tasks[RUNNER].runtime_ns_total==tick*1000 && cpu->accounting.live.events==tick,
                  "accounting_progresses_without_queue_ownership");
        }
    }
    __atomic_store_n(&release_holder,1,__ATOMIC_RELEASE);
    CHECK(!pthread_join(peer,NULL),"join_queue_holder");
    if (!unrelated) {
        scheduler_preempt_deferred();
        CHECK(cpu->charged_ticks==8 && !cpu->pending_ticks && !interrupts_reschedule_pending(),
              "queue_refusal_debt_is_consumed_once_after_release");
    }
    irq_restore(flags);
}

static void *reservation_owner(void *unused)
{
    (void)unused;bind(2);irq_flags_t flags=irq_save();task_registry_reference_t reference;
    CHECK(task_registry_get(scheduler_task_identity(&tasks[INTERACTIVE]),&reference)==TASK_REGISTRY_OK,"reserve_priority_lifetime");
    scheduler_runqueue_guard_t queue;
    CHECK(scheduler_runqueue_enter(&g_scheduler_cpus[0].runqueue,false,&queue)==SCHED_RUNQ_OK,"reserve_priority_source");
    CHECK(scheduler_runqueue_reserve(&g_scheduler_cpus[0].runqueue,&reference,2,1)==SCHED_RUNQ_OK,"reserve_priority_claim");
    CHECK(scheduler_runqueue_leave(&queue)==SCHED_RUNQ_OK,"reserve_priority_source_released");
    __atomic_store_n(&ready,1,__ATOMIC_RELEASE);wait_flag(&release_holder);
    CHECK(scheduler_runqueue_enter(&g_scheduler_cpus[0].runqueue,false,&queue)==SCHED_RUNQ_OK,"reserve_priority_cancel_source");
    CHECK(scheduler_runqueue_unreserve(&g_scheduler_cpus[0].runqueue,&reference,2,1,false)==SCHED_RUNQ_OK,"reserve_priority_cancel");
    CHECK(scheduler_runqueue_leave(&queue)==SCHED_RUNQ_OK,"reserve_priority_cancel_released");
    CHECK(task_registry_put(&reference)==TASK_REGISTRY_OK,"reserve_priority_reference_released");
    irq_restore(flags);unbind();return NULL;
}

static void reserved_priority(void)
{
    CHECK(scheduler_wake_task_by_identity(tasks[INTERACTIVE].id,tasks[INTERACTIVE].lifecycle_generation,
          1,TASK_WAKE_SIGNAL)==SCHED_WAKE_WON,"reserve_priority_wake");
    pthread_t peer;CHECK(!pthread_create(&peer,NULL,reservation_owner,NULL),"create_reservation_owner");
    wait_flag(&ready);irq_flags_t flags=irq_save();
    CHECK(g_interactive_available==1 && !g_interactive_assigned,"reservation_is_pending_not_execution");
    CHECK(schedule_impl_at(1,0,true) && g_scheduler_cpus[0].current==&tasks[0] &&
          tasks[NORMAL].state==TASK_READY && !tasks[NORMAL].on_cpu,"normal_cannot_bypass_unassigned_reserved_interactive");
    __atomic_store_n(&release_holder,1,__ATOMIC_RELEASE);CHECK(!pthread_join(peer,NULL),"join_reservation_owner");
    CHECK(schedule_impl_at(1,0,true) && g_scheduler_cpus[0].current==&tasks[INTERACTIVE] &&
          !g_interactive_available && !g_interactive_assigned,"released_reservation_progresses");
    irq_restore(flags);
}

static void *coordination_holder(void *unused)
{
    (void)unused;bind(1);irq_flags_t flags=irq_save();
    scheduler_coordination_lock();__atomic_store_n(&ready,1,__ATOMIC_RELEASE);
    wait_flag(&release_holder);scheduler_coordination_unlock();irq_restore(flags);unbind();return NULL;
}

static void independent_mutation(void)
{
    pthread_t peer;CHECK(!pthread_create(&peer,NULL,coordination_holder,NULL),"create_coordination_holder");
    wait_flag(&ready);irq_flags_t flags=irq_save();normal_mutation=true;
    scheduler_task_transaction_t transaction=scheduler_task_enter(&tasks[NORMAL]);
    CHECK(queue_detach_locked(&tasks[NORMAL]) && enqueue_task_locked(&tasks[NORMAL]),
          "actual_normal_membership_progresses_independent_of_coordination");
    scheduler_task_leave(&transaction);normal_mutation=false;
    CHECK(g_coordination_owner==1 && tasks[NORMAL].queue_membership==TASK_QUEUE_RUNQ_NORMAL,
          "normal_mutation_completes_while_coordinator_is_owned_remotely");
    __atomic_store_n(&release_holder,1,__ATOMIC_RELEASE);irq_restore(flags);
    CHECK(!pthread_join(peer,NULL),"join_coordination_holder");
}

static void *snapshot_mover(void *unused)
{
    (void)unused;bind(1);task_registry_reference_t reference;
    CHECK(task_registry_get(scheduler_task_identity(&tasks[NORMAL]),&reference)==TASK_REGISTRY_OK,"moving_snapshot_lifetime");
    wait_flag(&ready);
    for(unsigned i=0;i<2000;i++) {
        irq_flags_t flags=irq_save();task_state_guard_t state;
        OK(task_state_enter(reference.task,reference.handle,false,&state));
        scheduler_runqueue_pair_t queues;
        CHECK(scheduler_runqueue_pair_enter(&g_scheduler_cpus[0].runqueue,&g_scheduler_cpus[2].runqueue,false,&queues)==SCHED_RUNQ_OK,"snapshot_movement_queues");
        scheduler_observe_before_write(reference.task);
        unsigned source=reference.task->runqueue_slot,destination=source?0:2;
        CHECK(scheduler_runqueue_move(&g_scheduler_cpus[source].runqueue,&g_scheduler_cpus[destination].runqueue,reference.task)==SCHED_RUNQ_OK,"snapshot_actual_membership_moved");
        CHECK(scheduler_runqueue_pair_leave(&queues)==SCHED_RUNQ_OK,"snapshot_movement_release");
        OK(task_state_leave(&state));irq_restore(flags);
    }
    CHECK(task_registry_put(&reference)==TASK_REGISTRY_OK,"snapshot_mover_reference_released");
    unbind();return NULL;
}

static uint32_t publisher_entered,publisher_release;

static task_observation_status_t movement_fill(task_observation_row_t *row,void *context)
{
    task_observation_status_t status=scheduler_fill_observation_locked(row,context);
    __atomic_store_n(&publisher_entered,1,__ATOMIC_RELEASE);
    wait_flag(&publisher_release);
    return status;
}

static void *movement_publisher(void *unused)
{
    (void)unused;bind(1);
    task_registry_reference_t ref;
    CHECK(task_registry_get(scheduler_task_identity(&tasks[NORMAL]),&ref)==TASK_REGISTRY_OK,
          "publisher_has_lifetime");
    scheduler_task_transaction_t tx=scheduler_task_read(ref.task);
    CHECK(task_observation_cut_preserve(&g_task_observation_cut,ref.handle,movement_fill,
        ref.task)==TASK_OBSERVE_OK,"publisher_preserved_real_row");
    scheduler_task_leave(&tx);
    CHECK(task_registry_put(&ref)==TASK_REGISTRY_OK,"publisher_releases_lifetime");
    unbind();return NULL;
}

static task_snapshot_result_t movement_sample(task_snapshot_t *values)
{
    movement_prepares=movement_busy=0;
    movement_record=true;
    task_snapshot_result_t result=scheduler_snapshot_tasks(values,HOST_TASKS,0);
    movement_record=false;
    CHECK(result.attempts==movement_prepares && result.attempts>=1 && result.attempts<=4,
          "actual_prepare_count_matches_attempts");
    if (result.status==TASK_OBSERVE_OK) {
        CHECK(movement_busy+1==movement_prepares &&
              (movement_busy ? result.first_status==TASK_OBSERVE_BUSY &&
               result.first_stage==TASK_OBSERVE_CAPTURE : result.first_status==TASK_OBSERVE_OK),
              "successful_movement_preserves_prior_refusals");
    }
    return result;
}

static void movement_refusal(task_snapshot_result_t result,const task_snapshot_t *before,
                             const task_snapshot_t *values)
{
    CHECK(result.status==TASK_OBSERVE_EXHAUSTED && result.attempts==4 &&
          movement_busy==4 && result.first_status==TASK_OBSERVE_BUSY &&
          result.first_stage==TASK_OBSERVE_CAPTURE && !result.first_task.id &&
          !result.first_task.lifecycle_generation && !result.written &&
          !memcmp(before,values,HOST_TASKS*sizeof(*values)),
          "retiring_publisher_preserves_first_cause_and_output");
}

static void movement_causes(void)
{
    task_snapshot_t values[HOST_TASKS],before[HOST_TASKS];
    memset(values,0xa5,sizeof(values));memcpy(before,values,sizeof(values));
    task_registry_reference_t ref;
    uint64_t epoch;
    CHECK(task_registry_get(scheduler_task_identity(&tasks[NORMAL]),&ref)==TASK_REGISTRY_OK &&
          task_observation_cut_prepare(&g_task_observation_cut,&ref,1,&epoch)==TASK_OBSERVE_OK &&
          task_observation_cut_activate(&g_task_observation_cut,epoch,clock_monotonic_ns())==TASK_OBSERVE_OK,
          "activate_publisher_workspace");
    pthread_t peer;
    CHECK(!pthread_create(&peer,NULL,movement_publisher,NULL),"start_publisher");
    wait_flag(&publisher_entered);
    CHECK(task_observation_cut_finish(&g_task_observation_cut,epoch)==TASK_OBSERVE_OK &&
          __atomic_load_n(&g_task_observation_cut.users,__ATOMIC_SEQ_CST)==1,
          "retired_workspace_has_real_publisher");
    movement_refusal(movement_sample(values),before,values);
    __atomic_store_n(&publisher_release,1,__ATOMIC_RELEASE);
    CHECK(!pthread_join(peer,NULL) && task_registry_put(&ref)==TASK_REGISTRY_OK &&
          !__atomic_load_n(&g_task_observation_cut.users,__ATOMIC_SEQ_CST),
          "publisher_quiescent_before_membership_control");

    /* Invalidate exactly one real registry capture per attempt. */
    movement_rename=true;
    task_snapshot_result_t result=movement_sample(values);
    movement_rename=false;
    CHECK(result.status==TASK_OBSERVE_EXHAUSTED && movement_renames==4 && !movement_busy &&
          result.first_stage==TASK_OBSERVE_MEMBERSHIP && !result.first_task.id &&
          !result.first_task.lifecycle_generation && !result.written &&
          result.attempts==4 && result.first_status==TASK_OBSERVE_CHANGED &&
          !memcmp(before,values,sizeof(values)),"exhausted_integrated_snapshot_preserves_first_cause_and_output");
}

static void snapshot_movement(void)
{
    CHECK(tasks[NORMAL].runqueue_generation==2 && tasks[NORMAL].runqueue_slot==0,
          "snapshot_model_starts_after_binding_and_initial_enqueue");
    pthread_t peer;CHECK(!pthread_create(&peer,NULL,snapshot_mover,NULL),"create_snapshot_mover");
    __atomic_store_n(&ready,1,__ATOMIC_RELEASE);
    unsigned accepted=0,refused=0;
    for(unsigned i=0;i<500;i++) {
        task_snapshot_t values[HOST_TASKS],before[HOST_TASKS];
        memset(values,0xa5,sizeof(values));memcpy(before,values,sizeof(values));
        task_snapshot_result_t result=movement_sample(values);
        if(result.status==TASK_OBSERVE_EXHAUSTED) {
            ++refused;movement_refusal(result,before,values);
            continue;
        }
        CHECK(result.status==TASK_OBSERVE_OK && result.written==HOST_TASKS && !result.truncated,"integrated_snapshot_complete_population");
        ++accepted;bool seen[HOST_TASKS]={0};
        for(unsigned j=0;j<HOST_TASKS;j++) {
            CHECK(values[j].id && values[j].id<=HOST_TASKS && !seen[values[j].id-1],"integrated_snapshot_unique_population");
            seen[values[j].id-1]=true;
            if(values[j].id==tasks[NORMAL].id)
                CHECK(values[j].state==TASK_READY && !values[j].on_cpu &&
                    values[j].queue_membership==TASK_QUEUE_RUNQ_NORMAL &&
                    values[j].runqueue_slot==((values[j].runqueue_generation&1)?2u:0u),
                    "integrated_snapshot_movement_revision_matches_domain");
        }
    }
    CHECK(!pthread_join(peer,NULL),"join_snapshot_mover");
    CHECK(accepted && accepted+refused==500 && tasks[NORMAL].runqueue_generation==2002 &&
          tasks[NORMAL].runqueue_slot==0,"finite_snapshot_population_reconciled");
    movement_causes();
}

static void snapshot_workspace_busy(void)
{
    task_registry_reference_t reference;
    CHECK(task_registry_get(scheduler_task_identity(&tasks[NORMAL]),&reference)==TASK_REGISTRY_OK,
        "busy_observer_owns_lifetime");
    uint64_t sequence;
    CHECK(task_observation_cut_prepare(&g_task_observation_cut,&reference,1,&sequence)==TASK_OBSERVE_OK,
        "busy_observer_reserves_actual_workspace");
    task_snapshot_t values[HOST_TASKS],before[HOST_TASKS];
    memset(values,0xa5,sizeof(values));memcpy(before,values,sizeof(values));
    task_snapshot_result_t result=scheduler_snapshot_tasks(values,HOST_TASKS,0);
    CHECK(result.status==TASK_OBSERVE_EXHAUSTED && result.attempts==4 &&
        result.first_status==TASK_OBSERVE_BUSY && result.first_stage==TASK_OBSERVE_CAPTURE &&
        !memcmp(values,before,sizeof(values)),"busy_snapshot_has_finite_budget_and_intact_output");
    scheduler_runtime_stats_t stats;
    CHECK(!scheduler_validate_runtime_invariants(&stats) && stats.failure_code==8 && !stats.violations &&
        stats.snapshot.status==TASK_OBSERVE_EXHAUSTED && stats.snapshot.attempts==4 &&
        stats.snapshot.first_status==TASK_OBSERVE_BUSY && stats.snapshot.first_stage==TASK_OBSERVE_CAPTURE,
        "runtime_checker_preserves_typed_first_observation_cause");
    CHECK(task_observation_cut_finish(&g_task_observation_cut,sequence)==TASK_OBSERVE_OK &&
        task_registry_put(&reference)==TASK_REGISTRY_OK,"busy_observer_releases_session_and_lifetime");
}

static void snapshot_self_preemption(void)
{
    task_snapshot_t values[HOST_TASKS];
    uint64_t revision=tasks[RUNNER].state_revision;
    uint64_t ticks=g_scheduler_cpus[0].received_ticks;
    uint64_t elapsed=__atomic_load_n(&tasks[RUNNER].runtime_ns_total,__ATOMIC_SEQ_CST);
    snapshot_irq_active=true;
    task_snapshot_result_t result=scheduler_snapshot_tasks(values,HOST_TASKS,0);
    snapshot_irq_active=false;
    CHECK(host_if && !preempt_count(),"snapshot_restores_irq_and_preemption");
    CHECK(snapshot_irq_count && g_scheduler_cpus[0].received_ticks==ticks+snapshot_irq_count &&
          __atomic_load_n(&tasks[RUNNER].runtime_ns_total,__ATOMIC_SEQ_CST)==
              elapsed+snapshot_irq_count*1000000ULL,
          "actual_local_irq_accounting_keeps_progress");
    CHECK(!switches[0],"snapshot_observer_does_not_fake_physical_switch");
    CHECK(result.status==TASK_OBSERVE_OK && result.attempts==1 && result.written==HOST_TASKS,
          "local_irq_cannot_invalidate_pinned_observer");
    CHECK(tasks[RUNNER].state_revision==revision && interrupts_reschedule_pending() &&
          g_scheduler_cpus[0].pending_ticks==snapshot_irq_count,
          "observation_preserves_deferred_request_and_tick_debt");
    CHECK(values[RUNNER].runtime_ns_total==elapsed &&
          values[RUNNER].id==tasks[RUNNER].id && values[RUNNER].quantum==DEFAULT_QUANTUM,
          "snapshot_projects_tick_time_without_consuming_quantum_debt");
}

static void *idle_irq_peer(void *unused)
{
    (void)unused;bind(1);task_registry_reference_t reference;
    CHECK(task_registry_get(scheduler_task_identity(&tasks[NORMAL]),&reference)==TASK_REGISTRY_OK,
          "remote_writer_lifetime_before_state_access");
    __atomic_store_n(&idle_ready,1,__ATOMIC_RELEASE);
    while (!__atomic_load_n(&idle_stop,__ATOMIC_ACQUIRE)) {
        uint32_t sequence=__atomic_load_n(&idle_request,__ATOMIC_ACQUIRE);
        if (sequence==__atomic_load_n(&idle_completed,__ATOMIC_RELAXED)) {sched_yield();continue;}
        irq_flags_t flags=irq_save();interrupts_request_reschedule();
        uint64_t tick=__atomic_add_fetch(&host_now,1000000,__ATOMIC_SEQ_CST);
        scheduler_preempt_from_irq(tick);irq_restore(flags);
        if (!strcmp(mode,"snapshot-peer-change")) {
            scheduler_task_transaction_t change=scheduler_task_enter(reference.task);
            ++reference.task->wait_generation;
            scheduler_task_leave(&change);
        }
        __atomic_store_n(&idle_completed,sequence,__ATOMIC_RELEASE);
    }
    CHECK(task_registry_put(&reference)==TASK_REGISTRY_OK,"remote_writer_reference_released");
    unbind();return NULL;
}

static void snapshot_remote_idle(void)
{
    scheduler_task_transaction_t change=scheduler_task_enter(&tasks[NORMAL]);
    CHECK(queue_detach_locked(&tasks[NORMAL]),"remove_last_ready_work");
    tasks[NORMAL].state=TASK_BLOCKED;tasks[NORMAL].wait_active=1;
    tasks[NORMAL].wait_generation=1;tasks[NORMAL].wait_kind=TASK_WAIT_GENERIC;
    scheduler_task_leave(&change);
    task_snapshot_t before,after,values[HOST_TASKS];
    CHECK(scheduler_snapshot_task_by_handle(scheduler_task_identity(&tasks[1]),&before),"idle_before");
    uint64_t revision=tasks[1].state_revision;
    memset(values,0xa5,sizeof(values));
    pthread_t peer;CHECK(!pthread_create(&peer,NULL,idle_irq_peer,NULL),"create_remote_idle_cpu");
    wait_flag(&idle_ready);idle_irq_active=true;
    task_snapshot_result_t result=scheduler_snapshot_tasks(values,HOST_TASKS,0);
    scheduler_runtime_stats_t stats;bool valid=scheduler_validate_runtime_invariants(&stats);
    idle_irq_active=false;__atomic_store_n(&idle_stop,1,__ATOMIC_RELEASE);
    CHECK(!pthread_join(peer,NULL),"join_remote_idle_cpu");
    CHECK(scheduler_snapshot_task_by_handle(scheduler_task_identity(&tasks[1]),&after),"idle_after");
    uint64_t runtime=after.runtime_ns_total;after.runtime_ns_total=before.runtime_ns_total;
    CHECK(!memcmp(&before,&after,sizeof(before)) && runtime>before.runtime_ns_total,
          "remote_idle_ticks_change_time_without_state_or_membership");
    CHECK(!switches[1] && !g_scheduler_cpus[1].pending_ticks &&
          g_scheduler_cpus[1].charged_ticks==idle_completed && host_if && !preempt_count(),
          "idle_debt_is_consumed_once_without_switch_or_external_protection");
    if (!strcmp(mode,"snapshot-peer-change")) {
        CHECK(result.status==TASK_OBSERVE_OK && result.attempts==1 && valid &&
              values[NORMAL].wait_generation==1 && tasks[NORMAL].wait_generation>1 &&
              stats.failure_code==0 && stats.violations==0,
              "real_remote_change_preserves_the_common_cut");
    } else {
        CHECK(result.status==TASK_OBSERVE_OK && result.attempts==1 && valid &&
              tasks[1].state_revision==revision && stats.failure_code==0,
              "remote_idle_does_not_invalidate_global_observation");
    }
}

static void *fixture_holder(void *unused)
{
    (void)unused;bind(2);wait_flag(&fixture_holder_go);
    irq_flags_t flags=irq_save();scheduler_runqueue_guard_t guard;
    CHECK(scheduler_runqueue_enter(&g_scheduler_cpus[1].runqueue,false,&guard)==SCHED_RUNQ_OK,
          "fixture_external_holder_acquires_real_queue");
    __atomic_store_n(&fixture_holder_ready,1,__ATOMIC_RELEASE);
    wait_flag(&fixture_holder_release);
    CHECK(scheduler_runqueue_leave(&guard)==SCHED_RUNQ_OK,"fixture_external_holder_releases_queue");
    irq_restore(flags);__atomic_store_n(&fixture_holder_done,1,__ATOMIC_RELEASE);unbind();return NULL;
}

static void *fixture_member(void *argument)
{
    unsigned member=(unsigned)(uintptr_t)argument;bind(member);preempt_disable();
    if (fixture_irq_entry && member==1) wait_flag(&fixture_irq_started);
    fixture_results[member]=scheduler_queue_test_member(&fixture_pair,member);
    CHECK(host_if && preempt_count()==1 && !g_lock_graph.count[member],
          "fixture_member_balances_all_tickets_and_irq_scope");
    preempt_enable();unbind();return NULL;
}

static void fixture_irq_window(void)
{
    scheduler_task_transaction_t transaction=scheduler_task_enter(&tasks[INTERACTIVE]);
    tasks[INTERACTIVE].last_cpu_slot=1;
    tasks[INTERACTIVE].schedule_count=1;
    scheduler_task_leave(&transaction);
    fixture_pair.deadline_ns=host_deadline()+UINT64_C(3000000000);
    fixture_pair.resources_ready=1;fixture_irq_entry=true;
    unbind();bind(3);pthread_t workers[2];
    for(unsigned i=0;i<2;i++)
        CHECK(!pthread_create(&workers[i],NULL,fixture_member,(void *)(uintptr_t)i),
              "create_irq_fixture_member");
    for(unsigned i=0;i<2;i++) CHECK(!pthread_join(workers[i],NULL),"join_irq_fixture_member");
    fixture_irq_entry=false;
    CHECK(tasks[INTERACTIVE].wake_intent.stage==TASK_WAKE_INTENT_REMOTE &&
          tasks[INTERACTIVE].state==TASK_BLOCKED && g_wake_stats.delivery_pins==1,
          "fixture_irq_publishes_a_pinned_obligation");
    host_drain(1);
    fprintf(stderr,"QUEUE_IRQ_FIXTURE started=%u wakes=%u count=%llu state=%u slot=%u error=%u attempts=%u,%u operations=%u,%u\n",
        fixture_irq_started,fixture_irq_wakes,(unsigned long long)tasks[INTERACTIVE].wake_count,
        (unsigned)tasks[INTERACTIVE].state,tasks[INTERACTIVE].runqueue_slot,
        fixture_pair.first_error,fixture_pair.attempts[0],fixture_pair.attempts[1],
        fixture_pair.operations[0],fixture_pair.operations[1]);
    CHECK(fixture_irq_started && fixture_irq_wakes==1 &&
          tasks[INTERACTIVE].wake_count==1 && tasks[INTERACTIVE].state==TASK_READY &&
          tasks[INTERACTIVE].runqueue_slot==1,
          "fixture_irq_publishes_one_real_wake");
    CHECK(fixture_results[0] && fixture_results[1] && !fixture_pair.first_error &&
          fixture_pair.operations[0]==32 && fixture_pair.operations[1]==32 &&
          fixture_pair.overlap[0] && fixture_pair.overlap[1] &&
          fixture_pair.generation_after[0]-fixture_pair.generation_before[0]==64 &&
          fixture_pair.generation_after[1]-fixture_pair.generation_before[1]==64,
          "fixture_irq_wake_preserves_joint_round_progress");
    CHECK(fixture_peer_sampled && fixture_masked_before_ownership,
          "fixture_masks_irq_before_peer_ownership");
    unbind();bind(0);
}

static void fixture_contention(void)
{
    fixture_irq_refusal=!strcmp(mode,"fixture-irq-refusal");
    fixture_pair.deadline_ns=fixture_irq_refusal?host_deadline()+UINT64_C(3000000000):UINT64_MAX;
    fixture_pair.resources_ready=1;fixture_active=true;
    /* A finite real-thread delivery boundary forces the first Q admission
     * to encounter another owner. The queue/ticket algorithms are unmodified. */
    unbind();bind(3);pthread_t holder,workers[2];
    CHECK(!pthread_create(&holder,NULL,fixture_holder,NULL),"create_fixture_external_owner");
    for(unsigned i=0;i<2;i++)
        CHECK(!pthread_create(&workers[i],NULL,fixture_member,(void *)(uintptr_t)i),"create_fixture_member");
    for(unsigned i=0;i<2;i++)CHECK(!pthread_join(workers[i],NULL),"join_fixture_member");
    CHECK(!pthread_join(holder,NULL),"join_fixture_external_owner");fixture_active=false;
    if (fixture_irq_refusal) {
        CHECK(fixture_irq_wakes==1 && fixture_results[0] && fixture_results[1] &&
              !fixture_pair.first_error && tasks[INTERACTIVE].wake_count==1,
              "fixture_irq_refusal_preserves_joint_round_progress");
        CHECK(fixture_restored_after_release,"fixture_restores_only_after_joint_release");
        fixture_irq_refusal=false;
    }
    CHECK(fixture_injected && fixture_holder_done && fixture_pair.slot[0]!=fixture_pair.slot[1],
          "contention_was_real_and_cpu_domains_distinct");
#ifdef FIXTURE_RENDEZVOUS_EXPECT_ENTRY
    CHECK(!fixture_results[0] && !fixture_results[1] && !fixture_pair.operations[0] &&
          !fixture_pair.operations[1] && fixture_pair.first_error==1,
          "entry_aborts_on_busy_and_overwrites_first_cause");
#else
    bool exhausted=!strcmp(mode,"fixture-exhaustion");
    CHECK(fixture_pair.attempts[0]==fixture_pair.attempts[1] &&
          fixture_pair.attempts[1]==(exhausted?SCHEDULER_QUEUE_TEST_ROUNDS:2) &&
          fixture_pair.busy[1]==(exhausted?SCHEDULER_QUEUE_TEST_ROUNDS:1),
          "fixture_round_population_is_bounded_and_reconciled");
    if (exhausted) {
        CHECK(!fixture_results[0] && !fixture_results[1] && !fixture_pair.operations[0] &&
              !fixture_pair.operations[1] && fixture_pair.first_error==2,
              "persistent_queue_contention_is_explicit_exhaustion_not_pass");
    } else {
        CHECK(fixture_results[0] && fixture_results[1] && !fixture_pair.first_error &&
              fixture_pair.operations[0]==32 && fixture_pair.operations[1]==32 &&
              fixture_pair.overlap[0]==1 && fixture_pair.overlap[1]==1 &&
              fixture_pair.generation_after[0]-fixture_pair.generation_before[0]==64 &&
              fixture_pair.generation_after[1]-fixture_pair.generation_before[1]==64,
              "legitimate_busy_round_precedes_real_simultaneous_progress");
    }
    scheduler_queue_test_error(&fixture_pair,9);scheduler_queue_test_error(&fixture_pair,7);
    CHECK(fixture_pair.first_error==(exhausted?2u:9u),"fixture_preserves_first_cause");
#endif
    for(unsigned i=0;i<2;i++)CHECK(!g_queue_test_members[i].state_lock_ready &&
        !g_queue_test_members[i].registry_registered && !g_queue_test_members[i].registry_references &&
        g_queue_test_members[i].queue_membership==TASK_QUEUE_NONE,
        "fixture_private_lifetime_ends_after_withdrawal_and_unlock");
    unbind();bind(0);
}

static bool guard_byte_oracle(const task_t *task)
{
    if (!task || !task->stack_base) return task && (task->flags&TASK_FLAG_IDLE);
    if (task->kernel_stack_guard_bytes!=HOBBYOS_KERNEL_STACK_GUARD_BYTES) return false;
    const unsigned char *bytes=task->stack_base;
    for (uint32_t index=0;index<task->kernel_stack_guard_bytes;++index)
        if (bytes[index]!=0xa5) return false;
    return true;
}

static void guard_load_coverage(void)
{
    const size_t page=(size_t)sysconf(_SC_PAGESIZE);
    CHECK(page>=2u*HOBBYOS_KERNEL_STACK_GUARD_BYTES,"host_page_covers_guard");
    unsigned char *region=mmap(NULL,3*page,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    CHECK(region!=MAP_FAILED && !mprotect(region+page,page,PROT_READ|PROT_WRITE),"guard_page_fixture");
    task_t model=tasks[NORMAL];
    uint32_t positives=0,corruptions=0;
    for (unsigned edge=0;edge<2;++edge) for (unsigned shift=0;shift<8;++shift) {
        memset(region+page,0xcc,page);
        unsigned char *bytes=edge?region+2*page-HOBBYOS_KERNEL_STACK_GUARD_BYTES-shift:region+page+shift;
        memset(bytes,0xa5,HOBBYOS_KERNEL_STACK_GUARD_BYTES);
        model.stack_base=bytes;model.kernel_stack_guard_bytes=HOBBYOS_KERNEL_STACK_GUARD_BYTES;
        CHECK(guard_byte_oracle(&model) && scheduler_task_stack_guard_ok(&model),"all_guard_bytes_accepted_at_page_boundary");++positives;
        for (uint32_t index=0;index<HOBBYOS_KERNEL_STACK_GUARD_BYTES;++index) for (unsigned bit=0;bit<8;++bit) {
            bytes[index]^=(unsigned char)(1u<<bit);
            CHECK(!guard_byte_oracle(&model) && !scheduler_task_stack_guard_ok(&model),"every_guard_bit_is_observed");
            bytes[index]^=(unsigned char)(1u<<bit);++corruptions;
        }
        CHECK(guard_byte_oracle(&model) && scheduler_task_stack_guard_ok(&model),"guard_restoration_is_observed");++positives;
        --model.kernel_stack_guard_bytes;
        CHECK(!guard_byte_oracle(&model) && !scheduler_task_stack_guard_ok(&model),"invalid_guard_extent_rejected");
    }
    CHECK(!scheduler_task_stack_guard_ok(NULL),"null_guard_task_rejected");
    model.stack_base=NULL;model.flags=0;CHECK(!scheduler_task_stack_guard_ok(&model),"ordinary_null_stack_rejected");
    model.flags=TASK_FLAG_IDLE;CHECK(scheduler_task_stack_guard_ok(&model),"bootstrap_idle_without_stack_retained");
    CHECK(!munmap(region,3*page),"guard_fixture_released");
    CHECK(positives==32 && corruptions==65536,"guard_bit_population_complete");
    printf("GUARD_LOAD_COVERAGE positive=%u corruptions=%u alignments=8 edges=2 guest_boots=0\n",positives,corruptions);
}


static void departure_witness_controls(void)
{
    task_t *outgoing=&tasks[RUNNER], *incoming=&tasks[NORMAL];
    task_handle_t handle=scheduler_task_identity(outgoing);
    task_state_transfer_witness_t witness, before;
    memset(&witness,0xa5,sizeof(witness));before=witness;
    CHECK(task_state_transfer_observe(handle,0,&witness)==TASK_STATE_INVALID &&
        !memcmp(&witness,&before,sizeof(witness)),"departure_observe_if_and_output");
    irq_flags_t flags=irq_save();
    preempt_disable();
    CHECK(task_state_transfer_observe(handle,0,&witness)==TASK_STATE_INVALID &&
        !memcmp(&witness,&before,sizeof(witness)),"departure_observe_external_reference");
    preempt_enable_no_resched();
    CHECK(task_state_transfer_observe(TASK_HANDLE_INVALID,0,&witness)==TASK_STATE_INVALID &&
        !memcmp(&witness,&before,sizeof(witness)),"departure_observe_identity_and_output");
    CHECK(task_state_transfer_observe(handle,UINT64_MAX,&witness)==TASK_STATE_INVALID &&
        !memcmp(&witness,&before,sizeof(witness)),"departure_observe_sequence_overflow");
    physical_bias=1;
    CHECK(task_state_transfer_observe(handle,0,&witness)==TASK_STATE_BAD_TRANSFER &&
        !memcmp(&witness,&before,sizeof(witness)),"departure_observe_physical_identity");
    physical_bias=0;
    OK(task_state_transfer_observe(handle,0,&witness));
    CHECK(witness.active && witness.slot==0 && witness.apic==areas[0].apic_id &&
        witness.outgoing.id==handle.id && witness.outgoing.lifecycle_generation==handle.lifecycle_generation,
        "departure_observe_complete_identity");
    task_state_pair_t pair;
    OK(task_state_pair_enter(outgoing,incoming,false,&pair));
    scheduler_runqueue_guard_t queue;
    CHECK(scheduler_runqueue_enter(&g_scheduler_cpus[0].runqueue,false,&queue)==SCHED_RUNQ_OK,
        "departure_queue_owned");
    for (unsigned fault=0;fault<8;++fault) {
        task_state_transfer_witness_t bad=witness;
        uint64_t sequence=1;
        switch (fault) {
        case 0: bad.active=0;break;
        case 1: ++bad.previous_sequence;break;
        case 2: ++bad.slot;break;
        case 3: ++bad.apic;break;
        case 4: ++bad.outgoing.id;break;
        case 5: ++bad.outgoing.lifecycle_generation;break;
        case 6: sequence=2;break;
        case 7: preempt_disable();break;
        }
        task_state_pair_t pair_before=pair;
        before=bad;
        CHECK(task_state_transfer_begin_observed(&pair,outgoing,incoming,sequence,&bad)==TASK_STATE_BAD_TRANSFER,
            "departure_invalid_witness_rejected");
        CHECK(!memcmp(&pair,&pair_before,sizeof(pair)) && !memcmp(&bad,&before,sizeof(bad)),
            "departure_refusal_preserves_pair_and_witness");
        if (fault==7) preempt_enable_no_resched();
    }
    uint32_t reads=physical_reads;
    OK(task_state_transfer_begin_observed(&pair,outgoing,incoming,1,&witness));
    CHECK(!witness.active && pair.stage==TASK_STATE_PAIR_TRANSFERRING && physical_reads==reads,
        "departure_begin_consumes_without_duplicate_physical_read");
    OK(task_state_transfer_finish(&pair,outgoing,incoming,1));
    CHECK(physical_reads==reads+1,"departure_finish_has_independent_physical_read");
    CHECK(scheduler_runqueue_leave(&queue)==SCHED_RUNQ_OK,"departure_queue_released");
    OK(task_state_pair_leave(&pair));
    OK(task_state_pair_enter(outgoing,incoming,false,&pair));
    CHECK(scheduler_runqueue_enter(&g_scheduler_cpus[0].runqueue,false,&queue)==SCHED_RUNQ_OK,
        "departure_queue_reacquired");
    task_state_pair_t pair_before=pair;before=witness;
    CHECK(task_state_transfer_begin_observed(&pair,outgoing,incoming,1,&witness)==TASK_STATE_BAD_TRANSFER &&
        !memcmp(&pair,&pair_before,sizeof(pair)) && !memcmp(&witness,&before,sizeof(witness)),
        "departure_consumed_witness_cannot_reenter_fresh_pair");
    CHECK(scheduler_runqueue_leave(&queue)==SCHED_RUNQ_OK,"departure_queue_released_again");
    OK(task_state_pair_leave(&pair));irq_restore(flags);
}

int main(int argc,char **argv)
{
    CHECK(argc==2,"one_finite_scenario_required");mode=argv[1];initialize();
    if (!strcmp(mode,"promotion") || !strcmp(mode,"remote-promotion")) promotion();
    else if (!strcmp(mode,"fast-local") || !strcmp(mode,"fast-remote")) fast_selection();
    else if (!strcmp(mode,"guard-load-coverage")) guard_load_coverage();
    else if (!strcmp(mode,"departure-witness")) departure_witness_controls();
    else if (!strcmp(mode,"stale-departure-sequence")) {
        departure_invalidation_active=true;schedule_voluntary();
        CHECK(false,"stale_departure_sequence_must_be_terminal");
    }
    else if (!strcmp(mode,"fast-priority")) fast_priority();
    else if (!strcmp(mode,"precheck-drained")) precheck_drained();
    else if (!strcmp(mode,"watch-voluntary") || !strcmp(mode,"watch-irq") ||
             !strcmp(mode,"watch-deferred") || !strcmp(mode,"watch-stale")) preemption_observation();
    else if (!strcmp(mode,"competing-selection") || !strcmp(mode,"competing-interactive")) competing_selection();
    else if (!strcmp(mode,"queue-busy")) queue_contention(false);
    else if (!strcmp(mode,"coordination-busy")) coordination_contention();
    else if (!strcmp(mode,"independent-dispatch")) queue_contention(true);
    else if (!strcmp(mode,"reserved-priority")) reserved_priority();
    else if (!strcmp(mode,"snapshot-movement")) snapshot_movement();
    else if (!strcmp(mode,"snapshot-self-preemption")) snapshot_self_preemption();
    else if (!strcmp(mode,"snapshot-workspace-busy")) snapshot_workspace_busy();
    else if (!strcmp(mode,"snapshot-idle-irq") || !strcmp(mode,"snapshot-peer-change")) snapshot_remote_idle();
    else if (!strcmp(mode,"fixture-contention") || !strcmp(mode,"fixture-exhaustion") ||
             !strcmp(mode,"fixture-irq-refusal")) fixture_contention();
    else if (!strcmp(mode,"fixture-irq-entry")) fixture_irq_window();
    else if (!strcmp(mode,"independent-mutation")) independent_mutation();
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
        scheduler_task_transaction_t prepare=scheduler_task_enter(&tasks[NORMAL]);
        tasks[NORMAL].flags|=TASK_FLAG_KILLABLE;
        scheduler_task_leave(&prepare);
        irq_flags_t flags=irq_save();(void)flags;
        scheduler_runqueue_guard_t queue;
        CHECK(scheduler_runqueue_enter(&g_scheduler_cpus[0].runqueue,false,&queue)==SCHED_RUNQ_OK,
              "missing_state_fixture_has_owner_queue");
        scheduler_coordination_lock();
        bool fatal=false;uint32_t observed_flags=0;
        task_kill_result_t result=scheduler_request_kill_locked(&tasks[NORMAL],tasks[NORMAL].id,
            host_now,&fatal,&observed_flags,&(scheduler_delivery_t){0});
        CHECK(result==TASK_KILL_ACCEPTED && tasks[NORMAL].kill_pending && !fatal,
              "missing_state_mutant_reaches_real_kill_transition");
        CHECK(false,"unprotected_state_transition_was_accepted");
    }
    else if ((!strncmp(mode,"wrong-",6) && strstr(mode,"-apic")) ||
        !strcmp(mode,"missing-state-lock") || !strcmp(mode,"wrong-state-lifecycle") ||
        !strcmp(mode,"extra-reference") || !strcmp(mode,"wrong-task-lock") || !strcmp(mode,"double-finish")) {
        schedule_voluntary();CHECK(false,"invalid_transfer_must_be_terminal");
    } else CHECK(false,"unknown_scenario");
    balance();unbind();
    printf("PER_CPU_RUNQUEUE_SCHEDULER PASS case=%s guest_boots=0\n",mode);
    return 0;
}
