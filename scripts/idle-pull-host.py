#!/usr/bin/env python3
"""Actual bounded idle decisions through the inherited hosted runner."""
import argparse
import json
from pathlib import Path
import signal

import per_cpu_evidence as V

SCENARIOS = (
    'stable', 'sparse', 'empty', 'local', 'class', 'queue', 'task', 'coord',
    'reservation', 'busy-inbox', 'two', 'assigned', 'between', 'late-normal',
    'move', 'withdraw', 'promote', 'local-race', 'before-notice', 'late-inbox',
    'late-class', 'late-request', 'late-ipi', 'final-ipi', 'single', 'bootstrap',
    'guards', 'return', 'budget')


def producer():
    native = V.module('per-cpu-runqueue-host').producer('integration')
    old_inputs = native.inputs
    native.HARNESS['scheduler'] = 'scripts/idle-pull-host.c'
    native.MARKERS['scheduler'] = 'IDLE_PULL_HOST PASS'
    scheduler = native.SCHEDULER
    mutations = [
        ('no-quiet-pull', '    (void)interrupts_consume_reschedule();',
         '    if (!scheduler_idle_pending(scheduler_idle_owner())) return SCHED_IDLE_OBSERVED;\n'
         '    (void)interrupts_consume_reschedule();', 'stable', 'quiet_idle_pulls_before_halt'),
        ('busy-halt', 'if (result!=SCHED_IDLE_OBSERVED) return result;',
         'if (result!=SCHED_IDLE_OBSERVED) return result==SCHED_REFUSED ? SCHED_IDLE_OBSERVED : result;',
         'queue', 'busy_is_not_empty_even_on_retry'),
        ('blocking-retry', 'schedule_impl_at(SCHEDULER_IDLE_PULL, 0, false',
         'schedule_impl_at(SCHEDULER_IDLE_PULL, 0, cpu_local_self_raw()->restore_check != 0', 'task', 'no_blocking_acquisition_before_assignment'),
        ('guard-consumes', 'if (!offering) return SCHED_GUARDED;',
         'if (!offering) { (void)interrupts_consume_reschedule(); return SCHED_GUARDED; }',
         'bootstrap', 'guard_preserves_bootstrap_request'),
        ('no-recheck', 'if (!fresh || scheduler_idle_pending(fresh))',
         'if (!fresh || (false && scheduler_idle_pending(fresh)))',
         'late-request', 'final_recheck_retains_new_request'),
        ('ignore-outstanding', 'cpu->notification.due ||\n        __atomic_load_n(&cpu->notification.outstanding,__ATOMIC_ACQUIRE);',
         'cpu->notification.due;', 'late-ipi', 'pending_edge_not_cleared_by_idle'),
        ('ignore-generation', 'scheduler_class_due(cpu) || remote_wake_pending(&cpu->inbox) ||',
         'remote_wake_pending(&cpu->inbox) ||', 'late-class', 'class_generation_precedes_edge'),
        ('skip-pending', 'bool check_publication=wait_for_lock || idle_pull;',
         'bool check_publication=wait_for_lock;', 'before-notice', 'consume_visible_lane_before_notice'),
        ('early-decision', 'if (cpu->notification.due) ++cpu->notification.deferred;',
         'if (cpu->notification.due) reschedule_ipi_decide(&cpu->notification);',
         'busy-inbox', 'busy_drain_preserves_notice_and_pin'),
        ('normal-bypass', 'if (!idle && next->task_class==TASK_CLASS_NORMAL &&',
         'if (false && !idle && next->task_class==TASK_CLASS_NORMAL &&', 'promote',
         'revalidate_class_before_normal'),
        ('reservation-empty', 'if (out->idle_pull && source->reserved_count) out->busy=1;',
         'if (false && out->idle_pull && source->reserved_count) out->busy=1;',
         'reservation', 'busy_is_not_empty_even_on_retry'),
        ('stale-local', 'if (out->idle_pull) out->busy=1;',
         'if (false && out->idle_pull) out->busy=1;', 'local-race', 'late_local_head_refuses_stale_preview'),
        ('stale-return', 'if (result!=SCHED_IDLE_OBSERVED) return result;',
         'if (result!=SCHED_IDLE_OBSERVED) return result==SCHED_SWITCHED ? SCHED_IDLE_OBSERVED : result;',
         'return', 'resumed_stack_never_uses_old_sleep_decision'),
        ('truncate-scan', 'if (*budget<=1u) return false;', 'if (*budget<=1u) break;',
         'budget', 'budget_exhaustion_cannot_certify_empty'),
    ]
    native.MUTANTS = [(name, scheduler, before, after, 'scheduler', (scenario,),
                       -signal.SIGABRT, 'TASK_SCHED_ASSERT ' + oracle)
                      for name, before, after, scenario, oracle in mutations]

    def inputs():
        files = old_inputs()
        for path in (native.HARNESS['scheduler'], 'scripts/idle-pull-host.py',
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
