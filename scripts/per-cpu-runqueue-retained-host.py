#!/usr/bin/env python3
"""Retained state, rank and laboratory contracts with CPU-owned queue adapters.

The integrated scheduler and queue authority are exercised by the companion
per-cpu-runqueue-host producer. This population keeps the predecessor's smaller
component predicates, including the legacy graph API, without claiming that
the old global-queue scheduler harness executes the new implementation.
"""
import argparse
import importlib.util
import json
import signal
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def producer():
    spec = importlib.util.spec_from_file_location('retained_task_host_runner',
                                                 ROOT/'scripts/task-state-locks-host.py')
    native = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(native)
    original_inputs, original_population = native.inputs, native.population
    targets = {'state', 'graph', 'selection', 'preparation', 'reap-observer'}
    native.HARNESS['preparation'] = 'scripts/per-cpu-runqueue-preparation-host.c'
    native.MARKERS['preparation'] = 'TASK_STATE_PREPARATION PASS cases=27'
    native.HARNESS['reap-observer'] = 'scripts/per-cpu-runqueue-reap-host.c'
    native.MARKERS['reap-observer'] = 'REAP_OBSERVER_HOST PASS cases=11 guest_boots=0'
    native.MUTANTS = [row for row in native.MUTANTS if row[4] in targets]
    # The contender now takes its pin on admission, before getting the reference.
    for index, row in enumerate(native.MUTANTS):
        if row[0]=='contender-not-pinned':
            native.MUTANTS[index]=(*row[:2],
                '        preempt_disable();\n        if (local_state_offer(role))',
                '        if (role!=STATE_CONTENDER) preempt_disable();\n        if (local_state_offer(role))',
                *row[4:])

    native.MUTANTS.append(('preparation-sleeps',native.FIXTURE,
        '        schedule_voluntary();\n    return __atomic_load_n(flag,',
        '        timer_sleep(1);\n    return __atomic_load_n(flag,',
        'preparation',(),-signal.SIGABRT,'preparation_must_remain_runnable'))
    for name,before,after,reason in (
        ('offer-unbounded','if (until-now>REGISTRY_OFFER_NS)','if (false)',
         'offer_cannot_pin_until_command_deadline'),
        ('offer-stale','&offered,PROBE_ABSENT,','&offered,PROBE_OFFERED,',
         'withdraw_before_unpin'),
        ('claim-after-deadline','if (clock_monotonic_ns()>=local_fixture.deadline_ns ||',
         'if (clock_monotonic_ns()>local_fixture.deadline_ns ||',
         'expired_offer_cannot_start_a_hold'),
        ('claim-unmasked','bool held=scheduler_registry_accounting_hold(',
         'irq_restore(flags);bool held=scheduler_registry_accounting_hold(',
         'holder_claim_keeps_interrupts_excluded')):
        native.MUTANTS.append((name,native.FIXTURE,before,after,
                               'preparation',(),-signal.SIGABRT,reason))

    def inputs():
        result = original_inputs()
        path = 'scripts/per-cpu-runqueue-retained-host.py'
        result[path] = native.sha(ROOT/path)
        return dict(sorted(result.items()))

    native.inputs = inputs
    native.population = lambda: [row for row in original_population() if row[1] in targets]
    return native


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode', choices=('run', 'verify'))
    parser.add_argument('--evidence', type=Path, required=True)
    args = parser.parse_args()
    module = producer()
    if args.mode == 'run':
        module.run(args.evidence)
    print(json.dumps(module.verify(args.evidence), sort_keys=True))
