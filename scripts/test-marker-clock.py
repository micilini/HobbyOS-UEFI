#!/usr/bin/env python3
"""Exercise task observation with a clock lock above the ordered runqueues."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import runpy
import shlex
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
FIXTURE = 'scripts/marker-clock-host.c'
BUILDER = 'scripts/per-cpu-runqueue-host.py'
PROFILES = ('kvm', 'kvm-lag', 'kvm-busy', 'hpet64', 'hpet32')
COUNTS = {2048: (4, 31, 32, 33, 64, 2048), 32: (32,)}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def save(path, data):
    path.write_text(json.dumps(data, sort_keys=True, indent=2) + '\n')


def run(out):
    if out == ROOT or ROOT in out.parents:
        raise ValueError('Use a new evidence directory outside the checkout')
    out.mkdir(parents=True, exist_ok=False)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    sys.dont_write_bytecode = True
    native = runpy.run_path(str(ROOT / BUILDER))['producer']('cut')
    env = dict(os.environ, TMPDIR=str(out), ASAN_OPTIONS='abort_on_error=1:detect_leaks=1',
               UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
    commands, inputs = [], {}

    def record(name):
        path = (ROOT / name).resolve()
        key = str(path.relative_to(ROOT))
        value = digest(path.read_bytes())
        if inputs.setdefault(key, value) != value:
            raise ValueError(f'Input changed during the test: {path}')

    def invoke(tag, args, expected=None, timeout=120):
        proc = subprocess.run(args, cwd=ROOT, env=env, capture_output=True, timeout=timeout)
        (out / (tag + '.out')).write_bytes(proc.stdout)
        (out / (tag + '.err')).write_bytes(proc.stderr)
        commands.append(dict(tag=tag, argv=list(map(str, args)), exit=proc.returncode,
                             stdout=digest(proc.stdout), stderr=digest(proc.stderr)))
        save(out / 'commands.json', commands)
        if proc.returncode or proc.stderr or (expected is not None and proc.stdout != expected.encode()):
            raise ValueError(f'{tag} failed. See {out}/{tag}.out and .err')
        return proc.stdout.decode()

    snapshots = refusals = 0
    try:
        for name in (BUILDER, 'scripts/task-state-locks-host.py', __file__):
            record(name)
        compiler = invoke('compiler', ['gcc', '--version']).splitlines()[0]
        for cap, counts in COUNTS.items():
            for mode in ('normal', 'ubsan', 'asan'):
                tag = f'{cap}-{mode}'
                binary = out / tag
                args = native.compile_arguments('cut-scheduler', mode, binary)
                args[args.index(native.HARNESS['cut-scheduler'])] = FIXTURE
                args.insert(1, f'-DHOBBYOS_MAX_CPUS={cap}u')
                # Keep dependency output off the checkout and include the C units
                # brought in by the scheduler fixture, the clock and the HPET.
                deps = invoke(tag + '-deps', [*args[:args.index('-Wl,--gc-sections')], '-MM'])
                for line in deps.replace('\\\n', ' ').splitlines():
                    for name in shlex.split(line.split(':', 1)[1]):
                        record(name)
                invoke(tag + '-build', args)
                invoke(tag + '-bounds', [binary, 'bounds', '0'],
                       f'PASS refusals=10 diagnostic={cap + 1}\n', 20)
                refusals += 10
                for count in counts:
                    for profile in PROFILES:
                        projection = 250 if profile in ('kvm-lag', 'kvm-busy') else 300
                        busy = int(profile == 'kvm-busy')
                        expected = (f'PASS profile={profile} queues={count} '
                                    f'projected_ns={projection} busy={busy}\n')
                        invoke(f'{tag}-{count}-{profile}', [binary, profile, str(count)], expected, 20)
                        snapshots += 1
                print(f'PASS {tag} snapshots={len(counts) * len(PROFILES)} refusals=10', flush=True)
        for name in list(inputs):
            record(name)
        result = dict(status='PASS_MARKER_CLOCK', inputs=inputs, compiler=compiler,
                      snapshots=snapshots, refusals=refusals, commands=digest((out / 'commands.json').read_bytes()),
                      scope='Hosted C with synthetic CPU slots and counter inputs, no VM or hardware')
        save(out / 'result.json', result)
        print(f'PASS_MARKER_CLOCK snapshots={snapshots} refusals={refusals}')
    except Exception as exc:
        save(out / 'failure.json', dict(error=str(exc), inputs=inputs, commands=len(commands)))
        raise


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    run(parser.parse_args().output.resolve())
