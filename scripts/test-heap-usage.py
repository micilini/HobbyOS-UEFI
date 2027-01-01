#!/usr/bin/env python3
"""Run actual heap ownership, exact byte accounting and concurrent lifetime tests."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import signal
import subprocess

ROOT = Path(__file__).resolve().parents[1]
MEMORY = Path('kernel/src/memory')
SOURCES = ('scripts/heap-usage-host.c', 'kernel/src/utils/bitmap.c', 'kernel/src/core/lock_graph.c')
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}
CASES = 'cache last-slot aligned padding pressure levels lifetime saturation partial retirement churn'.split()

# Each control changes a production operation. Require the intended rejection
# from the unchanged fixture, including the panic reason when applicable.
MUTATIONS = [
    ('shared', 'heap.c', 'return heap_allocate(size, 0, size, true);',
     'return heap_allocate(size, 0, size, false);', 'cache', 'REFUSED task-live'),
    ('cache-hit', 'heap.c', 'heap_charge(object_block(key), requested, requested, token, slot);',
     'if (!requested) heap_charge(object_block(key), requested, requested, token, slot);',
     'cache', 'REFUSED heap-total'),
    ('retire', 'heap.c', 'heap_uncharge(b, slot);', '(void)slot;', 'cache', 'REFUSED task-live'),
    ('truncate-owner', 'heap.c', '(uint16_t)(slot * OBJECTS_PER_CPU + cls * CACHE_WIDTH + i)',
     '(uint16_t)((uint8_t)slot * OBJECTS_PER_CPU + cls * CACHE_WIDTH + i)',
     'last-slot', 'REFUSED retired-local'),
    ('aligned', 'heap.c', 'heap_allocate(raw_size, alignment, size, false)',
     'heap_allocate(raw_size, alignment, raw_size, false)', 'aligned', 'REFUSED task-live'),
    ('padding', 'heap_usage.h', 'size_t extra = b->charge >> 12;', 'size_t extra = b->charge >> 13;',
     'padding', 'panic HEAP: live byte underflow'),
    ('tail', 'heap_usage.h', 'extra += b->extent_info;', 'extra += b->extent_info / 2;',
     'padding', 'panic HEAP: live byte underflow'),
    ('peak', 'heap_usage.h', 'USAGE_WRITE(a->peak, live);', 'USAGE_WRITE(a->peak, live + 1);',
     'levels', 'REFUSED task-peak'),
    ('old-peak', 'heap_usage.h', 'USAGE_WRITE(a->peak, 0);', '(void)0;',
     'lifetime', 'REFUSED task-peak'),
    ('no-reference', 'heap_usage.h', '__atomic_fetch_add(&a->references, 1, __ATOMIC_RELAXED);',
     '(void)0;', 'lifetime', 'panic HEAP: recycled live account'),
    ('old-generation', 'heap_usage.h', 'USAGE_WRITE(a->generation, 0);', '(void)0;',
     'lifetime', 'REFUSED unavailable-task'),
    ('unstable', 'heap_usage.h', 'if (seq & 1) continue;', 'if (seq & 2) continue;',
     'partial', 'REFUSED unavailable-task'),
    ('total-cut', 'heap_usage.h', 'a.acquired - a.released <= reserved)',
     'a.acquired - a.released <= reserved + 1)', 'partial', 'REFUSED torn-total'),
    ('late-return', 'heap_usage.h', 'heap_traffic(cpu)->released, bytes, __ATOMIC_RELEASE',
     'heap_traffic(cpu)->released, bytes - 1, __ATOMIC_RELEASE', 'levels', 'REFUSED heap-total')
]


def run(folder):
    folder.mkdir(parents=True)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    env = dict(os.environ, TMPDIR=str(folder), LC_ALL='C', ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1')
    flags = ['gcc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O2', '-g', '-pthread',
             '-fno-pie', '-no-pie', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
             '-DHOBBYOS_SELFTEST=1', '-DHOBBYOS_LOCK_VALIDATOR=1']
    common = ['-Ikernel/src', '-iquote', str(MEMORY), *SOURCES]
    deps = subprocess.check_output([*flags, '-MM', '-MT', 'unit', *common], cwd=ROOT, env=env, text=True)
    files = {(ROOT/p).resolve().relative_to(ROOT) for p in deps.split() if p not in ('unit:', '\\')}
    files.add(Path(__file__).resolve().relative_to(ROOT))

    def hashes():
        return {str(p): hashlib.sha256((ROOT/p).read_bytes()).hexdigest() for p in sorted(files)}

    def invoke(label, cmd, expected='', refusal=''):
        result = subprocess.run(cmd, env=env, cwd=ROOT, timeout=45, capture_output=True)
        (folder/(label+'.stdout')).write_bytes(result.stdout)
        (folder/(label+'.stderr')).write_bytes(result.stderr)
        (folder/(label+'.json')).write_text(json.dumps(dict(argv=cmd, status=result.returncode)))
        status = -signal.SIGABRT if refusal.startswith('panic ') else (41 if refusal else 0)
        if (result.returncode != status or result.stdout != expected.encode() or
                result.stderr != (refusal+'\n' if refusal else '').encode()):
            raise RuntimeError(f'unexpected result in {label}: {result.returncode} {result.stderr[-512:]!r}')

    start = hashes()
    (folder/'sources.json').write_text(json.dumps(start, indent=2)+'\n')
    for mode, options in MODES.items():
        executable = str(folder/mode)
        invoke(mode+'-build', [*flags, *options, *common, '-o', executable])
        for case in CASES:
            invoke(mode+'-'+case, [executable, case], f'PASS heap usage {case}\n')

    for name, filename, before, after, case, refusal in MUTATIONS:
        target = folder/name
        (target/'memory').mkdir(parents=True)
        for unit in ('heap.c', 'heap_usage.h'):
            source = (ROOT/MEMORY/unit).read_text()
            if unit == filename:
                if source.count(before) != 1:
                    raise RuntimeError('mutation anchor '+name)
                source = source.replace(before, after)
            (target/'memory'/unit).write_text(source)
        executable = str(target/'test')
        invoke(name+'-build', [*flags, '-I'+str(target), *common, '-o', executable])
        invoke(name+'-control', [executable, case], refusal=refusal)

    if hashes() != start:
        raise RuntimeError('inputs changed')
    result = dict(status='PASS', modes=list(MODES), cases=CASES, controls=[m[0] for m in MUTATIONS])
    (folder/'receipt.json').write_text(json.dumps(result, indent=2)+'\n')
    print(json.dumps(result))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    run(parser.parse_args().output.resolve())
