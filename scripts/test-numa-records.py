#!/usr/bin/env python3
"""Semantic refusals with valid record CRC/sequence/FNV; no VM is started."""
import argparse
import copy
import hashlib
import json
from pathlib import Path
import re
import zlib
from numa_verify import FNV_INIT, MASK64, inventory, verify


def render(rows):
    digest, size, result = FNV_INIT, 0, []
    for sequence, (kind, row) in enumerate(rows):
        row = dict(row, seq=sequence)
        if kind=='END':
            row.update(records=sequence, bytes=size, fnv64=digest)
        body = (f'[NUMA][{kind}] '+' '.join(f'{k}={v}' for k,v in row.items())).encode()
        result.append(body+f' crc={zlib.crc32(body):08x}\r\n'.encode())
        if kind!='END':
            size += len(body)+1
            for byte in body+b'\n':
                digest = ((digest^byte)*1099511628211)&MASK64
    return b''.join(result)


def suite(capture, output):
    output.mkdir(parents=True, exist_ok=False)
    raw=(capture/'qemu-serial.log').read_bytes()
    profile=json.loads((capture/'launch.json').read_text())['profile']
    original=inventory(raw)
    start=raw.index(b'[NUMA][BEGIN]')
    end=raw.index(b'\n',raw.index(b'[NUMA][END]'))+1
    results=[]

    def check(name, data, expected=None):
        path=output/(name+'.serial');path.write_bytes(data)
        outcome='PASS';reason=None
        try:
            verify(data, profile)
            if expected is not None:
                outcome='FAIL'
        except ValueError as exc:
            reason=str(exc)
            if reason!=expected:
                outcome='FAIL'
        results.append(dict(name=name,status=outcome,expected=expected,observed=reason,
                            sha256=hashlib.sha256(data).hexdigest()))

    def mutation(name, change, expected):
        rows=copy.deepcopy(original);change(rows)
        check(name,raw[:start]+render(rows)+raw[end:],expected)

    check('original',raw)
    check('reserialized-control',raw[:start]+render(copy.deepcopy(original))+raw[end:])
    check('truncated',raw[:raw.index(b'[NUMA][END]')+30],'INCOMPLETE_LINE')
    check('missing-final-newline',raw[:end].rstrip(b'\r\n'),'INCOMPLETE_LINE')
    check('missing-runtime-cpu',re.sub(rb'\[SMP\]\[CPU\] ONLINE[^\n]*\n',b'',raw,count=1),'RUNTIME_CPU_IDENTITY')
    mutation('cpu-missing',lambda rows:rows.pop(next(i for i,(k,_) in enumerate(rows) if k=='CPU')),'CPU_CENSUS')
    def swap(rows):
        cpus=[r for k,r in rows if k=='CPU']
        left=cpus[0];right=next(r for r in cpus if r['node']!=left['node'])
        left['node'],right['node']=right['node'],left['node']
    mutation('cpu-nodes-swapped',swap,'CPU_AFFINITY')
    mutation('managed-total',lambda rows:rows[0][1].update(managed_bytes=rows[0][1]['managed_bytes']+4096),'MANAGED_TOTAL')
    mutation('range-missing',lambda rows:rows.pop(next(i for i,(k,_) in enumerate(rows) if k=='RANGE')),'RANGE_CENSUS')
    mutation('duplicate-data',lambda rows:rows.insert(4,copy.deepcopy(rows[3])),'DATA_OFFSET')
    def corrupt_distance(rows):
        row=next(r for k,r in rows if k=='DATA' and r['tag']=='DIST')
        data=bytearray.fromhex(row['hex']);data[1],data[2]=data[2],data[1];row['hex']=data.hex()
    mutation('distance-direction',corrupt_distance,'COMPACT_DISTANCES')
    mutation('valid-srat-fallback',lambda rows:rows[0][1].update(source=1,reason=1),'VALID_SRAT_SOURCE')
    mutation('metadata-over-budget',lambda rows:rows[0][1].update(peak_bytes=rows[0][1]['budget']+8),'SUMMARY')
    def reserved_page(rows):
        row=next(r for k,r in rows if k=='RANGE')
        row['first']-=4096
    mutation('reserved-page-published',reserved_page,'EFI_POOL_PARTITION')
    result=dict(status='PASS' if all(r['status']=='PASS' for r in results) else 'FAIL',cases=results,
                input_sha256=hashlib.sha256(raw).hexdigest(),semantic_mutations_resealed=True,
                reader_sha256=hashlib.sha256(Path(__file__).with_name('numa_verify.py').read_bytes()).hexdigest())
    (output/'result.json').write_text(json.dumps(result,indent=2)+'\n')
    print(json.dumps(result,indent=2))
    return result['status']=='PASS'


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--capture',type=Path,required=True)
    p.add_argument('--output',type=Path,required=True)
    a=p.parse_args()
    raise SystemExit(0 if suite(a.capture,a.output) else 1)
