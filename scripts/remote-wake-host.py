#!/usr/bin/env python3
"""Actual remote wake interleavings through the inherited hosted runner."""
import argparse
import json
from pathlib import Path
import signal

import per_cpu_evidence as V

SCENARIOS = ('independence', 'reservation', 'payload', 'published', 'serial',
             'gate-normal', 'gate-interactive', 'gate-idle', 'gate-observation', 'gate-free',
             'coordination', 'coordination-recheck', 'coordination-promotion',
             'detach', 'last', 'recheck', 'busy', 'pinned-observer', 'pinned-peer', 'idle-busy', 'idle-recheck', 'preview-bound', 'preview-free', 'preview-mixed', 'budget', 'lifecycle', 'capacity')


def producer():
    native = V.module('per-cpu-runqueue-host').producer('integration')
    old_inputs = native.inputs
    native.HARNESS['scheduler'] = 'scripts/remote-wake-host.c'
    native.MARKERS['scheduler'] = 'REMOTE_WAKE_HOST PASS'
    scheduler = native.SCHEDULER
    compile_base = native.compile_arguments

    def compile_arguments(*args, **kwargs):
        argv = compile_base(*args, **kwargs)
        return [argv[0], '-DHOBBYOS_REMOTE_WAKE_ADMISSION_TEST=1', *argv[1:]]

    native.compile_arguments = compile_arguments
    source = (native.ROOT / scheduler).read_text()
    start = source.index('    task_registry_delivery_t held;')
    claim = source.index('    if (!remote_wake_claim(', start)
    boundary = source.index('    REMOTE_WAKE_BOUNDARY(4,index);', claim)
    end = source.index('    task_registry_delivery_put(&registry,&held);', boundary)
    # Restore the old blocking put following READY and cell release. Keep the
    # BUSY label reachable in the compiled source for the -Werror build.
    old = (source[claim:end] +
           '    if (task_registry_put_locked(&registry,&pin)!=TASK_REGISTRY_OK) goto release_registry;')
    mutations = [
        ('gate-blocking-put', source[start:source.index('\n', end)], old,
         'gate-normal', 'drain_cannot_wait_for_admission'),
        ('gate-early-claim', source[start:boundary], source[claim:boundary]+source[start:claim],
         'gate-normal', 'admission_precedes_bit_claim'),
        ('no-admission-recheck', 'if (!local_delivery) break;', 'if (!local_delivery || budget) break;',
         'coordination-recheck', 'revalidate_one_local_head_after_admission_collision'),
        ('blocking-local-recheck', 'scheduler_probe_queue(slot,&cpu->runqueue,recheck,false,&dispatch)',
         'scheduler_probe_queue(slot,&cpu->runqueue,recheck,true,&dispatch)',
         'coordination-recheck', 'drain_never_joins_a_ticket'),
        ('stale-normal-admission', 'if (!idle && next->task_class==TASK_CLASS_NORMAL &&',
         'if (false && !idle && next->task_class==TASK_CLASS_NORMAL &&',
         'coordination-promotion', 'no_normal_commit_after_new_demand_or_persistent_contention'),
        ('probe-owner-only', 'if (source!=slot && (__atomic_load_n(&g_scheduler_cpus[source].runqueue.test_owner_only,',
         'if (false && (__atomic_load_n(&g_scheduler_cpus[source].runqueue.test_owner_only,',
         'preview-bound', 'remote_preview_matches_actual_eligibility'),
        ('skip-mixed', 'if (source!=slot && (__atomic_load_n(&g_scheduler_cpus[source].runqueue.test_owner_only,',
         'if (source!=slot || (__atomic_load_n(&g_scheduler_cpus[source].runqueue.test_owner_only,',
         'preview-mixed', 'mixed_queue_retains_unbound_member'),
        ('pending-class-omitted', '(g_interactive_available || g_wake_stats.interactive_pending)) {',
         'g_interactive_available) {', 'pinned-observer', 'pending_supervisor_prevents_normal_dispatch'),
        ('remote-ticket', '&g_scheduler_cpus[local].runqueue,false,&transaction.queue',
         '&g_scheduler_cpus[scheduler_wake_preferred_slot(task)].runqueue,false,&transaction.queue',
         'independence', 'sender_never_joins_remote_queue'),
        ('remove-pin', 'task_registry_result_t result=task_registry_get(scheduler_task_identity(t),&pin);',
         'task_registry_result_t result=TASK_REGISTRY_OK; (void)pin;',
         'reservation', 'reserved_winner_owns_a_registry_pin'),
        ('stale-wait', 'value->wait_generation==intent->wait_generation &&', '',
         'lifecycle', 'consumer_checks_wait_generation'),
        ('stale-life', 'value->owner.lifecycle_generation==intent->owner.lifecycle_generation &&', '',
         'lifecycle', 'consumer_checks_lifecycle'),
        ('idle-early-decision', 'if (!cpu->inbox.due) reschedule_ipi_decide(&cpu->notification);',
         'reschedule_ipi_decide(&cpu->notification);', 'idle-busy', 'idle_cannot_retire_busy_delivery'),
        ('idle-no-recheck', 'if (scan || !attempts || attempts==REMOTE_WAKE_BUDGET ||',
         'if (true || scan || !attempts || attempts==REMOTE_WAKE_BUDGET ||',
         'idle-recheck', 'idle_recheck_publishes_after_transient_contention'),
        ('early-clear', '        inbox->due=1;\n        if (attempts==REMOTE_WAKE_BUDGET',
         '        inbox->due=0;\n        if (attempts==REMOTE_WAKE_BUDGET',
         'budget', 'finite_budget_preserves_unfinished_work'),
        ('blocking-drain', 'task_state_enter(task,value.owner,true,&state)',
         'task_state_enter(task,value.owner,false,&state)', 'busy', 'drain_never_joins_a_ticket'),
        ('synthetic-tick', '    ++cpu->inbox.consumed;', '    ++cpu->inbox.consumed; ++cpu->received_ticks;',
         'independence', 'delivery_is_not_a_tick'),
        ('duplicate-winner', '        return SCHED_WAKE_NO_MATCH;\n    }\n    if (t->wake_intent.stage',
         '        return SCHED_WAKE_WON;\n    }\n    if (t->wake_intent.stage',
         'lifecycle', 'one_winner_only'),
        ('unpublished', '    remote_wake_publish(&cpu->inbox,g_wake_cells,intent);',
         '    (void)intent;', 'independence', 'independent_of_destination_queue'),
    ]
    native.MUTANTS = [(name, scheduler, before, after, 'scheduler', (scenario,),
                       -signal.SIGABRT, 'TASK_SCHED_ASSERT ' + oracle)
                      for name, before, after, scenario, oracle in mutations]
    native.MUTANTS.append(('gate-leaked-pin', native.REGISTRY,
                           '    release_pin(task);\n    *held=', '    *held=',
                           'scheduler', ('gate-normal',), -signal.SIGABRT,
                           'TASK_SCHED_ASSERT delivery_retains_then_returns_exactly_one_pin'))

    def inputs():
        files = old_inputs()
        for path in (native.HARNESS['scheduler'], 'scripts/remote-wake-host.py',
                     'scripts/per-cpu-runqueue-scheduler-host.c', 'kernel/src/core/reschedule_ipi.c'):
            files[path] = native.sha(native.ROOT / path)
        return dict(sorted(files.items()))

    def population():
        rows = []
        for mode in native.MODES:
            rows.extend((case+'-'+mode, 'scheduler', mode, (case,), 0, None, None)
                        for case in SCENARIOS)
            rows.extend((name+'-'+mode, target, mode, args, status, predicate, (path, name+'.c'))
                        for name, path, _, _, target, args, status, predicate in native.MUTANTS)
        return rows

    native.inputs = inputs
    native.population = population
    return native


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode', choices=('run', 'verify'))
    parser.add_argument('--evidence', required=True, type=Path)
    args = parser.parse_args()
    test = producer()
    if args.mode == 'run':
        test.run(args.evidence)
    print(json.dumps(test.verify(args.evidence), sort_keys=True))
