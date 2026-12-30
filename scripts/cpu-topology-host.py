#!/usr/bin/env python3
"""Actual topology C, sanitizer modes and assertion-specific compiling mutants."""
import argparse
import hashlib
import json
from pathlib import Path
import signal
import subprocess

ROOT = Path(__file__).resolve().parent.parent
MODEL = 'kernel/src/smp/cpu_topology.c'
DECODE = 'kernel/src/smp/cpu_topology_decode.c'
BOOT = 'kernel/src/smp/cpu_topology_boot.c'
COMMAND = 'kernel/src/shell/commands/cmd_cpu.c'
REPORT = 'kernel/src/smp/cpu_topology_report.c'
TEST = 'scripts/cpu-topology-host.c'
BOOT_TEST = 'scripts/cpu-topology-boot-host.c'
INPUTS = (MODEL, DECODE, BOOT, COMMAND, REPORT, TEST, BOOT_TEST,
          'kernel/src/smp/cpu_topology.h', 'kernel/src/smp/cpu_topology_internal.h',
          'kernel/src/smp/cpu_topology_x86.c', 'kernel/src/smp/cpu_limits.h',
          'kernel/src/smp/cpu_local.h', 'scripts/cpu-topology-host.py')
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}

MUTANTS = [
    ('slot-for-apic', DECODE, 'd.cpu.apic_id = raw->identity.apic_id;',
     'd.cpu.apic_id = raw->identity.slot;', 'cpu_topology_store_publish(&store) == CPU_TOPOLOGY_OK', 'model'),
    ('floor-cache-width', DECODE, 'remaining = capacity - 1u;',
     'remaining = capacity / 2u;', 'store.decoded[0].caches[2].shift == 2', 'model'),
    ('local-core-key', DECODE, 'd->cpu.core_key = d->cpu.apic_id >> d->cpu.smt_shift;',
     'd->cpu.core_key = (d->cpu.apic_id & low_bits(previous_shift)) >> d->cpu.smt_shift;',
     'cpu.core_key == fixture.ids[i].apic_id', 'model'),
    ('ignore-package-key', DECODE, 'd->cpu.package_key = d->cpu.apic_id >> previous_shift;',
     'd->cpu.package_key = 0;', 'cpu.package_key == fixture.ids[i].apic_id', 'model'),
    ('clone-bsp', MODEL, 'raw->identity = s->identities[slot];',
     'raw->identity = s->identities[s->count - 1];', 'cpu_topology_store_publish(&store) == CPU_TOPOLOGY_OK', 'model'),
    ('publish-before-participants', MODEL,
     'if (!s->count || s->count > HOBBYOS_MAX_CPUS || s->generation != 1)\n        return CPU_TOPOLOGY_INVALID;',
     'if (!s->count || s->count > HOBBYOS_MAX_CPUS || s->generation != 1)\n'
     '        return CPU_TOPOLOGY_INVALID;\n    __atomic_store_n(&s->published, 1, __ATOMIC_RELEASE);',
     'cpu_topology_store_cpu(&store, 0, &cpu) == CPU_TOPOLOGY_NOT_READY', 'model'),
    ('invent-last-cache', MODEL,
     '(cpu.cache_status != CPU_TOPOLOGY_OK || !cpu_topology_mask_contains(&cpu.domains[domain], slot)))\n'
     '        return CPU_TOPOLOGY_UNAVAILABLE;',
     '(cpu.cache_status != CPU_TOPOLOGY_OK || !cpu_topology_mask_contains(&cpu.domains[domain], slot))) {\n'
     '        *out = cpu.domains[CPU_TOPOLOGY_PACKAGE]; return CPU_TOPOLOGY_OK; }',
     'cpu_topology_store_domain(&store, i, CPU_TOPOLOGY_LLC, &mask) == CPU_TOPOLOGY_UNAVAILABLE', 'model'),
    ('qualified-fallback', MODEL, 'cpu->source = CPU_TOPOLOGY_SOURCE_FALLBACK;',
     'cpu->source = CPU_TOPOLOGY_SOURCE_INTEL_1F;', 'store.summary.source == CPU_TOPOLOGY_SOURCE_FALLBACK', 'model'),
    ('omit-last-cpu', MODEL, 'mask_add(&s->summary.online, i);',
     'if (i + 1 < s->count) mask_add(&s->summary.online, i);', 'smp_has(&store.summary.online,i)', 'model'),
    ('cache-overflow-accepted', DECODE, 'if (product > UINT64_MAX / cache->sets)',
     'if (false && product > UINT64_MAX / cache->sets)',
     'store.summary.cache_reason == CPU_TOPOLOGY_REASON_CACHE_OVERFLOW', 'model'),
    ('out-before-validation', MODEL,
     'cpu_topology_result_t cpu_topology_store_cpu(const cpu_topology_store_t *s,\n'
     '    uint32_t slot, cpu_topology_cpu_t *out)\n{\n    if (!s || !out) return CPU_TOPOLOGY_INVALID;',
     'cpu_topology_result_t cpu_topology_store_cpu(const cpu_topology_store_t *s,\n'
     '    uint32_t slot, cpu_topology_cpu_t *out)\n{\n    if (!s || !out) return CPU_TOPOLOGY_INVALID;\n'
     '    *out = (cpu_topology_cpu_t){0};', '!memcmp(&cpu, &before, sizeof(cpu))', 'model'),
    ('unsafe-collection-context', BOOT,
     'if (irq_is_enabled() || cpu_local_runtime_ready() || slot >= g_cpu_count ||',
     'if ((irq_is_enabled() && false) || cpu_local_runtime_ready() || slot >= g_cpu_count ||',
     '!host_if && !host_runtime && host_identity', 'boot'),
    ('legacy-summary-drift', COMMAND, '"[CPU][SUMMARY] %s vendor=%s family=%u model=%u stepping=%u "',
     '"[CPU][LOCAL_SUMMARY] %s vendor=%s family=%u model=%u stepping=%u "',
     'strstr(output, "[CPU][SUMMARY] PASS vendor=") == output', 'boot'),
    ('legacy-unpinned-fields', COMMAND, '    preempt_disable();',
     '    /* Mutation: omitted local identity protection. */', 'host_pin == 1', 'boot'),
]


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def run(directory):
    directory = Path(directory).resolve()
    directory.mkdir(parents=True, exist_ok=False)
    inputs = {name: sha(ROOT / name) for name in INPUTS}
    commands = []
    def execute(name, argv, expected=0, assertion=None):
        try:
            result = subprocess.run(argv, cwd=ROOT, capture_output=True, timeout=120)
            stdout, stderr, status = result.stdout, result.stderr, result.returncode
        except subprocess.TimeoutExpired as error:
            stdout, stderr, status = error.stdout or b'', error.stderr or b'', 'HOST_TIMEOUT'
        (directory / (name + '.stdout')).write_bytes(stdout)
        (directory / (name + '.stderr')).write_bytes(stderr)
        row = {'name': name, 'argv': argv, 'exit_status': status,
               'stdout_sha256': sha(directory / (name + '.stdout')),
               'stderr_sha256': sha(directory / (name + '.stderr'))}
        commands.append(row)
        (directory / 'commands.json').write_text(json.dumps(commands, indent=2) + '\n')
        if status != expected or (assertion and assertion.encode() not in stderr):
            raise ValueError('TOPOLOGY_HOST_EXECUTION: ' + name + ': ' + str(status) + '\n' + stderr.decode(errors='replace'))
        return stdout.decode()
    def compile_and_execute(label, target, mode, mutation=None, assertion=None, production=False):
        binary = directory / label
        argv = ['gcc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-pthread', '-no-pie',
                '-iquote', str(ROOT / 'kernel/src/smp'), '-iquote', str(ROOT / 'kernel/src/shell/commands'),
                *MODES[mode]]
        sources = [MODEL, DECODE]
        if target == 'boot':
            sources += [BOOT_TEST, REPORT]
            argv += ['-DHOBBYOS_SELFTEST=' + ('0' if production else '1')]
        else: sources += [TEST]
        if mutation:
            path, replacement = mutation
            if path in (BOOT, COMMAND):
                macro = 'CPU_TOPOLOGY_BOOT_SOURCE' if path == BOOT else 'CPU_TOPOLOGY_COMMAND_SOURCE'
                argv += ['-D' + macro + '="' + str(replacement) + '"']
            else: sources = [str(replacement) if name == path else name for name in sources]
        argv += [*sources, '-o', str(binary)]
        execute(label + '-compile', argv)
        output = execute(label + '-execute', [str(binary)], -signal.SIGABRT if assertion else 0, assertion)
        if not assertion:
            marker = 'CPU_TOPOLOGY_BOOT_HOST PASS' if target == 'boot' else 'CPU_TOPOLOGY_HOST PASS'
            if marker not in output: raise ValueError('TOPOLOGY_HOST_MARKER: ' + label)
        return {'name': label, 'target': target, 'mode': mode, 'status': 'EXPECTED_ASSERTION' if assertion else 'PASS',
                'binary_sha256': sha(binary), 'assertion': assertion}
    try:
        positives, negatives = [], []
        for mode in MODES:
            positives.append(compile_and_execute('model-' + mode, 'model', mode))
            positives.append(compile_and_execute('boot-' + mode, 'boot', mode))
            positives.append(compile_and_execute('production-' + mode, 'boot', mode, production=True))
        for name, path, before, after, assertion, target in MUTANTS:
            source = (ROOT / path).read_text()
            if source.count(before) != 1: raise ValueError('TOPOLOGY_MUTANT_ANCHOR: ' + name)
            replacement = directory / (name + '.c')
            replacement.write_text(source.replace(before, after, 1))
            for mode in MODES:
                negatives.append(compile_and_execute(name + '-' + mode, target, mode,
                    mutation=(path, replacement), assertion=assertion))
        result = {'schema': 1, 'status': 'PASS_ACTUAL_C', 'inputs': inputs,
                  'executions': positives, 'mutants': negatives,
                  'new_guest_boots': 0, 'concurrency': 'Eight actual hosted writer threads and one reader; not guest CPU evidence.'}
    except BaseException as error:
        result = {'schema': 1, 'status': 'FAIL', 'inputs': inputs, 'reason': str(error), 'new_guest_boots': 0}
        (directory / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
        raise
    (directory / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    return result


def verify(directory):
    directory = Path(directory)
    result = json.loads((directory / 'result.json').read_text())
    if result['status'] != 'PASS_ACTUAL_C' or result['inputs'] != {name: sha(ROOT / name) for name in INPUTS}:
        raise ValueError('TOPOLOGY_HOST_SOURCE_OR_RESULT')
    if len(result['executions']) != 9 or len(result['mutants']) != len(MUTANTS) * len(MODES):
        raise ValueError('TOPOLOGY_HOST_POPULATION')
    expected_rows = [(prefix + '-' + mode, target, mode, None)
                     for mode in MODES for prefix, target in
                     (('model', 'model'), ('boot', 'boot'), ('production', 'boot'))]
    expected_rows += [(name + '-' + mode, target, mode, assertion)
                     for name, path, before, after, assertion, target in MUTANTS for mode in MODES]
    actual = result['executions'] + result['mutants']
    if [(row['name'], row['target'], row['mode'], row['assertion']) for row in actual] != expected_rows:
        raise ValueError('TOPOLOGY_HOST_EXPECTED_ORACLES')
    for name, path, before, after, assertion, target in MUTANTS:
        source = (ROOT / path).read_text()
        if source.count(before) != 1 or (directory / (name + '.c')).read_text() != source.replace(before, after, 1):
            raise ValueError('TOPOLOGY_HOST_MUTATION_SOURCE')
    commands = json.loads((directory / 'commands.json').read_text())
    names = set()
    for row in commands:
        if row['name'] in names: raise ValueError('TOPOLOGY_HOST_DUPLICATE_COMMAND')
        names.add(row['name'])
        for kind in ('stdout', 'stderr'):
            if sha(directory / (row['name'] + '.' + kind)) != row[kind + '_sha256']:
                raise ValueError('TOPOLOGY_HOST_RAW_HASH')
    lookup = {row['name']: row for row in commands}
    if set(lookup) != {name + suffix for name, _, _, _ in expected_rows
                       for suffix in ('-compile', '-execute')}:
        raise ValueError('TOPOLOGY_HOST_COMMAND_POPULATION')
    for row in result['executions'] + result['mutants']:
        if sha(directory / row['name']) != row['binary_sha256'] or lookup[row['name'] + '-compile']['exit_status'] != 0:
            raise ValueError('TOPOLOGY_HOST_BINARY_OR_COMPILE')
        command = lookup[row['name'] + '-execute']
        expected = -signal.SIGABRT if row['assertion'] else 0
        stderr = (directory / (row['name'] + '-execute.stderr')).read_text()
        stdout = (directory / (row['name'] + '-execute.stdout')).read_text()
        if command['exit_status'] != expected or (row['assertion'] and row['assertion'] not in stderr):
            raise ValueError('TOPOLOGY_HOST_CAUSAL_ASSERTION')
        if not row['assertion'] and ('CPU_TOPOLOGY_BOOT_HOST PASS' if row['target'] == 'boot' else 'CPU_TOPOLOGY_HOST PASS') not in stdout:
            raise ValueError('TOPOLOGY_HOST_POSITIVE_MARKER')
    return {'status': 'PASS', 'executions': len(result['executions']), 'mutants': len(result['mutants']), 'new_guest_boots': 0}


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode', choices=('run', 'verify'))
    parser.add_argument('--evidence', required=True, type=Path)
    args = parser.parse_args()
    if args.mode == 'run': run(args.evidence)
    print(json.dumps(verify(args.evidence), sort_keys=True))
