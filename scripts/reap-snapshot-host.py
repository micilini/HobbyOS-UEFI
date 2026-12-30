#!/usr/bin/env python3
"""Actual concurrent-churn snapshot consumer on the existing hosted runner."""
import argparse
import importlib.util
import json
from pathlib import Path
import signal

ROOT = Path(__file__).resolve().parent.parent
COMMAND = 'kernel/src/shell/commands/cmd_reaptest.c'
CASES = ('stable', 'membership', 'workspace', 'exhausted', 'accounting',
         'structural', 'clock', 'mixed', 'policy', 'boundary-restart')
MUTANTS = (
    ('abort-transient', 'if(cc_snapshot_retry(c,&x,off))break;',
     'if(cc_snapshot_retry(c,&x,off) && false)break;', 'membership',
     'stable_errors_and_exhaustion_stop_transient_progress_completes'),
    ('omit-refusal-budget', 'if (c->snapshot_refusals>=c->snapshot_refusal_budget) {',
     'if (false) {', 'exhausted', 'caller_retry_is_finite'),
    ('retry-stable-error', 'if (!transient) return false;', '(void)transient;',
     'accounting', 'stable_error_is_not_retried'),
    ('overwrite-first-cause',
     'if (!c->snapshot_refusals) c->snapshot_first_refusal=*result;',
     'c->snapshot_first_refusal=*result;', 'mixed',
     'first_cause_survives_later_stable_failure'),
    ('count-refused-page',
     'if(!restart&&__atomic_load_n(&c->snapshots_completed,__ATOMIC_ACQUIRE)<c->snapshot_target)',
     'if((restart||!restart)&&__atomic_load_n(&c->snapshots_completed,__ATOMIC_ACQUIRE)<c->snapshot_target)',
     'exhausted', 'only_complete_accepted_snapshots_count'),
    ('remove-writer-progress',
     'c->killed_target/2)break;timer_sleep(1);',
     'c->killed_target/2)break;', 'workspace',
     'stable_errors_and_exhaustion_stop_transient_progress_completes'),
    ('reset-refusal-budget', '   if(!gen){\n    gen=x.registry_generation;',
     '   c->snapshot_refusals=0;c->snapshot_refusal_retries=0;\n   if(!gen){\n    gen=x.registry_generation;',
     'membership', 'every_refusal_is_accounted'),
    ('lose-pending-boundary',
     'if(__atomic_load_n(&c->boundary_state,__ATOMIC_ACQUIRE)==CC_BOUNDARY_TARGET_REMOVED){',
     'if(gen&&__atomic_load_n(&c->boundary_state,__ATOMIC_ACQUIRE)==CC_BOUNDARY_TARGET_REMOVED){',
     'boundary-restart', 'retry_preserves_pending_boundary_verification'),
)


def producer():
    spec = importlib.util.spec_from_file_location('reap_snapshot_queue_host',
                                                ROOT/'scripts/per-cpu-runqueue-host.py')
    queue = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(queue)
    native = queue.producer()
    prior_compile, prior_inputs = native.compile_arguments, native.inputs
    native.HARNESS['reap-snapshot'] = 'scripts/reap-snapshot-host.c'
    native.MARKERS['reap-snapshot'] = 'REAP_SNAPSHOT_CALLER PASS scenario='
    native.MUTANTS = [(name, COMMAND, before, after, 'reap-snapshot', (case,),
                       -signal.SIGABRT, 'TASK_SCHED_ASSERT '+cause)
                      for name, before, after, case, cause in MUTANTS]

    def inputs():
        rows = prior_inputs()
        for path in ('scripts/reap-snapshot-host.py', 'scripts/per-cpu-runqueue-host.py',
                     'scripts/per-cpu-runqueue-scheduler-host.c', COMMAND):
            rows[path] = native.sha(ROOT/path)
        return dict(sorted(rows.items()))

    def compile_arguments(target, mode, binary, mutation=None, source_root=ROOT):
        assert target == 'reap-snapshot'
        argv = prior_compile('scheduler', mode, binary, None, source_root)
        argv[argv.index(native.HARNESS['scheduler'])] = native.HARNESS[target]
        argv[1:1] = ['-iquote', str(Path(source_root)/'kernel/src/shell/commands')]
        if mutation:
            assert mutation[0] == COMMAND
            argv[1:1] = ['-DREAP_COMMAND_IMPLEMENTATION="'+str(mutation[1])+'"']
        return argv

    def population():
        rows = []
        for mode in native.MODES:
            rows.extend(('reap-'+case+'-'+mode, 'reap-snapshot', mode, (case,), 0, None, None)
                        for case in CASES)
            rows.extend((name+'-'+mode, target, mode, args, status, reason, (path, name+'.c'))
                        for name, path, before, after, target, args, status, reason in native.MUTANTS)
        return rows

    native.inputs, native.compile_arguments, native.population = inputs, compile_arguments, population
    return native


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode', choices=('run', 'verify'))
    parser.add_argument('--evidence', type=Path, required=True)
    args = parser.parse_args()
    native = producer()
    if args.mode == 'run':
        native.run(args.evidence)
    print(json.dumps(native.verify(args.evidence), sort_keys=True))
