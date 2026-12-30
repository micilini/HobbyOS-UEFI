#!/usr/bin/env python3
"""CPU-owned queue producers, through the existing hosted evidence runner.

The population compiles queue primitives, observation, validator handoff and
the actual scheduler callers. Privileged switch delivery is a controlled host
boundary; these executions do not claim guest CPU or physical-machine coverage.
"""
import argparse
import importlib.util
import json
from pathlib import Path
import signal

ROOT = Path(__file__).resolve().parent.parent
QUEUE = 'kernel/src/core/scheduler_runqueue.c'
OBSERVATION = 'kernel/src/core/task_observation.c'
CUT = 'kernel/src/core/task_observation_cut.c'
PS = 'kernel/src/shell/commands/cmd_ps.c'
TASKDIAG = 'kernel/src/shell/commands/cmd_taskdiag.c'


def producer(scope='all'):
    path = ROOT/'scripts/task-state-locks-host.py'
    spec = importlib.util.spec_from_file_location('queue_native_host_runner', path)
    native = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(native)
    prior_inputs, prior_compile = native.inputs, native.compile_arguments
    prior_mutants = list(native.MUTANTS)
    native.SCENARIOS += ('remote-promotion', 'competing-interactive', 'queue-busy',
                         'independent-dispatch', 'reserved-priority', 'snapshot-movement',
                         'independent-mutation', 'coordination-busy', 'snapshot-self-preemption',
                         'snapshot-idle-irq', 'snapshot-peer-change', 'snapshot-workspace-busy', 'fixture-contention',
                         'fixture-irq-entry', 'fixture-irq-refusal',
                         'fixture-exhaustion', 'fast-local', 'fast-remote', 'fast-priority',
                         'guard-load-coverage', 'departure-witness', 'precheck-drained', 'watch-voluntary', 'watch-irq',
                         'watch-deferred', 'watch-stale')
    native.FAULTS += ('wrong-owner-apic', 'wrong-pair-apic',
                      'wrong-both-apic', 'wrong-physical-apic', 'stale-departure-sequence')
    native.HARNESS['runqueue'] = 'scripts/per-cpu-runqueue-host.c'
    native.HARNESS['graph'] = 'scripts/per-cpu-runqueue-graph-host.c'
    native.HARNESS['transfer'] = 'scripts/per-cpu-runqueue-transfer-host.c'
    native.HARNESS['observation'] = 'scripts/per-cpu-runqueue-observation-host.c'
    native.HARNESS['scheduler'] = 'scripts/per-cpu-runqueue-scheduler-host.c'
    native.HARNESS['availability'] = 'scripts/per-cpu-runqueue-availability-host.c'
    native.HARNESS['reaper-observation'] = 'scripts/per-cpu-runqueue-reaper-observation-host.c'
    native.MARKERS['reaper-observation'] = 'REAPER_OBSERVATION PASS stable=1 changes=4 rows=7 threads=2 guest_boots=0'
    native.MARKERS['availability'] = ('RUNQUEUE_AVAILABILITY PASS scans=32 remote_empty_acquisitions=0 '
        'stale_positive=1 publications=1 threads=3 guest_boots=0')
    native.HARNESS['snapshot-report'] = 'scripts/task-snapshot-report-host.c'
    native.MARKERS['snapshot-report'] = 'TASK_SNAPSHOT_REPORT PASS cases=6 guest_boots=0'
    native.HARNESS['summary-report'] = 'scripts/task-summary-report-host.c'
    native.MARKERS['summary-report'] = 'TASK_SUMMARY_REPORT PASS cases=10 guest_boots=0'
    native.HARNESS['cut-scheduler'] = 'scripts/task-observation-cut-scheduler-host.c'
    native.MARKERS['cut-scheduler'] = 'TASK_OBSERVATION_CUT PASS'
    native.HARNESS['cut-storage'] = 'scripts/task-observation-cut-storage-host.c'
    native.MARKERS['cut-storage'] = 'TASK_OBSERVATION_STORAGE PASS threads=2 guest_boots=0'
    native.MARKERS['scheduler'] = 'PER_CPU_RUNQUEUE_SCHEDULER PASS'
    native.MARKERS['runqueue'] = ('PER_CPU_RUNQUEUE_HOST PASS cases=18 moves=4000 '
        'selectors=2 independent_queues=2 references=5')
    native.MARKERS['graph'] = 'PER_CPU_RUNQUEUE_GRAPH PASS cases=54 guest_boots=0'
    native.MARKERS['transfer'] = 'PER_CPU_RUNQUEUE_TRANSFER PASS cases=18 threads=2 guest_boots=0'
    native.MARKERS['observation'] = 'PER_CPU_RUNQUEUE_OBSERVATION PASS cases=20 snapshots=1000 moves=4000 guest_boots=0'
    native.MUTANTS = [
        ('address-order', QUEUE,
         'if (b->slot < a->slot) {', 'if ((uintptr_t)b < (uintptr_t)a) {',
         'runqueue', (), -signal.SIGABRT,
         'TASK_STATE_UNEXPECTED_PANIC LOCK: dependency validation failed error=8 from=41 to=41'),
        ('destination-owner-lost', QUEUE,
         'task->runqueue_slot = destination->slot; ++task->runqueue_generation;',
         '++task->runqueue_generation;', 'runqueue', (), 1,
         'TASK_STATE_ASSERT stale_owner_revalidated_after_move'),
        ('stale-owner-accepted', QUEUE,
         'task->runqueue_generation && task->runqueue_slot == queue->slot;',
         'task->runqueue_generation != 0;', 'runqueue', (), 1,
         'TASK_STATE_ASSERT stale_owner_revalidated_after_move'),
        ('source-population-lost', QUEUE,
         'publish_count(count(source, task), -1); publish_count(count(destination, task), 1);',
         'publish_count(count(destination, task), 1);', 'runqueue', (), 1,
         'TASK_STATE_ASSERT queue_count_conservation'),
        ('duplicate-enqueue-accepted', QUEUE,
         'task->queue_membership != TASK_QUEUE_NONE ||\n'
         '        task->list.next != &task->list || task->list.prev != &task->list ||',
         'false ||', 'runqueue', (), 1,
         'TASK_STATE_ASSERT duplicate_enqueue_rejected'),
        ('reservation-overwritten', QUEUE,
         'if (task->reservation_sequence) return SCHED_RUNQ_RESERVED;\n'
         '    if (queue->reserved_count == UINT32_MAX',
         'if (queue->reserved_count == UINT32_MAX', 'runqueue', (), 1,
         'TASK_STATE_ASSERT one_ready_task_cannot_be_reserved_twice'),
        ('stale-reservation-cancelled', QUEUE,
         '!scheduler_runqueue_reserved(queue, reference->task, target, sequence) ||',
         '!sequence ||', 'runqueue', (), 1,
         'TASK_STATE_ASSERT stale_reservation_cannot_cancel_winner'),
        ('partial-release', QUEUE,
         '            guard->holder != __atomic_load_n(&guard->queue->holder, __ATOMIC_ACQUIRE) ||\n',
         '', 'runqueue', (), 1,
         'TASK_STATE_ASSERT validate_whole_set_before_release'),
        ('failed-output-published', QUEUE,
         'if (!spin_trylock(&queue->lock)) return SCHED_RUNQ_BUSY;',
         'if (!spin_trylock(&queue->lock)) { *out=(scheduler_runqueue_guard_t){0}; return SCHED_RUNQ_BUSY; }',
         'runqueue', (), 1, 'TASK_STATE_ASSERT failed_queue_try_preserves_request_scope_output'),
    ]
    transfer_mutants = [
        ('remote-queue-transferred', native.GRAPH,
         'queue_slot != c->cpu || p->order_id != (uint64_t)queue_slot + 1u',
         'p->order_id != (uint64_t)queue_slot + 1u', 'graph', (), 1,
         'RUNQUEUE_GRAPH_ASSERT remote_queue_cannot_replace_local_queue'),
        ('queue-slot-identity-ignored', native.GRAPH,
         'queue_slot != c->cpu || p->order_id != (uint64_t)queue_slot + 1u',
         'queue_slot != c->cpu', 'graph', (), 1,
         'RUNQUEUE_GRAPH_ASSERT invalid_transfer_rejected'),
        ('queue-generation-ignored', native.GRAPH,
         'h->generation != set->scheduler_generation) return false;',
         'false) return false;', 'graph', (), 1,
         'RUNQUEUE_GRAPH_ASSERT invalid_transfer_rejected'),
        ('open-window-transferred', native.GRAPH,
         'g->count[c->cpu] != 3u || g->task_try[c->cpu].active || !set->scheduler ||',
         'g->count[c->cpu] != 3u || !set->scheduler ||', 'graph', (), 1,
         'RUNQUEUE_GRAPH_ASSERT open_window_cannot_transfer'),
        ('remote-window-lock-released', native.GRAPH,
         'if (!e && try_queue_matches(&g->task_try[c->cpu], &g->instances[index]))',
         'if (!e && g->task_try[c->cpu].active && g->task_try[c->cpu].scheduler == address)',
         'graph', (), 1, 'RUNQUEUE_GRAPH_ASSERT remote_queue_not_released_in_open_window'),
        ('try-task-order-ignored', native.GRAPH,
         '(p->class_id == LOCK_CLASS_TASK_STATE && window->active)) &&',
         '(p->class_id == LOCK_CLASS_TASK_STATE && false)) &&',
         'graph', (), 1, 'RUNQUEUE_GRAPH_ASSERT try_pair_still_uses_task_identity_order'),
        ('window-local-identity-ignored', native.GRAPH,
         'valid = valid && local;', 'valid = valid;', 'graph', (), 1,
         'RUNQUEUE_GRAPH_ASSERT selection_requires_exact_local_queue_set'),
    ]
    observation_mutants = [
        ('snapshot-first-report-overwritten', PS,
         'if (first_refusal.status==TASK_OBSERVE_OK) first_refusal=probe;',
         'first_refusal=probe;', 'snapshot-report', (), -signal.SIGABRT,
         'SNAPSHOT_REPORT_ASSERT first_pagination_change_survives_later_failure'),
        ('writer-revision-omitted', native.STATE,
         'if (!read_only) ++task->state_revision;', 'if (false) ++task->state_revision;',
         'observation', (), 1, 'TASK_STATE_ASSERT changed_revision_retries_without_mixing'),
        ('reader-revision-mutated', native.STATE,
         'if (!read_only) ++task->state_revision;', '++task->state_revision;',
         'observation', (), 1, 'TASK_STATE_ASSERT readers_do_not_invalidate_other_readers'),
        ('reader-authorizes-writer', native.STATE,
         '!task->state_lock_read_only;', 'true;', 'observation', (), 1,
         'TASK_STATE_ASSERT read_guard_cannot_authorize_transition'),
        ('observation-validation-omitted', OBSERVATION,
         'source->validate(&references[i], &rows[i], source->context);',
         'TASK_OBSERVE_OK;', 'observation', (), 1,
         'TASK_STATE_ASSERT changed_revision_retries_without_mixing'),
        ('observation-published-early', OBSERVATION,
         'task_observation_status_t status = source->copy(&references[i], &rows[i], source->context);',
         'task_observation_status_t status = source->copy(&references[i], &rows[i], source->context);\n'
         '            out[i] = rows[i].value;', 'observation', (), 1,
         'TASK_STATE_ASSERT publication_waits_for_validation'),
        ('observation-first-cause-lost', OBSERVATION,
         'if (result->first_status == TASK_OBSERVE_OK) {', 'if (true) {',
         'observation', (), 1, 'TASK_STATE_ASSERT later_busy_does_not_erase_first_change'),
        ('rename-observation-omitted', native.REGISTRY,
         'memcpy(task->name, copy, sizeof(task->name));\n        ++g_registry_observation;',
         'memcpy(task->name, copy, sizeof(task->name));', 'observation', (), 1,
         'TASK_STATE_ASSERT rename_changes_observation_not_membership_generation'),
    ]
    integration_mutants = [row for row in prior_mutants if row[0] in {
        'reap-full-batch-delayed', 'finish-drain-omitted', 'incoming-lifecycle-omitted',
        'uncertified-transition-accepted', 'wait-generation-omitted',
        'second-wake-accepted', 'task-lock-in-accounting', 'unprotected-state-transition'}]
    # The typed intent is now an additional winner fence. Keep the original
    # duplicate-winner assertion, bypassing the complete current authority in
    # this mutant instead of accepting an unrelated fatal-invariant abort.
    duplicate_anchor='    if (!t || t->lifecycle_generation != lifecycle || !t->wait_active ||'
    duplicate_reset=('    if (t && t->wait_generation==wait_gen && t->wake_reason!=TASK_WAKE_NONE) {\n'
        '        if (t->wake_intent.cell_generation) (void)remote_wake_release(\n'
        '            &g_wake_cells[t->wake_intent.cell],t->wake_intent.cell_generation);\n'
        '        t->wake_reason=TASK_WAKE_NONE;t->deferred_ready=0;\n'
        '        t->wake_intent.stage=TASK_WAKE_INTENT_NONE;\n    }\n'+duplicate_anchor)
    integration_mutants=[(row[0],row[1],duplicate_anchor,duplicate_reset,*row[4:])
        if row[0]=='second-wake-accepted' else row for row in integration_mutants]
    integration_mutants += [
        ('departure-entry-physical-check-cached', native.STATE,
         'uint32_t apic = lapic_get_id();', 'uint32_t apic = cpu_local_apic_raw();',
         'scheduler', ('departure-witness',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT departure_observe_physical_identity'),
        ('departure-active-unchecked', native.STATE,
         'witness->active != 1 ||', 'false ||',
         'scheduler', ('departure-witness',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT departure_invalid_witness_rejected'),
        ('departure-sequence-unchecked', native.STATE,
         'sequence != witness->previous_sequence + 1u ||', 'false ||',
         'scheduler', ('departure-witness',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT departure_invalid_witness_rejected'),
        ('departure-slot-unchecked', native.STATE,
         'witness->slot != pair->slot ||\n        witness->slot != cpu_local_slot_raw() ||', 'false ||',
         'scheduler', ('departure-witness',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT departure_invalid_witness_rejected'),
        ('departure-apic-unchecked', native.STATE,
         'witness->apic != cpu_local_apic_raw() ||', 'false ||',
         'scheduler', ('departure-witness',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT departure_invalid_witness_rejected'),
        ('departure-owner-unchecked', native.STATE,
         '!handle_matches(witness->outgoing,outgoing)', 'false',
         'scheduler', ('departure-witness',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT departure_invalid_witness_rejected'),
        ('departure-not-consumed', native.STATE,
         '    witness->active = 0;', '    witness->active = 1;',
         'scheduler', ('departure-witness',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT departure_begin_consumes_without_duplicate_physical_read'),
        ('departure-duplicate-physical-read', native.STATE,
         'transfer_publish(pair,outgoing,incoming,sequence,witness->apic);',
         'transfer_publish(pair,outgoing,incoming,sequence,witness->apic);(void)lapic_get_id();',
         'scheduler', ('departure-witness',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT departure_begin_consumes_without_duplicate_physical_read'),
        ('departure-caller-sequence-unchecked', native.SCHEDULER,
         '    if (!departure || !departure->active ||\n        departure->previous_sequence!=handoff->sequence)\n'
         '        kpanic("SCHED: stale departure identity observation");',
         '    (void)departure;', 'scheduler', ('stale-departure-sequence',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT stale_departure_refused_before_membership_and_handoff_commit'),
        ('guard-last-word-ignored', native.SCHEDULER,
         'if (word!=UINT64_C(0xa5a5a5a5a5a5a5a5)) return false;',
         'if (offset+sizeof(word)<task->kernel_stack_guard_bytes && word!=UINT64_C(0xa5a5a5a5a5a5a5a5)) return false;',
         'scheduler', ('guard-load-coverage',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT every_guard_bit_is_observed'),
        ('guard-word-truncated', native.SCHEDULER,
         'if (word!=UINT64_C(0xa5a5a5a5a5a5a5a5)) return false;',
         'if ((uint32_t)word!=UINT32_C(0xa5a5a5a5)) return false;',
         'scheduler', ('guard-load-coverage',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT every_guard_bit_is_observed'),
        ('guard-extent-unchecked', native.SCHEDULER,
         'if(task->kernel_stack_guard_bytes!=HOBBYOS_KERNEL_STACK_GUARD_BYTES)return false;',
         'if(false)return false;',
         'scheduler', ('guard-load-coverage',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT invalid_guard_extent_rejected'),
        ('preview-coordination-restored', native.SCHEDULER,
         '    for (uint32_t rank=0;rank<(interactive_only?1u:2u);++rank) {',
         '    scheduler_coordination_lock();scheduler_coordination_unlock();\n    for (uint32_t rank=0;rank<(interactive_only?1u:2u);++rank) {',
         'scheduler', ('fast-local',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT preview_uses_hints_and_exact_commit_once'),
        ('empty-hint-aborts-next-class', native.SCHEDULER,
         'if (!available) continue;', 'if (!available && slot==0) return false;\n            if (!available) continue;',
         'scheduler', ('precheck-drained',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT drained_interactive_precheck_is_refreshed_before_normal_scan'),
        ('duplicate-physical-read', native.SCHEDULER,
         '    handoff->owner_apic_id=handoff->state_pair.apic;',
         '    handoff->owner_apic_id=handoff->state_pair.apic;(void)lapic_get_id();',
         'scheduler', ('fast-local',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT physical_witness_sampled_once_per_boundary'),
        ('enclosing-apic-unchecked', native.SCHEDULER,
         'if (handoff->owner_apic_id != handoff->state_pair.apic) failed |= FF_WRONG_APIC;',
         'if (false) failed |= FF_WRONG_APIC;',
         'scheduler', ('wrong-owner-apic',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT physical_or_token_mismatch_must_be_terminal'),
        ('physical-check-cached', native.STATE,
         'pair->apic != lapic_get_id()', 'pair->apic != cpu_local_apic_raw()',
         'scheduler', ('wrong-physical-apic',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT physical_or_token_mismatch_must_be_terminal'),
        ('forged-pair-accepted', native.STATE,
         'pair->apic != lapic_get_id()', 'false',
         'scheduler', ('wrong-both-apic',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT physical_or_token_mismatch_must_be_terminal'),
        ('voluntary-watch-coordination', native.SCHEDULER,
         'if (g_preempt_switch_reason[slot] >= 2u) {', 'if (true) {',
         'scheduler', ('watch-voluntary',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT voluntary_handoff_does_not_acquire_unreachable_watch_coordination'),
        ('preemption-event-lost', native.SCHEDULER,
         'if (g_preempt_watch_task.id == prev->id &&',
         'if (false && g_preempt_watch_task.id == prev->id &&',
         'scheduler', ('watch-irq',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT only_matching_preemption_handoff_is_observed'),
        ('watch-lifecycle-ignored', native.SCHEDULER,
         'g_preempt_watch_task.lifecycle_generation == prev->lifecycle_generation &&',
         'true &&', 'scheduler', ('watch-stale',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT only_matching_preemption_handoff_is_observed'),
        ('fixture-first-cause-overwritten', native.SCHEDULER,
         '    uint32_t expected=0;\n    __atomic_compare_exchange_n(&pair->first_error,&expected,error,false,\n'
         '                                __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);',
         '    __atomic_store_n(&pair->first_error,error,__ATOMIC_RELEASE);',
         'scheduler', ('fixture-contention',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT fixture_preserves_first_cause'),
        ('fixture-irq-rendezvous-omitted', native.SCHEDULER,
         '        __atomic_store_n(&pair->irq_ready[member],round,__ATOMIC_RELEASE);\n'
         '        if (!scheduler_queue_test_barrier(pair,pair->irq_ready,round)) {\n'
         '            scheduler_queue_test_error(pair,1);irq_restore(flags);break;\n'
         '        }',
         '        (void)0;', 'scheduler', ('fixture-irq-entry',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT fixture_masks_irq_before_peer_ownership'),
        ('fixture-refused-irq-restored-early', native.SCHEDULER,
         '        if (admission==SCHED_RUNQ_BUSY) {\n'
         '            ++pair->busy[member];\n'
         '            scheduler_state_require(task_state_leave(&state));',
         '        if (admission==SCHED_RUNQ_BUSY) {\n'
         '            ++pair->busy[member];\n'
         '            scheduler_state_require(task_state_leave(&state));irq_restore(flags);',
         'scheduler', ('fixture-irq-refusal',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT fixture_restores_only_after_joint_release'),
        ('fixture-busy-counted-as-admission', native.SCHEDULER,
         'ok=ready && __atomic_load_n(&pair->admitted[0],__ATOMIC_ACQUIRE) &&\n'
         '            __atomic_load_n(&pair->admitted[1],__ATOMIC_ACQUIRE);',
         'ok=ready;', 'scheduler', ('fixture-contention',), -signal.SIGABRT,
         'TASK_SCHED_PANIC case=fixture-contention text=SCHED: task transition without state lock'),
        ('fixture-budget-extended', native.SCHEDULER,
         'round<=SCHEDULER_QUEUE_TEST_ROUNDS &&', 'round<=SCHEDULER_QUEUE_TEST_ROUNDS+1u &&',
         'scheduler', ('fixture-exhaustion',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT fixture_round_population_is_bounded_and_reconciled'),
        ('idle-observation-admits-writer', native.SCHEDULER,
         'if (rank==SCHED_SELECT_IDLE && prev==next) {', 'if (false) {',
         'scheduler', ('snapshot-idle-irq',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT remote_idle_does_not_invalidate_global_observation'),
        ('idle-debt-unconsumed', native.SCHEDULER,
         '            scheduler_charge_pending_ticks_locked(cpu);\n#if defined(HOBBYOS_CONCURRENCY_MEASURE)',
         '            (void)0;\n#if defined(HOBBYOS_CONCURRENCY_MEASURE)',
         'scheduler', ('snapshot-idle-irq',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT idle_debt_is_consumed_once_without_switch_or_external_protection'),
        ('runtime-observation-cause-omitted', native.SCHEDULER,
         '    stats.snapshot=captured;', '    (void)captured;',
         'scheduler', ('snapshot-workspace-busy',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT runtime_checker_preserves_typed_first_observation_cause'),
        ('snapshot-observer-preemptible', native.SCHEDULER,
         '    preempt_disable();\n    task_observation_result_t observed=task_observation_collect_at_cut(&source,&boundary,references,rows,\n'
         '        capacity,out_entries,capacity,offset);\n    preempt_enable();',
         '    task_observation_result_t observed=task_observation_collect_at_cut(&source,&boundary,references,rows,\n'
         '        capacity,out_entries,capacity,offset);',
         'scheduler', ('snapshot-self-preemption',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT observation_preserves_deferred_request_and_tick_debt'),
        ('snapshot-irqs-suppressed', native.SCHEDULER,
         '    preempt_disable();\n    task_observation_result_t observed=task_observation_collect_at_cut(&source,&boundary,references,rows,\n'
         '        capacity,out_entries,capacity,offset);\n    preempt_enable();',
         '    irq_flags_t observation_flags=irq_save();\n    preempt_disable();\n'
         '    task_observation_result_t observed=task_observation_collect_at_cut(&source,&boundary,references,rows,\n'
         '        capacity,out_entries,capacity,offset);\n    preempt_enable();\n    irq_restore(observation_flags);',
         'scheduler', ('snapshot-self-preemption',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT actual_local_irq_accounting_keeps_progress'),
        ('debt-before-class-admission', native.SCHEDULER,
         '        if (wait_for_lock) scheduler_coordination_lock();\n        else if (!scheduler_coordination_trylock()) {',
         '        scheduler_charge_pending_ticks_locked(cpu);\n        if (wait_for_lock) scheduler_coordination_lock();\n        else if (!scheduler_coordination_trylock()) {',
         'scheduler', ('coordination-busy',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT late_coordination_refusal_preserves_debt_request_and_locks'),
        ('distributed-priority-unchecked', native.SCHEDULER,
         'if (!idle && next->task_class==TASK_CLASS_NORMAL &&\n        (g_interactive_available || g_wake_stats.interactive_pending)) {',
         'if (false) {', 'scheduler', ('remote-promotion',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT interactive_priority_revalidated_before_commit'),
        ('uncontended-reservation-forced', native.SCHEDULER,
         'task_state_result_t state_result=scheduler_runqueue_try_tasks(&selected.queues,',
         'task_state_result_t state_result=blocking?TASK_STATE_BUSY:scheduler_runqueue_try_tasks(&selected.queues,',
         'scheduler', ('fast-local',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT uncontended_selection_needs_no_lifetime_gap_or_reservation'),
        ('successful-try-priority-skipped', native.SCHEDULER,
         'if (!idle && next->task_class==TASK_CLASS_NORMAL &&\n        (g_interactive_available || g_wake_stats.interactive_pending)) {',
         'if (dispatch->reserved && !idle && next->task_class==TASK_CLASS_NORMAL &&\n        (g_interactive_available || g_wake_stats.interactive_pending)) {',
         'scheduler', ('fast-priority',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT successful_try_still_revalidates_global_interactive_admission'),
        ('reservation-counted-as-assignment', native.SCHEDULER,
         'selected.reserved=1;',
         'selected.reserved=1;\n        if(rank==SCHED_SELECT_INTERACTIVE) { scheduler_coordination_lock(); --g_interactive_available; scheduler_coordination_unlock(); }',
         'scheduler', ('competing-interactive',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT unassigned_interactive_not_hidden_by_reservation'),
        ('reap-unexamined-backlog-lost', native.SCHEDULER,
         'uint64_t backlog=g_reaper_stats.current_zombies;',
         'g_reaper_stats.current_zombies=zombies>=n?zombies-n:0;\n    uint64_t backlog=g_reaper_stats.current_zombies;',
         'scheduler', ('reap-batch-progress',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT unexamined_backlog_remains_visible'),
        ('boot-domain-state-omitted', native.SCHEDULER,
         'queue_transaction=scheduler_private_test_enter(&guard_task);', '(void)0;',
         'scheduler', ('boot-fixtures',), -signal.SIGABRT,
         'TASK_SCHED_PANIC case=boot-fixtures text=SCHED: task transition without state lock'),
        ('coordination-in-normal-membership', native.SCHEDULER,
         'scheduler_runqueue_t *queue=scheduler_task_queue(t);\n    if (scheduler_runqueue_enqueue',
         'scheduler_runqueue_t *queue=scheduler_task_queue(t);\n    if(t->task_class==TASK_CLASS_NORMAL && !scheduler_coordination_owned()) { scheduler_coordination_lock(); scheduler_coordination_unlock(); }\n    if (scheduler_runqueue_enqueue',
         'scheduler', ('independent-mutation',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT normal_membership_does_not_acquire_coordination'),
        ('coordination-in-local-accounting', native.SCHEDULER,
         'if (irq_is_enabled()) kpanic("SCHED: accounting requires local IRQ exclusion");',
         'if (irq_is_enabled()) kpanic("SCHED: accounting requires local IRQ exclusion");\n    scheduler_coordination_lock(); scheduler_coordination_unlock();',
         'scheduler', ('first-busy',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT accounting_path_has_no_instrumented_lock'),
        ('queue-miss-request-lost', native.SCHEDULER,
         '           the pending request and retry at the next scheduling boundary. */\n        interrupts_request_reschedule();',
         '           the pending request and retry at the next scheduling boundary. */\n        interrupts_consume_reschedule();',
         'scheduler', ('queue-busy',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT busy_queue_retains_identity_debt_and_request'),
        ('queue-debt-consumed-twice', native.SCHEDULER,
         'cpu->pending_ticks = 0;', '(void)0;',
         'scheduler', ('queue-busy',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT queue_refusal_debt_is_consumed_once_after_release'),
    ]
    availability_mutants = [
        ('removed-empty-filter', native.SCHEDULER, '            if (!available) continue;',
         '            (void)available;', 'availability', (), -signal.SIGABRT,
         'TASK_SCHED_ASSERT empty_scan_does_not_acquire_remote_queues'),
        ('enqueue-publication-omitted', QUEUE,
         'publish_count(count(queue, task), 1); publish_increment(&queue->generation); publish_increment(&queue->enqueued); ++task->runqueue_generation;\n    publish_classes(queue);',
         'publish_count(count(queue, task), 1); publish_increment(&queue->generation); publish_increment(&queue->enqueued); ++task->runqueue_generation;',
         'availability', (), -signal.SIGABRT, 'TASK_SCHED_ASSERT initial_ready_hint_published'),
        ('dequeue-publication-omitted', QUEUE,
         'publish_count(count(queue, task), -1); publish_increment(&queue->generation); ++queue->dequeued; ++task->runqueue_generation;\n    publish_classes(queue);',
         'publish_count(count(queue, task), -1); publish_increment(&queue->generation); ++queue->dequeued; ++task->runqueue_generation;',
         'availability', (), -signal.SIGABRT, 'TASK_SCHED_ASSERT last_dequeue_clears_ready_hint'),
        ('source-move-publication-omitted', QUEUE, '    publish_classes(source);',
         '    (void)source;', 'availability', (), -signal.SIGABRT,
         'TASK_SCHED_ASSERT source_empty_after_assignment'),
        ('destination-move-publication-omitted', QUEUE,
         '    publish_classes(source);\n    publish_classes(destination);',
         '    publish_classes(source);\n    (void)destination;', 'runqueue', (), 1,
         'TASK_STATE_ASSERT move_publishes_new_destination_class'),
        ('class-bits-swapped', QUEUE, 'task_class==TASK_CLASS_INTERACTIVE ? 1u : 2u',
         'task_class==TASK_CLASS_INTERACTIVE ? 2u : 1u', 'runqueue', (), 1,
         'TASK_STATE_ASSERT class_hint_matches_independent_membership'),
        ('invalid-hint-output-published', QUEUE, 'if (mask & ~3u) return SCHED_RUNQ_INVALID;',
         'if (mask & ~3u) { *out=false; return SCHED_RUNQ_INVALID; }', 'runqueue', (), 1,
         'TASK_STATE_ASSERT invalid_class_bits_preserve_output'),
        ('reservation-hides-work', QUEUE,
         '++queue->reserved_count; ++queue->reservations; publish_increment(&queue->generation);',
         '++queue->reserved_count; ++queue->reservations; publish_increment(&queue->generation);\n'
         '    __atomic_fetch_and(&queue->class_hint,(uint8_t)~1u,__ATOMIC_RELEASE);',
         'runqueue', (), 1, 'TASK_STATE_ASSERT reservation_does_not_hide_interactive_availability'),
    ]
    reaper_mutants = [
        ('read-only-reaper-admits-writer', native.SCHEDULER,
         '        scheduler_task_transaction_t transaction=scheduler_task_read(t);\n'
         '        if (t->state!=TASK_ZOMBIE) {',
         '        scheduler_task_transaction_t transaction=scheduler_task_enter_coordinated(t);\n'
         '        if (t->state!=TASK_ZOMBIE) {',
         'reaper-observation', (), -signal.SIGABRT,
         'TASK_SCHED_ASSERT read_only_reaper_does_not_invalidate_coherent_observation'),
    ]
    summary_mutants = [
        ('summary-first-cause-overwritten', TASKDIAG,
         '    if (rejection->first.status != TASK_OBSERVE_OK) return;',
         '    (void)rejection;', 'summary-report', (), -signal.SIGABRT,
         'SUMMARY_REPORT_ASSERT first_final_refusal_preserved'),
        ('summary-refusal-reported-success', TASKDIAG,
         '    if (!capture_summary(&summary, &rejection))',
         '    if (!capture_summary(&summary, &rejection) && false)',
         'summary-report', (), -signal.SIGABRT,
         'SUMMARY_REPORT_ASSERT command_status_matches_observation'),
    ]
    cut_mutants = [
        ('cut-late-admission-recheck-omitted', CUT,
         '    else if (sequence==__atomic_load_n(&cut->active,__ATOMIC_SEQ_CST)) {',
         '    else {', 'cut-storage', (), -signal.SIGABRT,
         'CUT_STORAGE_ASSERT late_user_cannot_touch_reprepared_workspace'),
        ('cut-existing-queue-writer-omitted', native.SCHEDULER,
         '        if (!__atomic_load_n(&g_scheduler_cpus[slot].initialized,__ATOMIC_ACQUIRE)) continue;',
         '        if (slot==0 || !__atomic_load_n(&g_scheduler_cpus[slot].initialized,__ATOMIC_ACQUIRE)) continue;',
         'cut-scheduler', ('barrier',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT cut_cannot_activate_before_existing_queue_writer_finishes'),
        ('cut-inflight-storage-reused', CUT,
         '    if (__atomic_load_n(&cut->users,__ATOMIC_SEQ_CST)) status=TASK_OBSERVE_BUSY;',
         '    if (false) status=TASK_OBSERVE_BUSY;', 'cut-storage', (), -signal.SIGABRT,
         'CUT_STORAGE_ASSERT inflight_publisher_prevents_workspace_reuse'),
        ('cut-lifecycle-ignored', CUT,
         '    if (a.lifecycle_generation != b.lifecycle_generation)',
         '    if (false)', 'cut-storage', (), -signal.SIGABRT,
         'CUT_STORAGE_ASSERT same_id_wrong_lifecycle_is_not_a_member'),
        ('cut-preimage-overwritten', CUT,
         '        if (saved && !saved->ready) {',
         '        if (saved) {', 'cut-storage', (), -signal.SIGABRT,
         'CUT_STORAGE_ASSERT first_preimage_is_not_overwritten'),
        ('cut-writer-preimage-omitted', native.SCHEDULER,
         '        if (!read_only) scheduler_observe_before_write(task);',
         '        (void)read_only;', 'cut-scheduler', ('wait',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT cut_preserves_state_before_peer_transition'),
        ('cut-selector-preimage-omitted', native.SCHEDULER,
         '        scheduler_observe_before_write(prev);\n        if (next!=prev) scheduler_observe_before_write(next);',
         '        (void)prev;', 'cut-scheduler', ('switch',), -signal.SIGABRT,
         'TASK_SCHED_ASSERT cut_accepts_complete_observation_during_real_transition'),
    ]
    snapshot_callers=('snapshot-movement','snapshot-self-preemption','snapshot-idle-irq',
                      'snapshot-peer-change','snapshot-workspace-busy')
    if scope == 'snapshot-callers':
        native.MUTANTS=[row for row in integration_mutants if row[0] in {
            'runtime-observation-cause-omitted','snapshot-observer-preemptible','snapshot-irqs-suppressed',
            'idle-observation-admits-writer','idle-debt-unconsumed'}]
    elif scope == 'cut':
        native.MUTANTS = cut_mutants
    elif scope == 'summary':
        native.MUTANTS = summary_mutants
    elif scope == 'reaper':
        native.MUTANTS = reaper_mutants
    elif scope == 'availability':
        native.MUTANTS = availability_mutants
    elif scope == 'integration':
        native.MUTANTS = integration_mutants
    elif scope == 'transfer':
        native.MUTANTS = transfer_mutants
    elif scope == 'observation':
        native.MUTANTS = observation_mutants
    elif scope == 'all':
        native.MUTANTS += transfer_mutants + observation_mutants + integration_mutants + availability_mutants + reaper_mutants + summary_mutants + cut_mutants
    elif scope != 'primitives':
        raise ValueError('RUNQUEUE_HOST_SCOPE')

    def inputs():
        rows = prior_inputs()
        for name in (QUEUE, 'kernel/src/core/task_affinity.h', 'kernel/src/core/scheduler_balance.h',
                     'kernel/src/core/scheduler_placement.h', 'kernel/src/smp/cpu_topology.h',
                     'kernel/src/core/scheduler_balance_test.h',
                     'kernel/src/core/reschedule_ipi.c', 'kernel/src/core/scheduler_runqueue.h',
                     OBSERVATION, CUT, 'kernel/src/core/task_observation.h', PS, TASKDIAG,
                     'scripts/per-cpu-runqueue-host.c', 'scripts/per-cpu-runqueue-host.py'):
            rows[name] = native.sha(ROOT/name)
        return dict(sorted(rows.items()))

    def compile_arguments(target, mode, binary, mutation=None, source_root=ROOT):
        if target=='cut-storage':
            unit=str(mutation[1]) if mutation and mutation[0]==CUT else CUT
            return ['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-pthread','-no-pie',
                '-DHOBBYOS_OBSERVATION_CUT_HOST_TEST=1',
                '-iquote',str(Path(source_root)/'kernel/src/core'),*native.MODES[mode],
                native.HARNESS[target],unit,'-o',str(binary)]
        if target in ('snapshot-report', 'summary-report'):
            args=['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-no-pie',
                  '-ffunction-sections','-fdata-sections','-Wl,--gc-sections',
                  '-iquote',str(Path(source_root)/'kernel/src/shell/commands'),*native.MODES[mode]]
            if mutation:
                subject,define=(PS,'PS_IMPLEMENTATION') if target=='snapshot-report' else (TASKDIAG,'TASKDIAG_IMPLEMENTATION')
                if mutation[0]!=subject: raise ValueError('SNAPSHOT_REPORT_MUTATION_SUBJECT')
                args+=['-D'+define+'="'+str(mutation[1])+'"']
            return args+[native.HARNESS[target],'-o',str(binary)]
        base = 'scheduler' if target in ('availability', 'reaper-observation', 'cut-scheduler') else target
        args = prior_compile(base, mode, binary, mutation, source_root)
        if target in ('availability', 'reaper-observation', 'cut-scheduler'):
            args[args.index(native.HARNESS['scheduler'])]=native.HARNESS[target]
        if target != 'graph':
            unit = str(mutation[1]) if mutation and mutation[0] == QUEUE else QUEUE
            args.insert(args.index('-Wl,--gc-sections'), unit)
        if target in ('observation', 'scheduler', 'availability', 'reaper-observation', 'cut-scheduler'):
            for source in ((OBSERVATION, native.ACCOUNTING) if target == 'observation' else (OBSERVATION,)):
                unit = str(mutation[1]) if mutation and mutation[0] == source else source
                args.insert(args.index('-Wl,--gc-sections'), unit)
            unit=str(mutation[1]) if mutation and mutation[0]==CUT else CUT
            args.insert(args.index('-Wl,--gc-sections'),unit)
        return args

    def population():
        rows = []
        for mode in native.MODES:
            if scope=='snapshot-callers':
                rows += [('queue-scheduler-'+scenario+'-'+mode,'scheduler',mode,
                          (scenario,),0,None,None) for scenario in snapshot_callers]
            if scope in ('all', 'cut'):
                rows.append(('cut-storage-'+mode,'cut-storage',mode,(),0,None,None))
                for scenario in ('wait','switch','barrier'):
                    rows.append(('cut-scheduler-'+scenario+'-'+mode,'cut-scheduler',mode,(scenario,),0,None,None))
            if scope in ('all', 'summary'):
                rows.append(('summary-report-'+mode, 'summary-report', mode, (), 0, None, None))
            if scope in ('all', 'reaper'):
                rows.append(('reaper-observation-'+mode, 'reaper-observation', mode, (), 0, None, None))
            if scope in ('all','availability'):
                rows.append(('queue-availability-'+mode,'availability',mode,(),0,None,None))
            if scope in ('all', 'integration'):
                rows += [('queue-scheduler-'+scenario+'-'+mode, 'scheduler', mode,
                          (scenario,), 0, None, None) for scenario in native.SCENARIOS]
                rows += [('queue-scheduler-'+fault+'-'+mode, 'scheduler', mode, (fault,),
                          -signal.SIGABRT, 'TASK_SCHED_PANIC case='+fault+' text='+
                          ('SCHED: task transition without state lock' if fault=='unlocked-transition'
                           else 'SCHED: stale departure identity observation' if fault=='stale-departure-sequence'
                           else 'SCHED: invalid switch finish state'), None) for fault in native.FAULTS]
            if scope in ('all', 'observation'):
                rows.append(('queue-observation-'+mode, 'observation', mode, (), 0, None, None))
                rows.append(('snapshot-report-'+mode, 'snapshot-report', mode, (), 0, None, None))
                rows.append(('retained-task-state-'+mode, 'state', mode, (), 0, None, None))
            if scope in ('all', 'transfer'):
                rows.append(('queue-graph-'+mode, 'graph', mode, (), 0, None, None))
                rows.append(('queue-transfer-'+mode, 'transfer', mode, (), 0, None, None))
            if scope in ('all', 'primitives'):
                rows.append(('runqueue-'+mode, 'runqueue', mode, (), 0, None, None))
            for case, error, source, destination in (() if scope not in ('all', 'primitives') else (
                    ('reverse-queue-order', 8, 41, 41),
                    ('registry-before-queue', 9, 39, 41),
                    ('queue-before-task', 9, 41, 40))):
                reason = (f'TASK_STATE_LOCK_REJECT case={case} error={error} '
                          f'from={source} to={destination}')
                rows.append((case+'-'+mode, 'runqueue', mode, (case,),
                             -signal.SIGABRT, reason, None))
            for name, source, before, after, target, args, status, reason in native.MUTANTS:
                rows.append((name+'-'+mode, target, mode, args, status, reason,
                             (source, name+'.c')))
        return rows

    native.inputs, native.compile_arguments, native.population = inputs, compile_arguments, population
    return native


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode', choices=('run', 'verify'))
    parser.add_argument('--evidence', type=Path, required=True)
    parser.add_argument('--scope', choices=('all', 'primitives', 'transfer', 'observation', 'integration','availability','reaper','summary','cut','snapshot-callers'), default='all')
    args = parser.parse_args()
    native = producer(args.scope)
    value = getattr(native, args.mode)(args.evidence)
    print(json.dumps(dict(result=value, scope=args.scope,
                          guest_boots=0), sort_keys=True))
