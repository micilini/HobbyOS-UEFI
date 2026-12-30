#!/usr/bin/env python3
"""Actual global class interleavings through the inherited hosted runner."""
import argparse
import json
from pathlib import Path
import signal

import per_cpu_evidence as V

SCENARIOS = ('creation', 'sparse', 'simultaneous', 'reserved', 'published', 'serial',
             'coalesced', 'guarded', 'saturated', 'assignment', 'requeue', 'single',
             'admission', 'reservation')


def producer():
    native = V.module('per-cpu-runqueue-host').producer('integration')
    old_inputs = native.inputs
    native.HARNESS['scheduler'] = 'scripts/global-class-host.c'
    native.MARKERS['scheduler'] = 'GLOBAL_CLASS_HOST PASS'
    scheduler = native.SCHEDULER
    mutations = [
        ('normal-entry', 'if (!idle && next->task_class==TASK_CLASS_NORMAL &&',
         'if (false && !idle && next->task_class==TASK_CLASS_NORMAL &&', 'admission',
         'successful_try_still_revalidates_global_interactive_admission'),
        ('normal-continuation', 'prev->task_class==TASK_CLASS_INTERACTIVE || !interactive',
         'prev->task_class==TASK_CLASS_INTERACTIVE || !interactive || true',
         'creation', 'normal_continuation_must_revalidate'),
        ('no-creation', 'log_class==TASK_CLASS_INTERACTIVE ? scheduler_class_plan_locked() : 0',
         '0', 'creation', 'creation_has_distinct_class_debt'),
        ('no-target', 'targets|=bit;', 'targets|=0;', 'creation', 'targeted_edge_without_broadcast'),
        ('no-arrival', '&& !g_scheduler_cpus[slot].interactive_arrivals &&',
         '&& true &&', 'simultaneous', 'simultaneous_winners_cover_both_free_slots'),
        ('stale-authority', 'targets=scheduler_class_plan_locked();\n        /* The drain',
         'targets=0;\n        /* The drain', 'published', 'stale_hint_cannot_hide_replacement_service'),
        ('coalesced-loss', 'reschedule_notice_t notice=reschedule_ipi_interrupt(&cpu->notification,slot,cpu->apic_id);',
         'reschedule_notice_t notice=reschedule_ipi_interrupt(&cpu->notification,slot,cpu->apic_id);\n'
         '        if (notice.action==RESCHEDULE_COALESCED) cpu->class_settled=cpu->class_requested;',
         'coalesced', 'one_latch_covers_delivery_and_class'),
        ('early-release', 'return scheduler_usable(slot) && !cpu->interactive_assignment &&',
         'return scheduler_usable(slot) &&', 'assignment', 'committed_target_is_no_longer_capacity'),
        ('double-assignment', '++g_interactive_assigned;cpu->interactive_assignment=1;',
         'g_interactive_assigned+=2;cpu->interactive_assignment=1;', 'assignment',
         'one_irreversible_assignment_consumes_exactly_one_ready'),
        ('early-ready', 'switch_context(prev,next,cpu,handoff->sequence);',
         'if (prev->task_class==TASK_CLASS_INTERACTIVE) prev->state=TASK_READY;\n'
         '    switch_context(prev,next,cpu,handoff->sequence);',
         'requeue', 'runnable_exit_is_not_ready_before_finish'),
        ('no-finish', 'class_targets=scheduler_class_plan_locked();\n        scheduler_coordination_unlock();',
         'class_targets=0;\n        scheduler_coordination_unlock();', 'single', 'finish_requeue_owes_a_new_decision'),
        ('abort-retires-debt', '++cpu->deferred_misses;\n        interrupts_request_reschedule();',
         '++cpu->deferred_misses; cpu->class_settled=cpu->class_requested;\n        interrupts_request_reschedule();',
         'guarded', 'busy_decision_cannot_acknowledge'),
    ]
    # The wide mask represents an empty target set with a zero initializer.
    # Keep each mutation at its original publication site and the same oracle.
    if 'static smp_mask_t scheduler_class_plan_locked(void)' in (native.ROOT/scheduler).read_text():
        empty = '(smp_mask_t){0}'
        overrides = {
            'no-creation': ('log_class==TASK_CLASS_INTERACTIVE ? scheduler_class_plan_locked() : '+empty, empty),
            'no-target': ('smp_add(&targets,target);', '(void)target;'),
            'stale-authority': ('targets=scheduler_class_plan_locked();\n        /* The drain',
                                'targets='+empty+';\n        /* The drain'),
            'no-finish': ('class_targets=scheduler_class_plan_locked();\n        scheduler_coordination_unlock();',
                          'class_targets='+empty+';\n        scheduler_coordination_unlock();'),
        }
        mutations = [(label, *overrides.get(label, (before, after)), scenario, oracle)
                     for label,before,after,scenario,oracle in mutations]
    native.MUTANTS = [(name, scheduler, before, after, 'scheduler', (scenario,),
                       -signal.SIGABRT, 'TASK_SCHED_ASSERT ' + oracle)
                      for name, before, after, scenario, oracle in mutations]

    def inputs():
        files = old_inputs()
        for path in (native.HARNESS['scheduler'], 'scripts/global-class-host.py',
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
