#!/usr/bin/env python3
"""Expire the receiver's quantum between class publications using the actual selector."""
from pathlib import Path
import os
import resource
import subprocess
import sys

import memory_evidence as E
import per_cpu_evidence as V

FIXTURE = Path('kernel/src/core/load_balance_test.c')
HOST = Path('scripts/load-balance-host.c')
PROBE = Path('scripts/placement-admission-host.c')


def driver(early):
    source = FIXTURE.read_text()
    text = source[source.index('static void class_driver(void)'):source.index('static void traffic(')]
    high = '    if (!create(CLASS_HIGH,bit(TRACE.donor),TASK_CLASS_INTERACTIVE)) return;\n'
    low = '    if (!create(CLASS_LOW,bit(TRACE.receiver),TASK_CLASS_NORMAL)) return;\n'
    arm = '    TRACE.normal=trial.rows[CLASS_LOW].handle;\n    WRITE(TRACE.denial,1);\n'
    E.require(text.count(high + low + arm) == 1, 'PLACEMENT_ADMISSION_ORDER')
    return text.replace(high + low + arm, low + arm + high) if early else text


def run(output):
    output.mkdir(parents=True, exist_ok=False)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    native = V.module('load-balance-host').producer()
    original = HOST.read_text()
    entry = 'int main(int argc,char **argv)'
    E.require(original.count(entry) == 1, 'PLACEMENT_HOST_ENTRY')
    unit = original.replace(entry, 'int baseline_main(int argc,char **argv)') + '\n' + PROBE.read_text()
    files = [FIXTURE, HOST, PROBE, Path(__file__)]
    inputs = {str(p.relative_to(E.ROOT)): E.sha(p) for p in map(Path.resolve, files)}
    sanitizers = dict(ASAN_OPTIONS='detect_leaks=1:halt_on_error=1:abort_on_error=1',
                      UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
    rows = []
    for early in (False, True):
        directory = output / ('early-normal' if early else 'current')
        directory.mkdir()
        combined = directory / 'selector.c'
        combined.write_text(unit)
        include = directory / 'placement_driver.inc'
        include.write_text(driver(early))
        for mode in native.MODES:
            binary = directory / mode
            argv = native.compile_arguments('scheduler', mode, binary)
            index, = [i for i, name in enumerate(argv) if name.endswith(str(HOST))]
            argv[index] = str(combined)
            argv[1:1] = ['-iquote', 'scripts']
            E.write(directory / (mode + '.build.json'),
                    dict(argv=argv, driver=E.sha(include), selector=E.sha(combined), env=sanitizers))
            subprocess.run(argv, check=True)
            r = subprocess.run([str(binary)], capture_output=True, timeout=25,
                               env=dict(os.environ, **sanitizers))
            (directory / (mode + '.stdout')).write_bytes(r.stdout)
            (directory / (mode + '.stderr')).write_bytes(r.stderr)
            row = dict(mode=mode, variant=directory.name, binary=E.sha(binary),
                       exit=r.returncode, stdout=E.sha(directory / (mode + '.stdout')),
                       stderr=E.sha(directory / (mode + '.stderr')))
            E.write(directory / (mode + '.result.json'), row)
            expected = f'ADMISSION early={int(early)} refused=1 normal={int(not early)} served=1\n'
            E.require(r.returncode == (32 if early else 0) and r.stdout == expected.encode() and not r.stderr,
                      'PLACEMENT_INTERLEAVING ' + directory.name + ' ' + mode)
            rows.append(row)
    E.require(len(rows) == 6, 'PLACEMENT_POPULATION')
    E.write(output / 'results.json', dict(inputs=inputs, results=rows, status='PASS'))
    print('Placement admission PASS 3 current, 3 early-publication controls')


if __name__ == '__main__':
    run(Path(sys.argv[1]).resolve())
