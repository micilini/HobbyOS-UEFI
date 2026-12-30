#!/usr/bin/env python3
"""Run actual-C acquisition fixtures and independent serial waiter controls."""
import os
import subprocess
import tempfile
from pathlib import Path

import irq_latency_pairs as pairs

ROOT = Path(__file__).resolve().parents[1]


def hosted():
    with tempfile.TemporaryDirectory(prefix='irq-poll-') as tmp:
        for order in (0, 1):
            for extra in ([], ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
                          ['-fsanitize=address']):
                exe = Path(tmp) / 'calibration'
                subprocess.run([
                    'gcc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror',
                    '-g', '-fno-pie', '-no-pie', *extra, '-DIRQ_LATENCY_HOSTED_CLOCK=1',
                    '-DHOBBYOS_IRQ_LATENCY=1', '-DHOBBYOS_SERIAL_PROOF_DIAGNOSTIC=1',
                    '-DHOBBYOS_IRQ_LOCAL_TSC_ORDER=' + str(order),
                    'scripts/irq-latency-calibration-host.c',
                    'kernel/src/core/irq_latency_calibration.c', 'kernel/src/core/irq_latency_time.c',
                    '-o', str(exe)], cwd=ROOT, check=True)
                subprocess.run([str(exe)], check=True, env={
                    **os.environ, 'ASAN_OPTIONS': 'detect_leaks=1:abort_on_error=1',
                    'UBSAN_OPTIONS': 'halt_on_error=1'})


def controls():
    method = 'hpet-pause-v1'
    def read(windows, headers, expected=True):
        raw = dict(WINDOW=windows, PAIRING=headers)
        return pairs.polling_summary(raw, 1, expected=expected)

    refused = []
    def reject(name, *args):
        try:
            read(*args)
        except ValueError:
            refused.append(name)
        else:
            raise AssertionError(name)

    headers = [dict(role=str(r), waiter=method) for r in range(2)]
    windows = [dict(role=str(r), index=str(i), acquisition='1', polls='4', pause_batches='3')
               for r in range(2) for i in range(64)]
    assert read(windows, headers)['roles'] == [
        dict(role=r, attempts=64, polls=256, pause_batches=192) for r in range(2)]
    legacy_headers = [dict(role=str(r)) for r in range(2)]
    old = [{k: v for k, v in row.items() if k not in ('polls', 'pause_batches')}
           for row in windows]
    assert read(old, legacy_headers, False) is None
    reject('missing method', old, legacy_headers)
    reject('wrong ELF', windows, headers, False)
    reject('missing poll counts', old, headers)
    reject('mixed methods', windows, [headers[0], legacy_headers[1]])
    reject('undeclared counts', windows, legacy_headers, False)
    reject('missing post window', windows[:-1], headers)
    reject('duplicate window', windows + [windows[0]], headers)
    for outcome, polls, batches in ((1,1,0), (1,2000000,122), (2,0,0), (3,2,1), (4,2000000,0)):
        row = dict(windows[0], acquisition=str(outcome), polls=str(polls), pause_batches=str(batches))
        read([row, *windows[1:]], headers)
    for outcome, polls, batches in ((1,0,0), (1,3,3), (2,1,0), (3,2,2), (4,1999999,0),
                                    (1,2000001,2), (1,150,123), (1,'02',0), (0,1,0)):
        row = dict(windows[0], acquisition=str(outcome), polls=str(polls), pause_batches=str(batches))
        reject((outcome, polls, batches), [row, *windows[1:]], headers)
    print('HPET poll ledger PASS, rejected', len(refused), 'mutations')


if __name__ == '__main__':
    if not __debug__:
        raise SystemExit('Run with assertions enabled')
    controls()
    hosted()
