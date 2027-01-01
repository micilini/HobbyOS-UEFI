#!/usr/bin/env python3
"""Exercise the real CPU sampler and bound its comparisons on shuffled input."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
METRICS = Path('kernel/src/core/task_metrics.c')
HOST = Path('scripts/task-sampler-host.c')
CASES = ('identity', 'guards', 'arithmetic', 'pressure')
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}
MUTANTS = (
    ('generation', 'a->lifecycle_generation == b->lifecycle_generation',
     '(uint32_t)a->lifecycle_generation == (uint32_t)b->lifecycle_generation',
     'identity', 'reused_generation'),
    ('identifier', 'a->id != b->id', '(uint32_t)a->id != (uint32_t)b->id',
     'identity', 'full_width_id'),
    ('absent', ' || !task->lifecycle_generation', '', 'guards', 'unknown_identity'),
    ('zombie', 'if (task->state == TASK_ZOMBIE)', 'if (false)', 'identity', 'zombie'),
    ('clock', 'now > s->sample_time_ns', 'now != s->sample_time_ns',
     'arithmetic', 'wall_regression'),
    ('overflow', 'value = UINT32_MAX;', 'value = 0;', 'arithmetic', 'overflow_u64'),
    ('unsorted', 'sorted = false;', 'sorted = true;', 'pressure', 'ordered_baseline'),
    ('capacity', 'kept < TASK_CPU_BASELINE_MAX', 'kept < TASK_CPU_BASELINE_MAX - 1',
     'pressure', 'retention_limit'),
    ('drops', 's->dropped_baselines += n - kept;', 's->dropped_baselines += 0;',
     'pressure', 'pressure'),
    ('linear', 'mid = lo + (hi - lo) / 2;', 'mid = lo;', 'pressure', 'binary_depth'),
)


def replace_once(text, old, new):
    if text.count(old) != 1:
        raise ValueError(('source anchor', old))
    return text.replace(old, new)


def instrument(text):
    """Count work only in a separate copy after exercising unchanged C."""
    text = 'unsigned probe_max_depth, probe_queries, probe_comparisons, probe_passes;\n' + text
    for anchor, extra in (
            ('if (a->id != b->id)', '++probe_comparisons;'),
            ('uint32_t lo = 0, hi = s->count;', 'unsigned depth = 0; ++probe_queries;'),
            ('uint32_t mid = lo + (hi - lo) / 2;',
             'if (++depth > probe_max_depth) probe_max_depth = depth;'),
            ('for (uint32_t first = 0; first < count; first += 2 * width) {', '++probe_passes;')):
        text = replace_once(text, anchor, extra + '\n        ' + anchor)
    return text


def run(out):
    out = out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    env = dict(os.environ, TMPDIR=str(out), LC_ALL='C',
               ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1')
    commands = {}

    def execute(label, args, failure=None):
        cmd = [str(a) for a in args]
        result = subprocess.run(cmd, cwd=ROOT, env=env, capture_output=True, timeout=30)
        commands[label] = dict(argv=cmd, exit=result.returncode, expected_failure=failure)
        (out / (label + '.json')).write_text(json.dumps(commands[label]) + '\n')
        (out / (label + '.out')).write_bytes(result.stdout)
        (out / (label + '.err')).write_bytes(result.stderr)
        if failure is None:
            ok = result.returncode == 0 and not result.stderr
        else:
            ok = (result.returncode == 1 and not result.stdout and
                  result.stderr == ('TASK_SAMPLER_FAIL ' + failure + '\n').encode())
        if not ok:
            raise ValueError((label, result.returncode, failure, result.stderr[-500:]))
        return result.stdout.decode('ascii')

    deps = execute('dependencies', ['gcc', '-MM', HOST, METRICS])
    inputs = {Path(__file__).resolve().relative_to(ROOT)}
    for item in deps.split():
        if item.endswith(('.c', '.h')):
            inputs.add((ROOT / item).resolve().relative_to(ROOT))

    def hashes():
        return {str(p): hashlib.sha256((ROOT / p).read_bytes()).hexdigest()
                for p in sorted(inputs)}

    before = hashes()
    (out / 'sources.json').write_text(json.dumps(before, indent=2) + '\n')
    flags = ['gcc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-fno-builtin',
             '-fno-pie', '-no-pie', '-iquote', METRICS.parent]
    obj = out / 'metrics.o'
    execute('freestanding', [*flags, '-ffreestanding', '-mgeneral-regs-only', '-fstack-usage',
                             '-c', METRICS, '-o', obj])
    symbols = execute('symbols', ['nm', '-u', obj])
    if {line.split()[-1] for line in symbols.splitlines()} != {
            'memcpy', 'memset', 'serial_write_all', 'strcmp'}:
        raise ValueError(('unexpected freestanding dependencies', symbols))

    def test(name, source, options, cases, reason=None):
        target = out / name
        execute(name + '-build', [*flags, *options, HOST, source, '-o', target])
        for case in cases:
            actual = execute(name + '-' + case, [target, case], reason)
            prefix = 'depth=13 passes=12 ' if name == 'probe' else ''
            if reason is None and actual != prefix + 'TASK_SAMPLER PASS case=' + case + '\n':
                raise ValueError((name, case, actual))

    for mode, extra in MODES.items():
        test(mode, METRICS, extra, CASES)
    test('unsafe-control', METRICS, ['-DHOBBYOS_ACCOUNT_NEGATIVE_UNSAFE_MULDIV=1'],
         ['arithmetic'])
    data = (ROOT / METRICS).read_text()
    probe = out / 'probe.c'
    probe.write_text(instrument(data))
    test('probe', probe, ['-DSAMPLER_PROBES'], ['pressure'])
    for name, old, new, case, reason in MUTANTS:
        path = out / (name + '.c')
        linear = name == 'linear'
        path.write_text(replace_once(probe.read_text() if linear else data, old, new))
        test(name, path, ['-DSAMPLER_PROBES'] if linear else [], [case], reason)
    if before != hashes():
        raise ValueError('sampler inputs changed during execution')
    receipt = dict(status='PASS', inputs=before, commands=commands, cases=CASES,
                   modes=list(MODES), mutants=len(MUTANTS), guest_boots=0)
    (out / 'receipt.json').write_text(json.dumps(receipt, indent=2) + '\n')
    print(f'TASK_SAMPLER PASS hosted={len(MODES) * len(CASES)} '
          f'controls=2 rejected={len(MUTANTS)} guest_boots=0')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    run(parser.parse_args().output)
