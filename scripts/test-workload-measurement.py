#!/usr/bin/env python3
"""Actual C event encoding and lock windows, plus strict lossless decoding."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import subprocess
import workload_measurement as M

ROOT = Path(__file__).resolve().parents[1]


def run(output, historical=False):
    output = output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    rows = []
    env = dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1')
    common = ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
              '-no-pie', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
              '-DHOBBYOS_SELFTEST=1', '-DHOBBYOS_CONCURRENCY_MEASURE=1',
              '-DHOBBYOS_LOCK_VALIDATOR=1', '-DHOBBYOS_CONCURRENCY_WAKE_BATCHES=32',
              '-DHOBBYOS_SERIAL_WORKLOAD_CONTROL=1',
              '-Ikernel/src/shell/commands', '-Ikernel/src/core']
    profile = ['-DHOBBYOS_SERIAL_WORKLOAD_MEASURE=1']

    def command(label, argv, accepted=True):
        proc = subprocess.run(argv, cwd=ROOT, env=env, capture_output=True, timeout=60,
                              preexec_fn=lambda: resource.setrlimit(resource.RLIMIT_CORE, (0, 0)))
        (output/(label+'.out')).write_bytes(proc.stdout)
        (output/(label+'.err')).write_bytes(proc.stderr)
        row = dict(label=label, argv=argv, exit=proc.returncode, expected_success=accepted)
        (output/(label+'.json')).write_text(json.dumps(row, indent=2)+'\n')
        assert (proc.returncode == 0) == accepted, (label, proc.returncode, proc.stderr[-2000:])
        rows.append(row)
        return proc

    def codec(raw):
        lines = raw.decode('ascii').splitlines()
        expected = []
        for line in lines:
            if not line.startswith('EXPECTED '):
                continue
            values = [int(x) for x in line.split()[1:]]
            assert len(values) == 10
            expected.append('[CONCURRENCY][EVENT] sequence='+str(values[0])+' '+
                            ' '.join(f'{k}={v}' for k,v in zip(M.FIELDS, values[1:])))
        packed = [line for line in lines if line.startswith('[CONCURRENCY][EVENTSHEX] ')]
        test = [M.MARKER, '[CONCURRENCY][SESSION] events=37', *packed]
        decoded, receipt = M.decode(test)
        assert decoded[2:] == expected and receipt['events'] == 37 and receipt['groups'] == 10
        return test

    def build(label, source, flags, extra=()):
        binary = output/label
        command(label+'-compile', [*common, *flags, *extra, *source, '-o', str(binary)])
        return binary

    wire = None
    for mode, flags in [('normal', []), ('ubsan', ['-fsanitize=undefined', '-fno-sanitize-recover=all']),
                        ('asan', ['-fsanitize=address', '-fno-omit-frame-pointer'])]:
        binary = build(mode+'-codec', ['scripts/workload-event-codec-host.c'], [*profile, *flags])
        result = command(mode+'-codec', [str(binary)])
        wire = codec(result.stdout)
        profiles = [('w1', profile)]
        if not historical:
            profiles.append(('original-plan', ['-DHOBBYOS_MEASUREMENT_PLAN=1']))
        for name, option in profiles:
            binary = build(mode+'-statistics-'+name,
                           ['scripts/workload-lock-statistics-host.c', 'kernel/src/core/lock_graph.c'],
                           [*option, *flags])
            command(mode+'-statistics-'+name, [str(binary)])
        pending_flags = []
        if historical and 'X(RUNQUEUE,' not in (ROOT/'kernel/src/core/lock_classes.h').read_text():
            pending_flags.append('-DWORKLOAD_HISTORICAL_SCHEDULER=1')
        binary = build(mode+'-pending', ['scripts/measurement-lock-window-host.c',
                                        'kernel/src/core/lock_graph.c'], [*profile, *flags, *pending_flags, '-pthread'])
        command(mode+'-pending', [str(binary)])
        print(mode, 'actual C codec, statistics and concurrent publication PASS', flush=True)

    faults = {
        'missing-group': wire[:-1],
        'duplicate-group': wire + wire[-1:],
        'wrong-first': [s.replace('first=4 ', 'first=5 ') for s in wire],
        'wrong-count': [s.replace('count=4 ', 'count=3 ', 1) for s in wire],
        'wrong-population': [s.replace('events=37', 'events=36') for s in wire],
        'missing-profile': wire[1:],
        'extra-profile': [M.MARKER, *wire],
        'wide-integer': [s.replace('samples=0,', 'samples=100000000,', 1) for s in wire],
        'leading-zero': [s.replace('samples=0,', 'samples=00,', 1) for s in wire],
        'negative': [s.replace('samples=0,', 'samples=-1,', 1) for s in wire],
        'unknown-prefix': [s.replace('[CONCURRENCY][EVENTSHEX]', 'x[CONCURRENCY][EVENTSHEX]', 1) for s in wire],
        'mixed-format': [*wire, '[CONCURRENCY][EVENT] sequence=0'],
        'missing-field': [s.replace('samples=0,0,', 'samples=0,', 1) for s in wire],
    }
    for label, lines in faults.items():
        try:
            M.decode(lines)
        except ValueError:
            pass
        else:
            raise AssertionError('accepted damaged codec: '+label)

    graph = (ROOT/'kernel/src/core/lock_graph.c').read_text()
    for name, before, after in [
        ('lost-hold-total', 'if (hold) s->hold_total += value;', 'if (hold) s->hold_total += 0;'),
        ('stale-peaks', 's->recent_wait_max = s->recent_hold_max = 0;', '(void)0;'),
        ('lifetime-reset', 's->collection = a.collection;',
         's->collection = a.collection; s->wait_total = s->hold_total = 0;'),
    ]:
        assert graph.count(before) == 1
        path = output/(name+'.c');path.write_text(graph.replace(before, after))
        binary = build('mutant-'+name, ['scripts/workload-lock-statistics-host.c', str(path)], profile)
        command('mutant-'+name, [str(binary)], False)
    code = (ROOT/'kernel/src/shell/commands/cmd_concurrency.c').read_text()
    before = 'e->wait_generation, e->wake_sequence, e->slot, e->ns, e->aux, e->valid'
    assert code.count(before) == 1
    path = output/'lost-event-field.c';path.write_text(code.replace(before, before.replace('e->wake_sequence', '0')))
    binary = build('mutant-lost-event-field', ['scripts/workload-event-codec-host.c'], profile,
                   [f'-DWORKLOAD_ACTUAL_SOURCE="{path}"'])
    result = command('mutant-lost-event-field', [str(binary)])
    try:
        codec(result.stdout)
    except AssertionError:
        pass
    else:
        raise AssertionError('accepted omitted event field')

    receipt = dict(status='PASS', historical=historical, cases=rows, decoding_refusals=list(faults),
                   causal_mutations=4, physical_credit=False,
                   sources={name:hashlib.sha256((ROOT/name).read_bytes()).hexdigest() for name in
                       ['kernel/src/core/lock_graph.c', 'kernel/src/shell/commands/cmd_concurrency.c',
                        'scripts/workload_measurement.py']},
                   authority='Actual C serialization/counter invariants; synthetic endpoints and fields supply no performance credit')
    (output/'receipt.json').write_text(json.dumps(receipt, indent=2)+'\n')
    print('PASS workload measurement controls', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--historical', action='store_true')
    args = parser.parse_args()
    run(args.output, args.historical)
