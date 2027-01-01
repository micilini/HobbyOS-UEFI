#!/usr/bin/env python3
"""Exercise the real device registry, including dependency and ownership faults."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import subprocess

ROOT = Path(__file__).resolve().parents[1]
REGISTRY = Path('kernel/src/drivers/device_registry.c')
HOST = Path('scripts/device-registry-host.c')
SOURCES = (REGISTRY, REGISTRY.with_suffix('.h'), HOST, Path('scripts/test-device-registry.py'),
           Path('kernel/src/memory/physical_layout.h'))
CASES = ('states', 'exclusive', 'failed', 'intervals', 'delayed', 'late-cycle',
         'graphs', 'depth', 'capacity', 'publication')
MODES = {
    'normal': [],
    'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
    'asan': ['-fsanitize=address', '-fno-omit-frame-pointer'],
}
# Change only private copies. An intended control must compile, reach the named
# check and exit normally with the harness's failure status.
MUTANTS = {
    'overlap': ('if (overlaps(&d->resources[j]', 'if (!other->claimed && overlaps(&d->resources[j]',
                'exclusive', '!device_registry_begin(2)'),
    'adjacent': ('a->first < b->first + b->bytes', 'a->first <= b->first + b->bytes',
                 'exclusive', 'device_registry_begin(id)'),
    'failed-release': ('d->state = success ?', 'if (!success) d->claimed = false;\n    d->state = success ?',
                       'failed', 'get(1)->claimed && get(1)->owner == 1'),
    'interrupt-alias': ('a->kind == b->kind &&', '(a->kind == b->kind || (a->kind == DEVICE_GSI && '
                        'b->kind == DEVICE_VECTOR)) &&', 'intervals', 'device_registry_begin(id)'),
    'wrap': ('bytes <= limit - first', 'first + bytes <= limit', 'intervals',
             '!device_registry_request(id, bad[i].kind, bad[i].first, bad[i].bytes)'),
    'missing': ('if (s && s->state == DEVICE_READY)', 'if (!s || s->state == DEVICE_READY)',
                'delayed', '!device_registry_begin(1)'),
    'graph-stale': ('graph_changed = true;', 'graph_changed = false;', 'late-cycle',
                    'get(2)->reason == DEVICE_DEPENDENCY_CYCLE && get(3)->reason == DEVICE_DEPENDENCY_CYCLE'),
    'self-cycle': ('v->self_loop = true;', 'v->self_loop = false;', 'graphs',
                   '(get(id)->reason == DEVICE_DEPENDENCY_CYCLE) == cycle[id]'),
    'generation': ('devices[count].generation = count + 1;', 'devices[count].generation = 1;',
                   'capacity', 'd && d->generation == i + 1 && get(d->id) == d'),
    'late-add': ('if (device_registry_frozen() || !id', 'if (!id', 'states', '!device_registry_add(3)'),
}


def run(out):
    out = out.resolve()
    out.mkdir(parents=True)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    env = dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1', LC_ALL='C', TMPDIR=str(out))

    def save(label, content):
        (out / (label + '.json')).write_text(json.dumps(content, indent=2) + '\n')

    def hashes(base):
        return {str(p): hashlib.sha256((base / p).read_bytes()).hexdigest() for p in SOURCES}

    snapshot = out / 'sources'
    for p in SOURCES:
        (snapshot / p).parent.mkdir(parents=True, exist_ok=True)
        (snapshot / p).write_bytes((ROOT / p).read_bytes())
    initial = hashes(snapshot)
    save('sources', initial)

    def execute(label, args, *, witness=None):
        argv = list(map(str, args))
        try:
            result = subprocess.run(argv, cwd=ROOT, env=env, capture_output=True, timeout=25)
            code, stdout, stderr = result.returncode, result.stdout, result.stderr
        except subprocess.TimeoutExpired as error:
            code, stdout, stderr = 'TIMEOUT', error.stdout or b'', error.stderr or b''
        (out / (label + '.out')).write_bytes(stdout)
        (out / (label + '.err')).write_bytes(stderr)
        save(label, dict(argv=argv, exit=code, witness=witness))
        expected = f'check failed: {witness}\n'.encode('ascii') if witness else b''
        if code != (97 if witness else 0) or stderr != expected or (witness and stdout):
            raise ValueError((label, code, stdout[-300:], stderr[-800:]))
        return stdout

    flags = ['gcc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-fno-builtin', '-g',
             '-fno-pie', '-no-pie']
    obj = out / 'registry.o'
    execute('freestanding', [*flags, '-ffreestanding', '-fno-stack-protector', '-mno-red-zone',
                             '-fstack-usage', '-Wframe-larger-than=256', '-c', REGISTRY, '-o', obj])
    if execute('references', ['nm', '-u', obj]):
        raise ValueError('unexpected external dependency')
    frames = [line.split('\t') for line in obj.with_suffix('.su').read_text().splitlines()]
    if not frames or any(kind != 'static' or int(size) > 256 for _, size, kind in frames):
        raise ValueError('unbounded or oversized frame')
    execute('footprint', ['size', obj])
    for mode, options in MODES.items():
        binary = out / mode
        execute(mode + '-build', [*flags, '-pthread', *options, HOST, REGISTRY, '-o', binary])
        for case in CASES:
            raw = execute(mode + '-' + case, [binary, case])
            if raw != f'PASS {case}\n'.encode('ascii'):
                raise ValueError((mode, case, raw))

    original = (snapshot / REGISTRY).read_text()
    for fault, (before, after, case, witness) in MUTANTS.items():
        if original.count(before) != 1:
            raise ValueError('ambiguous mutation: ' + fault)
        label = 'mutant-' + fault
        binary = out / label
        source = binary.with_suffix('.c')
        source.write_text(original.replace(before, after))
        execute(label + '-build', [*flags, '-pthread', '-I', REGISTRY.parent, HOST, source, '-o', binary])
        execute(label, [binary, case], witness=witness)

    if hashes(ROOT) != initial:
        raise ValueError('sources changed')
    receipt = dict(status='PASS', hosted=len(CASES)*len(MODES), modes=list(MODES), cases=list(CASES),
                   negative=list(MUTANTS), graphs_per_mode=512, max_depth=1537, readers=4,
                   largest_frame=max(int(size) for _, size, _ in frames), external_symbols=[],
                   authority='hosted production registry only')
    save('receipt', receipt)
    print(json.dumps(receipt))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    run(parser.parse_args().output)
