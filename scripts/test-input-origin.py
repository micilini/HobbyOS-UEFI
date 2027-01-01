#!/usr/bin/env python3
"""Exercise HID to consumer handoff across queue pressure, detach and modal transitions."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import signal
import subprocess

ROOT = Path(__file__).resolve().parents[1]
CORE = Path('kernel/src/core')
QUEUE = CORE/'input_queue.c'
ROUTER = CORE/'input_router.c'
KEYS = Path('kernel/src/drivers/keyboard.c')
HOST = Path('scripts/input-origin-host.c')
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}
CASES = {'fifo': (514, 0), 'default': (2, 0), 'modal': (2, 0),
         'blocked': (2, 2), 'pressure': (256, 0), 'malformed': (2, 0)}
MUTATIONS = (
    ('admission', QUEUE, '!keyboard_source_current(event)', 'false', 'fifo', '==INPUT_QUEUE_PUSH_STALE'),
    ('delivery', QUEUE, '!keyboard_source_current(entry.event)', 'false', 'blocked', 'waits==2'),
    ('slot', QUEUE, 'event.slot < 64', 'event.slot <= 64', 'malformed', 'snapshot().invalid==9'),
    ('sequence', QUEUE, '.queue_sequence = queue->next_sequence++', '.queue_sequence = ++queue->next_sequence',
     'default', 'e.queue_sequence==2'),
    ('census', QUEUE, 'queue->pops + queue->stale_pops +', 'queue->pops +', 'modal', 'input_router_validate'),
    ('full', QUEUE, 'queue->drops++;', 'queue->drops+=2;', 'pressure', 'd.default_queue.drops==1'),
    ('route', ROUTER, 'g_router.stale_sources++;', 'g_router.invalid_events++;', 'modal', 'd.stale_sources==1'),
    ('transition', ROUTER, 'g_router.modal_drained += result.modal_drained;\n    g_router.end_transitions', 'g_router.modal_drained += 1;\n    g_router.end_transitions',
     'pressure', 'd.modal_tail_dropped==128'),
    ('destination', ROUTER, 'destination = INPUT_DEST_MODAL;', 'destination = INPUT_DEST_DEFAULT;',
     'modal', 'e.destination=='),
)


def run(output):
    output = output.resolve()
    output.mkdir(parents=True)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    env = dict(os.environ, TMPDIR=str(output), LC_ALL='C',
               ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1')
    files = [HOST, QUEUE, ROUTER, KEYS, Path('scripts/test-input-origin.py')]
    files += sorted(p.relative_to(ROOT) for base in ('kernel', 'shared') for p in (ROOT/base).rglob('*.h'))

    def inventory():
        return {str(p): hashlib.sha256((ROOT/p).read_bytes()).hexdigest() for p in files}

    def execute(label, cmd, expected=None):
        cmd = [str(value) for value in cmd]
        r = subprocess.run(cmd, cwd=ROOT, env=env, timeout=30, capture_output=True)
        (output/(label+'.json')).write_text(json.dumps(dict(argv=cmd, exit=r.returncode))+'\n')
        (output/(label+'.out')).write_bytes(r.stdout)
        (output/(label+'.err')).write_bytes(r.stderr)
        if expected is None:
            ok = not r.returncode and not r.stderr
        else:
            ok = (r.returncode == -signal.SIGABRT and expected.encode() in r.stderr and
                  b'Assertion' in r.stderr and not r.stdout)
        if not ok:
            raise ValueError((label, expected, r.returncode, r.stderr[-1000:]))
        return r.stdout.decode('ascii')

    initial = inventory()
    (output/'sources.json').write_text(json.dumps(initial, indent=2)+'\n')
    flags = ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
             '-fno-pie', '-no-pie', '-DHOBBYOS_MAX_CPUS=2048u', '-DHOBBYOS_IRQ_LATENCY=0',
             '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections', '-fno-builtin',
             '-DHOBBYOS_SELFTEST=1', '-iquote', CORE]
    records = {}
    for mode, options in MODES.items():
        binary = output/mode
        execute(mode+'-build', [*flags, *options, HOST, '-o', binary])
        records[mode] = {}
        for name, (wakes, waits) in CASES.items():
            text = execute(mode+'-'+name, [binary, name])
            if text != f'INPUT_ORIGIN case={name} wakes={wakes} waits={waits} PASS\n':
                raise ValueError((mode, name, text))
            records[mode][name] = text.strip()

    rejected = {}
    for name, source, before, after, case, reason in MUTATIONS:
        body = (ROOT/source).read_text()
        if body.count(before) != 1:
            raise ValueError(('mutation source', name))
        mutant = output/(name+'.c')
        mutant.write_text(body.replace(before, after))
        macro = 'QUEUE_UNIT' if source == QUEUE else 'ROUTER_UNIT'
        binary = output/('fault-'+name)
        execute('fault-'+name+'-build', [*flags, f'-D{macro}="{mutant}"', HOST, '-o', binary])
        execute('fault-'+name, [binary, case], reason)
        rejected[name] = dict(source=str(source), case=case, assertion=reason)
    if inventory() != initial:
        raise ValueError('inputs changed during execution')
    result = dict(status='PASS', controllers=2, guest_boots=0, actual_executions=len(MODES)*len(CASES),
                  builds=records, refused_mutations=rejected,
                  authority='Actual keyboard, input queue and router. Scheduling, spinlocks and I/O substituted.')
    (output/'results.json').write_text(json.dumps(result, indent=2)+'\n')
    print(f'INPUT_ORIGIN PASS {len(CASES)} cases x {len(MODES)} builds, {len(rejected)} refused mutations')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path, help='new directory for binaries and logs')
    run(parser.parse_args().output)
