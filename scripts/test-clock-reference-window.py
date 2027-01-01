#!/usr/bin/env python3
"""Replay the two-period endpoint failure or verify the current KVM controller."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}
FIXTURES = ('clock-reference-window-host.c', 'clocksource-host.c', 'pvclock-host.c', 'tsc-legacy-host.h')


def run(output, source, previous):
    output.mkdir(parents=True, exist_ok=False)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    env = dict(os.environ, TMPDIR=str(output), LC_ALL='C', ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1')
    commands = []
    core = source/'kernel/src/core'
    sources = [core/name for name in ('pvclock.c', 'clocksource.c', 'clock.c', 'tsc_clocksource.c',
                                      'tsc_qualification.c')]
    sources += sorted(f for d in ('kernel', 'shared') for f in (source/d).rglob('*.h'))

    def inputs():
        files = {str(p.relative_to(source)): hashlib.sha256(p.read_bytes()).hexdigest() for p in sources}
        for name in (*FIXTURES, Path(__file__).name):
            files['scripts/'+name] = hashlib.sha256((ROOT/'scripts'/name).read_bytes()).hexdigest()
        return files

    def execute(tag, argv):
        proc = subprocess.run(argv, cwd=ROOT, env=env, timeout=90, capture_output=True)
        (output/(tag+'.out')).write_bytes(proc.stdout)
        (output/(tag+'.err')).write_bytes(proc.stderr)
        commands.append(dict(tag=tag, argv=list(map(str, argv)), status=proc.returncode))
        (output/'commands.json').write_text(json.dumps(commands, indent=2)+'\n')
        if proc.returncode or proc.stderr:
            raise RuntimeError(f'{tag} failed in {output}')
        return proc.stdout.decode('ascii').strip()

    original = inputs()
    expected = 'REPRODUCED_REFERENCE_LOSS cases=1' if previous else 'PASS_REFERENCE_WINDOWS cases=11'
    # The same fixture must exercise the old kernel even if its tree lacks this test.
    with tempfile.TemporaryDirectory(dir=output) as tmp:
        tests = Path(tmp)/'scripts'
        tests.mkdir()
        for name in FIXTURES:
            shutil.copyfile(ROOT/'scripts'/name, tests/name)
        for name in ('kernel', 'shared'):
            (Path(tmp)/name).symlink_to(source/name, target_is_directory=True)
        for mode, opts in MODES.items():
            for subject in ('pvclock', 'clocksource', 'clock-reference-window'):
                tag = mode+'-'+subject
                binary = output/tag
                flags = []
                if subject == 'clock-reference-window':
                    flags = ['-DHOBBYOS_SELFTEST=1', '-DHOBBYOS_CONCURRENCY_MEASURE=1']
                    if previous:
                        flags.append('-DOBSERVE_OLD_REFERENCE')
                execute(tag+'-build', ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
                        '-no-pie', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
                        '-DIRQ_LATENCY_HOSTED_CLOCK=1', '-DHOBBYOS_IRQ_LATENCY=1', '-DHOBBYOS_DEBUG_ASSERT=1',
                        *opts, *flags, tests/(subject+'-host.c'), core/'pvclock.c', '-o', binary])
                result = execute(tag, [binary])
                if subject == 'clocksource':
                    extra = execute(tag+'-retry', [binary, '--reference-acquisition'])
                    if 'PASS controller_cases=5 tolerance_ppm=10000 max_attempts=4' not in extra:
                        raise RuntimeError(extra)
                if subject == 'clock-reference-window':
                    if result != expected:
                        raise RuntimeError(result)
                elif ': PASS ' not in result:
                    raise RuntimeError(result)
                print(mode, result, flush=True)
    if original != inputs():
        raise RuntimeError('changed inputs')
    receipt = dict(status=expected, inputs=original, modes=list(MODES))
    (output/'receipt.json').write_text(json.dumps(receipt, indent=2)+'\n')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--historical-source', type=Path, help='Pre-fix tree with the split-period failure')
    args = parser.parse_args()
    run(args.output.resolve(), (args.historical_source or ROOT).resolve(), args.historical_source is not None)
