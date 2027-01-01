#ifndef SCHEDULER_H
#define SCHEDULER_H

#include "task.h"
#include "task_state.h"
#include "scheduler_runqueue.h"
#include "idt.h"
#include "../smp/smp_topology.h"

typedef enum
{
    SCHED_BOOT_OK = 0,
    SCHED_BOOT_ERR_ALREADY_INITIALIZED = -1,
    SCHED_BOOT_ERR_GLOBAL_NOT_READY = -2,
    SCHED_BOOT_ERR_INVALID_SLOT = -3,
    SCHED_BOOT_ERR_SLOT_TOPOLOGY_MISMATCH = -4,
    SCHED_BOOT_ERR_CPU_ALREADY_INITIALIZED = -5,
    SCHED_BOOT_ERR_CURRENT_APIC_MISMATCH = -6,
    SCHED_BOOT_ERR_ALLOCATION = -7,
    SCHED_BOOT_ERR_CPU_NOT_READY = -8,
    SCHED_BOOT_ERR_ALREADY_STARTED = -9,
    SCHED_BOOT_ERR_UNKNOWN_CPU = -10
} scheduler_boot_result_t;

int scheduler_global_init(void);
int scheduler_cpu_init_bsp(cpu_slot_t slot);
int scheduler_cpu_init_ap(cpu_slot_t slot);
int scheduler_cpu_mark_timer_ready(cpu_slot_t slot);
int scheduler_start(void);
bool scheduler_is_started(void);
bool scheduler_cpu_is_ready(cpu_slot_t slot);
bool scheduler_bootstrap_selftest(void);

/* Each row is coherent under its owner queue. Rows collected separately do
 * not claim a simultaneous system snapshot. Invalid input preserves output. */
typedef struct {
    uint64_t generation, enqueued, dequeued, moved_in, moved_out;
    uint64_t reservations, committed, cancelled, handoffs;
    task_handle_t current, idle;
    uint32_t slot, apic, interactive, normal, reserved;
} scheduler_queue_snapshot_t;
bool scheduler_queue_snapshot(cpu_slot_t slot, scheduler_queue_snapshot_t *out);

#ifdef HOBBYOS_SCALING_PROBE
/* Independent monotonic counters, never used to make scheduling decisions. */
typedef struct {
    uint64_t published, local, coalesced, submitted, received, redundant;
    uint64_t pre_timeout, send_failed, indeterminate;
} scheduler_notice_counters_t;
bool scheduler_notice_counters(cpu_slot_t slot, scheduler_notice_counters_t *out);
#endif

typedef struct
{
    uint64_t idle_rsp;
    uint64_t early_preemption_attempts;
    uint8_t bootstrap_attached;
    uint8_t handoff_complete;
    uint8_t irq_preemption_enabled;
    uint8_t idle_rsp_valid;
} scheduler_preemption_snapshot_t;

bool scheduler_bootstrap_handoff_current_cpu(void);
bool scheduler_cpu_enable_irq_preemption(cpu_slot_t slot);
bool scheduler_cpu_irq_preemption_enabled(cpu_slot_t slot);
bool scheduler_cpu_bootstrap_handoff_complete(cpu_slot_t slot);
bool scheduler_preemption_snapshot(cpu_slot_t slot,
                                   scheduler_preemption_snapshot_t *out);
bool scheduler_preemption_gate_selftest(void);

#ifdef HOBBYOS_SELFTEST
typedef struct {
    uint64_t task, lifecycle, sequence, received, charged, pending;
    uint64_t deferred_ticks, deferred_checks, deferred_misses;
    uint32_t slot, apic, count, need_resched, caller_if;
    int quantum;
} scheduler_preempt_sample_t;
/* Copy only, IF=0. The observation acquires no reference and changes no state. */
bool scheduler_preempt_sample(scheduler_preempt_sample_t *out);
typedef struct {
    uint64_t task, lifecycle, next_task, next_lifecycle, sequence;
    uint64_t received, charged, pending, checks, misses;
    uint32_t slot, apic, count, reason;
    uint32_t state_locks, lock_set_verified;
} scheduler_preempt_event_t;
bool scheduler_preempt_watch(task_handle_t task);
bool scheduler_preempt_watch_result(scheduler_preempt_event_t *out, bool finish);
typedef struct {
    task_handle_t task;
    uint64_t runtime_ns, cpu_ns, events, last_ns;
    uint64_t received, charged, pending, accounting_ticks, queue_try_misses, state_try_misses;
    uint32_t slot, apic;
} scheduler_local_accounting_sample_t;
bool scheduler_local_accounting_sample(scheduler_local_accounting_sample_t *out);
bool scheduler_registry_accounting_hold(uint32_t *entered, const uint32_t *release,
                                         uint32_t *owner_slot, uint64_t deadline_ns, cpu_slot_t target);
void scheduler_registry_order_fault(void);
typedef enum {
    TASK_STATE_TEST_ORDER=1, TASK_STATE_TEST_MISSING_LOCK,
    TASK_STATE_TEST_WRONG_LIFECYCLE, TASK_STATE_TEST_WRONG_TASK,
    TASK_STATE_TEST_MISSING_REFERENCE, TASK_STATE_TEST_EXTRA_REFERENCE,
    TASK_STATE_TEST_DOUBLE_FINISH
} scheduler_task_state_fault_t;
void scheduler_task_state_test_fault(scheduler_task_state_fault_t kind);
/* Dedicated bounded SELFTEST holder; never available to production drivers. */
bool scheduler_preempt_test_hold(uint32_t *entered, const uint32_t *release,
                                 uint64_t deadline_ms, cpu_slot_t target);
#ifdef HOBBYOS_SCHED_NEGATIVE_STALE_SLOT_CAPTURE
/* One bounded causal preparation for the deliberately unprotected entry. */
bool scheduler_test_stale_slot_start(void);
bool scheduler_test_stale_slot_subject(void);
bool scheduler_test_stale_slot_capture(cpu_slot_t before, cpu_slot_t *destination);
#endif
#endif

typedef struct
{
    const char *name;
    int task_class;
    uint32_t flags;
    task_cleanup_fn cleanup_fn;
    void *cleanup_ctx;
    /* Test-only: bind a reap hold to this exact task while it is published. */
    uint8_t test_reap_hold;
#ifdef HOBBYOS_SELFTEST
    /* Zero preserves normal scheduling; a nonzero value is slot + 1. */
    uint32_t test_cpu_plus_one;
    uint8_t test_numa_disable, test_numa_no_hint;
    /* Explicit laboratory backing; never a forged scheduler node hint. */
    uint32_t test_stack_node_plus_one;
    /* Synchronous input only, consumed before scheduler publication. */
    struct stack_test_batch *test_stack_batch;
#ifdef HOBBYOS_BACKGROUND_PROBE
    /* Synchronous output before the publishing queue is released. */
    uint64_t *test_ready_ns;
#endif
#endif
    /* NULL permits every admitted participant. Explicit masks are copied. */
    const cpu_topology_mask_t *affinity;
} task_create_options_t;

struct numa_plan;
bool scheduler_numa_publish_boot(const struct numa_plan *plan);

bool thread_create_ex_handle(void (*entry_point)(void *),void *arg,const task_create_options_t *options,task_handle_t *out);
bool thread_create_named_with_class_flags_handle(void (*entry_point)(void *),void *arg,int task_class,const char *name,uint32_t flags,task_handle_t *out);
bool thread_create_named_with_class_handle(void (*entry_point)(void *),void *arg,int task_class,const char *name,task_handle_t *out);
bool thread_create_with_class_handle(void (*entry_point)(void *),void *arg,int task_class,task_handle_t *out);
bool thread_create_named_handle(void (*entry_point)(void *),void *arg,const char *name,task_handle_t *out);
bool thread_create_handle(void (*entry_point)(void *),void *arg,task_handle_t *out);
bool thread_create_ex(void (*entry_point)(void *),void *arg,const task_create_options_t *options);
bool thread_create_named_with_class_flags(void (*entry_point)(void *),void *arg,int task_class,const char *name,uint32_t flags);
bool thread_create_named_with_class(void (*entry_point)(void *),void *arg,int task_class,const char *name);
bool thread_create_with_class(void (*entry_point)(void *),void *arg,int task_class);
bool thread_create_named(void (*entry_point)(void *),void *arg,const char *name);
bool thread_create(void (*entry_point)(void *),void *arg);
bool scheduler_current_task_handle(task_handle_t *out);
/* Emergency IF=0 copy using independent architectural identity, without GS,
 * locks, allocation or scheduling. No task pointer escapes. */
bool scheduler_emergency_task_handle(task_handle_t *out);

void thread_set_name(task_t *t, const char *name);
bool scheduler_set_task_name_by_id(task_id_t id,const char *name);

void thread_set_current_name(const char *name);

void schedule(void);
void schedule_voluntary(void);

void scheduler_account_time(uint64_t now_ns);

void schedule_impl(int voluntary);
void scheduler_preempt_from_irq(uint64_t now_ns);
void scheduler_reschedule_irq_receive(void);
bool scheduler_reschedule_irq_pending(void);
void scheduler_preempt_reschedule_irq(uint8_t vector, uint64_t interrupted_flags);
void scheduler_idle_wait(void);
/* IF=0, no external preemption reference, certified task return boundary. */
void scheduler_preempt_deferred(void);
void scheduler_finish_switch(void *cpu_state, uint64_t expected_sequence);

#if defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE
bool scheduler_concurrency_measure_activate(void);
void scheduler_concurrency_measure_resume(void);
#endif

typedef struct
{
    irq_flags_t irq_flags;
    cpu_slot_t slot;
    uint32_t apic_id;
    task_t *task;
    uint8_t active;
} scheduler_cpu_pin_t;

bool scheduler_cpu_pin(scheduler_cpu_pin_t *pin);
bool scheduler_cpu_pin_validate(const scheduler_cpu_pin_t *pin);
void scheduler_cpu_unpin(scheduler_cpu_pin_t *pin);

task_t *get_current_task(void);

void thread_block(wait_queue_t *wq, task_state_t state);

int thread_wake_one(wait_queue_t *wq);

void thread_wake(task_t *t);

void thread_exit_with_reason(task_exit_reason_t reason) __attribute__((noreturn));
void thread_exit_normal(void) __attribute__((noreturn));
void thread_exit(void) __attribute__((noreturn));
bool task_cancel_requested(void);
void task_cancel_point(void);

typedef struct
{
    task_t *task;
    uint64_t lifecycle_generation;
    uint64_t wait_generation;
    task_wait_kind_t kind;
    uint8_t prepared;
    task_state_guard_t state_guard;
    scheduler_runqueue_guard_t queue_guard;
} task_block_token_t;

/* Capture before acquiring the wait object's lock. The identity is a value,
 * not a CPU-local pointer; migration before prepare is allowed. Only the
 * declared internal object reference may exist when prepare takes its lock. */
typedef struct {
    task_handle_t owner;
    uint32_t object_references;
    uint8_t admitted;
} scheduler_wait_admission_t;
bool scheduler_wait_admit(scheduler_wait_admission_t *admission,
                          uint32_t object_references);

typedef enum
{
    SCHED_BLOCK_PREPARED = 0,
    SCHED_BLOCK_CANCELLED,
    SCHED_BLOCK_ERROR
} scheduler_block_prepare_result_t;

typedef struct
{
    uint64_t prepared;
    uint64_t committed;
    uint64_t aborted;
    uint64_t preblock_cancelled;
    uint64_t prepare_errors;
} scheduler_wait_stats_t;

bool scheduler_prepare_block(wait_queue_t *wq, task_state_t state,
                             task_wait_kind_t kind, uintptr_t object_key,
                             task_block_token_t *out_token,
                             const scheduler_wait_admission_t *admission);
scheduler_block_prepare_result_t scheduler_prepare_block_interruptible(
    wait_queue_t *wq, task_state_t state, task_wait_kind_t kind,
    uintptr_t object_key, task_block_token_t *out_token,
    const scheduler_wait_admission_t *admission);
void scheduler_wait_stats_snapshot(scheduler_wait_stats_t *out);
typedef struct {
    uint8_t armed, consumed;
    task_handle_t target;
    task_wait_kind_t kind;
    uintptr_t object_key;
    uint64_t generation;
} scheduler_test_preblock_negative_t;
bool scheduler_test_arm_ignore_preblock_cancel(task_handle_t target,
    task_wait_kind_t kind, uintptr_t object_key);
void scheduler_test_preblock_negative_snapshot(scheduler_test_preblock_negative_t *out);
void scheduler_test_clear_preblock_negative(void);
task_wait_result_t scheduler_commit_block(task_block_token_t *token);
void scheduler_abort_block(task_block_token_t *token, task_wake_reason_t reason);
typedef enum { SCHED_WAKE_NO_MATCH = 0, SCHED_WAKE_WON, SCHED_WAKE_FATAL,
               SCHED_WAKE_REFUSED } scheduler_wake_status_t;
typedef struct {
    uint64_t requested, winners, ready, deferred, completed, obsolete;
    uint64_t completion_references, interactive_pending;
    uint64_t refused;
    uint64_t delivery_pins, remote_admitted, remote_ready;
} scheduler_wake_stats_t;
void scheduler_wake_stats_snapshot(scheduler_wake_stats_t *);
#ifdef HOBBYOS_SELFTEST
/* One bounded causal fixture. The handle and deadline remain immutable while
 * armed; no pointer or callback is retained. Absent from production. */
bool scheduler_wake_test_arm(task_handle_t, uint64_t);
uint32_t scheduler_wake_test_phase(void);
uint32_t scheduler_wake_test_error(void);
void scheduler_wake_test_release(uint32_t);
bool scheduler_wake_test_disarm(void);
int scheduler_wake_test_run(void);
#endif
scheduler_wake_status_t scheduler_wake_task_by_identity(task_id_t id, uint64_t lifecycle_generation,
                                                        uint64_t wait_generation, task_wake_reason_t reason);
scheduler_wake_status_t scheduler_wake_one_waiter(wait_queue_t *wq, task_wait_kind_t expected_kind,
                                                  uintptr_t object_key, task_wake_reason_t reason);
bool scheduler_current_context_can_block(void);

typedef enum {
    TASK_TRANSITION_NONE, TASK_TRANSITION_WAIT, TASK_TRANSITION_EXIT,
    TASK_TRANSITION_INVALID, TASK_TRANSITION_WAKE
} task_transition_t;
#define TASK_SNAPSHOT_SCHEMA 6u

typedef enum {
    TASK_OBSERVE_OK, TASK_OBSERVE_INVALID, TASK_OBSERVE_CAPACITY,
    TASK_OBSERVE_CHANGED, TASK_OBSERVE_BUSY, TASK_OBSERVE_EXHAUSTED,
    TASK_OBSERVE_REGISTRY, TASK_OBSERVE_ACCOUNTING, TASK_OBSERVE_CLOCK
} task_observation_status_t;

typedef struct
{
    task_id_t id;
    char name[32];
    task_state_t state;

    int task_class;
    int quantum;
    int quantum_default;

    uint64_t rsp;
    void *stack_base;

    uint32_t kernel_stack_bytes;
    uint32_t kernel_ctx_bytes_est;
    uint64_t kernel_mem_est_bytes;

    uint32_t current_cpu;
    uint8_t is_current;
    uint8_t is_idle;
    uint8_t on_cpu;
    uint32_t current_cpu_slot;

    uint32_t last_cpu_slot;
    uint64_t runtime_ns_total;
    uint64_t schedule_count;

    uint32_t flags;
    uint8_t kill_pending, exit_started, cleanup_started, cleanup_done;
    uint8_t lifecycle_notify_started, lifecycle_notify_completed, lifecycle_notify_failed, reap_claimed;
    task_exit_reason_t exit_reason;
    uint64_t kill_requested_ns;
    uint64_t kill_request_count;
    uint64_t cancellation_points;
    uint64_t lifecycle_generation;
    uint64_t wait_generation;
    task_wait_kind_t wait_kind;
    task_wake_reason_t wake_reason;
    uint8_t wait_active;
    task_queue_membership_t queue_membership;
    uintptr_t wait_object_key;
    uint8_t deferred_ready;
    uint32_t task_wake_timer_refs;
    uint64_t timer_ref_acquires,timer_ref_releases,reap_defer_mask_last;
    uint64_t zombie_generation, exit_started_ns, cleanup_completed_ns, zombie_entered_ns;
    /* Copy-only observation of a certified on-CPU commit window. Existing
     * state/on_cpu fields retain their meanings; invalid tokens are explicit. */
    uint32_t schema;
    task_transition_t transition;
    uint64_t transition_generation;
    uint32_t runqueue_slot;
    uint64_t runqueue_generation;
    task_wake_intent_t wake_intent;
    /* Zero end time means there is no completed CPU interval yet. */
    uint64_t last_run_end_ns;
    uint32_t last_run_slot;
    uint16_t allowed_count, first_allowed_cpu;
    uint8_t affinity_restricted;
} task_snapshot_t;

/* Read the immutable policy only for the selected lifetime. */
bool scheduler_snapshot_affinity(task_handle_t handle, task_affinity_t *out);

typedef struct
{
    uint32_t written;
    uint32_t total;
    uint32_t offset;
    uint8_t truncated;
    uint64_t registry_generation;
    uint64_t sample_time_ns;
    uint32_t schema;
    task_observation_status_t status, first_status;
    uint32_t attempts, first_stage;
    task_handle_t first_task;
} task_snapshot_result_t;

/* Reusable scratch belongs to a single observer and never retains pins. */
size_t scheduler_snapshot_workspace_bytes(uint32_t capacity);
task_snapshot_result_t scheduler_snapshot_buffered(task_snapshot_t *out_entries,
    uint32_t capacity, uint32_t offset, void *workspace, size_t bytes);
task_snapshot_result_t scheduler_snapshot_tasks(task_snapshot_t *out_entries,
                                                uint32_t capacity,
                                                uint32_t offset);
bool scheduler_snapshot_task_by_id(task_id_t id, task_snapshot_t *out);
bool scheduler_snapshot_task_by_handle(task_handle_t handle,
                                       task_snapshot_t *out);
bool scheduler_validate_task_identity(void);
bool scheduler_task_stack_guard_ok(const task_t *task);
bool scheduler_task_stack_rsp_in_bounds(const task_t *task);
void scheduler_report_stack_usage(void);
typedef struct
{
    uint32_t cpus;
    uint32_t tasks;
    uint64_t started;
    uint64_t finished;
    uint32_t pending;
    uint64_t violations;
    uint64_t stale_cpu_slot_entries;
    uint64_t pinned_current_mismatches;
    uint64_t finish_wrong_cpu;
    uint64_t finish_sequence_mismatch;
    uint64_t finish_without_pending;
    uint64_t pending_overwrite;
    uint64_t pending_cancel_wait_violations;
    uint32_t failure_code;
    /* Copy-only diagnostic of the bounded observation used by this check. */
    task_snapshot_result_t snapshot;
} scheduler_runtime_stats_t;
bool scheduler_validate_runtime_invariants(scheduler_runtime_stats_t *out_stats);
typedef enum
{
    TASK_ID_PARSE_OK = 0,
    TASK_ID_PARSE_ZERO,
    TASK_ID_PARSE_EMPTY,
    TASK_ID_PARSE_SIGN,
    TASK_ID_PARSE_NON_DECIMAL,
    TASK_ID_PARSE_OVERFLOW,
    TASK_ID_PARSE_INVALID_ARGUMENT
} task_id_parse_result_t;

task_id_parse_result_t task_id_parse_decimal_ex(const char *text,
                                                 task_id_t *out_id);
const char *task_id_parse_result_to_string(task_id_parse_result_t result);
bool task_id_parse_decimal(const char *text, task_id_t *out_id);
typedef struct {
 uint64_t accounting_events,runtime_ns_accounted,runtime_overflows,clock_regressions;
} scheduler_accounting_stats_t;
void scheduler_accounting_stats_snapshot(scheduler_accounting_stats_t *out);

const char *scheduler_task_state_to_string(task_state_t state);

typedef enum {
 TASK_KILL_ACCEPTED=0, TASK_KILL_ALREADY_PENDING=1, TASK_KILL_ALREADY_ZOMBIE=2, TASK_KILL_ALREADY_EXITING=3,
 TASK_KILL_ERR_NOT_FOUND=-1, TASK_KILL_ERR_PROTECTED=-2,
 TASK_KILL_ERR_NOT_KILLABLE=-3, TASK_KILL_ERR_INVALID=-4
} task_kill_result_t;
typedef struct { uint64_t requests,accepted,already_pending,already_zombie,already_exiting,not_found,protected_rejections,not_killable_rejections,cancellation_points,exits_normal,exits_killed,exits_init_failure,exits_internal_error,exit_phases_started,exit_phases_completed,cleanup_started,cleanup_completed,cleanup_callbacks_invoked,cleanup_duplicate_attempts,exit_duplicate_attempts; } task_kill_stats_t;

task_kill_result_t scheduler_request_kill(task_id_t task_id);
const char *scheduler_task_kill_result_to_string(task_kill_result_t result);
typedef enum { TASK_TEST_MATCH_READY_OFF_CPU, TASK_TEST_MATCH_RUNNING_ON_CPU, TASK_TEST_MATCH_SLEEPING_WAIT, TASK_TEST_MATCH_BLOCKED_WAIT, TASK_TEST_MATCH_ZOMBIE, TASK_TEST_MATCH_EXITING } task_test_match_t;
typedef enum { TASK_TEST_REQUEST_NOT_READY=0, TASK_TEST_REQUEST_APPLIED, TASK_TEST_REQUEST_GONE } task_test_request_status_t;
task_test_request_status_t scheduler_test_request_kill_when(task_id_t id, task_test_match_t match, task_kill_result_t *out_result, task_snapshot_t *out_observed);
void scheduler_test_hold_next_ready_creation(void);
void scheduler_test_hold_reap_next_creation(void);
void scheduler_test_cancel_hold_reap_next_creation(void);
void scheduler_test_set_lifecycle_log_quiet(bool quiet);
bool scheduler_test_hold_reap(task_id_t id, bool hold);
uint32_t scheduler_test_reap_holds(void);
void scheduler_test_force_finish_validation_failure(uint32_t bit);
bool scheduler_test_corrupt_stack_guard(task_id_t id, uint32_t offset);
void scheduler_kill_stats_snapshot(task_kill_stats_t *out);
const char *scheduler_task_exit_reason_to_string(task_exit_reason_t reason);
const char *scheduler_task_kill_state_to_string(const task_snapshot_t *task);
bool scheduler_cancellation_selftest(void);
int scheduler_current_task_should_exit(void);

/* Return claims submitted, not completed frees. free_inflight includes
 * queued and running obligations until kfree and completion accounting. */
uint32_t scheduler_reap_zombies(uint64_t grace_ms);

bool scheduler_task_timer_ref_acquire_by_identity(task_id_t id, uint64_t lifecycle_generation,
                                                   uint64_t wait_generation);
bool scheduler_task_timer_ref_acquire_locked(task_t *task,uint64_t lifecycle_generation,
                                              uint64_t wait_generation);
bool scheduler_task_timer_ref_release_by_identity(task_id_t id, uint64_t lifecycle_generation,
                                                   uint64_t wait_generation);
typedef enum {
 TASK_REAP_DEFER_NOT_ZOMBIE=1ull<<0,TASK_REAP_DEFER_TEST_HOLD=1ull<<1,TASK_REAP_DEFER_IDLE=1ull<<2,
 TASK_REAP_DEFER_EXIT_NOT_STARTED=1ull<<3,TASK_REAP_DEFER_CLEANUP_NOT_DONE=1ull<<4,
 TASK_REAP_DEFER_INVALID_REASON=1ull<<5,TASK_REAP_DEFER_NOTIFY_NOT_DONE=1ull<<6,
 TASK_REAP_DEFER_ON_CPU=1ull<<7,TASK_REAP_DEFER_CURRENT=1ull<<8,TASK_REAP_DEFER_CPU_SLOT=1ull<<9,
 TASK_REAP_DEFER_QUEUE=1ull<<10,TASK_REAP_DEFER_WAIT_ACTIVE=1ull<<11,TASK_REAP_DEFER_WAIT_KIND=1ull<<12,
 TASK_REAP_DEFER_WAIT_OBJECT=1ull<<13,TASK_REAP_DEFER_DEFERRED_READY=1ull<<14,
 TASK_REAP_DEFER_TIMER_REFS=1ull<<15,TASK_REAP_DEFER_STACK_GUARD=1ull<<16,
 TASK_REAP_DEFER_RSP_BOUNDS=1ull<<17,TASK_REAP_DEFER_ALREADY_CLAIMED=1ull<<18,
 TASK_REAP_DEFER_NO_TIMESTAMP=1ull<<19,TASK_REAP_DEFER_CLOCK=1ull<<20,TASK_REAP_DEFER_GRACE=1ull<<21,
 TASK_REAP_DEFER_NOTIFY_NOT_STARTED=1ull<<22,TASK_REAP_DEFER_ZOMBIE_GENERATION=1ull<<23,
 TASK_REAP_DEFER_TIMESTAMP_ORDER=1ull<<24,TASK_REAP_DEFER_TIMER_ACCOUNTING=1ull<<25,
 TASK_REAP_DEFER_REGISTRY_REFS=1ull<<26,TASK_REAP_DEFER_REGISTRY_ACCOUNTING=1ull<<27
} task_reap_defer_mask_t;
typedef struct {uint64_t scans,batches,candidates,claimed,reaped,current_zombies,max_zombie_backlog;
 uint64_t deferred_safety,deferred_expected,deferred_structural,deferred_grace,deferred_test_hold,deferred_current,deferred_on_cpu,deferred_queue,deferred_wait,deferred_timer_ref;
 uint64_t deferred_notification,deferred_cleanup,deferred_stack,claim_failures,invariant_failures;
 uint64_t timer_ref_underflows,notification_failures,refs_acquired,refs_released,refs_current,max_refs_per_task;
 uint64_t free_inflight,structural_faults,deferred_registry_ref;
 uint64_t retired_pending,free_running,reservation_refusals;} task_reaper_stats_t;
void scheduler_reaper_stats_snapshot(task_reaper_stats_t *out);
/* Fixed task and stack bytes pending retirement, already part of RAM usage. */
uint64_t scheduler_pending_release_bytes(void);
#ifdef HOBBYOS_SELFTEST
/* Check after observing all fixture handles absent. The claim transaction
 * accounts for pending and running destructors before releasing S. */
static inline bool scheduler_test_retirements_complete(void)
{
    task_reaper_stats_t stats;
    scheduler_reaper_stats_snapshot(&stats);
    return !stats.free_inflight;
}
#endif
bool scheduler_test_set_reap_grace_hold(task_id_t id,bool hold);
void scheduler_test_hold_next_zombie_on_cpu(void);
void scheduler_test_release_zombie_on_cpu(void);
bool scheduler_test_reset_zombie_age(task_id_t id);
bool scheduler_test_set_zombie_since_ms(task_id_t id,uint64_t since_ms);
bool scheduler_test_reap_mask(task_id_t id,uint64_t now_ms,uint64_t grace_ms,task_reap_defer_mask_t *out);
typedef struct {
 task_snapshot_t snapshot; task_reap_defer_mask_t mask; uint32_t total_holds;
 uint64_t observed_now_ms,zombie_since_ms;
 uint8_t found,held;
} scheduler_test_reap_observation_t;
bool scheduler_test_reap_observe_at(task_id_t id,uint64_t now_ms,uint64_t grace_ms,
                                    scheduler_test_reap_observation_t *out);
bool scheduler_test_reap_observe_now(task_id_t id,uint64_t grace_ms,
                                     scheduler_test_reap_observation_t *out);

void reaper_thread_entry(void *arg);

#endif
