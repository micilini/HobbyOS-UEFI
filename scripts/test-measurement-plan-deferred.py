#!/usr/bin/env python3
"""Exercise the original refusal, the TX plan derivative and W1 exclusion."""
import argparse
import json
import os
from pathlib import Path
import re
import resource
import subprocess
import zlib

import measurement_plan_profile as profile
import per_cpu_evidence
import serial_defer_evidence as deferred
from numa_integration_current import contract, sha
from numa_verify import require
from validation_resources import before_step

ROOT = Path(__file__).resolve().parents[1]
host = per_cpu_evidence.module('test-serial-defer-host')
fixture = ROOT / 'scripts/measurement-plan-deferred-host.c'


def wire(raw, nested):
    offset = 0
    for seq, payload in enumerate(([b'a\r\nb\r\n', b'second\r\n'] if nested else [None]), 1):
        require(raw.startswith(b'OP\r\n', offset), 'OUTER_BEGIN')
        end = re.compile(rb'END bytes=(\d+) crc=([a-f0-9]{8})\r\n').search(raw, offset)
        require(end is not None, 'OUTER_END')
        body = raw[offset+4:end.start()]
        require(len(body) == int(end[1]) and zlib.crc32(body) == int(end[2], 16), 'OUTER_CRC')
        if nested:
            scope = deferred.validate_scope(body, session=seq)
            require(body[:scope['begin']] == (b'before\r\n' if seq == 1 else b'') and
                    body[scope['end']:] == (b'after\r\n' if seq == 1 else b'') and
                    body[scope['body_start']:scope['body_end']] == payload, 'NESTED_BYTES')
        else:
            require(not body, 'EXCLUSIVE_BYTES')
        offset = end.end()
    require(offset == len(raw), 'OUTER_TRAILING')


def test(source, out):
    require(__debug__, 'OPTIMIZED_HOST')
    out.mkdir(parents=True)
    before_step(out / 'admission', 'fixtures')
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    baseline = contract(ROOT)
    derivative = profile.verify(source, baseline)
    seam = (ROOT/'scripts/serial-defer-host.c').read_text().split('static void *producer(', 1)[0]
    (out/'host.h').write_text(seam)
    original = host.actual()
    host.ROOT = source
    fixed = host.actual()
    cases = [
        ('original', original, 'MEASUREMENT_PLAN', 'exclusive', None),
        ('fixed', fixed, 'MEASUREMENT_PLAN', 'nested', None),
        ('w1', fixed, 'SERIAL_WORKLOAD_CONTROL', 'exclusive', None),
    ]
    for label, before, after, cause in (
        ('task', 'capture_owner.id == task.id &&', 'true &&', 'session == 99'),
        ('generation', 'capture_owner.lifecycle_generation == task.lifecycle_generation;',
         'true;', 'session == 99'),
        ('early', '!measurement_owner(owner) || diagnostic_tx.active', '!measurement_owner(owner)',
         'EARLY'),
        ('reuse', '!capture_deferred && measurement_owner(owner)', 'measurement_owner(owner)',
         'session == 1'),
    ):
        require(fixed.count(before) == 1, 'MUTANT_ANCHOR')
        cases.append((label, fixed.replace(before, after), 'MEASUREMENT_PLAN', 'nested', cause))
    rows = []
    for label, text, flag, case, failure in cases:
        (out/(label+'.c')).write_text(text)
        for mode, extra in host.MODES.items():
            name = label+'-'+mode
            exe = out/name
            command = [v for v in host.FLAGS if v != '-DHOBBYOS_SERIAL_CONSOLE=1']
            command += extra + ['-I'+str(source/'kernel/src/drivers'), '-DHOBBYOS_'+flag+'=1',
                                '-DSERIAL_ACTUAL_SOURCE="'+str(out/(label+'.c'))+'"',
                                '-DSERIAL_HOST_SEAM="'+str(out/'host.h')+'"', str(fixture), '-o', str(exe)]
            with (out/(name+'.build')).open('xb') as log:
                subprocess.run(command, stdout=log, stderr=subprocess.STDOUT, check=True, timeout=40)
            run = subprocess.run([str(exe),case], capture_output=True, timeout=10,
                                 env=dict(os.environ, **host.SANITIZERS))
            (out/(name+'.out')).write_bytes(run.stdout)
            (out/(name+'.err')).write_bytes(run.stderr)
            if failure:
                require(run.returncode == -6 and failure.encode() in run.stderr and
                        b'Assertion' in run.stderr, 'EXPECTED_MUTANT_FAILURE '+name)
            else:
                require(run.returncode == 0 and not run.stderr, 'HOST_EXECUTION '+name)
                wire(run.stdout, case == 'nested')
            rows.append(dict(name=name, argv=command, exe=sha(exe), expected=failure,
                             exit=run.returncode, output_sha256=sha(out/(name+'.out'))))
    receipt = dict(status='PASS_MEASUREMENT_TX_HOST', derivative=derivative, results=rows,
                   fixture=sha(fixture), driver=sha(source/profile.DRIVER), runner=sha(__file__))
    (out/'receipt.json').write_text(json.dumps(receipt, indent=2)+'\n')
    print(receipt['status'],len(rows))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    test(args.source.resolve(strict=True), args.output.resolve())
