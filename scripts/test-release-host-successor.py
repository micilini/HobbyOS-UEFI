#!/usr/bin/env python3
"""Causal record controls for the explicit hosted ticket-release successor."""
import argparse
import copy
import json
from pathlib import Path
import shutil
import tempfile
import memory_evidence as E
import release_host_evidence as M


def write(path, value):
    path.write_bytes(E.canonical(value))


def update(path, change):
    value = M.read(path)
    change(value)
    write(path, value)


def refresh(evidence):
    """Rebind synthetic mutations, so semantic checks cannot hide behind hashes."""
    selection = M.read(evidence / 'local-host/ticket-release-successor.json')
    control = evidence / selection['successor']
    manifest = M.read(control / 'artifacts.json')
    manifest['files'] = [dict(row, original_mode=0o644) for row in M.files(control)
                         if row['path'] not in ('artifacts.json', 'result.json')]
    write(control / 'artifacts.json', manifest)
    update(control / 'result.json', lambda value: value.update(artifacts_sha256=E.sha(control / 'artifacts.json')))
    selection['result_sha256'] = E.sha(control / 'result.json')
    write(evidence / 'local-host/ticket-release-successor.json', selection)


def run(evidence):
    evidence = Path(evidence)
    positive = M.verify(evidence)
    original_selection = M.read(evidence / 'local-host/ticket-release-successor.json')
    cases = []

    def case(name, expected, mutate, rebind=True):
        with tempfile.TemporaryDirectory(prefix='release-successor-negative-') as temporary:
            area = Path(temporary)
            (area / 'local-host').mkdir()
            shutil.copyfile(evidence/'local-host/ticket-release-authorization.json',area/'local-host/ticket-release-authorization.json')
            shutil.copytree(evidence / original_selection['original'], area / original_selection['original'])
            shutil.copytree(evidence / original_selection['successor'], area / original_selection['successor'])
            if original_selection['schema'] == 1:
                shutil.copytree(evidence / 'local-host/ticket-release-capacity-control', area / 'local-host/ticket-release-capacity-control')
            write(area / 'local-host/ticket-release-successor.json', copy.deepcopy(original_selection))
            dependencies=evidence/'local-host/ticket-release-dependencies'
            if dependencies.exists():shutil.copytree(dependencies,area/'local-host/ticket-release-dependencies')
            control = area / original_selection['successor']
            mutate(area, control)
            if rebind:
                refresh(area)
            try:
                M.verify(area)
            except ValueError as error:
                E.require(str(error) == expected, 'RELEASE_SUCCESSOR_WRONG_REJECTION: ' + name + ': ' + str(error))
            else:
                raise ValueError('RELEASE_SUCCESSOR_FALSE_ACCEPTANCE: ' + name)
        cases.append({'name': name, 'status': 'REJECTED', 'reason': expected})

    case('missing-original', 'RELEASE_SUCCESSOR_ORIGINAL',
         lambda area, control: shutil.rmtree(area / original_selection['original']))
    case('changed-original', 'RELEASE_SUCCESSOR_ORIGINAL',
         lambda area, control: (area / original_selection['original'] / 'normal-execute.log').write_text('changed\n'))

    def hide_timeout(area, control):
        path = area / original_selection['original']
        update(path / 'commands.json', lambda value: value[-1].update(exit=0, classification='COMPLETED'))
        update(area / 'local-host/ticket-release-successor.json',
               lambda value: value.update(original_files=M.files(path)))
    case('promoted-original-timeout', 'RELEASE_SUCCESSOR_ORIGINAL_TIMEOUT', hide_timeout)
    case('missing-approval', 'RELEASE_CONTROL_AUTHORIZATION',
         lambda area, control: update(control / 'authorization.json', lambda value: value.update(approved=False)))
    case('build-input-mismatch', 'RELEASE_CONTROL_BUILD_INPUTS',
         lambda area, control: update(control / 'build-inputs.json',
               lambda value: value['files'][0].update(sha256='0' * 64)))

    def plan_change(control, change):
        update(control / 'plan.json', change)
    case('reduced-population', 'RELEASE_CONTROL_POPULATION',
         lambda area, control: plan_change(control, lambda value: value['population'].update(threads=7)))
    case('native-driver-mismatch', 'RELEASE_CONTROL_SOURCES',
         lambda area, control: plan_change(control,
               lambda value: value['source_sha256'].update({'scripts/test-spinlock-release.py': '0' * 64})))
    case('lost-raw-bytes', 'RELEASE_CONTROL_ARTIFACTS',
         lambda area, control: (control / 'current/normal-execute.log').unlink(), False)
    case('failed-native-receipt', 'RELEASE_CONTROL_NATIVE_RESULT',
         lambda area, control: update(control / 'current/receipt.json', lambda value: value.update(status='FAIL')))
    case('promoted-timing-authority', 'RELEASE_CONTROL_NATIVE_RESULT',
         lambda area, control: update(control / 'current/receipt.json', lambda value: value.update(timing_acceptance=True)))
    case('wrong-native-population', 'RELEASE_CONTROL_NATIVE_POPULATION',
         lambda area, control: (control / 'current/normal-execute.log').write_text(M.MARKER.replace('160000', '20000')))
    case('missing-codegen-role', 'RELEASE_CONTROL_NATIVE_COMMANDS',
         lambda area, control: update(control / 'current/commands.json', lambda value: value.pop()))
    case('native-command-substituted', 'RELEASE_CONTROL_NATIVE_ARGV',
         lambda area, control: update(control / 'current/commands.json',
               lambda value: value[0].update(command=['true'])))
    case('wrong-control-population', 'RELEASE_CONTROL_RESULT',
         lambda area, control: update(control / 'result.json', lambda value: value.update(current_executions=2)))
    case('extended-deadline', 'RELEASE_CONTROL_DEADLINE',
         lambda area, control: update(control / 'result.json', lambda value: value['commands'][0].update(timeout_seconds=181)))
    case('wrong-child-affinity', 'RELEASE_CONTROL_EXECUTION',
         lambda area, control: update(control / 'current-native-identity.json',
               lambda value: value.update(affinity_after=[0, 1, 2, 3])))

    def reused_pid(area, control):
        baseline = M.read(control / 'baseline-normal-identity.json')
        identity = M.read(control / 'current-native-identity.json')
        identity['pid'] = baseline['pid']
        identity['process_stat'] = str(identity['pid']) + ' ' + identity['process_stat'].split(' ', 1)[1]
        write(control / 'current-native-identity.json', identity)
        update(control / 'current-native-command.json', lambda value: value.update(pid=baseline['pid']))
        update(control / 'result.json', lambda value: value['commands'][1].update(pid=baseline['pid']))
    case('reused-process-id', 'RELEASE_CONTROL_LIFETIME', reused_pid)
    case('wrong-control-order', 'RELEASE_CONTROL_ORDER',
         lambda area, control: update(control / 'result.json', lambda value: value['commands'].reverse()))
    case('same-attempt-selected', 'RELEASE_SUCCESSOR_PATH',
         lambda area, control: update(area / 'local-host/ticket-release-successor.json',
               lambda value: value.update(successor='local-host/ticket-release')), False)
    case('false-cleanup', 'RELEASE_CONTROL_PREFLIGHT',
         lambda area, control: update(control / 'preflight.json', lambda value: value.update(scratch_live_owned_pidfiles=1)))
    if original_selection['schema'] == 1:
        case('altered-baseline-history', 'RELEASE_CONTROL_BASELINE_INPUTS',
             lambda area, control: update(control / 'baseline-source/receipt.json', lambda value: value.update(status='PASS')))
        case('missing-mask-history', 'RELEASE_MASK_HISTORY',
             lambda area, control: shutil.rmtree(area/'local-host/ticket-release-capacity-control'))
        def mask_timeout(area,control):
            path=area/'local-host/ticket-release-capacity-control'
            update(path/'result.json',lambda v:v.update(status='PASS'))
            update(area/'local-host/ticket-release-successor.json',lambda v:v.update(mask_only_files=M.files(path)))
        case('promoted-mask-timeout','RELEASE_MASK_TIMEOUT',mask_timeout)
    else:
        case('missing-baseline-history', 'RELEASE_BASELINE_HISTORY',
             lambda area, control: shutil.rmtree(control / 'baseline-history'))
        def baseline_mutation(control, filename, change):
            update(control / 'baseline-history' / filename, change)
            update(control / 'plan.json', lambda v: v['baseline'].update(
                history_files=M.files(control / 'baseline-history')))
        case('promoted-baseline-timeout', 'RELEASE_BASELINE_TIMEOUT',
             lambda a, c: baseline_mutation(c, 'execution/commands.json',
                 lambda v: v[-1].update(exit=0, classification='COMPLETED')))
        case('wrong-accepted-commit', 'RELEASE_BASELINE_PROVENANCE',
             lambda a, c: baseline_mutation(c, 'source-plan.json',
                 lambda v: v.update(base_commit='0' * 40)))
        case('substituted-baseline-command', 'RELEASE_BASELINE_EXECUTION',
             lambda a, c: baseline_mutation(c, 'execution/commands.json',
                 lambda v: v[0].update(command=['true'])))
        case('changed-baseline-executable', 'RELEASE_BASELINE_BINARY',
             lambda a, c: (c / 'baseline-control').write_bytes(b'not the retained executable'))
    def placed(control,change):update(control/'placement.json',change)
    case('host-isolation-written','RELEASE_PLACEMENT_SCOPE',lambda a,c:placed(c,lambda v:v.update(host_isolation_changed=True)))
    case('missing-worker-role','RELEASE_PLACEMENT_POPULATION',lambda a,c:placed(c,lambda v:v['records'].pop()))
    case('wrong-worker-executable','RELEASE_PLACEMENT_EXECUTABLE',lambda a,c:placed(c,lambda v:v['records'][0].update(executable_sha256='0'*64)))
    case('unrelated-worker-owner','RELEASE_PLACEMENT_OWNER',lambda a,c:placed(c,lambda v:v['records'][0].update(parent_pid=1)))
    case('worker-outside-lifetime','RELEASE_PLACEMENT_LIFETIME',lambda a,c:placed(c,lambda v:v['records'][0].update(utc='1900-01-01T00:00:00Z')))
    case('reused-worker-tid','RELEASE_PLACEMENT_THREAD',lambda a,c:placed(c,lambda v:v['records'][0]['workers'][0]['after'].update(start_ticks=1)))
    case('worker-not-placed','RELEASE_PLACEMENT_READBACK',lambda a,c:placed(c,lambda v:v['records'][0]['workers'][0]['after'].update(affinity=list(range(12)))))
    case('placement-journal-differs','RELEASE_PLACEMENT_JOURNAL',lambda a,c:(c/'baseline-normal-placement.json').write_text('[]\n'))
    return {'status': 'PASS_DECLARED_RECORD_CONTROLS', 'positive': positive, 'cases': cases,
            'subject_sha256': E.sha(Path(M.__file__)), 'test_sha256': E.sha(Path(__file__)),
            'native_stress_executions': 0, 'new_vm_boots': 0, 'affinity_writes': 0,
            'authority': 'Native retained object predicates and causal synthetic record mutations; no new hosted stress or guest execution.'}


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--evidence', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    result = run(args.evidence)
    E.write(args.output, result)
    print(json.dumps({'status': result['status'], 'negative_controls': len(result['cases'])}))
