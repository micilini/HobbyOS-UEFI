#!/usr/bin/env python3
"""Actual recorder/exporter capacity tests with finite causal mutations.

The controlled clock proves stored interval and export conservation, not guest
provider qualification. All production translation units and headers are frozen.
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import memory_evidence as E

ROOT = E.ROOT
DRIVER = 'scripts/concurrency-recorder-host.c'
SELF = 'scripts/concurrency-recorder-host.py'
HEADER = 'kernel/src/core/concurrency_measurement.h'
RECORDER = 'kernel/src/core/concurrency_measurement.c'
EXPORTER = 'kernel/src/shell/commands/cmd_concurrency.c'
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}
MUTANTS = {
    'small-capacity': (HEADER, '#define CONCURRENCY_ACCOUNT_CAPACITY 65536u',
                       '#define CONCURRENCY_ACCOUNT_CAPACITY 8192u', 'budget has complete intervals'),
    'missing-overflow-count': (RECORDER,
        'else __atomic_add_fetch(&g_concurrency.dropped, 1, __ATOMIC_RELAXED);\n    /* The tick token',
        'else (void)0;\n    /* The tick token', 'exact overflow count'),
    'accept-overflow': (EXPORTER,
        'return !snapshot->dropped && !snapshot->invalid && snapshot->begin_valid && snapshot->end_valid;',
        'return !snapshot->invalid && snapshot->begin_valid && snapshot->end_valid;',
        'overflow exporter refusal'),
}


def inputs():
    # Use the same explicit build closure as candidate identity, plus this driver.
    manifest = E.manifest()
    paths = [r['path'] for r in manifest['files']]
    return {p: E.sha(ROOT / p) for p in sorted(set(paths + [DRIVER, SELF]))}


def population():
    return [(case, mode) for case in ('positive', *MUTANTS) for mode in MODES]


def compiler(source, binary, mode):
    return ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
            '-fno-pie', '-no-pie', '-ffunction-sections', '-fdata-sections',
            '-DHOBBYOS_SELFTEST=1', '-DHOBBYOS_CONCURRENCY_MEASURE=1',
            '-DHOBBYOS_CONCURRENCY_WAKE_BATCHES=32', *MODES[mode], '-I', str(source),
            str(source / DRIVER), str(source / RECORDER),
            str(source / 'kernel/src/libc/string.c'), '-Wl,--gc-sections', '-o', str(binary)]


def expected_output(case):
    lines = []
    for provider in (1, 2, 4):
        for name, requested, dropped, accepted in (
                ('observed-counts', 200695, 0, 1), ('existing-budget', 66000, 0, 1),
                ('exact-capacity', 65536, 0, 1), ('overflow', 131074, 2, 0)):
            if case == 'small-capacity': return ''
            if case in ('missing-overflow-count', 'accept-overflow') and name == 'overflow':
                return ''.join(lines)
            lines.append(f'RECORDER_CAPACITY_CASE name={name} source={provider} requested={requested} dropped={dropped} accepted={accepted} capacity=65536\n')
    return ''.join(lines) + 'RECORDER_CAPACITY_BUDGET_AND_OVERFLOW: PASS\n'


def run(directory):
    directory = Path(directory).resolve()
    directory.mkdir(parents=True, exist_ok=False)
    original = inputs()
    E.write(directory / 'plan.json', dict(schema=1, inputs=original, population=population(),
        capacity=65536, budget_intervals=33000, compile_seconds=90, execute_seconds=45,
        thread_model='Deterministic controlled per-CPU writer; not a concurrent guest or clock qualification.',
        guest_boots=0))
    for case in ('positive', *MUTANTS):
        source = directory / 'source' / case
        for name in original:
            target = source / name
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(ROOT / name, target)
        if case in MUTANTS:
            name, before, after, _ = MUTANTS[case]
            path = source / name
            value = path.read_text()
            E.require(value.count(before) == 1, 'RECORDER_MUTANT_ANCHOR: ' + case)
            path.write_text(value.replace(before, after, 1))
    commands, executions = [], []
    def command(name, argv, timeout):
        try:
            result = subprocess.run(argv, cwd=ROOT, capture_output=True, timeout=timeout)
            status, stdout, stderr = result.returncode, result.stdout, result.stderr
        except subprocess.TimeoutExpired as error:
            status, stdout, stderr = 'HOST_TIMEOUT', error.stdout or b'', error.stderr or b''
        for kind, data in (('stdout', stdout), ('stderr', stderr)):
            (directory / (name + '.' + kind)).write_bytes(data)
        row = dict(name=name, argv=argv, exit=status,
                   **{kind+'_sha256': E.sha(directory / (name+'.'+kind)) for kind in ('stdout','stderr')})
        commands.append(row)
        with (directory / 'commands.jsonl').open('ab') as stream:
            stream.write(E.canonical(row))
            stream.flush()
            os.fsync(stream.fileno())
        return status, stdout.decode(), stderr.decode()
    try:
        for case, mode in population():
            name = case + '-' + mode
            binary = directory / name
            source = directory / 'source' / case
            compiled = command(name + '-compile', compiler(source, binary, mode), 90)
            E.require(compiled == (0, '', ''), 'RECORDER_COMPILE: ' + name + ': ' + str(compiled))
            status, stdout, stderr = command(name + '-execute', [str(binary)], 45)
            expected_status = 0 if case == 'positive' else 42
            expected_error = '' if case == 'positive' else 'RECORDER_CAPACITY_ASSERT: ' + MUTANTS[case][3] + '\n'
            E.require((status, stdout, stderr) == (expected_status, expected_output(case), expected_error),
                      'RECORDER_CAUSAL_ORACLE: ' + name + ': ' + str((status, stdout, stderr)))
            executions.append(dict(case=case, mode=mode, binary_sha256=E.sha(binary)))
        E.require(inputs() == original, 'RECORDER_INPUT_CHANGED')
    except BaseException as error:
        E.write(directory / 'result.json', dict(status='FAIL', inputs=original, executions=executions,
                origin=str(directory), reason=str(error), guest_boots=0))
        raise
    E.write(directory / 'result.json', dict(status='PASS_ACTUAL_C', inputs=original, executions=executions,
            origin=str(directory), guest_boots=0))
    return verify(directory)


def verify(directory):
    directory = Path(directory).resolve()
    record = json.loads((directory / 'result.json').read_text())
    plan = json.loads((directory / 'plan.json').read_text())
    original = inputs()
    E.require(record['inputs'] == plan['inputs'] == original, 'RECORDER_SOURCE_BINDING')
    E.require(plan['population'] == [list(r) for r in population()] and
              (plan['capacity'], plan['budget_intervals'], plan['compile_seconds'], plan['execute_seconds']) ==
              (65536, 33000, 90, 45), 'RECORDER_FINITE_PLAN')
    for case in ('positive', *MUTANTS):
        for name, digest in original.items():
            path = directory / 'source' / case / name
            if case in MUTANTS and name == MUTANTS[case][0]:
                _, before, after, _ = MUTANTS[case]
                value = (ROOT / name).read_text()
                E.require(value.count(before) == 1 and path.read_text() == value.replace(before, after, 1), 'RECORDER_MUTANT_BYTES')
            else: E.require(E.sha(path) == digest, 'RECORDER_FROZEN_BYTES: ' + name)
    commands = [json.loads(line) for line in (directory / 'commands.jsonl').read_text().splitlines()]
    expected = population()
    E.require(len(commands) == 2*len(expected) and len(record['executions']) == len(expected), 'RECORDER_POPULATION')
    origin = Path(record['origin'])
    for index, ((case, mode), execution) in enumerate(zip(expected, record['executions'])):
        name = case + '-' + mode
        binary = origin / name
        E.require(execution == dict(case=case, mode=mode, binary_sha256=E.sha(directory/name)), 'RECORDER_BINARY')
        for part, command in enumerate(commands[index*2:index*2+2]):
            suffix = '-compile' if part == 0 else '-execute'
            argv = compiler(origin/'source'/case, binary, mode) if part == 0 else [str(binary)]
            status = 0 if part == 0 or case == 'positive' else 42
            E.require((command['name'], command['argv'], command['exit']) == (name+suffix, argv, status), 'RECORDER_COMMAND')
            actual = {}
            for kind in ('stdout', 'stderr'):
                path = directory / (name+suffix+'.'+kind)
                E.require(E.sha(path) == command[kind+'_sha256'], 'RECORDER_RAW_HASH')
                actual[kind] = path.read_text()
            expected_stdout = '' if part == 0 else expected_output(case)
            expected_stderr = '' if part == 0 or case == 'positive' else 'RECORDER_CAPACITY_ASSERT: '+MUTANTS[case][3]+'\n'
            E.require(actual == dict(stdout=expected_stdout, stderr=expected_stderr), 'RECORDER_RAW_ORACLE')
    return dict(status='PASS', positive_executions=3, positive_cases=36, mutant_executions=9,
                guest_boots=0, provider_qualification_claimed=False)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode', choices=('run','verify'))
    parser.add_argument('--evidence', required=True, type=Path)
    args = parser.parse_args()
    print(json.dumps(globals()[args.mode](args.evidence), sort_keys=True))
