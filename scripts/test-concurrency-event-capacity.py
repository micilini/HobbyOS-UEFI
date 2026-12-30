#!/usr/bin/env python3
"""Actual event storage/export conservation, fixed observed count and overflow."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
HEADER = 'kernel/src/core/concurrency_measurement.h'
RECORDER = 'kernel/src/core/concurrency_measurement.c'
EXPORTER = 'kernel/src/shell/commands/cmd_concurrency.c'


def run(output):
    output = output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    source = output / 'source'
    for directory in ('kernel', 'shared'):
        shutil.copytree(ROOT / directory, source / directory,
                        ignore=shutil.ignore_patterns('*.o', '*.d', '*.su'))
    (source / 'scripts').mkdir()
    driver = 'scripts/concurrency-event-host.c'
    shutil.copy2(ROOT / driver, source / driver)
    manifest = {str(p.relative_to(source)): hashlib.sha256(p.read_bytes()).hexdigest()
                for p in source.rglob('*') if p.is_file()}
    (output / 'source-manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    env = dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1')
    results = []

    def command(label, argv, expected=0):
        r = subprocess.run(argv, cwd=source, env=env, capture_output=True, timeout=90)
        (output / (label + '.out')).write_bytes(r.stdout)
        (output / (label + '.err')).write_bytes(r.stderr)
        row = dict(label=label, argv=argv, exit=r.returncode)
        (output / (label + '.json')).write_text(json.dumps(row, indent=2) + '\n')
        assert r.returncode == expected, (label, r.returncode, r.stderr.decode()[-2000:])
        return r

    mutations = {
        'small-storage': (HEADER, '#define CONCURRENCY_EVENT_CAPACITY 65536u',
                          '#define CONCURRENCY_EVENT_CAPACITY 32768u', 'observed population fits'),
        'lost-overflow': (RECORDER,
            'else __atomic_add_fetch(&g_concurrency.dropped, 1, __ATOMIC_RELAXED);\n    leave(token);',
            'else (void)0;\n    leave(token);', 'exact event overflow'),
        'accept-overflow': (EXPORTER,
            'return !snapshot->dropped && !snapshot->invalid && snapshot->begin_valid && snapshot->end_valid;',
            'return !snapshot->invalid && snapshot->begin_valid && snapshot->end_valid;', 'overflow export refusal'),
    }
    for mode, flags in [('normal', []), ('ubsan', ['-fsanitize=undefined', '-fno-sanitize-recover=all']),
                        ('asan', ['-fsanitize=address', '-fno-omit-frame-pointer'])]:
        for role in ('legacy', 'w1', *mutations):
            saved = None
            if role in mutations:
                name, before, after, assertion = mutations[role]
                path = source / name
                saved = path.read_text()
                assert saved.count(before) == 1
                path.write_text(saved.replace(before, after))
            try:
                label = mode + '-' + role
                binary = output / label
                argv = ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
                        '-fno-pie', '-no-pie', '-ffunction-sections', '-fdata-sections',
                        '-DHOBBYOS_SELFTEST=1', '-DHOBBYOS_CONCURRENCY_MEASURE=1',
                        '-DHOBBYOS_CONCURRENCY_WAKE_BATCHES=32',
                        *([] if role == 'legacy' else ['-DHOBBYOS_SERIAL_WORKLOAD_CONTROL=1']),
                        *flags, '-I', str(source), driver, RECORDER, 'kernel/src/libc/string.c',
                        '-Wl,--gc-sections', '-o', str(binary)]
                command(label + '-compile', argv)
                result = command(label, [str(binary), *(['--historical'] if role == 'legacy' else [])],
                                 42 if role in mutations else 0)
                if role in mutations:
                    assert result.stderr == ('EVENT_CAPACITY_ASSERT: ' + assertion + '\n').encode()
                else:
                    assert not result.stderr and len(result.stdout.splitlines()) == 9
                results.append(dict(mode=mode, role=role, status='REJECTED' if role in mutations else 'PASS'))
                print(label, results[-1]['status'], flush=True)
            finally:
                if saved is not None:
                    path.write_text(saved)
    (output / 'receipt.json').write_text(json.dumps(dict(status='PASS', executions=results,
        observed_events=33031, new_capacity=65536, overflow_still_rejected=True,
        authority='Actual C recorder/exporter with controlled hardware seams; no workload or clock qualification'),
        indent=2) + '\n')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    run(parser.parse_args().output)
