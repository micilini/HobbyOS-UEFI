#!/usr/bin/env python3
"""Collect and replay the fixed current inherited-regression contract."""
import argparse
import copy
import datetime
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
import memory_evidence as E
import validation_candidates as candidates
import memory_current

ROOT = Path(__file__).resolve().parent.parent
REQUIREMENTS = ROOT / 'scripts/memory-current-requirements.json'


def load_module(name):
    spec = importlib.util.spec_from_file_location(name.replace('-', '_'), ROOT / 'scripts' / (name + '.py'))
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def read(path):
    return json.loads(Path(path).read_text())


def native_artifact_path(attempt, captured, transport=None):
    """Relocate only the same captured path beneath its recorded source root."""
    path = Path(captured)
    if transport is not None:
        return transport.mapped(str(path / 'evidence.json')).parent
    target = attempt / 'evidence'
    if path.resolve() == target.resolve(): return path
    scripts = read(attempt / 'command-0.json').get('environment', {}).get('PYTHONPATH')
    if not isinstance(scripts, str) or ':' in scripts or '\0' in scripts: return path
    origin = Path(scripts).parent
    if not origin.is_absolute() or '..' in origin.parts or scripts != str(origin / 'scripts'):
        return path
    try: relative = target.relative_to(ROOT)
    except ValueError: return path
    return target if path == origin / relative else path


def report_dependency_failure(attempt, original, transport=None):
    """Recognize only a completed IRQ collector's missing production report input.

    This diagnosis grants no native PASS. The later verifier must consume the
    candidate and all original stages; the failed command remains immutable.
    """
    E.require(original['key'] == 'interrupts' and original['status'] == 'FAIL' and
              original['commands'] == ['command-0.json'], 'unsupported report dependency failure')
    command = read(attempt / 'command-0.json')
    output = attempt / 'command-0.stdout.log'
    E.require(command['exit_status'] == 1 and
              command['argv'] == ['scripts/test-interrupt-bringup.sh', 'current'] and
              command['build_input_sha256'] == original['build_input_sha256'] and
              E.sha(output) == command['stdout_sha256'], 'report dependency command binding')
    captured = Path(command['environment']['HOBBYOS_TEST_ARTIFACT'])
    E.require(captured.is_absolute() and '..' not in captured.parts and
              captured.name == 'evidence' and captured.parent.parent.name == 'regression-attempts',
              'report dependency captured location')
    actual = native_artifact_path(attempt, captured, transport)
    E.require(actual.resolve() == (attempt / 'evidence').resolve(), 'report dependency target differs')
    missing = captured.parent.parent.parent / 'candidates/production/candidate.json'
    lines = output.read_text().splitlines()
    expected = "[IRQ][EVIDENCE] FAIL reason=[Errno 2] No such file or directory: '" + str(missing) + "'"
    E.require(lines and lines[-1] == expected and
              lines.count('[IRQ][FINAL_BUILD] PASS') == 1 and
              sum(line.startswith('[IRQ][EVIDENCE] FAIL') for line in lines) == 1,
              'report dependency failure boundary differs')
    return {'kind': 'missing-production-report-input', 'collection_exit_status': 1,
            'original_command_sha256': E.sha(attempt / 'command-0.json'),
            'missing_input': str(missing), 'collection_status': 'FAIL_PRESERVED',
            'replay_status': 'PASS_NATIVE_REPLAY', 'fresh_boots': 0}


def verified_collection_exit(command, result):
    """Keep collection failure distinct from an independently verified replay."""
    return command['exit_status'] == 0 or (
        result.get('report_dependency', {}).get('kind') == 'missing-production-report-input' and
        result['key'] == 'interrupts' and command['exit_status'] == 1)


def family_result(attempt, transport=None):
    """Retain a failed aggregate while binding a fresh replay of completed work."""
    original = read(attempt / 'result.json')
    path = attempt / 'replayed-result.json'
    if not path.exists(): return original
    if original['key'] == 'taskman-statistics':
        row = read(path)
        E.require(row.get('schema') == 1 and row.get('status') == 'PASS' and
                  row.get('fresh_boots') == 0 and original['status'] == 'FAIL' and
                  row['original_sha256'] == E.sha(attempt/'result.json') and
                  row['started_sha256'] == E.sha(attempt/'started.json') and
                  original['build_input_sha256'] == row['build_input_sha256'] and
                  __import__('concurrency_current').compatible_nonmeasurement_source(row['build_input_sha256']),
                  'statistics replay original/source binding')
        E.require(original['commands'] == ['command-0.json'] and
                  set(row['commands']) == set(original['commands']), 'statistics replay command coverage')
        captured = read(attempt/'command-0.json')
        E.require(captured['exit_status'] == 0 and E.sha(attempt/'command-0.json') == row['commands']['command-0.json'] and
                  E.sha(attempt/'command-0.stdout.log') == captured['stdout_sha256'],
                  'statistics replay collection failed or changed')
        E.safe(row['verification']); proof = attempt/row['verification']
        command = read(proof/'command.json')
        relative = (attempt/'evidence').relative_to(ROOT).as_posix()
        E.require(E.sha(proof/'command.json') == row['verification_sha256'] and command['exit_status'] == 0 and
                  command['argv'] == ['python3', '-B', 'scripts/memory-current-regression.py', 'records',
                                     'taskman-statistics', '--evidence', relative, '--replay'] and
                  command['started_ns'] > original['finished_ns'] and command['finished_ns'] > command['started_ns'] and
                  E.sha(proof/'stdout.log') == command['stdout_sha256'] and
                  read(proof/'stdout.log') == read(attempt/'evidence/current-result.json'),
                  'statistics replay verification binding')
        return dict(original, status='PASS', reason=None)
    row = read(path); source = E.identity(E.manifest())
    E.require(row.get('schema') == 1 and row.get('status') == 'PASS' and
              original['status'] == 'FAIL' and original['key'] == 'interrupts' and
              row['original_sha256'] == E.sha(attempt / 'result.json') and
              row['started_sha256'] == E.sha(attempt / 'started.json') and
              original['build_input_sha256'] == row['build_input_sha256'] == source,
              'completed native replay original/source binding')
    E.require(original['commands'] and set(row['commands']) == set(original['commands']),
              'completed native replay command inventory')
    recovery = row.get('report_dependency')
    if recovery is not None:
        E.require(recovery == report_dependency_failure(attempt, original, transport) and
                  row.get('fresh_boots') == 0 and row.get('stack_services') is not None,
                  'report dependency replay binding')
    for name in original['commands']:
        E.safe(name); command = read(attempt / name)
        E.require(E.sha(attempt / name) == row['commands'][name] and
                  (command['exit_status'] == 0 or recovery is not None) and
                  command['build_input_sha256'] == source and
                  E.sha((attempt / name).with_suffix('.stdout.log')) == command['stdout_sha256'],
                  'completed native replay failed or changed collection')
    E.safe(row['verification']); proof = attempt / row['verification']
    command = read(proof / 'command.json'); output = proof / 'stdout.log'
    artifact = command['environment']['HOBBYOS_TEST_ARTIFACT']
    actual = native_artifact_path(attempt, artifact, transport)
    E.require(E.sha(proof / 'command.json') == row['verification_sha256'] and
              command['exit_status'] == 0 and command['build_input_sha256'] == source and
              command['argv'] == ['python3', '-B', 'scripts/verify-interrupt-bringup.py', 'verify', 'current'] and
              actual.resolve() == (attempt / 'evidence').resolve() and
              command['started_ns'] > original['finished_ns'] and
              command['finished_ns'] > command['started_ns'] and
              E.sha(output) == command['stdout_sha256'] and output.read_text().strip() == '[IRQ][EVIDENCE] PASS',
              'completed native replay verification binding')
    if recovery is not None:
        return dict(original, status='PASS', reason=None, report_dependency=recovery,
                    stack_services=row['stack_services'])
    return dict(original, status='PASS', reason=None)


def reverify_interrupts(campaign, attempt):
    attempt.relative_to(campaign / 'regression-attempts')
    original = read(attempt / 'result.json')
    E.require(original['status'] == 'FAIL' and original['key'] == 'interrupts' and original['commands'],
              'only completed interrupt collection can be replayed')
    recovery = None
    current = dict(original, status='PASS', reason=None)
    if any(read(attempt / n)['exit_status'] != 0 for n in original['commands']):
        recovery = report_dependency_failure(attempt, original)
        import stack_native_audit
        current['stack_services'] = stack_native_audit.verify_family(attempt / 'evidence', required=True)
    replay_family(campaign, 'interrupts', attempt, result=current)
    G = load_module('memory-observation-gate')
    proof = G.run(attempt, 'completed-native-replay',
                  ['python3', '-B', 'scripts/verify-interrupt-bringup.py', 'verify', 'current'],
                  {'HOBBYOS_TEST_ARTIFACT': str(attempt / 'evidence'),
                   'HOBBYOS_EXPECTED_BRANCH': __import__('concurrency_current').expected_branch()})
    E.write(attempt / 'replayed-result.json', {'schema': 1, 'status': 'PASS', 'fresh_boots': 0,
        'build_input_sha256': E.identity(E.manifest()), 'harness_sha256': E.identity(E.manifest(harness=True)),
        'original_sha256': E.sha(attempt / 'result.json'), 'started_sha256': E.sha(attempt / 'started.json'),
        'commands': {n: E.sha(attempt / n) for n in original['commands']},
        'verification': proof.relative_to(attempt).as_posix(), 'verification_sha256': E.sha(proof / 'command.json'),
        **({'report_dependency': recovery, 'stack_services': current['stack_services']} if recovery else {})})
    replay_family(campaign, 'interrupts', attempt)
    selected = read(campaign / 'regression-selection.json')
    E.require('interrupts' not in selected, 'interrupt family already selected')
    selected['interrupts'] = attempt.relative_to(campaign).as_posix()
    temporary = campaign / 'regression-selection.pending'; E.write(temporary, selected)
    os.replace(temporary, campaign / 'regression-selection.json')


def reverify_statistics(campaign, attempt):
    """Derive a new replay receipt without changing or recounting six boots."""
    attempt.relative_to(campaign/'regression-attempts')
    original = read(attempt/'result.json')
    E.require(original['status'] == 'FAIL' and original['key'] == 'taskman-statistics' and
              original['commands'] == ['command-0.json'] and read(attempt/'command-0.json')['exit_status'] == 0,
              'only a complete statistics collection can be replayed')
    replay_family(campaign, 'taskman-statistics', attempt, result=dict(original, status='PASS', reason=None))
    proof = load_module('memory-observation-gate').run(attempt, 'completed-native-replay',
        ['python3', '-B', 'scripts/memory-current-regression.py', 'records', 'taskman-statistics',
         '--evidence', (attempt/'evidence').relative_to(ROOT).as_posix(), '--replay'])
    E.write(attempt/'replayed-result.json', {'schema':1, 'status':'PASS', 'fresh_boots':0,
        'build_input_sha256':original['build_input_sha256'], 'harness_sha256':E.identity(E.manifest(harness=True)),
        'original_sha256':E.sha(attempt/'result.json'), 'started_sha256':E.sha(attempt/'started.json'),
        'commands':{n:E.sha(attempt/n) for n in original['commands']},
        'verification':proof.relative_to(attempt).as_posix(), 'verification_sha256':E.sha(proof/'command.json')})
    replay_family(campaign, 'taskman-statistics', attempt)
    selected = read(campaign/'regression-selection.json')
    E.require('taskman-statistics' not in selected, 'statistics family already selected')
    selected['taskman-statistics'] = attempt.relative_to(campaign).as_posix()
    temporary = campaign/'regression-selection.pending'; E.write(temporary, selected)
    os.replace(temporary, campaign/'regression-selection.json')


def reject_case(name, expected, operation):
    try:
        operation()
    except Exception as error:
        E.require(expected in str(error), 'wrong rejection boundary for ' + name + ': ' + str(error))
        return {'name': name, 'synthetic': True, 'expected_boundary': expected,
                'reason': str(error), 'expected_exit': 1, 'actual_exit': 1}
    raise ValueError('negative accepted: ' + name)


def assertion_records(root, assertions, *, validated_matrix=None):
    """Use the native context matrix and strict record parser on fresh captures."""
    V = load_module('verify-assert-record-evidence')
    A = load_module('verify-assert-list-evidence')
    # Portable callers separately replay every native runtime record, with
    # omitted executable identity checked against the transport index.
    matrix = A.verify_all(assertions) if validated_matrix is None else validated_matrix
    host = V.load_json(root / 'host/result.json')
    V.require(host.get('status') == 'PASS' and host.get('profiles') == ['normal', 'ubsan', 'asan']
              and host.get('cases') == 9 and host.get('records') == 4 and host.get('record_capacity') == 96,
              'HOST_COVERAGE_INVALID')
    for profile in host['profiles']:
        directory = root / 'host' / profile
        V.require((directory / 'run-exit-code.txt').read_text().strip() == '0', 'HOST_EXIT_INVALID')
        V.require(re.search(r'^\[ASSERT_RECORD_HOST\]\[SUITE_END\] status=PASS cases=9 assertions=[1-9][0-9]* failures=0 records=4 capacity=96$',
                            (directory / 'run.log').read_text(), re.M), 'HOST_SUMMARY_INVALID')
    E.require(read(root / 'static/result.json')['status'] == 'PASS', 'assertion source invariants')
    campaign = read(assertions / 'campaign.json')
    records = []
    cases = []
    for row in campaign['planned_runs']:
        raw = assertions / 'runtime' / row['name'] / 'serial-transcript.log'
        transcript = raw.read_text()
        context = row['scenario'] == 'warn' or row['scenario'] not in A.NONFATAL
        complete = row['scenario'] in A.NONFATAL
        scenario = A.SCENARIOS[row['scenario']]
        V.validate_transcript(transcript, scenario, context, complete)
        records.append({'run': row['name'], 'serial_sha256': E.sha(raw), 'scenario': scenario,
                        'context': context, 'complete': complete})
        if not cases:
            execute = f'[ASSERT_TEST][EXECUTE] scenario={scenario}'
            mutations = [
                ('split', transcript.replace(execute, '[ASSERT_TEST][EXECUTE] scenario=[BOOT][PROGRESS]\n' + str(scenario), 1), 'EXECUTE_SCENARIO_INVALID'),
                ('interleaved', transcript.replace(execute, execute + ' [BOOT][PROGRESS] stage=x', 1), 'EXECUTE_FIELD_INVALID'),
                ('missing-field', transcript.replace(execute, '[ASSERT_TEST][EXECUTE] unrelated=1', 1), 'EXECUTE_FIELD_SET_INVALID'),
            ]
            for name, value, boundary in mutations:
                case = reject_case(name, boundary, lambda text=value: V.validate_transcript(text, scenario, context, complete))
                case.update(base_sha256=E.sha(raw), materialized_sha256=E.identity(value), recipe=name, base_run=row['name'])
                cases.append(case)
    E.require(records and len(cases) == 3, 'fresh assertion mutation coverage')
    return {'status': 'PASS', 'contract': 'current-assertion-record', 'matrix': matrix,
            'records': records, 'mutations': cases, 'historical': 'HISTORICAL_REPLAY_UNAVAILABLE'}


def statistics_records(root):
    V = load_module('verify-taskman-stats-evidence')
    result = read(root / 'result.json')
    E.require(result['historical_split_record_status'] == 'HISTORICAL_REPLAY_UNAVAILABLE', 'historical status falsely promoted')
    E.require(result['field_count'] == 52 and result['record_capacity'] == 1953 and
              result['qemu_profiles'] == list(V.QEMU_PROFILES), 'current statistics coverage')
    candidate = E.sha(root / 'candidate/kernel.elf')
    E.require(result['candidate_sha256'] == candidate, 'statistics candidate identity')
    errors = V.verify_sources(root, result['implementation_base_commit'], False) + V.verify_host(root)
    E.require(not errors, 'current statistics: ' + '; '.join(errors))
    replay = None
    if __import__('concurrency_current').enabled():
        # The captured statistics subset predates the current transport helper
        # closure. Replay the same native predicate from the bound full harness.
        native = load_module('verify-foundation-regression')
        def replay(directory, record, serial):
            errors = native.verify_transport_command(directory, record, serial)
            return subprocess.CompletedProcess([], int(bool(errors)), '\n'.join(errors))
    return statistics_runtime_records(root, candidate, transport_replay=replay)


def statistics_runtime_records(root, candidate, *, transport_replay=None):
    """Shared raw runtime and fresh-mutation replay, after source/host validation."""
    V = load_module('verify-taskman-stats-evidence')
    result = read(root / 'result.json')
    E.require(result['historical_split_record_status'] == 'HISTORICAL_REPLAY_UNAVAILABLE' and
              result['field_count'] == 52 and result['record_capacity'] == 1953 and
              result['qemu_profiles'] == list(V.QEMU_PROFILES) and result['candidate_sha256'] == candidate,
              'current statistics contract/candidate')
    for name in V.QEMU_PROFILES:
        errors = V.verify_qemu_profile(root, name, candidate, transport_replay=transport_replay)
        E.require(not errors, 'current statistics runtime: ' + '; '.join(errors))
    cases, records = [], []
    for profile in V.QEMU_PROFILES:
        raw = root / 'qemu' / profile / 'qemu/qemu-serial.log'
        lines = [line for line in raw.read_text().splitlines() if line.startswith('[TASKMANTEST][STATS] ')]
        E.require(lines, 'fresh statistics record missing')
        for line in lines: V.parse_stats_record(line)
        records.append({'profile': profile, 'records': len(lines), 'serial_sha256': E.sha(raw)})
        if not cases:
            line = lines[0]
            parts = line.split(' ')
            variants = [('split', line.replace('sessions=', 'sessions=[BOOT][PROGRESS]\n', 1)),
                        ('truncated', line[:-12]), ('missing-field', ' '.join(parts[:-1])),
                        ('malformed', line + ' unexpected=1')]
            for name, value in variants:
                try:
                    V.parse_stats_record(value)
                except V.EvidenceError as error:
                    cases.append({'name': name, 'synthetic': True, 'recipe': name, 'base_profile': profile,
                                  'base_sha256': E.identity(line), 'materialized_sha256': E.identity(value),
                                  'reason': str(error), 'expected_exit': 1, 'actual_exit': 1})
                else: raise ValueError('fresh malformed statistics accepted: ' + name)
    E.require(len(cases) == 4, 'fresh statistics mutation coverage')
    return {'status': 'PASS', 'contract': 'current-taskman-statistics', 'candidate': candidate,
            'records': records, 'mutations': cases, 'historical': 'HISTORICAL_REPLAY_UNAVAILABLE'}


def modal_current(campaign):
    """Replay the maintained ownership and outer-resource checkpoint validators."""
    selected = read(campaign / 'regression-selection.json')
    attempt = campaign / selected['formatting']
    E.require(read(attempt / 'result.json')['status'] == 'PASS', 'modal source campaign incomplete')
    root = attempt / 'evidence'
    V = load_module('verify-libc-format-evidence')
    errors = V.verify_evidence(root)
    E.require(not errors, 'current modal checkpoint: ' + '; '.join(errors))
    result = read(root / 'result.json')
    consumers = read(root / result['consumer_result'])
    expected = [f'q35-kvm-smp{smp}-run{repeat}' for smp, count in ((4, 2), (8, 3))
                for repeat in range(1, count + 1)]
    E.require(consumers['modal_heap_profiles'] == expected, 'current modal repetition contract')
    return {'status': 'PASS', 'contract': 'current-modal-ownership-and-resource-checkpoint',
            'source_family': selected['formatting'], 'family_receipt_sha256': E.sha(attempt / 'result.json'),
            'consumer_result_sha256': E.sha(root / result['consumer_result']), 'profiles': expected,
            'invariant_authority': 'docs/test-reports/TMV1-CL-13-FIX14-modal-ownership-vs-global-heap.md',
            'legacy_classification': 'NOT_REPLAYED_DEPENDENCY_UNAVAILABLE',
            'legacy_mode': 'scripts/test-cl13-modal-heap-focused.sh all',
            'legacy_capture': 'artifacts/build/cl13fix12-soak8-kvm-failed.log'}


def panic_current_inventory(names):
    """Keep every instrumented scenario from the unchanged native inventory."""
    native = load_module('verify-panic-evidence')
    expected = native.CURRENT_RUNS - {'production-simple-tcg-smp1'}
    E.require(len(names) == len(set(names)) and set(names) == expected,
              'current panic instrumented scenario inventory differs')
    return sorted(expected)


def panic_current(directory):
    """Verify native destructive scenarios and the current production policy."""
    current = __import__('concurrency_current')
    E.require(current.enabled(), 'Current panic replay requires the functional contract')
    current.scope('panic-current')
    native = load_module('verify-panic-evidence')
    targets = sorted(path.parent for path in (directory/'runtime').rglob('result.json'))
    names = panic_current_inventory([path.name for path in targets])
    for target in targets:
        errors = native.verify_run(target)
        E.require(not errors, 'native panic scenario '+target.name+': '+'; '.join(errors))
    production = load_module('verify-foundation-regression')
    errors = production.verify_production(directory/'production-command-policy/production',
                                          scope='panic-command-policy')
    E.require(not errors, 'native panic production policy: '+'; '.join(errors))
    return {'schema':1, 'status':'PASS', 'contract':'current-panic-and-production-policy',
            'instrumented_scenarios':names, 'production_scope':'panic-command-policy',
            'historical_production_trigger':'Not applicable to the current production registry; historical tree mode is unchanged.'}


def inventory():
    value = read(REQUIREMENTS)
    keys = [r['key'] for r in value['requirements']]
    E.require(len(keys) == len(set(keys)) and len(keys) == 17, 'fixed requirement inventory invalid')
    return value


def requirement_binding(key, started, result):
    """Keep a captured inventory-description correction explicit and bounded."""
    captured = result['requirement']
    current = next(r for r in inventory()['requirements'] if r['key'] == key)
    E.require(started['requirement'] == captured, 'regression captured requirement changed')
    if captured == current: return {'status': 'UNCHANGED'}
    earlier = copy.deepcopy(current)
    earlier['profiles'] = [p.replace('modal-q35-kvm-smp4:2', 'modal-q35-kvm-smp4:3') for p in earlier['profiles']]
    E.require(key == 'formatting' and captured == earlier, 'unapproved regression requirement revision')
    source = 'scripts/verify-libc-format-evidence.py'
    digest = '5d5010938475c17ecff1bfdec514b4c4a9d91eb7475227aea02e733860f588b3'
    if os.environ.get('HOBBYOS_VALIDATION_CONTRACT') in ('owned-device-mapping','verified-ram-direct-map','low-address-isolation','kernel-image-protection','guarded-kernel-stacks'):
        import device_current
        contract = device_current.contract()
        if os.environ.get('HOBBYOS_VALIDATION_CONTRACT') in ('verified-ram-direct-map','low-address-isolation','kernel-image-protection','guarded-kernel-stacks'):
            prior = read(ROOT / 'scripts/device-mapping-scope.json')['promoted_sources'][source]
            E.require(prior['baseline_sha256'] == digest, 'formatting historical baseline changed')
            digest = prior['candidate_sha256']
        if os.environ.get('HOBBYOS_VALIDATION_CONTRACT') in ('low-address-isolation','kernel-image-protection','guarded-kernel-stacks'):
            prior = read(ROOT / 'scripts/direct-map-scope.json')['promoted_sources'][source]
            E.require(prior['baseline_sha256'] == digest, 'formatting RAM predecessor changed')
            digest = prior['candidate_sha256']
        if os.environ.get('HOBBYOS_VALIDATION_CONTRACT') in ('kernel-image-protection','guarded-kernel-stacks'):
            prior=read(ROOT/'scripts/low-address-scope.json')['promoted_sources'][source]
            E.require(prior['baseline_sha256']==digest,'formatting no-low predecessor changed')
            digest=prior['candidate_sha256']
        if os.environ.get('HOBBYOS_VALIDATION_CONTRACT')=='guarded-kernel-stacks':
            anchor=read(ROOT/'scripts/kernel-image-scope.json')['promoted_sources'][source]
            E.require(anchor['baseline_sha256']==digest,'formatting image predecessor changed')
            digest=anchor['candidate_sha256']
            anchor=contract['promoted_sources'][source]
            E.require(anchor['baseline_sha256']==digest,
                'formatting stack successor predecessor changed')
            digest=anchor['candidate_sha256']
        else:
            anchor = contract['promoted_sources'][source]
            E.require(anchor['baseline_sha256'] == digest, 'formatting successor baseline changed')
            digest = anchor['candidate_sha256']
    E.require(E.sha(ROOT / source) == digest, 'maintained formatting contract changed')
    return {'status': 'CORRECTED_DESCRIPTION', 'captured_requirement': captured,
            'current_requirement': current, 'invariant_source': source, 'invariant_sha256': digest,
            'reason': 'The unchanged native all-mode requires two SMP4 and three SMP8 modal consumer runs; the initial inventory description misstated the SMP4 count.'}


def ledger_policy(ledger, candidate_source):
    """Policy-only entry point; raw verification is mandatory in verify_ledger."""
    fixed = inventory()
    E.require(ledger.get('schema') == 1 and ledger.get('inventory_sha256') == E.sha(REQUIREMENTS), 'regression inventory identity')
    rows = ledger.get('rows', [])
    keys = [r.get('key') for r in rows]
    E.require(len(keys) == len(set(keys)), 'duplicate regression requirement')
    E.require(set(keys) == {r['key'] for r in fixed['requirements']}, 'incomplete regression inventory')
    by_key = {r['key']: r for r in rows}
    for requirement in fixed['requirements']:
        row = by_key[requirement['key']]
        E.require(row['requirement'] == requirement, 'wrong regression mode/profile/evidence contract')
        E.require(row['status'] == 'PASS' and row['exit_status'] == 0, 'nonzero/unavailable regression result')
        if row['build_input_sha256'] != candidate_source:
            current=__import__('concurrency_current')
            E.require(current.enabled() and candidate_source==E.identity(E.manifest()) and
                      ledger.get('source_continuity_sha256')==E.sha(ROOT/'scripts/concurrency-source-continuity.json') and
                      current.compatible_nonmeasurement_source(row['build_input_sha256']), 'stale regression candidate inputs')
        E.require(row.get('raw') and row.get('commands') and row.get('replay'), 'missing raw regression proof')
    E.require(ledger.get('historical_unavailable') == fixed['historical_unavailable'], 'historical authority mapping changed')


def verify_native_command_identity(record, argv, environment):
    """Compare exact options while permitting relocation of the verified root."""
    expected_argv = argv
    expected_environment = environment
    if __import__('concurrency_current').enabled():
        captured = record.get('environment',{}).get('PYTHONPATH')
        E.require(isinstance(captured,str) and ':' not in captured and '\0' not in captured,
                  'Native replay requires one captured scripts path')
        origin = Path(captured).parent
        E.require(origin.is_absolute() and '..' not in origin.parts and
                  captured==str(origin/'scripts') and environment.get('PYTHONPATH')==str(ROOT/'scripts'),
                  'Native replay source root is not bound to its scripts directory')
        prefix = str(ROOT)+'/'
        def original_path(value):
            return str(origin)+'/'+value[len(prefix):] if value.startswith(prefix) else value
        expected_argv = [original_path(value) for value in argv]
        expected_environment = {key:original_path(value) for key,value in environment.items()}
    E.require(record['argv']==expected_argv and record['environment']==expected_environment,
              'regression command/options differ from the captured source root')


def verify_ledger(root, source, *, ledger=None):
    if ledger is None: ledger = read(root / 'regression-ledger.json')
    ledger_policy(ledger, source)
    E.require(ledger['replay_harness_sha256'] == E.identity(E.manifest(harness=True)), 'regression replay verifier version changed')
    for row in ledger['rows']:
        attempt = root / row['attempt']
        E.safe(row['attempt'])
        listed = [item['path'] for item in row['raw']]
        E.require(len(listed) == len(set(listed)), 'duplicate raw regression output')
        actual = {p.relative_to(root).as_posix() for p in attempt.rglob('*') if p.is_file()}
        E.require(set(listed) == actual, 'missing or unlisted raw regression output')
        for item in row['raw']:
            E.safe(item['path']); path = root / item['path']
            E.require(path.resolve().is_relative_to(attempt.resolve()) and path.is_file() and not path.is_symlink(), 'missing raw regression output')
            E.require(path.stat().st_size == item['size'] and E.sha(path) == item['sha256'], 'changed raw regression output')
        result = family_result(attempt)
        E.require(row.get('report_dependency') == result.get('report_dependency'),
                  'regression collection/replay disposition differs')
        E.require(row['requirement_binding'] == requirement_binding(row['key'], read(attempt / 'started.json'), result),
                  'regression requirement authority receipt differs')
        E.require(row['commands'] == [str(Path(row['attempt']) / p) for p in result['commands']], 'regression command inventory differs')
        expected_commands = family_commands(row['key'], attempt / 'evidence', root)
        E.require(len(expected_commands) == len(row['commands']), 'regression command count differs')
        for item, (argv, environment) in zip(row['commands'], expected_commands):
            receipt = read(root / item)
            E.require(verified_collection_exit(receipt, result) and receipt['build_input_sha256'] == row['build_input_sha256'], 'failed/stale regression command receipt')
            verify_native_command_identity(receipt,argv,environment)
            E.require(receipt['started_ns'] < receipt['finished_ns'], 'regression command chronology differs')
            E.require(E.sha((root / item).with_suffix('.stdout.log')) == receipt['stdout_sha256'], 'regression command raw output differs')
        E.require(row['replay'] == {'family': row['key'], 'attempt': row['attempt']}, 'regression replay contract differs')
        replay_family(root, row['key'], attempt)
    return {'status': 'PASS', 'requirements': len(ledger['rows']), 'historical': ledger['historical_unavailable']}


NATIVE = {
    'build-profile': ('BUILD_PROFILE_EVIDENCE_DIR', 'verify-build-profile.py'),
    'architecture': ('ARCH_EVIDENCE_DIR', 'verify-arch-contract.py'),
    'assertion-context': ('ASSERT_EVIDENCE_DIR', 'verify-assert-list-evidence.py'),
    'assertion-record': ('ASSERT_RECORD_EVIDENCE_DIR', None),
    'taskman-statistics': ('STATS_EVIDENCE_DIR', None),
    'section-layout': ('SECTION_EVIDENCE_DIR', None),
    'formatting': ('FORMAT_EVIDENCE_DIR', 'verify-libc-format-evidence.py'),
    'panic': ('PANIC_EVIDENCE_DIR', 'verify-panic-evidence.py'),
    'foundation': ('FOUNDATION_EVIDENCE_DIR', 'verify-foundation-regression.py'),
    'interrupts': ('HOBBYOS_TEST_ARTIFACT', 'verify-interrupt-bringup.py'),
    'clockevent': ('HOBBYOS_TIMER_ARTIFACT', 'verify-timer-clockevent.py'),
    'lock-progress': ('LOCK_PROGRESS_EVIDENCE_DIR', 'verify-lock-progress.py'),
    'allocator': ('ALLOC_HARDENING_EVIDENCE_DIR', 'verify-alloc-hardening.py'),
    'modal-heap': ('MODAL_HEAP_EVIDENCE_DIR', None),
    'taskman-visual': ('TASKMAN_VISUAL_EVIDENCE_DIR', 'verify-taskman-visual-evidence.py'),
}
STACK_RUNTIME_FAMILIES={'build-profile','architecture','assertion-context','taskman-statistics',
    'formatting','panic','foundation','interrupts','clockevent','lock-progress','allocator','taskman-visual'}


def replay_family(campaign, key, attempt, result=None):
    result = family_result(attempt) if result is None else result
    requirement_binding(key, read(attempt / 'started.json'), result)
    E.require(result['status'] == 'PASS' and result['key'] == key, 'uncompleted regression family')
    E.require(__import__('concurrency_current').compatible_nonmeasurement_source(result['build_input_sha256']), 'regression source changed')
    directory = attempt / 'evidence'
    env = dict(os.environ, PYTHONDONTWRITEBYTECODE='1', HOBBYOS_EXPECTED_BRANCH=__import__('concurrency_current').expected_branch())
    commands = []
    if key == 'panic' and (directory / 'production-completion.json').is_file():
        verify_panic_production_completion(directory, campaign)
    if key == 'architecture' and (directory / 'reuse.json').is_file():
        verify_architecture_reuse(directory, campaign)
    if key == 'formatting' and (directory / 'reuse.json').is_file():
        if read(directory/'reuse.json')['source'].get('rejection') == 'typed-snapshot-diagnostic-boundary':
            verify_snapshot_formatting_reuse(directory, campaign)
    if key in ('build-profile', 'architecture', 'assertion-context', 'formatting', 'lock-progress', 'allocator'):
        commands = [['python3', 'scripts/' + NATIVE[key][1], 'all', str(directory)]]
    elif key == 'panic':
        commands = [['python3', 'scripts/verify-panic-evidence.py', 'tree', str(directory / 'runtime')]]
        if __import__('concurrency_current').enabled():
            commands = [['python3', '-B', 'scripts/memory-current-regression.py', 'panic-current',
                         '--evidence', str(directory)]]
    elif key == 'assertion-record':
        selected = read(campaign / 'regression-selection.json')
        actual = assertion_records(directory, campaign / selected['assertion-context'] / 'evidence')
        E.require(read(directory / 'current-result.json') == actual, 'current assertion replay differs')
    elif key == 'taskman-statistics':
        E.require(read(directory / 'current-result.json') == statistics_records(directory), 'current statistics replay differs')
    elif key == 'section-layout':
        commands = [['python3', 'scripts/memory-current-layout.py', 'verify', '--evidence', str(directory)]]
    elif key == 'taskman-visual':
        commands = [['python3', 'scripts/verify-taskman-visual-evidence.py', 'current', '--evidence', str(directory),
                     '--candidate', str(candidates.resolve(campaign / 'candidates/selftest')), '--replay']]
    elif key in ('interrupts', 'clockevent'):
        env[NATIVE[key][0]] = str(directory)
        commands = [['python3', 'scripts/' + NATIVE[key][1], 'verify', 'current' if key == 'interrupts' else 'matrix']]
    elif key == 'foundation':
        if (directory / 'reuse.json').is_file():
            verify_foundation_reuse(directory, campaign)
        commands = [['python3', 'scripts/verify-foundation-regression.py', 'all', str(directory)],
                    ['python3', 'scripts/verify-foundation-regression.py', 'production', str(directory / 'production-contract/production')],
                    ['python3', 'scripts/verify-foundation-regression.py', 'diagnostic-negative', str(directory / 'negative-contract/diagnostic-negative')]]
    elif key == 'modal-heap':
        E.require(read(directory / 'current-result.json') == modal_current(campaign), 'current modal replay differs')
    elif key == 'production-policy':
        policy = (attempt / 'command-1.stdout.log').read_text()
        E.require('[BOOT][PRODUCTION_TEST_POLICY] PASS' in policy and ' FAIL' not in policy, 'production policy raw failure')
        production_policy(directory, campaign, replay=True)
    elif key == 'canonical-builds':
        canonical_builds(campaign)
    else: raise ValueError('unknown regression replay family')
    for argv in commands:
        subprocess.run(argv, cwd=ROOT, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=True)
    if os.environ.get('HOBBYOS_VALIDATION_CONTRACT')=='guarded-kernel-stacks':
        import stack_native_audit
        actual=stack_native_audit.verify_family(directory,required=key in STACK_RUNTIME_FAMILIES)
        E.require(result.get('stack_services')==actual,'native stack audit terminal launch inventory differs')


def verify_ledger_revision(previous, current):
    """Only the replay harness may change when reusing completed raw results."""
    old = dict(previous); new = dict(current)
    old_harness = old.pop('replay_harness_sha256', None)
    new_harness = new.pop('replay_harness_sha256', None)
    E.require(old == new, 'ledger revision changed existing evidence or requirements')
    E.require(all(isinstance(value, str) and len(value) == 64 and
                  all(c in '0123456789abcdef' for c in value) for value in (old_harness, new_harness)) and
              old_harness != new_harness, 'ledger revision requires distinct valid harness identities')


def finalize(campaign):
    selected = read(campaign / 'regression-selection.json')
    required = inventory()
    E.require(set(selected) == {r['key'] for r in required['requirements']}, 'incomplete selected regression families')
    rows = []
    source = E.identity(E.manifest())
    for requirement in required['requirements']:
        key = requirement['key']; relative = selected[key]; E.safe(relative)
        attempt = campaign / relative
        replay_family(campaign, key, attempt)
        result = family_result(attempt)
        commands = []
        for name in result['commands']:
            record = read(attempt / name)
            E.require(verified_collection_exit(record, result), 'failed command cannot close family')
            commands.append((attempt / name).relative_to(campaign).as_posix())
        raw = []
        for p in sorted(attempt.rglob('*')):
            if not p.is_file(): continue
            E.require(not p.is_symlink(), 'regression raw symlink')
            raw.append({'path': p.relative_to(campaign).as_posix(), 'size': p.stat().st_size, 'sha256': E.sha(p)})
        rows.append({'key': key, 'requirement': requirement, 'attempt': relative,
                     'requirement_binding': requirement_binding(key, read(attempt / 'started.json'), result),
                     'status': 'PASS', 'exit_status': 0, 'build_input_sha256': result['build_input_sha256'],
                     'raw': raw, 'commands': commands, 'replay': {'family': key, 'attempt': relative},
                     **({'report_dependency': result['report_dependency']} if 'report_dependency' in result else {})})
    ledger = {'schema': 1, 'inventory_sha256': E.sha(REQUIREMENTS), 'rows': rows,
              'replay_harness_sha256': E.identity(E.manifest(harness=True)),
              'historical_unavailable': required['historical_unavailable']}
    if (__import__('concurrency_current').enabled() and
            any(row['build_input_sha256'] != source for row in rows)):
        __import__('concurrency_current').source_continuity()
        ledger['source_continuity_sha256']=E.sha(ROOT/'scripts/concurrency-source-continuity.json')
    ledger_policy(ledger, source)
    verified = verify_ledger(campaign, source, ledger=ledger)
    path = campaign / 'regression-ledger.json'
    if path.exists():
        previous_bytes = path.read_bytes()
        previous = json.loads(previous_bytes)
        if previous != ledger:
            E.require(not (campaign / 'acceptance.json').exists() and
                      not (campaign / 'control-acceptance.json').exists(),
                      'accepted campaign requires a new verification campaign')
            verify_ledger_revision(previous, ledger)
            stamp = datetime.datetime.now(datetime.timezone.utc).strftime('%Y%m%dT%H%M%S.%fZ')
            revision = campaign / 'attempts' / (stamp + '-ledger-reverification')
            revision.mkdir(parents=True, exist_ok=False)
            (revision / 'previous-ledger.json').write_bytes(previous_bytes)
            E.write(revision / 'replayed-ledger.json', ledger)
            E.write(revision / 'replay.json', {
                'schema': 1, 'kind': 'native-ledger-reverification', 'status': verified['status'],
                'previous_sha256': E.sha(revision / 'previous-ledger.json'),
                'replayed_sha256': E.sha(revision / 'replayed-ledger.json'),
                'previous_harness_sha256': previous['replay_harness_sha256'],
                'harness_sha256': ledger['replay_harness_sha256'],
                'build_input_sha256': source, 'existing_raw_rows': 'UNCHANGED'})
            temporary = path.with_suffix('.pending')
            E.require(not temporary.exists() and path.read_bytes() == previous_bytes,
                      'ledger publication changed during replay')
            temporary.write_bytes(E.canonical(ledger)); os.replace(temporary, path)
    else:
        E.write(path, ledger)
    return verified


def family_commands(key, directory, campaign):
    requirement = next(r for r in inventory()['requirements'] if r['key'] == key)
    env = {'JOBS': '4', 'PYTHONDONTWRITEBYTECODE': '1', 'HOBBYOS_EXPECTED_BRANCH': __import__('concurrency_current').expected_branch()}
    if __import__('concurrency_current').enabled():
        env['PYTHONPATH'] = str(ROOT/'scripts')
        for key_name in ('ARCH_BASE_COMMIT','ASSERT_BASE_COMMIT','ASSERT_RECORD_BASE_COMMIT','STATS_BASE_COMMIT'):
            env[key_name] = __import__('concurrency_current').BASE
    if os.environ.get('HOBBYOS_VALIDATION_CONTRACT') in ('cpu-control-state', 'tlb-coherency', 'physical-translation', 'owned-device-mapping','verified-ram-direct-map','low-address-isolation','kernel-image-protection','guarded-kernel-stacks'):
        env['HOBBYOS_VALIDATION_CONTRACT'] = os.environ['HOBBYOS_VALIDATION_CONTRACT']
    if os.environ.get('HOBBYOS_VALIDATION_CONTRACT')=='guarded-kernel-stacks':
        env['HOBBYOS_STACK_NATIVE_AUDIT']=str(directory/'service-audits')
    if key in NATIVE: env[NATIVE[key][0]] = str(directory)
    if key == 'lock-progress' and (campaign/'lock-progress-host-reference').is_dir():
        E.require(__import__('tsc_current').enabled(), 'Lock host reuse requires the current native-clock contract')
        env['LOCK_PROGRESS_HOST_REFERENCE'] = str(campaign/'lock-progress-host-reference')
    if key == 'architecture' and (campaign / 'architecture-reuse.json').is_file():
        architecture_reuse_origin(campaign)
        return [(['python3', '-B', 'scripts/memory-current-regression.py', 'resume-architecture',
                  '--evidence', str(directory), '--campaign', str(campaign)], env)]
    if key == 'formatting' and (campaign / 'formatting-reuse.json').is_file():
        reuse = read(campaign / 'formatting-reuse.json')
        E.safe(reuse['attempt'])
        E.require(reuse['schema'] == 1 and reuse['build_input_sha256'] == E.identity(E.manifest()) and
                  reuse['attempt'].startswith('regression-attempts/'), 'formatting reuse source/attempt')
        return [(['python3', '-B', 'scripts/memory-current-regression.py', 'resume-formatting',
                  '--evidence', str(directory), '--campaign', str(campaign)], env)]
    if key == 'panic' and (campaign / 'panic-production-completion.json').is_file():
        panic_production_origin(campaign)
        return [(['python3', '-B', 'scripts/memory-current-regression.py', 'resume-panic-production',
                  '--evidence', str(directory), '--campaign', str(campaign)], env)]
    if key == 'panic' and (campaign/'panic-reuse.json').is_file():
        reuse = read(campaign/'panic-reuse.json')
        E.safe(reuse['attempt'])
        E.require(reuse['schema']==1 and reuse['build_input_sha256']==E.identity(E.manifest()) and
                  reuse['attempt'].startswith('regression-attempts/'), 'panic reuse source/attempt')
        return [(['python3', '-B', 'scripts/memory-current-regression.py', 'resume-panic',
                  '--evidence', str(directory), '--campaign', str(campaign)], env)]
    candidate = candidates.resolve(campaign / 'candidates/selftest')
    if key == 'canonical-builds':
        return [(['python3', 'scripts/memory-current-regression.py', 'canonical', '--evidence', str(campaign)], env)]
    if key == 'assertion-record':
        selected = read(campaign / 'regression-selection.json')
        env['MEMORY_ASSERTION_EVIDENCE'] = str(campaign / selected['assertion-context'] / 'evidence')
    if key == 'taskman-visual': env['MEMORY_CURRENT_CANDIDATE'] = str(candidate)
    if key == 'modal-heap': env['MEMORY_CURRENT_CAMPAIGN'] = str(campaign)
    if key in ('interrupts', 'clockevent'):
        # Unix socket paths have a small fixed limit independent of the evidence
        # path length. Each immutable attempt gets its own compact runtime.
        env['HOBBYOS_TEST_RUNTIME' if key == 'interrupts' else 'HOBBYOS_TIMER_RUNTIME'] = '/tmp/memory-' + directory.parent.name
    if key == 'foundation':
        if (campaign / 'foundation-reuse.json').is_file():
            return [(['python3', '-B', 'scripts/memory-current-regression.py', 'resume-foundation',
                      '--evidence', str(directory), '--campaign', str(campaign)], env)]
        return [([requirement['family'], 'existing-all', str(candidate), 'memory-diagnostic-current'], env),
                ([requirement['family'], 'production'], dict(env, FOUNDATION_EVIDENCE_DIR=str(directory / 'production-contract'))),
                ([requirement['family'], 'diagnostic-negative'], dict(env, FOUNDATION_EVIDENCE_DIR=str(directory / 'negative-contract')))]
    if key == 'section-layout':
        env['SECTION_CANDIDATE_MANIFEST'] = str(campaign / 'layout-roles.json')
    if key == 'production-policy':
        return [(['make', 'production-image', 'JOBS=4'], env), ([requirement['family']], env),
                (['python3', 'scripts/memory-current-regression.py', 'policy', '--evidence', str(directory), '--campaign', str(campaign)], env)]
    E.require(key in NATIVE, 'family requires explicit adapter: ' + key)
    return [([requirement['family'], requirement['mode']], env)]


def canonical_builds(campaign):
    G = load_module('memory-observation-gate')
    E.require(read(campaign / 'build.json')['status'] == 'PASS', 'canonical build collection incomplete')
    for profile in ('debug', 'selftest', 'production'): G.verify_local_candidate(campaign / 'candidates' / profile)
    found = set()
    for base in (campaign / 'attempts', campaign / 'reused-build-commands'):
        for path in base.glob('*/command.json'):
            name = path.parent.name.split('Z-', 1)[-1]
            if name not in ('deps-check', 'debug-stack', 'production-stack', 'selftest-stack'): continue
            record = read(path)
            E.require(record['exit_status'] == 0, 'canonical prerequisite or stack check failed')
            if name.endswith('-stack'): E.require('stack-check: PASS' in path.with_name('stdout.log').read_text(), 'stack output missing')
            found.add(name)
    E.require(found == {'deps-check', 'debug-stack', 'production-stack', 'selftest-stack'}, 'canonical prerequisite/stack inventory incomplete')
    return {'status': 'PASS', 'build_input_sha256': E.identity(E.manifest()), 'checks': sorted(found)}


def foundation_socket_preflight(profile, collector_output, command_output):
    """Authenticate a launcher refusal before QEMU opens its own streams."""
    name = 'timer-ref-no-release-kvm-smp4'
    runtime_path = (profile/'runtime-path.txt').read_text()
    runtime = Path(runtime_path.rstrip('\n'))
    recorded_profile = (profile/'profile.env').read_text().splitlines()
    E.require(runtime.is_absolute() and runtime_path == str(runtime) + '\n' and
              re.fullmatch(r'hobbyos-foundation-timer-ref-no-release-kvm-smp4\.[A-Za-z0-9]{6}', runtime.name) and
              'vm_id='+runtime.name in recorded_profile and 'name='+name in recorded_profile,
              'foundation preflight runtime identity')
    path_length = len(os.fsencode(runtime/'hmp.sock'))
    required = dict(bytes=path_length, maximum=107, reason='AF_UNIX_PATH_CAPACITY', role='hmp')
    marker = '[QEMU][SOCKET_PATH] ' + json.dumps(required, sort_keys=True)
    ending = [marker, 'foundation-regression: VM start failed profile='+name]
    E.require(path_length > 107 and all(text.splitlines()[-2:] == ending and text.splitlines().count(marker)==1
              for text in (collector_output,command_output)), 'foundation preflight socket refusal')
    E.require((profile/'start.log').read_bytes()==b'' and (profile/'commands.jsonl').read_bytes()==b'' and
              {p.name for p in (profile/'qemu').iterdir()}=={'qemu-with-gdb'} and
              not any((profile/n).exists() for n in ('runtime-ready.json','result.json','qemu.pid')),
              'foundation preflight contains guest execution')


def foundation_reuse_origin(campaign):
    """Accept only an identified preboot socket failure after two completed stages."""
    reuse = read(campaign / 'foundation-reuse.json')
    E.safe(reuse['attempt']); origin = campaign / reuse['attempt']
    original = read(origin / 'result.json'); source = E.identity(E.manifest())
    E.require(reuse['schema'] == 1 and reuse['attempt'].startswith('regression-attempts/') and
              reuse['build_input_sha256'] == source == original['build_input_sha256'] and
              reuse['failed_receipt_sha256'] == E.sha(origin / 'result.json') and
              reuse['started_sha256'] == E.sha(origin / 'started.json') and
              read(origin / 'started.json')['build_input_sha256'] == source and
              original['key'] == 'foundation' and original['status'] == 'FAIL' and
              original['commands'] == ['command-0.json', 'command-1.json', 'command-2.json'],
              'foundation reuse original/source binding')
    candidate = candidates.resolve(campaign / 'candidates/selftest')
    expected = [['scripts/test-foundation-regression.sh', 'existing-all', str(candidate), 'memory-diagnostic-current'],
                ['scripts/test-foundation-regression.sh', 'production'],
                ['scripts/test-foundation-regression.sh', 'diagnostic-negative']]
    for index, (name, argv) in enumerate(zip(original['commands'], expected)):
        command = read(origin / name)
        E.require(command['exit_status'] == (1 if index == 2 else 0) and
                  command['build_input_sha256'] == source and command['started_ns'] < command['finished_ns'] and
                  E.sha(origin / name) == reuse['commands'][name] and
                  E.sha((origin / name).with_suffix('.stdout.log')) == command['stdout_sha256'],
                  'foundation reuse original command binding')
        # The captured root may be relocated; every option and environment value is retained.
        verify_native_command_identity(command, argv, dict(command['environment'], PYTHONPATH=str(ROOT/'scripts'),
            FOUNDATION_EVIDENCE_DIR=str(origin/'evidence'/('', 'production-contract', 'negative-contract')[index]),
            HOBBYOS_STACK_NATIVE_AUDIT=str(origin/'evidence/service-audits')))
    profile = origin / 'evidence/negative-contract/diagnostic-negative/profiles/timer-ref-no-release-kvm-smp4'
    if (profile/'qemu/qemu-trace.log').is_file():
        trace = (profile / 'qemu/qemu-trace.log').read_text()
        E.require(re.fullmatch(r"qemu-system-x86_64: -monitor unix:(.+),server=on,wait=off: UNIX socket path '\1' is too long\nPath must be less than 108 bytes\n", trace) and
                  len(re.search(r'-monitor unix:(.+),server=', trace)[1].encode()) >= 108,
                  'foundation reuse is not a preboot socket-length failure')
        E.require(all((profile / name).is_file() and not (profile / name).read_bytes() for name in
                      ('commands.jsonl', 'qemu/qemu-serial.log', 'qemu/qemu-debugcon.log')) and
                  not (profile / 'result.json').exists(),
                  'foundation reuse failed launch contains guest execution')
    else:
        foundation_socket_preflight(profile,(origin/'evidence/negative-contract/foundation-regression.log').read_text(),
                                    (origin/'command-2.stdout.log').read_text())
    E.require(not list((origin/'evidence/negative-contract').rglob('guarded-native-service.json')),
              'foundation reuse failed launch contains guest execution')
    return origin, reuse


def verify_foundation_reuse(directory, campaign):
    origin, reuse = foundation_reuse_origin(campaign)
    proof = read(directory / 'reuse.json')
    E.require(proof['schema'] == 1 and proof['status'] == 'PASS' and proof['source'] == reuse and
              proof['fresh_boots'] == 1, 'foundation reuse completion identity')
    actual = {p.relative_to(origin/'evidence').as_posix() for p in (origin/'evidence').rglob('*')
              if p.is_file() and p.relative_to(origin/'evidence').parts[0] != 'negative-contract'}
    E.require(set(proof['raw_files']) == actual, 'foundation reuse completed input coverage')
    for name, digest in proof['raw_files'].items():
        E.safe(name); old = origin/'evidence'/name; new = directory/name
        E.require(not old.is_symlink() and not new.is_symlink() and E.sha(old) == digest,
                  'foundation reuse original input changed')
        if name == 'service-audits/launches.jsonl':
            E.require(new.read_bytes().startswith(old.read_bytes()) and
                      len(new.read_text().splitlines()) == len(old.read_text().splitlines()) + 1,
                      'foundation reuse launch prefix or completion count changed')
        else:
            E.require(E.sha(new) == digest, 'foundation reuse copied input changed')
    command = read(directory/'completion-command.json')
    E.require(command['argv'] == ['scripts/test-foundation-regression.sh', 'diagnostic-negative'] and
              command['exit_status'] == 0 and command['build_input_sha256'] == reuse['build_input_sha256'] and
              command['started_ns'] > read(origin/'result.json')['finished_ns'] and
              command['finished_ns'] > command['started_ns'] and
              E.sha(directory/'completion.stdout.log') == command['stdout_sha256'],
              'foundation reuse missing negative completion')


def resume_foundation(directory, campaign):
    """Reuse completed foundation stages and collect only the missing negative."""
    import validation_resources
    origin, reuse = foundation_reuse_origin(campaign)
    for mode, location in [('all', origin/'evidence'), ('production', origin/'evidence/production-contract/production')]:
        subprocess.run(['python3', '-B', 'scripts/verify-foundation-regression.py', mode, str(location)],
                       cwd=ROOT, check=True)
    E.require(not directory.exists(), 'foundation successor output exists')
    rows = {}
    for path in sorted((origin/'evidence').rglob('*')):
        relative = path.relative_to(origin/'evidence')
        if relative.parts[0] == 'negative-contract': continue
        E.require(not path.is_symlink(), 'foundation reuse symlink')
        if path.is_dir(): continue
        E.require(path.is_file(), 'foundation reuse nonregular input')
        target = directory/relative; target.parent.mkdir(parents=True, exist_ok=True)
        validation_resources.sparse_copy(path, target); rows[relative.as_posix()] = E.sha(path)
    argv = ['scripts/test-foundation-regression.sh', 'diagnostic-negative']
    env = dict(os.environ, FOUNDATION_EVIDENCE_DIR=str(directory/'negative-contract'))
    record = {'argv': argv, 'build_input_sha256': reuse['build_input_sha256'], 'started_ns': time.monotonic_ns()}
    with (directory/'completion.stdout.log').open('xb') as output:
        completed = subprocess.run(argv, cwd=ROOT, env=env, stdout=output, stderr=subprocess.STDOUT)
    record.update(exit_status=completed.returncode, finished_ns=time.monotonic_ns(),
                  stdout_sha256=E.sha(directory/'completion.stdout.log'))
    E.write(directory/'completion-command.json', record)
    E.require(completed.returncode == 0, 'foundation missing negative collection failed')
    E.write(directory/'reuse.json', {'schema': 1, 'status': 'PASS', 'source': reuse,
            'raw_files': rows, 'fresh_boots': 1})
    verify_foundation_reuse(directory, campaign)
    print(json.dumps({'status': 'PASS', 'fresh_boots': 1, 'reused_raw_files': len(rows)}))


ARCHITECTURE_SOURCE_COMPLETION = (
    'kernel/src/drivers/usb/xhci/xhci_dma.h', 'scripts/xhci-dma-codegen.py')


def architecture_reuse_origin(campaign):
    reuse = read(campaign / 'architecture-reuse.json')
    E.safe(reuse['attempt'])
    origin = campaign / reuse['attempt']
    source = E.identity(E.manifest())
    started = read(origin / 'started.json')
    original = read(origin / 'result.json')
    E.require(reuse['schema'] == 1 and reuse['attempt'].startswith('regression-attempts/') and
              reuse['build_input_sha256'] == source == started['build_input_sha256'] and
              original['build_input_sha256'] == source and original['status'] == 'FAIL' and
              original['key'] == 'architecture' and original['commands'] == ['command-0.json'],
              'architecture completion original/source binding')
    E.require(set(reuse['original_files']) == {
        'started.json', 'result.json', 'command-0.json', 'command-0.stdout.log'},
        'architecture completion original receipt set')
    for name, digest in reuse['original_files'].items():
        E.require(E.sha(origin / name) == digest, 'architecture completion original receipt changed')
    command = read(origin / 'command-0.json')
    output = (origin / 'command-0.stdout.log').read_text()
    E.require(command['argv'] == ['scripts/test-arch-contract.sh', 'all'] and
              command['exit_status'] == 1 and command['stdout_sha256'] == E.sha(origin / 'command-0.stdout.log') and
              output.endswith('FILE_MISSING: kernel/src/drivers/usb/xhci/xhci_dma.h\n'),
              'architecture completion is not the named dependency rejection')
    inputs = {row['path']: row for row in started['build_inputs']['files'] + started['harness']['files']}
    for name in ARCHITECTURE_SOURCE_COMPLETION:
        E.require(name in inputs and E.sha(ROOT / name) == inputs[name]['sha256'] and
                  not (origin / 'evidence/source' / name).exists(),
                  'architecture completion missing-input identity')
    return origin, reuse, inputs


def verify_architecture_reuse(directory, campaign):
    origin, reuse, inputs = architecture_reuse_origin(campaign)
    original = origin / 'evidence'
    proof = read(directory / 'reuse.json')
    E.require(proof['schema'] == 1 and proof['status'] == 'INPUTS_COMPLETED' and
              proof['source'] == reuse and proof['fresh_boots'] == 0,
              'architecture completion proof identity')
    actual = {p.relative_to(original).as_posix() for p in original.rglob('*') if p.is_file()}
    E.require(set(proof['raw_files']) == actual, 'architecture completion raw input coverage')
    for name, digest in proof['raw_files'].items():
        E.safe(name)
        old = original / name
        E.require(not old.is_symlink() and E.sha(old) == digest,
                  'architecture completion original input changed')
        new = directory / name
        if name == 'source/manifest.json':
            new = directory / 'source/manifest-original.json'
        E.require(new.is_file() and not new.is_symlink() and E.sha(new) == digest,
                  'architecture completion copied input changed')
    manifest = read(original / 'source/manifest.json')
    added = []
    for name in ARCHITECTURE_SOURCE_COMPLETION:
        path = directory / 'source' / name
        E.require(path.is_file() and not path.is_symlink() and
                  E.sha(path) == inputs[name]['sha256'] and
                  path.stat().st_size == inputs[name]['size'],
                  'architecture completion dependency bytes changed')
        added.append({'path': 'source/' + name, 'bytes': path.stat().st_size,
                      'sha256': E.sha(path)})
    E.require(not {row['path'] for row in added} & {row['path'] for row in manifest['files']},
              'architecture completion dependency already listed')
    manifest['files'].extend(added)
    E.require(read(directory / 'source/manifest.json') == manifest,
              'architecture completion manifest changed original entries')
    return {'fresh_boots': 0, 'preserved_raw_files': len(actual),
            'completed_inputs': list(ARCHITECTURE_SOURCE_COMPLETION)}


def resume_architecture(directory, campaign):
    """Complete two exported dependencies, preserving every original raw capture."""
    import validation_resources
    origin, reuse, inputs = architecture_reuse_origin(campaign)
    E.require(not directory.exists(), 'architecture completion destination exists')
    original = origin / 'evidence'
    rows = {}
    for path in sorted(original.rglob('*')):
        E.require(not path.is_symlink(), 'architecture completion symlink')
        if path.is_dir(): continue
        E.require(path.is_file(), 'architecture completion nonregular input')
        relative = path.relative_to(original)
        destination = directory / relative
        destination.parent.mkdir(parents=True, exist_ok=True)
        validation_resources.sparse_copy(path, destination)
        rows[relative.as_posix()] = E.sha(path)
    manifest_path = directory / 'source/manifest.json'
    shutil.copyfile(manifest_path, directory / 'source/manifest-original.json')
    manifest = read(manifest_path)
    for name in ARCHITECTURE_SOURCE_COMPLETION:
        destination = directory / 'source' / name
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(ROOT / name, destination)
        manifest['files'].append({'path': 'source/' + name, 'bytes': destination.stat().st_size,
                                  'sha256': E.sha(destination)})
    manifest_path.write_bytes(E.canonical(manifest))
    E.write(directory / 'reuse.json', {'schema': 1, 'status': 'INPUTS_COMPLETED',
            'source': reuse, 'raw_files': rows, 'fresh_boots': 0})
    verify_architecture_reuse(directory, campaign)
    for mode, extra in [('all', [str(directory)]), ('fixtures',
            ['--output-dir', str(directory / 'oracle-fixtures'), '--source-evidence', str(directory)])]:
        argv = ['python3', '-B', 'scripts/verify-arch-contract.py', mode, *extra]
        record = {'argv': argv, 'started_ns': time.monotonic_ns()}
        log = directory / ('source-completion-' + mode + '.log')
        with log.open('xb') as stream:
            result = subprocess.run(argv, cwd=ROOT, stdout=stream, stderr=subprocess.STDOUT)
        record.update(exit_status=result.returncode, finished_ns=time.monotonic_ns(), stdout_sha256=E.sha(log))
        E.write(log.with_suffix('.json'), record)
        E.require(result.returncode == 0, 'architecture completion native ' + mode + ' failed: ' + str(log))
    print(json.dumps(verify_architecture_reuse(directory, campaign), sort_keys=True))


def panic_production_origin(campaign):
    plan = read(campaign / 'panic-production-completion.json')
    if plan.get('schema') == 2:
        return __import__('panic_build_completion').origin(campaign, plan)
    E.safe(plan['attempt'])
    origin = campaign / plan['attempt']
    original = read(origin / 'result.json')
    source = E.identity(E.manifest())
    E.require(plan['schema'] == 1 and plan['attempt'].startswith('regression-attempts/') and
              plan['build_input_sha256'] == source == original['build_input_sha256'] and
              read(origin / 'started.json')['build_input_sha256'] == source and
              original['key'] == 'panic' and original['status'] == 'FAIL' and
              original['commands'] == ['command-0.json'],
              'panic production completion original/source binding')
    E.require(set(plan['original_files']) == {'started.json', 'result.json', 'command-0.json',
                                           'command-0.stdout.log'},
              'panic production completion receipt set')
    for name, digest in plan['original_files'].items():
        E.require(E.sha(origin / name) == digest, 'panic production completion original receipt changed')
    command = read(origin / 'command-0.json')
    E.require(command['argv'] == ['scripts/test-panic-lock-contention.sh', 'all'] and
              command['exit_status'] == 1 and command['stdout_sha256'] == E.sha(origin / 'command-0.stdout.log') and
              (origin / 'command-0.stdout.log').read_text().endswith(
                  'production-error: q35-tcg-smp1: production command coverage or order differs\n'),
              'panic production completion is not the named coverage failure')
    current = __import__('concurrency_current')
    import per_cpu_current
    E.require(per_cpu_current.enabled(), 'panic production completion requires CPU-local contract')
    rows = [json.loads(line) for line in (origin / 'evidence/production-command-policy/production/profiles/q35-tcg-smp1/commands.jsonl').read_text().splitlines()]
    E.require([row['payload'] for row in rows] == [name for name in current.PRODUCTION_COMMANDS
              if name not in per_cpu_current.LABORATORY_COMMANDS],
              'panic production completion unexpected original command coverage')
    return origin, plan


def verify_panic_production_completion(directory, campaign):
    origin, plan = panic_production_origin(campaign)
    if plan.get('schema') == 2:
        return __import__('panic_build_completion').verify(directory, campaign, origin, plan)
    original = origin / 'evidence'
    proof = read(directory / 'production-completion.json')
    E.require(proof['schema'] == 1 and proof['source'] == plan and proof['fresh_boots'] == 1,
              'panic production completion proof identity')
    actual = {p.relative_to(original).as_posix() for p in original.rglob('*') if p.is_file()}
    E.require(set(proof['raw_files']) == actual, 'panic production completion raw coverage')
    for name, digest in proof['raw_files'].items():
        E.safe(name)
        before = original / name
        E.require(not before.is_symlink() and E.sha(before) == digest,
                  'panic production completion original input changed')
        relative = name.replace('production-command-policy/', 'historical-production-command-policy/', 1) if name.startswith('production-command-policy/') else name
        after = directory / relative
        E.require(after.is_file() and not after.is_symlink(), 'panic production completion copied input missing')
        if name == 'service-audits/launches.jsonl':
            old = before.read_bytes()
            new = after.read_bytes()
            E.require(new.startswith(old), 'panic production completion launch prefix changed')
            additions = [json.loads(line) for line in new[len(old):].splitlines()]
            old_ids = {json.loads(line)['identity'] for line in old.splitlines()}
            E.require(len(additions) == 1 and additions[0]['identity'] not in old_ids,
                      'panic production completion new boot count')
        else:
            E.require(E.sha(after) == digest, 'panic production completion copied input changed')
    command = read(directory / 'production-completion-command.json')
    E.require(command['argv'] == ['scripts/test-foundation-regression.sh', 'production-panic-policy'] and
              command['exit_status'] == 0 and command['started_ns'] < command['finished_ns'] and
              command['stdout_sha256'] == E.sha(directory / 'production-completion-command.log'),
              'panic production completion native command failed or changed')
    old_elf = original / 'production-command-policy/production/candidate/kernel.elf'
    new_elf = directory / 'production-command-policy/production/candidate/kernel.elf'
    E.require(E.sha(old_elf) == E.sha(new_elf), 'panic production completion changed executable')
    return {'fresh_boots': 1, 'original_raw_files': len(actual),
            'original_production_status': 'MISSING_CPU_LOCAL_COMMAND_COVERAGE'}


def resume_panic_production(directory, campaign):
    """Preserve all destructive captures and complete the missing production role."""
    import validation_resources
    origin, plan = panic_production_origin(campaign)
    if plan.get('schema') == 2:
        return __import__('panic_build_completion').resume(directory, campaign, origin, plan)
    native = load_module('verify-panic-evidence')
    targets = sorted(path.parent for path in (origin / 'evidence/runtime').rglob('result.json'))
    panic_current_inventory([path.name for path in targets])
    for target in targets:
        E.require(not native.verify_run(target), 'panic production original destructive predicate failed')
    E.require(not directory.exists(), 'panic production completion destination exists')
    original = origin / 'evidence'
    rows = {}
    for path in sorted(original.rglob('*')):
        E.require(not path.is_symlink(), 'panic production completion symlink')
        if path.is_dir(): continue
        E.require(path.is_file(), 'panic production completion nonregular input')
        name = path.relative_to(original).as_posix()
        relative = name.replace('production-command-policy/', 'historical-production-command-policy/', 1) if name.startswith('production-command-policy/') else name
        destination = directory / relative
        destination.parent.mkdir(parents=True, exist_ok=True)
        validation_resources.sparse_copy(path, destination)
        rows[name] = E.sha(path)
    argv = ['scripts/test-foundation-regression.sh', 'production-panic-policy']
    environment = dict(os.environ, FOUNDATION_EVIDENCE_DIR=str(directory / 'production-command-policy'),
                       HOBBYOS_STACK_NATIVE_AUDIT=str(directory / 'service-audits'))
    record = {'argv': argv, 'started_ns': time.monotonic_ns()}
    log = directory / 'production-completion-command.log'
    with log.open('xb') as stream:
        result = subprocess.run(argv, cwd=ROOT, env=environment, stdout=stream, stderr=subprocess.STDOUT)
    record.update(exit_status=result.returncode, finished_ns=time.monotonic_ns(), stdout_sha256=E.sha(log))
    E.write(directory / 'production-completion-command.json', record)
    E.require(result.returncode == 0, 'panic production completion native role failed: ' + str(log))
    E.write(directory / 'production-completion.json', {'schema': 1, 'source': plan,
            'raw_files': rows, 'fresh_boots': 1})
    proof = verify_panic_production_completion(directory, campaign)
    panic_current(directory)
    print(json.dumps(proof, sort_keys=True))


def snapshot_formatting_origin(campaign, reuse):
    """Bind the completed collection to the obsolete one-record predicate."""
    native=__import__('tsc_current')
    E.require(native.enabled(), 'snapshot formatting requires the current native contract')
    E.safe(reuse['attempt']);origin=campaign/reuse['attempt']
    result=read(origin/'result.json');started=read(origin/'started.json')
    command=read(origin/'command-0.json');output=origin/'command-0.stdout.log'
    E.require(reuse['schema']==1 and reuse['attempt'].startswith('regression-attempts/') and
              reuse['rejection']=='typed-snapshot-diagnostic-boundary' and
              reuse['build_input_sha256']==E.identity(E.manifest())==result['build_input_sha256'] and
              started['build_inputs']==E.manifest() and result['key']=='formatting' and
              result['status']=='FAIL' and result['commands']==['command-0.json'] and
              E.sha(origin/'result.json')==reuse['failed_receipt_sha256'] and
              E.sha(origin/'started.json')==reuse['started_sha256'] and
              E.sha(origin/'command-0.json')==reuse['command_sha256'] and
              E.sha(output)==command['stdout_sha256']==reuse['output_sha256'] and
              command['exit_status']==1 and command['argv']==['scripts/test-libc-format.sh','all'],
              'snapshot formatting original collection identity')
    text=output.read_text()
    E.require(text.endswith('FORMAT_EVIDENCE_REJECTED: RAM paging diagnostic boundary differs\n') and
              'FORMAT_CONSUMERS: PASS modal_runs=5 visual_modes=2\n' in text and
              'FORMAT_QEMU_TESTS: PASS profiles=2\n' in text,
              'snapshot formatting collection is not the completed source-only rejection')
    verifier='scripts/verify-libc-format-evidence.py'
    anchor=native.contract()['promoted_sources'][verifier]
    for row in read(origin/'evidence/source-manifest.json')['files']:
        E.safe(row['path']);E.safe(row['evidence_copy'])
        E.require(E.sha(origin/'evidence'/row['evidence_copy'])==row['sha256'],
                  'snapshot formatting original source copy')
        expected=anchor['baseline_sha256'] if row['path']==verifier else E.sha(ROOT/row['path'])
        E.require(row['sha256']==expected,'snapshot formatting captured input differs: '+row['path'])
    return origin


def verify_snapshot_formatting_reuse(directory, campaign):
    proof=read(directory/'reuse.json');reuse=read(campaign/'formatting-reuse.json')
    origin=snapshot_formatting_origin(campaign,reuse)/'evidence'
    E.require(proof['schema']==1 and proof['status']=='PASS' and proof['source']==reuse and
              proof['fresh_boots']==0,'snapshot formatting successor identity')
    rows=proof['raw_files'];names={row['path'] for row in rows}
    E.require(len(rows)==len(names)==proof['raw_file_count'] and
              names=={p.relative_to(origin).as_posix() for p in origin.rglob('*') if p.is_file()},
              'snapshot formatting original input coverage')
    for row in rows:
        E.safe(row['path'])
        for base in (origin,directory):
            path=base/row['path']
            E.require(path.is_file() and not path.is_symlink() and
                      path.stat().st_size==row['size'] and E.sha(path)==row['sha256'] and
                      path.stat().st_mode & 0o777==row['mode'],
                      'snapshot formatting original or copied bytes changed')
    return {'status':'PASS','raw_files':len(rows),'fresh_boots':0}


def resume_formatting(directory, campaign):
    """Replay captured native work after an exact source-only predicate correction."""
    import validation_resources
    reuse = read(campaign / 'formatting-reuse.json')
    E.safe(reuse['attempt'])
    origin = campaign / reuse['attempt']
    E.require(reuse['schema'] == 1 and reuse['build_input_sha256'] == E.identity(E.manifest()) and
              E.sha(origin / 'result.json') == reuse['failed_receipt_sha256'] and
              read(origin / 'result.json')['status'] == 'FAIL' and
              read(origin / 'started.json')['build_input_sha256'] == reuse['build_input_sha256'],
              'formatting reuse failed-attempt identity')
    output = (origin / 'command-0.stdout.log').read_text()
    expected_rejection = 'FORMAT_EVIDENCE_REJECTED: boot progress no longer emits one complete line\n'
    if os.environ.get('HOBBYOS_VALIDATION_CONTRACT') in ('verified-ram-direct-map','low-address-isolation','kernel-image-protection','guarded-kernel-stacks'):
        expected_rejection = 'FORMAT_EVIDENCE_REJECTED: constant-only paging diagnostics were needlessly migrated\n'
    if reuse.get('rejection') == 'typed-snapshot-diagnostic-boundary':
        snapshot_formatting_origin(campaign, reuse)
        expected_rejection = 'FORMAT_EVIDENCE_REJECTED: RAM paging diagnostic boundary differs\n'
    if reuse.get('rejection') == 'current-source-entered-historical-continuity':
        E.require(__import__('concurrency_current').enabled(), 'Current formatting replay requires the functional contract')
        expected_rejection = 'ValueError: source continuity current identity\n'
        E.require('formatter_capture_predecessor' in output and
                  'FORMAT_CONSUMERS: PASS modal_runs=5 visual_modes=2\n' in output,
                  'Current formatting replay lacks the completed consumers or exact failing path')
        captured = read(origin/'evidence/source-manifest.json')
        for row in captured['files']: E.safe(row['path'])
        E.require(all(E.sha(ROOT/row['path']) == row['sha256'] for row in captured['files']),
                  'Current formatting replay cannot replace a changed captured source')
    E.require(output.endswith(expected_rejection),
              'formatting reuse is not the named source-only rejection')
    V = load_module('verify-libc-format-evidence')
    errors = V.verify_evidence(origin / 'evidence')
    E.require(not errors, 'formatting reuse raw/native predicate: ' + '; '.join(errors))
    E.require(not directory.exists(), 'formatting successor output exists')
    rows = []
    for path in sorted((origin / 'evidence').rglob('*')):
        E.require(not path.is_symlink(), 'formatting reuse symlink')
        if path.is_dir(): continue
        E.require(path.is_file(), 'formatting reuse nonregular input')
        relative = path.relative_to(origin / 'evidence')
        destination = directory / relative
        destination.parent.mkdir(parents=True, exist_ok=True)
        validation_resources.sparse_copy(path, destination)
        rows.append({'path': relative.as_posix(), 'size': path.stat().st_size,
                     'mode': path.stat().st_mode & 0o777, 'sha256': E.sha(path)})
    V.run_fixtures(directory / 'oracle-fixtures')
    errors = V.verify_evidence(directory)
    E.require(not errors, 'formatting successor native predicate: ' + '; '.join(errors))
    E.write(directory / 'reuse.json', {'schema': 1, 'status': 'PASS', 'source': reuse,
            'raw_files': rows, 'raw_file_count': len(rows), 'fresh_boots': 0,
            'predicate': 'Native source, hosted C, exact runtime and modal/input predicates; regenerated negatives.',
            'harness_sha256': E.identity(E.manifest(harness=True))})
    print(json.dumps({'status': 'PASS', 'reused_raw_files': len(rows), 'fresh_boots': 0}))


def resume_panic(directory, campaign):
    """Preserve a completed collection after its current-role aggregation fix."""
    import validation_resources
    reuse = read(campaign/'panic-reuse.json')
    E.safe(reuse['attempt']);origin = campaign/reuse['attempt']
    original = read(origin/'result.json');command = read(origin/'command-0.json')
    E.require(reuse['schema']==1 and reuse['build_input_sha256']==E.identity(E.manifest()) and
              reuse['rejection']=='retired-production-trigger-in-current-matrix' and
              E.sha(origin/'result.json')==reuse['failed_receipt_sha256'] and
              original['status']=='FAIL' and original['key']=='panic' and
              read(origin/'started.json')['build_input_sha256']==reuse['build_input_sha256'],
              'panic reuse failed-attempt identity')
    E.require(command['argv']==['scripts/test-panic-lock-contention.sh','all'] and
              command['exit_status']==1 and command['stdout_sha256']==E.sha(origin/'command-0.stdout.log'),
              'panic reuse original command differs')
    output = (origin/'command-0.stdout.log').read_text()
    E.require('panic-matrix status=FAIL missing=production-simple-tcg-smp1 unexpected=\n' in output,
              'panic reuse is not the named current-role rejection')
    proof = panic_current(origin/'evidence')
    E.require(not directory.exists(), 'panic successor output exists')
    rows = []
    for path in sorted((origin/'evidence').rglob('*')):
        E.require(not path.is_symlink(), 'panic reuse symlink')
        if path.is_dir():continue
        E.require(path.is_file(), 'panic reuse nonregular input')
        relative = path.relative_to(origin/'evidence');target = directory/relative
        target.parent.mkdir(parents=True,exist_ok=True)
        validation_resources.sparse_copy(path,target)
        rows.append({'path':relative.as_posix(),'size':path.stat().st_size,
                     'mode':path.stat().st_mode&0o777,'sha256':E.sha(path)})
    E.require(panic_current(directory)==proof, 'Panic copied raw replay differs')
    E.write(directory/'reuse.json', {'schema':1,'status':'PASS','source':reuse,'raw_files':rows,
            'raw_file_count':len(rows),'fresh_boots':0,'proof':proof,
            'predicate':'Every native instrumented panic semantic and the actual current production command-policy consumer.',
            'harness_sha256':E.identity(E.manifest(harness=True))})
    print(json.dumps({'status':'PASS','reused_raw_files':len(rows),'fresh_boots':0}))


def production_policy(directory, campaign, replay=False):
    G = load_module('memory-observation-gate')
    reference = read(campaign / 'candidates/production/candidate.json')
    receipt = read(campaign / 'candidates/production/build-receipt.json')
    E.verify_candidate(reference, receipt)
    if not replay:
        directory.mkdir(parents=True, exist_ok=False)
        for name in ('kernel.elf', 'BOOTX64.EFI', 'hobbyos.img'): shutil.copyfile(ROOT / name, directory / name)
    for name in ('kernel.elf', 'BOOTX64.EFI'):
        E.require(E.sha(directory / name) == reference['artifacts'][name]['sha256'], 'production policy candidate payload changed')
    absence = G.absent(directory)
    payloads = {}
    with tempfile.TemporaryDirectory(prefix='memory-policy-payload-') as temp:
        for name, guest in [('kernel.elf', '::/kernel.elf'), ('BOOTX64.EFI', '::/EFI/BOOT/BOOTX64.EFI'),
                            ('zap-light16.psf', '::/EFI/fonts/zap-light16.psf'), ('logo.bmp', '::/EFI/images/logo.bmp'),
                            ('startup.nsh', '::/startup.nsh')]:
            target = Path(temp) / name
            subprocess.run(['mcopy', '-i', str(directory / 'hobbyos.img'), guest, str(target)], check=True)
            payloads[name] = {'size': target.stat().st_size, 'sha256': E.sha(target)}
    E.require(payloads == receipt['payload']['files'], 'production policy FAT payload differs')
    digest = read(directory/'policy-proof.json')['build_input_sha256'] if replay else E.identity(E.manifest())
    E.require(__import__('concurrency_current').compatible_nonmeasurement_source(digest), 'production policy tested source changed')
    result = {'status': 'PASS', 'build_input_sha256': digest, 'absence': absence,
              'image_sha256': E.sha(directory / 'hobbyos.img'), 'payloads': payloads}
    if replay: E.require(read(directory / 'policy-proof.json') == result, 'production policy replay differs')
    else: E.write(directory / 'policy-proof.json', result)
    return result


def current_layout_build(campaign, key, name, flags):
    """Bind a completed build even when an independent runtime gate is blocked."""
    matches = [p for p in (campaign/'regression-attempts').glob('*-'+key)
               if (p/'evidence'/name).is_file() and (p/'result.json').is_file()]
    E.require(len(matches) == 1, 'layout build needs one explicit native candidate: '+key)
    attempt = matches[0]; directory = attempt/'evidence'; elf = directory/name
    E.require(__import__('concurrency_current').compatible_nonmeasurement_source(read(attempt/'started.json')['build_input_sha256']),
              'layout native build source changed')
    files = ['started.json', 'result.json']
    if key == 'assertion-context':
        load_module('verify-assert-list-evidence').verify_build(directory, E.sha(elf), E.sha(elf.parent/'hobbyos.img'))
        files += ['evidence/build/result.json', 'evidence/commands/commands.tsv']
        flags = dict(flags, SELFTEST_AUTORUN=0, KERNEL_EXTRA_CFLAGS='-DHOBBYOS_PANIC_TEST')
    elif key == 'architecture':
        variant = elf.parent.name
        command = read(directory/'commands'/('build-'+variant+'-image.json'))['argv']
        E.require(all(str(k)+'='+str(v) in command for k,v in flags.items()), 'layout architecture flags')
        exit_path = directory/'build'/(variant+'-image.log.exit-code')
        E.require(exit_path.read_text().strip() == '0', 'layout architecture build failed')
        manifest = elf.parent/'sha256.txt'
        E.require(E.sha(elf) in manifest.read_text() and E.sha(elf.parent/'hobbyos.img') in manifest.read_text(),
                  'layout architecture artifact identity')
        files += ['evidence/commands/build-'+variant+'-image.json',
                  'evidence/build/'+variant+'-image.log.exit-code', 'evidence/build/'+variant+'-image.log',
                  'evidence/candidates/'+variant+'/sha256.txt']
    elif key == 'panic':
        # This native wrapper copies its candidate only after make succeeds.
        # A separately verified completed run also binds the actual linked ELF.
        run = directory/'runtime/simple-tcg-smp1'
        errors = load_module('verify-panic-evidence').verify_run(run)
        E.require(not errors and read(run/'result.json')['elf_sha256'] == E.sha(elf),
                  'layout panic native candidate did not execute successfully')
        command = (directory/'commands/instrumented-image.txt').read_text()
        E.require('SELFTEST=1' in command and 'KERNEL_EXTRA_CFLAGS=-DHOBBYOS_PANIC_TEST' in command,
                  'layout panic build role differs')
        files += ['evidence/commands/instrumented-image.txt', 'evidence/builds/instrumented-image.log',
                  'evidence/builds/instrumented-final/SHA256SUMS', 'evidence/runtime/simple-tcg-smp1/result.json']
        flags = dict(flags, SELFTEST_AUTORUN=0)
    else:
        raise ValueError('unsupported independent layout build: '+key)
    proof = {'build_status':'PASS', 'family_status':read(attempt/'result.json')['status'],
             'family_receipt':(attempt/'result.json').relative_to(campaign).as_posix(),
             'inputs':{(attempt/f).relative_to(campaign).as_posix():E.sha(attempt/f) for f in files},
             'authority':'ELF layout only; no runtime family approval is implied.'}
    return elf, flags, proof


def write_layout_receipt(path, value):
    """Preserve a completed prefix only when its exact native receipt agrees."""
    if path.exists() or path.is_symlink():
        E.require(path.is_file() and not path.is_symlink() and
                  path.read_bytes() == E.canonical(value), 'existing layout receipt differs: ' + str(path))
    else:
        E.write(path, value)


def layout_roles(campaign):
    selected = read(campaign / 'regression-selection.json')
    paths = {k: campaign / v / 'evidence' for k, v in selected.items()}
    definitions = [
        ('assertions-debug', 'assertion-context', 'builds/instrumented/kernel.elf', {'SELFTEST': 1, 'DEBUG_ASSERT': 1, 'ASSERT_TEST': 1}),
        ('formatting-test', 'formatting', 'candidate/kernel.elf', {'SELFTEST': 1, 'DEBUG_ASSERT': 1, 'FORMAT_TEST': 1}),
        ('panic-instrumented', 'panic', 'builds/instrumented-final/kernel.elf', {'SELFTEST': 1, 'DEBUG_ASSERT': 1, 'KERNEL_EXTRA_CFLAGS': '-DHOBBYOS_PANIC_TEST'}),
        ('foundation-framed', 'foundation', 'candidate/kernel.elf', {'SELFTEST': 1, 'DEBUG_ASSERT': 1}),
        ('architecture-instrumented', 'architecture', 'candidates/instrumented/kernel.elf', {'SELFTEST': 1, 'DEBUG_ASSERT': 1, 'ARCH_TEST': 1}),
        ('architecture-negative', 'architecture', 'candidates/negative/kernel.elf', {'SELFTEST': 1, 'DEBUG_ASSERT': 1, 'ARCH_TEST': 1, 'ARCH_NEGATIVE_GP': 1}),
    ]
    rows = []
    for role, key, name, flags in definitions:
        receipt = campaign / 'layout-role-receipts' / (role + '.json'); receipt.parent.mkdir(exist_ok=True)
        if __import__('concurrency_current').enabled() and key == 'foundation':
            candidate = candidates.resolve(campaign/'candidates/selftest')
            load_module('memory-observation-gate').verify_local_candidate(candidate)
            rows.append({'role':role,'elf':str(candidate/'kernel.elf'),
                         'receipt':str(candidate/'candidate.json'),'configuration':flags})
            continue
        if __import__('concurrency_current').enabled() and key not in selected:
            elf, flags, proof = current_layout_build(campaign, key, name, flags)
            write_layout_receipt(receipt, dict(proof, role=role, elf_sha256=E.sha(elf), configuration=flags,
                                             build_input_sha256=E.identity(E.manifest())))
            rows.append({'role':role,'elf':str(elf),'receipt':str(receipt),'configuration':flags})
            continue
        elf = paths[key] / name
        E.require(elf.is_file(), 'current layout role binary missing: ' + role)
        attempt = campaign / selected[key]
        E.require(read(attempt / 'result.json')['status'] == 'PASS', 'layout role family not accepted')
        write_layout_receipt(receipt, {'role': role, 'elf_sha256': E.sha(elf), 'family_receipt': selected[key] + '/result.json',
                                      'family_receipt_sha256': E.sha(attempt / 'result.json'), 'configuration': flags,
                                      'build_input_sha256': E.identity(E.manifest())})
        rows.append({'role': role, 'elf': str(elf), 'receipt': str(receipt), 'configuration': flags})
    candidate = candidates.resolve(campaign / 'candidates/production')
    rows.append({'role': 'production-debug-off', 'elf': str(candidate / 'kernel.elf'),
                 'receipt': str(candidate / 'candidate.json'), 'configuration': {'DEBUG_ASSERT': 0, 'SELFTEST': 0}})
    if os.environ.get('HOBBYOS_VALIDATION_CONTRACT') in ('owned-device-mapping','verified-ram-direct-map','low-address-isolation','kernel-image-protection','guarded-kernel-stacks'):
        candidate=candidates.resolve(campaign/'candidates/framebuffer-reference')
        load_module('memory-observation-gate').verify_local_candidate(candidate)
        rows.append({'role':'framebuffer-reference','elf':str(candidate/'kernel.elf'),
            'receipt':str(candidate/'candidate.json'),'configuration':{
                'SELFTEST':1,'DEBUG_ASSERT':1,'SELFTEST_AUTORUN':0,'FRAMEBUFFER_REFERENCE':1}})
    E.write(campaign / 'layout-roles.json', {'schema': 1, 'candidates': rows})


def collect_all(campaign):
    order = ['canonical-builds', 'build-profile', 'architecture', 'assertion-context', 'assertion-record',
             'taskman-statistics', 'formatting', 'panic', 'foundation', 'interrupts', 'clockevent',
             'lock-progress', 'allocator', 'modal-heap', 'taskman-visual', 'section-layout', 'production-policy']
    for key in order:
        selection = read(campaign / 'regression-selection.json') if (campaign / 'regression-selection.json').is_file() else {}
        if key in selection:
            replay_family(campaign, key, campaign / selection[key])
            continue
        if key == 'section-layout' and not (campaign / 'layout-roles.json').exists(): layout_roles(campaign)
        collect_family(campaign, key)
    return finalize(campaign)


def collect_family(campaign, key):
    """Each invocation owns a new immutable attempt, including failed invocations."""
    import validation_resources
    validation_resources.before_step(campaign, 'native')
    requirement = next(r for r in inventory()['requirements'] if r['key'] == key)
    stamp = datetime.datetime.now(datetime.timezone.utc).strftime('%Y%m%dT%H%M%S.%fZ')
    attempt = campaign / 'regression-attempts' / (stamp + '-' + key)
    attempt.mkdir(parents=True, exist_ok=False)
    directory = attempt / 'evidence'
    before = E.manifest(); source = E.identity(before)
    harness = E.manifest(harness=True)
    E.write(attempt / 'started.json', {'schema': 1, 'requirement': requirement, 'build_inputs': before,
            'build_input_sha256': source, 'harness': harness, 'harness_sha256': E.identity(harness),
            'started_utc': stamp, 'started_ns': time.monotonic_ns()})
    commands = []
    status = 'FAIL'; reason = None;stack_services=None
    try:
        for index, (argv, environment) in enumerate(family_commands(key, directory, campaign)):
            record = {'schema': 1, 'argv': argv, 'environment': environment, 'build_input_sha256': source,
                      'started_ns': time.monotonic_ns(), 'started_utc': datetime.datetime.now(datetime.timezone.utc).isoformat()}
            with (attempt / f'command-{index}.stdout.log').open('xb') as out:
                proc = subprocess.run(argv, cwd=ROOT, env=dict(os.environ, **environment), stdout=out, stderr=subprocess.STDOUT)
                out.flush(); os.fsync(out.fileno())
            record.update(exit_status=proc.returncode, finished_ns=time.monotonic_ns(),
                          stdout_sha256=E.sha(attempt / f'command-{index}.stdout.log'))
            E.write(attempt / f'command-{index}.json', record); commands.append(f'command-{index}.json')
            E.require(proc.returncode == 0, f'{key}: command returned {proc.returncode}: {argv}; see {attempt}')
        E.require(E.identity(E.manifest()) == source, 'build inputs changed during inherited regression')
        if os.environ.get('HOBBYOS_VALIDATION_CONTRACT')=='guarded-kernel-stacks':
            import stack_native_audit
            stack_services=stack_native_audit.verify_family(directory,required=key in STACK_RUNTIME_FAMILIES)
        replay_family(campaign, key, attempt, result={'status':'PASS', 'key':key,
                      'requirement':requirement, 'commands':commands, 'build_input_sha256':source,
                      'stack_services':stack_services})
        status = 'PASS'
    except Exception as error:
        reason = str(error)
        raise
    finally:
        E.write(attempt / 'result.json', {'status': status, 'reason': reason, 'key': key,
                'requirement': requirement, 'commands': commands, 'build_input_sha256': source,
                'stack_services':stack_services,
                'finished_ns': time.monotonic_ns(), 'finished_utc': datetime.datetime.now(datetime.timezone.utc).isoformat()})
    # The selection is a resumable pointer; immutable attempts remain the authority.
    selection_path = campaign / 'regression-selection.json'
    selection = read(selection_path) if selection_path.is_file() else {}
    selection[key] = attempt.relative_to(campaign).as_posix()
    temporary = selection_path.with_suffix('.pending')
    temporary.write_bytes(E.canonical(selection)); os.replace(temporary, selection_path)
    print(json.dumps({'status': status, 'family': key, 'attempt': str(attempt)}), flush=True)
    return attempt


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest='mode', required=True)
    records = sub.add_parser('records')
    records.add_argument('family', choices=('assertion-record', 'taskman-statistics'))
    records.add_argument('--evidence', type=Path, required=True)
    records.add_argument('--assertions', type=Path)
    records.add_argument('--replay', action='store_true')
    verify = sub.add_parser('verify')
    verify.add_argument('--evidence', type=Path, required=True)
    verify.add_argument('--source', required=True)
    collect = sub.add_parser('family')
    collect.add_argument('key', choices=[r['key'] for r in inventory()['requirements']])
    collect.add_argument('--evidence', type=Path, required=True)
    final = sub.add_parser('finalize')
    final.add_argument('--evidence', type=Path, required=True)
    for mode in ('all', 'canonical', 'layout-roles'):
        item = sub.add_parser(mode); item.add_argument('--evidence', type=Path, required=True)
    modal = sub.add_parser('modal')
    modal.add_argument('--evidence', type=Path, required=True)
    modal.add_argument('--campaign', type=Path, required=True)
    policy = sub.add_parser('policy')
    policy.add_argument('--evidence', type=Path, required=True)
    policy.add_argument('--campaign', type=Path, required=True)
    architecture_resume = sub.add_parser('resume-architecture')
    architecture_resume.add_argument('--evidence', type=Path, required=True)
    architecture_resume.add_argument('--campaign', type=Path, required=True)
    resume = sub.add_parser('resume-formatting')
    resume.add_argument('--evidence', type=Path, required=True)
    resume.add_argument('--campaign', type=Path, required=True)
    panic = sub.add_parser('panic-current')
    panic.add_argument('--evidence', type=Path, required=True)
    panic_completion = sub.add_parser('resume-panic-production')
    panic_completion.add_argument('--evidence', type=Path, required=True)
    panic_completion.add_argument('--campaign', type=Path, required=True)
    panic_resume = sub.add_parser('resume-panic')
    panic_resume.add_argument('--evidence', type=Path, required=True)
    panic_resume.add_argument('--campaign', type=Path, required=True)
    foundation_resume = sub.add_parser('resume-foundation')
    foundation_resume.add_argument('--evidence', type=Path, required=True)
    foundation_resume.add_argument('--campaign', type=Path, required=True)
    replay = sub.add_parser('reverify-interrupts')
    replay.add_argument('--evidence', type=Path, required=True)
    replay.add_argument('--attempt', type=Path, required=True)
    replay_stats = sub.add_parser('reverify-statistics')
    replay_stats.add_argument('--evidence', type=Path, required=True)
    replay_stats.add_argument('--attempt', type=Path, required=True)
    args = parser.parse_args()
    if args.mode == 'panic-current':
        print(json.dumps(panic_current(args.evidence.resolve()),sort_keys=True)); return
    if args.mode == 'resume-panic-production':
        resume_panic_production(args.evidence.resolve(), args.campaign.resolve()); return
    if args.mode == 'resume-panic':
        resume_panic(args.evidence.resolve(),args.campaign.resolve()); return
    if args.mode == 'resume-foundation':
        resume_foundation(args.evidence.resolve(),args.campaign.resolve()); return
    if args.mode == 'reverify-statistics':
        reverify_statistics(args.evidence.resolve(), args.attempt.resolve()); return
    if args.mode == 'reverify-interrupts':
        reverify_interrupts(args.evidence.resolve(), args.attempt.resolve()); return
    if args.mode == 'resume-architecture':
        resume_architecture(args.evidence.resolve(), args.campaign.resolve()); return
    if args.mode == 'resume-formatting':
        resume_formatting(args.evidence.resolve(), args.campaign.resolve()); return
    if args.mode == 'family':
        collect_family(args.evidence.resolve(), args.key)
        return
    if args.mode == 'finalize':
        print(json.dumps(finalize(args.evidence.resolve()), sort_keys=True)); return
    if args.mode == 'modal':
        result = modal_current(args.campaign.resolve())
        args.evidence.mkdir(parents=True, exist_ok=False)
        E.write(args.evidence / 'current-scope.json', memory_current.scope('modal-heap'))
        E.write(args.evidence / 'current-result.json', result)
        print(json.dumps(result, sort_keys=True)); return
    if args.mode == 'policy':
        print(json.dumps(production_policy(args.evidence.resolve(), args.campaign.resolve()), sort_keys=True)); return
    if args.mode in ('all', 'canonical', 'layout-roles'):
        function = {'all': collect_all, 'canonical': canonical_builds, 'layout-roles': layout_roles}[args.mode]
        print(json.dumps(function(args.evidence.resolve()), sort_keys=True)); return
    if args.mode == 'records':
        result = (assertion_records(args.evidence, args.assertions) if args.family == 'assertion-record'
                  else statistics_records(args.evidence))
        path = args.evidence / 'current-result.json'
        if args.replay: E.require(read(path) == result, 'current record replay differs')
        else: E.write(path, result)
    else:
        result = verify_ledger(args.evidence, args.source)
    print(json.dumps(result, sort_keys=True))


if __name__ == '__main__': main()
