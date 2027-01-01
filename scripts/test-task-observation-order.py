#!/usr/bin/env python3
"""Check sorted observation members, original row ownership and bounded work."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
UNIT = Path('kernel/src/core/task_observation_cut.c')
HOST = Path('scripts/task-observation-order-host.c')
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}
CASES = {'ordered': (17, 0), 'inverted': (17, 0), 'shuffled': (17, 0),
         'permutations': (5913, 0), 'malformed': (1, 10)}
MUTANTS = (
    ('capacity', 'count>TASK_OBSERVATION_CAPACITY', 'count>=TASK_OBSERVATION_CAPACITY',
     'ordered', 'prepare'),
    ('duplicate', 'handle,handle)>=0) ordered=false;', 'handle,handle)>0) ordered=false;',
     'malformed', 'adjacent_duplicate'),
    ('nonadjacent', 'if (!compare(cut->members[i-1u].handle,cut->members[i].handle))',
     'if (i+1u==count && !compare(cut->members[i-1u].handle,cut->members[i].handle))',
     'malformed', 'distant_duplicate'),
    ('generation', 'a.lifecycle_generation != b.lifecycle_generation',
     '(uint32_t)a.lifecycle_generation != (uint32_t)b.lifecycle_generation', 'ordered', 'prepare'),
    ('child', 'members[child+1u].handle)<0', 'members[child+1u].handle)>0',
     'inverted', 'order'),
    ('skip-heap', 'if (!ordered && status==TASK_OBSERVE_OK)',
     'if (false && !ordered && status==TASK_OBSERVE_OK)', 'inverted', 'order'),
    ('position', '{handle,i}', '{handle,0}', 'ordered', 'source_index'),
    ('saved', 'saved[cut->members[middle].index]', 'saved[middle]', 'inverted', 'preserve_index'),
    ('fast-path', 'bool ordered=true;', 'bool ordered=false;', 'ordered', 'fast_path'),
    ('linear-find', 'middle=low+(high-low)/2u;', 'middle=low;', 'ordered', 'lookup_bound'),
)


def replace_once(text, old, new):
    if text.count(old) != 1:
        raise ValueError(('cut source anchor', old))
    return text.replace(old, new)


def instrument(text):
    text = 'unsigned comparisons, sifts, depth;\n' + text
    for anchor, prefix in (
            ('if (a.id != b.id)', '++comparisons;'),
            ('task_observation_member_t moving=members[root];', '++sifts; unsigned steps=0;'),
            ('uint32_t child=root*2u+1u;', 'if (++steps > depth) depth=steps;')):
        text = replace_once(text, anchor, prefix + '\n        ' + anchor)
    return text


def run(output):
    output = output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    env = dict(os.environ, LC_ALL='C', TMPDIR=str(output),
               ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1')
    commands = {}

    def execute(label, args, failure=None):
        cmd = [str(arg) for arg in args]
        r = subprocess.run(cmd, cwd=ROOT, env=env, capture_output=True, timeout=30)
        commands[label] = dict(argv=cmd, exit=r.returncode, expected_failure=failure)
        (output / (label + '.json')).write_text(json.dumps(commands[label]) + '\n')
        (output / (label + '.out')).write_bytes(r.stdout)
        (output / (label + '.err')).write_bytes(r.stderr)
        if failure is None:
            ok = not r.returncode and not r.stderr
        else:
            ok = r.returncode == 1 and not r.stdout and r.stderr == (
                'CUT_ORDER_FAIL ' + failure + '\n').encode()
        if not ok:
            raise ValueError((label, r.returncode, failure, r.stderr[-500:]))
        return r.stdout.decode('ascii')

    deps = execute('dependencies', ['gcc', '-MM', HOST, UNIT])
    files = {Path(__file__).resolve().relative_to(ROOT)}
    files.update((ROOT / f).resolve().relative_to(ROOT)
                 for f in deps.split() if f.endswith(('.c', '.h')))

    def hashes():
        return {str(p): hashlib.sha256((ROOT / p).read_bytes()).hexdigest() for p in sorted(files)}

    before = hashes()
    (output / 'sources.json').write_text(json.dumps(before, indent=2) + '\n')
    flags = ['gcc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror',
             '-fno-pie', '-no-pie', '-iquote', UNIT.parent]

    def test(name, source, options, cases, failure=None):
        binary = output / name
        execute(name + '-build', [*flags, *options, HOST, source, '-o', binary])
        for case in cases:
            actual = execute(name + '-' + case, [binary, case], failure)
            accepted, refused = CASES[case]
            expected = (f'CUT_ORDER PASS case={case} capacity=3584 '
                        f'accepted={accepted} refused={refused}\n')
            if failure is None and actual != expected:
                raise ValueError((name, case, expected, actual))

    for mode, extra in MODES.items():
        test(mode, UNIT, extra, CASES)
    data = (ROOT / UNIT).read_text()
    probe = output / 'probe.c'
    probe.write_text(instrument(data))
    test('probe', probe, ['-DCUT_ORDER_PROBES'], CASES)
    for name, old, new, case, reason in MUTANTS:
        path = output / (name + '.c')
        counts = name in ('fast-path', 'linear-find')
        path.write_text(replace_once(probe.read_text() if counts else data, old, new))
        test(name, path, ['-DCUT_ORDER_PROBES'] if counts else [], [case], reason)
    if before != hashes():
        raise ValueError('observation inputs changed during execution')
    receipt = dict(status='PASS', inputs=before, commands=commands, cases=CASES,
                   modes=list(MODES), mutants=len(MUTANTS), guest_boots=0)
    (output / 'receipt.json').write_text(json.dumps(receipt, indent=2) + '\n')
    print(f'CUT_ORDER PASS hosted={len(MODES) * len(CASES)} '
          f'probes={len(CASES)} rejected={len(MUTANTS)} guest_boots=0')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    run(parser.parse_args().output)
