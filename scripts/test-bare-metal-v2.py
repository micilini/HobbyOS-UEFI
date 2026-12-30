#!/usr/bin/env python3
"""Run controls against intact QEMU captures. Mutations are in-memory negative inputs."""
from argparse import ArgumentParser
from pathlib import Path
import re
import zlib
import bare_metal_v2 as v


def mutated(raw, seq, key, replacement):
    # Recompute the outer checksum so the inner proof must detect the change.
    h = re.search(rb'\[MEASURE\]\[OP\] run=\d+ seq=%d command=.+?\r\n'%seq, raw)
    end = re.compile(rb'\r\n\[MEASURE\]\[END\] run=\d+ seq=%d .*? bytes=(\d+) crc=([0-9a-f]{8})'%seq).search(raw,h.end())
    body = raw[h.end():end.start()]
    changed, count = re.subn(key,replacement,body,count=1)
    v.require(count and changed != body, f'bad negative {seq} {key!r}')
    return (raw[:h.end()] + changed + raw[end.start():end.start(1)] +
            b'%d crc=%08x'%(len(changed),zlib.crc32(changed)) + raw[end.end():])


def run(args):
    prod, lab = args.production.read_bytes(), args.selftest.read_bytes()
    source = args.source_id
    verify = lambda raw, role='selftest', identity=source: v.verify(raw,role,identity,False)
    for role,raw in (('production',prod), ('selftest',lab)):
        r = verify(raw,role)
        v.require(r['status']=='PASS',role)
        print('PASS',role,r['serial_sha256'])
    def reject(label,raw,role='selftest',identity=source):
        try:
            verify(raw,role,identity)
        except ValueError as error:
            print('REJECT',label,str(error)[:96])
            return
        raise ValueError('accepted negative '+label)
    reject('wrong-source',lab,'selftest','1'*16 if source != '1'*16 else '2'*16)
    reject('wrong-profile',lab,'production')
    reject('wrong-production-role',prod)
    reject('mixed-boots',prod+lab)
    reject('truncated-production',prod[:prod.rindex(b'[CPU_TOPOLOGY][CPU]')],'production')
    reject('truncated-plan',lab[:lab.index(b'[MEASURE][RESULT]')])
    reject('fault',lab+b'PANIC\r\n')
    reject('CPU-loss',lab.replace(b'[IRQ][CPU_READY] PASS slot=23',b'[IRQ][CPU_READY] PASS slot=22',1))
    reject('task-change',lab.replace(b'rc=0 same=1',b'rc=0 same=0',1))
    reject('duplicated-seq',lab.replace(b'seq=2 command=',b'seq=1 command=',1))
    reject('serial-loss',lab.replace(b'irq_enabled=0 route_enabled=0 pending=0 legacy=0',b'irq_enabled=0 route_enabled=0 legacy=0',1))
    reject('body-crc',lab.replace(b'acquisitions=48000',b'acquisitions=47000',1))
    for name,seq,pattern,value in [
        ('missing-raw',4,rb'\[CPU_TOPOLOGY\]\[RAW\][^\n]+\n',b''),
        ('clock-domain',5,rb'epoch=\d+',b'epoch=99'),
        ('lock-total',7,rb'acquisitions=48000',b'acquisitions=47000'),
        ('lock-per-worker',7,rb'index=0 acquisitions=2000',b'index=0 acquisitions=1999'),
        ('allocator-crc',10,rb'rounds=1024',b'rounds=1023'),
        ('rcu-crc',12,rb'participants=[0-9]+',b'participants=0'),
        ('worker-not-retired',14,rb'retired_workers=96',b'retired_workers=95'),
        ('lost-event',14,rb'dropped=0',b'dropped=1'),
        ('unmeasured-lock',14,rb'\[WINDOW\]\[LOCK\] collection=2 id=41 [^\n]+\n',b''),
        ('wrong-window',14,rb'\[WINDOW\]\[TIMING\] collection=2',b'[WINDOW][TIMING] collection=8'),
        ('wrong-slot',14,rb'\[WINDOW\]\[BATCH\] index=0 slot=\d+',b'[WINDOW][BATCH] index=0 slot=24'),
        ('false-capacity',14,rb'event_capacity=65536',b'event_capacity=32768')]:
        reject(name,mutated(lab,seq,pattern,value))
    print('PASS 2 intact boots, 24 refusals')


if __name__ == '__main__':
    parser = ArgumentParser()
    parser.add_argument('production',type=Path)
    parser.add_argument('selftest',type=Path)
    parser.add_argument('--source-id',required=True)
    run(parser.parse_args())
