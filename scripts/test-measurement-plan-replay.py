#!/usr/bin/env python3
"""Independent refusals for the additional TX-only source and its raw records."""
from pathlib import Path
import argparse
import json
import re
import zlib

from numa_integration_current import sha
from numa_verify import require
from per_cpu_evidence import module
from validation_resources import before_step

reader = module('verify-measurement-plan')
legacy = module('bare_metal_v2')
mutated = module('test-bare-metal-v2').mutated


def record_change(raw, tag, key, replacement):
    # Repair the record CRC and the outer CRC. The semantic guard must reject.
    pattern = rb'\[ALLOCATOR\]\[' + tag + rb'\] [^\r\n]+ crc=[0-9a-f]{8}'
    def update(m):
        body = m[0].rsplit(b' crc=',1)[0]
        new, count = re.subn(key, replacement, body, count=1)
        require(count == 1 and body != new, 'MUTATION_FIELD')
        return new + b' crc=%08x' % zlib.crc32(new)
    return mutated(raw, 10, pattern, update)


def run(source, capture, out):
    out.mkdir(parents=True)
    before_step(out/'admission', 'fixtures')
    raw = capture.read_bytes()
    report = reader.verify(raw, source)
    require(report['status'] == 'PASS', 'POSITIVE_CONTROL')
    results = []

    def reject(name, data, expected, old=False):
        try:
            if old:
                legacy.verify(data, 'selftest', reader.profile.SOURCE_ID, False)
            else:
                reader.verify(data, source)
        except ValueError as exc:
            require(expected in str(exc), f'WRONG_CAUSE {name} {exc!s}')
            results.append(dict(name=name, error=str(exc)))
            return
        raise ValueError('ACCEPTED '+name)

    reject('legacy-preserved', raw, 'ALLOCATOR_POPULATION', True)
    reject('truncation', raw[:raw.index(b'[MEASURE][RESULT]')], 'unexpected plan markers')
    reject('incomplete-result', raw[:raw.index(b'[MEASURE][RESULT]')+17], 'no final completion')
    reject('wrong-build', raw.replace(reader.profile.SOURCE_ID.encode(),
               reader.profile.BASE_ID.encode()), 'missing, repeated or out of order')
    reject('missing-cpu', raw.replace(b'[IRQ][CPU_READY] PASS slot=23',
               b'[IRQ][CPU_READY] PASS slot=22',1), 'IRQ identity')
    reject('return-code', raw.replace(b'seq=10 rc=0',b'seq=10 rc=1',1), 'operation 10 completion')
    reject('outer-crc', raw.replace(b'rounds=1024',b'rounds=1023',1), 'operation 10 bytes/CRC')
    reject('inner-crc', mutated(raw,10,rb'(\[DEFERRED_TX\]\[END\] [^\n]*? crc=)([0-9a-f])',
           lambda m: m[1]+(b'0' if m[2]!=b'0' else b'1')), 'DEFER_EXPORT_CRC')
    reject('unfinished', mutated(raw,10,rb'pending=0 crc=',b'pending=1 crc='), 'DEFER_EXPORT_COMPLETION')
    reject('wrong-session', mutated(raw,10,rb'BEGIN\] session=1 capacity=',b'BEGIN] session=2 capacity='),
           'DEFER_ENVELOPE_IDENTITY')
    reject('worker-crc', mutated(raw,10,rb'rounds=1024',b'rounds=1023'), 'ALLOCATOR_CRC')
    reject('lost-worker', record_change(raw,b'WORKER',rb'slot=0 ',b'slot=1 '), 'ALLOCATOR_WORKER')
    reject('rounds', record_change(raw,b'WORKER',rb'rounds=1024 ',b'rounds=1023 '), 'ALLOCATOR_WORKER')
    reject('budget-limit', record_change(raw,b'BUDGET',rb'barrier_limit=10000000000 ',
           b'barrier_limit=10000000001 '), 'ALLOCATOR_BUDGET_LIMITS')
    reject('barrier', record_change(raw,b'WORKER',rb'barrier_ns=\d+',b'barrier_ns=1'),
           'ALLOCATOR_BARRIER_BOUND')
    reject('reap', record_change(raw,b'BUDGET',rb'reap_end=\d+',b'reap_end=1'), 'ALLOCATOR_REAP_BOUND')
    reject('node-swap', mutated(raw,24,rb'nodes=1 ranges=',b'nodes=2 ranges='),'NUMA_SNAPSHOT_AGREEMENT')
    reject('memory', mutated(raw,24,rb' eligible=\d+ global_payload=',b' eligible=1 global_payload='),
           'PMM_SNAPSHOTS')
    reject('heap', mutated(raw,24,rb' headers=\d+ cached_blocks=',b' headers=1 cached_blocks='),
           'HEAP_SNAPSHOTS')
    receipt = dict(status='PASS_MEASUREMENT_PLAN_CONTROLS', reader=sha(reader.__file__),
                   test=sha(__file__), serial=sha(capture), cases=results)
    (out/'receipt.json').write_text(json.dumps(receipt,indent=2)+'\n')
    print(receipt['status'], len(results))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    parser.add_argument('capture', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    run(args.source, args.capture, args.output)
