#!/usr/bin/env python3
"""Check the complete text and submission count of concurrent monitor diagnostics."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import subprocess

ROOT = Path(__file__).resolve().parents[1]
HOST = Path('scripts/taskman-records-host.c')
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}


def check(output, source, historical):
    output.mkdir(parents=True)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    env = dict(os.environ, TMPDIR=str(output), LC_ALL='C', ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1')
    commands = source/'kernel/src/shell/commands'
    fmt = source/'kernel/src/libc/string.c'
    units = [commands/'cmd_taskman.c', commands/'cmd_taskmantest.c', fmt]
    units += sorted(f for d in ('kernel', 'shared') for f in (source/d).rglob('*.h'))

    def hashes():
        files = {str(f.relative_to(source)): hashlib.sha256(f.read_bytes()).hexdigest() for f in units}
        for f in (ROOT/HOST, Path(__file__).resolve()):
            files[str(f.relative_to(ROOT))] = hashlib.sha256(f.read_bytes()).hexdigest()
        return files

    def run(label, argv):
        proc = subprocess.run(argv, cwd=ROOT, env=env, timeout=75, capture_output=True)
        (output/(label+'.stdout')).write_bytes(proc.stdout)
        (output/(label+'.stderr')).write_bytes(proc.stderr)
        (output/(label+'.json')).write_text(json.dumps(dict(argv=list(map(str, argv)), status=proc.returncode)))
        if proc.returncode or proc.stderr:
            raise RuntimeError(label)
        return proc.stdout.decode('ascii')

    start = hashes()
    results = {}
    for mode, opts in MODES.items():
        run(mode+'-build', ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
             '-fno-builtin', '-fno-pie', '-no-pie', '-ffunction-sections', '-fdata-sections',
             '-Wl,--gc-sections', '-DHOBBYOS_MAX_CPUS=2048u', '-DHOBBYOS_IRQ_LATENCY=0',
             '-DHOBBYOS_SELFTEST=1', '-iquote', commands, *opts, HOST, fmt, '-o', output/mode])
        lines = run(mode, [output/mode]).splitlines()
        counts = [int(line.split()[0]) for line in lines]
        if counts != ([25, 156, 7, 13, 11, 19] if historical else [1]*6):
            raise RuntimeError(f'{mode} unexpected number of submissions {counts}')
        results[mode] = counts
    if hashes()!=start:
        raise RuntimeError('changed source')
    receipt = dict(status='REPRODUCED_SPLIT' if historical else 'PASS', submissions=results, inputs=start)
    (output/'receipt.json').write_text(json.dumps(receipt, indent=2)+'\n')
    print(receipt['status'], results)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--historical-source', type=Path, help='Replay the pre-fix split-output fixture')
    args = parser.parse_args()
    check(args.output.resolve(), (args.historical_source or ROOT).resolve(), args.historical_source is not None)
