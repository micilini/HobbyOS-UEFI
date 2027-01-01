#!/usr/bin/env python3
"""Exercise the x86 keyboard observer and its real queues in a deterministic host."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
CORE = Path('kernel/src/core')
DRIVERS = Path('kernel/src/drivers')
HOST = Path('scripts/input-timing-host.c')
UNITS = {'TIMING_UNIT': CORE/'input_timing.c', 'QUEUE_UNIT': CORE/'input_queue.c',
         'KEYBOARD_UNIT': DRIVERS/'keyboard.c'}
REQUIRED = {HOST, CORE/'input_router.c', *UNITS.values(), Path(__file__).resolve().relative_to(ROOT)}
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}
# Values are the observer's raw admissions, presentations and queue wake attempts.
CASES = {
    'usb': (4, 4, 8), 'poll': (4, 4, 8), 'edges': (4, 4, 8), 'ps2': (2, 2, 4),
    'taken': (2, 2, 4), 'rebind': (2, 2, 4), 'untimed': (1, 1, 2), 'invalid-ticket': (0, 0, 0),
    'burst': (160, 160, 320), 'modal': (1, 1, 2), 'stale': (1, 0, 1), 'identity': (1, 0, 2),
    'service': (1, 0, 1), 'capacity': (161, 0, 161), 'consumer': (1, 0, 2), 'loss': (1, 0, 512),
    'epoch': (1, 1, 2), 'stop': (1, 1, 2),
    **dict.fromkeys(('command', 'worker', 'cause', 'poll-irq', 'clock', 'stamps'), (0, 0, 0)),
    **dict.fromkeys(('skip-fifo', 'skip-wake', 'skip-take', 'bad-sequence', 'bad-action',
                     'duplicate', 'wrong-queue'), (1, 0, 0)),
    **dict.fromkeys(('out-of-order', 'empty', 'wrong-frame', 'redraw', 'missing-draw'), (2, 0, 4)),
}
MUTATIONS = (
    ('cause', 'TIMING_UNIT', 'cause != INPUT_USB_IRQ && cause != INPUT_USB_POLL', 'false',
     'cause', 'cause'),
    ('poll', 'TIMING_UNIT', 'g_input_timing.poll && cause != INPUT_USB_POLL', 'false',
     'poll-irq', 'cause'),
    ('coalesced', 'TIMING_UNIT', 'id = i+1;', 'id = 1;', 'usb', 'coalescing'),
    ('latest-id', 'TIMING_UNIT', 'uint64_t id = ticket >> 32;',
     'uint64_t id = ticket ? g_input_timing.posted : 0;', 'taken', 'taken_a'),
    ('stale-id', 'TIMING_UNIT', 'prior = __atomic_exchange_n(pending, ticket,',
     'prior = __atomic_exchange_n(pending, (prior & ~UINT64_C(0xffffffff)) | binding,',
     'rebind', 'replace_binding'),
    ('stale-binding', 'TIMING_UNIT', 'prior = __atomic_exchange_n(pending, ticket,',
     'prior = __atomic_exchange_n(pending, (id << 32) | (uint32_t)prior,',
     'rebind', 'replace_binding'),
    ('replace-first', 'TIMING_UNIT', 'if ((uint32_t)prior != binding)',
     'if (prior != binding)', 'rebind', 'same_binding'),
    ('narrow-binding', 'TIMING_UNIT', 'ticket = (id << 32) | binding;',
     'ticket = (id << 32) | (uint16_t)binding;', 'rebind', 'replace_binding'),
    ('second-wake', 'TIMING_UNIT', 'return !prior;', 'return !prior || (uint32_t)prior != binding;',
     'rebind', 'replace_binding'),
    ('untimed-first', 'TIMING_UNIT', 'if ((uint32_t)prior != binding)',
     'if ((uint32_t)prior != binding || !(prior >> 32))', 'untimed', 'untimed_first'),
    ('closed-post', 'TIMING_UNIT', 'if (start.ns && enabled())', 'if (start.ns)',
     'untimed', 'closed_binding'),
    ('service', 'TIMING_UNIT', 'r->service = id;', 'r->service = 0;', 'usb', 'source'),
    ('origin', 'TIMING_UNIT', 'r->stamp[ORIGIN] = work->start;', 'r->stamp[ORIGIN] = work->service;',
     'usb', 'coalescing'),
    ('generation', 'TIMING_UNIT', 'r->generation != k.generation',
     '(uint32_t)r->generation != (uint32_t)k.generation', 'identity', 'generation'),
    *(('drop-'+field, 'TIMING_UNIT', f'r->{field} != k.{field}', 'false', 'identity', field)
      for field in ('source', 'controller', 'slot', 'type', 'usage', 'repeated', 'value')),
    ('modifiers', 'TIMING_UNIT', ' || k.modifiers', '', 'identity', 'modifiers'),
    ('admission', 'TIMING_UNIT', ' || !r->stamp[step-1].ns', '', 'skip-fifo', 'order'),
    ('sequence', 'TIMING_UNIT', 'sequence != v->sequence',
     '(uint32_t)sequence != (uint32_t)v->sequence', 'bad-sequence', 'order'),
    ('duplicate', 'TIMING_UNIT', ' || r->stamp[step].ns', '', 'duplicate', 'order'),
    ('dequeue', 'TIMING_UNIT', '!r->stamp[SECOND_QUEUE + INPUT_TAKE].ns', 'false',
     'skip-take', 'order'),
    ('presentation', 'TIMING_UNIT', 'key.timing != g_input_timing.presented + 1 ||', '',
     'out-of-order', 'presentation_order'),
    ('owner', 'TIMING_UNIT', 's.task.id == r->queue[1].task',
     '(uint32_t)s.task.id == (uint32_t)r->queue[1].task', 'usb', 'foreign_glyph'),
    ('lifecycle', 'TIMING_UNIT', 's.task.lifecycle_generation == r->queue[1].generation',
     '(uint32_t)s.task.lifecycle_generation == (uint32_t)r->queue[1].generation',
     'usb', 'foreign_glyph'),
    ('empty', 'TIMING_UNIT', 'g_input_timing.level && !r->glyphs', 'false', 'empty', 'empty'),
    ('loss', 'TIMING_UNIT', 't->seen != t->presented ||', '', 'stale', 'lost'),
    ('epoch', 'TIMING_UNIT', 't->epoch != clocksource_epoch() ||', '', 'epoch', 'finish'),
    ('posts', 'TIMING_UNIT', 'i >= MAX_POSTS', 'i >= MAX_POSTS-1', 'stamps', 'last_post'),
    ('capacity', 'TIMING_UNIT', 'i >= MAX_KEYS', 'i >= MAX_KEYS-1', 'capacity', 'last_key'),
    ('wake', 'QUEUE_UNIT', 'INPUT_WAKE, entry.queue_sequence, wake == SCHED_WAKE_WON',
     'INPUT_WAKE, entry.queue_sequence, false', 'usb', 'sequence'),
    ('repeat', 'KEYBOARD_UNIT', 'now_ms >= p->repeat_next_ms', 'now_ms + 1 >= p->repeat_next_ms',
     'usb', 'early_repeat'),
)


def check(condition, label):
    if not condition:
        raise ValueError(label)


def mutation(macro, old, new):
    source = (ROOT/UNITS[macro]).read_text()
    check(source.count(old) == 1, 'ambiguous mutation '+old)
    return source.replace(old, new)


def replay(folder):
    def verify(label, expected=b'', reason=None):
        row = json.loads((folder/(label+'.json')).read_text())
        err = f'TIMING_FAIL {reason}\n'.encode() if reason else b''
        check(row['status'] == int(bool(reason)) and (folder/(label+'.stderr')).read_bytes() == err,
              'diagnostic '+label)
        check((folder/(label+'.stdout')).read_bytes() == expected, 'output '+label)

    hashes = json.loads((folder/'sources.json').read_text())
    check(set(map(str, REQUIRED)) <= hashes.keys(), 'absent dependencies')
    for name, expected in hashes.items():
        file = (ROOT/name).resolve()
        check(file.is_relative_to(ROOT) and hashlib.sha256(file.read_bytes()).hexdigest() == expected,
              'source drift '+name)
    for name in MODES:
        verify(name+'-build')
        for case, (keys, shown, wakes) in CASES.items():
            verify(name+'-'+case, f'PASS {case} keys={keys} presented={shown} wakes={wakes}\n'.encode())
    for name, macro, old, new, _, reason in MUTATIONS:
        check((folder/(name+'.c')).read_text() == mutation(macro, old, new), 'source '+name)
        verify(name+'-build')
        verify(name, reason=reason)
    return dict(status='PASS', executions=len(CASES)*len(MODES), cases=list(CASES), modes=list(MODES),
                mutants=[x[0] for x in MUTATIONS])


def run(folder):
    folder.mkdir(parents=True)
    env = dict(os.environ, TMPDIR=str(folder), LC_ALL='C', ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1')
    flags = ['gcc', '-O2', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-fno-builtin', '-no-pie',
             '-Wl,--gc-sections', '-ffunction-sections', '-fdata-sections', '-DHOBBYOS_SELFTEST=1',
             '-DHOBBYOS_INPUT_TIMING=1', '-DHOBBYOS_IRQ_LATENCY=0', '-DHOBBYOS_LOCK_VALIDATOR=0',
             '-iquote', str(CORE), '-iquote', str(DRIVERS)]
    deps = subprocess.check_output([*flags, '-MM', '-MT', 'unit', HOST], cwd=ROOT, env=env, text=True)
    files = {(ROOT/p).resolve().relative_to(ROOT) for p in deps.split() if p.endswith(('.h', '.c'))}
    files.add(Path(__file__).resolve().relative_to(ROOT))
    check(REQUIRED <= files, 'dependencies')
    hashes = {str(f): hashlib.sha256((ROOT/f).read_bytes()).hexdigest() for f in sorted(files)}
    (folder/'sources.json').write_text(json.dumps(hashes, indent=2)+'\n')

    def execute(label, command, reason=None):
        argv = list(map(str, command))
        result = subprocess.run(argv, cwd=ROOT, env=env, capture_output=True, timeout=45)
        (folder/(label+'.stdout')).write_bytes(result.stdout)
        (folder/(label+'.stderr')).write_bytes(result.stderr)
        (folder/(label+'.json')).write_text(json.dumps(dict(argv=argv, status=result.returncode))+'\n')
        check(result.returncode == int(bool(reason)), label+': '+result.stderr.decode()[-400:])

    for name, options in MODES.items():
        binary = folder/name
        execute(name+'-build', [*flags, *options, HOST, '-o', binary])
        for case in CASES:
            execute(name+'-'+case, [binary, case])
    for name, macro, old, new, case, reason in MUTATIONS:
        path = folder/(name+'.c')
        path.write_text(mutation(macro, old, new))
        binary = folder/name
        execute(name+'-build', [*flags, f'-D{macro}="{path}"', HOST, '-o', binary])
        execute(name, [binary, case], reason)
    result = replay(folder)
    (folder/'receipt.json').write_text(json.dumps(result, indent=2)+'\n')
    return result


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    arg = parser.add_mutually_exclusive_group(required=True)
    arg.add_argument('--output', type=Path)
    arg.add_argument('--replay', type=Path)
    args = parser.parse_args()
    if args.output:
        result = run(args.output.resolve())
    else:
        result = replay(args.replay.resolve())
        check(result == json.loads((args.replay/'receipt.json').read_text()), 'receipt mismatch')
    print('INPUT_TIMING_HOST PASS', result['executions'], len(result['mutants']))
