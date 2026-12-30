#!/usr/bin/env python3
"""Wake callers through the existing finite actual-C evidence runner."""
import argparse
import importlib.util
import json
from pathlib import Path
import signal

ROOT=Path(__file__).resolve().parent.parent
SCENARIOS=('wake-last','wake-last-before-irq-release','wake-never','wake-invalid-last','wake-same','wake-source-higher',
           'wake-busy-last','wake-no-runtime','wake-deferred','wake-deferred-ipi','wake-partial','wake-race',
           'wake-boundary','wake-occupancy-race',
           'wake-exit-normal','wake-exit-killed','wake-exit-notification',
           'wake-exit-normal-deferred','wake-exit-killed-deferred','wake-exit-notification-deferred')


def producer():
    spec=importlib.util.spec_from_file_location('wake_queue_host',ROOT/'scripts/per-cpu-runqueue-host.py')
    module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
    native=module.producer('integration')
    previous_inputs=native.inputs
    native.HARNESS['scheduler']='scripts/scheduler-wake-host.c'
    native.MARKERS['scheduler']='SCHEDULER_WAKE_HOST PASS'
    native.MUTANTS=[
        ('wake-exit-cleanup-refused',native.SCHEDULER,
         '        t->reap_claimed ||\n        (t->state != TASK_BLOCKED',
         '        t->exit_started || t->reap_claimed ||\n        (t->state != TASK_BLOCKED',
         'scheduler',('wake-exit-normal',),-signal.SIGABRT,
         'TASK_SCHED_ASSERT wake_valid_generation_wins'),
        ('wake-exit-completion-refused',native.SCHEDULER,
         '        !task->reservation_sequence && !task->reap_claimed &&',
         '        !task->reservation_sequence && !task->exit_started && !task->reap_claimed &&',
         'scheduler',('wake-exit-normal-deferred',),-signal.SIGABRT,
         'text=SCHED: invalid departure wake obligation'),
        ('wake-fallback-slot-zero',native.SCHEDULER,
         '    return waker!=TASK_CPU_SLOT_NONE ? waker : task->runqueue_slot;',
         '    return waker!=TASK_CPU_SLOT_NONE ? 0 : task->runqueue_slot;',
         'scheduler',('wake-never',),-signal.SIGABRT,
         'TASK_SCHED_ASSERT wake_published_once_at_authoritative_destination'),
        ('wake-capacity-preflight-omitted',native.SCHEDULER,
         '    if (admission==SCHED_RUNQ_OVERFLOW) {',
         '    admission=SCHED_RUNQ_OK; if (admission==SCHED_RUNQ_OVERFLOW) {',
         'scheduler',('wake-partial',),-signal.SIGABRT,
         'TASK_SCHED_ASSERT wake_capacity_refusal_preserves_winner_and_wait'),
        ('wake-kill-refusal-consumed',native.SCHEDULER,
         '        return wake == SCHED_WAKE_FATAL || wake == SCHED_WAKE_REFUSED;',
         '        return wake == SCHED_WAKE_FATAL;',
         'scheduler',('wake-partial',),-signal.SIGABRT,
         'TASK_SCHED_ASSERT kill_cannot_report_success_after_capacity_refusal'),
        ('wake-domain-counted-as-ready-move','kernel/src/core/scheduler_runqueue.c',
         '    task->runqueue_slot=destination->slot;',
         '    if (source!=destination) { ++source->generation; ++source->moved_out; }\n    task->runqueue_slot=destination->slot;',
         'scheduler',('wake-last',),-signal.SIGABRT,
         'TASK_SCHED_ASSERT wake_preserves_ready_queue_counter_universes'),
        ('wake-last-ignored',native.SCHEDULER,
         '        return task->last_cpu_slot;',
         '        return scheduler_wake_runtime_slot();','scheduler',('wake-last',),-signal.SIGABRT,
         'TASK_SCHED_ASSERT wake_published_once_at_authoritative_destination'),
        ('wake-interactive-occupancy-ignored',native.SCHEDULER,
         'if (scheduler_class_open(preferred)) return preferred;',
         'if (scheduler_wake_slot_online(preferred)) return preferred;','scheduler',('wake-busy-last',),-signal.SIGABRT,
         'TASK_SCHED_ASSERT wake_published_once_at_authoritative_destination'),
        ('wake-completion-pin-omitted',native.SCHEDULER,
         '        wake_completion=(task_registry_reference_t){prev,scheduler_task_identity(prev)};',
         '        (void)wake_completion;','scheduler',('wake-deferred',),-signal.SIGABRT,
         'TASK_SCHED_ASSERT deferred_obligation_transferred_to_remote_consumer'),
        # Corrupt the recorded target itself. Changing only its local copy
        # now fails earlier at the independent publication check.
        ('wake-completion-destination-lost',native.SCHEDULER,
         '        prev->wake_intent.stage=TASK_WAKE_INTENT_COMPLETION;',
         '        prev->wake_intent.stage=TASK_WAKE_INTENT_COMPLETION;\n'
         '        prev->wake_intent.destination_slot=prev->runqueue_slot;','scheduler',('wake-deferred',),-signal.SIGABRT,
         'TASK_SCHED_ASSERT deferred_obligation_transferred_to_remote_consumer'),
        ('wake-domain-publication-omitted','kernel/src/core/scheduler_runqueue.c',
         '    task->runqueue_slot=destination->slot;',
         '    (void)destination;','scheduler',('wake-last-before-irq-release',),-signal.SIGABRT,
         'TASK_SCHED_ASSERT wake_published_once_at_authoritative_destination'),
        ('wake-domain-notification-preview','kernel/src/core/scheduler_runqueue.c',
         '    publish_increment(&destination->enqueued); ++task->runqueue_generation;\n    publish_classes(destination);',
         '    publish_increment(&destination->enqueued); ++task->runqueue_generation;','scheduler',('wake-last',),-signal.SIGABRT,
         'TASK_SCHED_ASSERT wake_publishes_exact_selection_hint'),
        ('wake-pending-class-omitted',native.SCHEDULER,
         '(g_interactive_available || g_wake_stats.interactive_pending)) {',
         '(g_interactive_available)) {','scheduler',('wake-boundary',),-signal.SIGABRT,
         'TASK_SCHED_ASSERT pending_interactive_completion_prevents_normal_admission'),
        ('wake-common-cut-omitted',native.SCHEDULER,
         '        scheduler_observe_before_write(task);\n    }\n    scheduler_coordination_lock();transaction.coordinated=true;',
         '        (void)task;\n    }\n    scheduler_coordination_lock();transaction.coordinated=true;',
         'scheduler',('wake-boundary',),-signal.SIGABRT,
         'TASK_SCHED_ASSERT common_cut_preserves_pending_preimage_before_remote_publication'),
    ]

    def inputs():
        value=previous_inputs()
        for path in ('scripts/scheduler-wake-host.py','scripts/scheduler-wake-host.c',
                     'scripts/per-cpu-runqueue-scheduler-host.c'):
            value[path]=native.sha(ROOT/path)
        return dict(sorted(value.items()))

    def population():
        rows=[]
        for mode in native.MODES:
            rows += [(case+'-'+mode,'scheduler',mode,(case,),0,None,None) for case in SCENARIOS]
            rows += [(name+'-'+mode,target,mode,args,status,reason,(source,name+'.c'))
                     for name,source,before,after,target,args,status,reason in native.MUTANTS]
        return rows

    native.inputs=inputs;native.population=population
    return native


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode',choices=('run','verify'))
    parser.add_argument('--evidence',required=True,type=Path)
    args=parser.parse_args();native=producer()
    result=getattr(native,args.mode)(args.evidence)
    print(json.dumps(result,sort_keys=True))
