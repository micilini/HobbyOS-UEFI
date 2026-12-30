#!/usr/bin/env python3
"""Finite snapshot host proofs and two independently identified guest roles."""
import argparse
import copy
import json
import re
import zlib
from pathlib import Path
import memory_evidence as E
import per_cpu_evidence as V

COMMANDS=['wxtest snapshot','lockdiag check','clockdiag check','irq check']
PROFILES=[('kvm',8,'normal'),('tcg',4,'nx-disabled')]


def read(path):return json.loads(Path(path).read_text())


def decode(segment):
    rows=[]
    for line in segment.splitlines():
        if not line.startswith('[IMAGE_SNAPSHOT]'):continue
        match=re.fullmatch(r'(\[IMAGE_SNAPSHOT\]\[(CHILD|TEST)\] .+) crc=([0-9a-f]{8})',line)
        E.require(match and zlib.crc32(match[1].encode())==int(match[3],16),'IMAGE_SNAPSHOT_RECORD_CRC')
        fields=dict(token.split('=',1) for token in match[1].split()[1:]);fields['kind']=match[2];rows.append(fields)
    tests=[r for r in rows if r['kind']=='TEST'];children=[r for r in rows if r['kind']=='CHILD']
    E.require(len(tests)==1 and len(children)==8,'IMAGE_SNAPSHOT_POPULATION')
    t=tests[0]
    E.require(t['status']=='PASS' and int(t['observations'])==32 and
              all(int(t[k])==8 for k in ('children','created','entered','retired')) and
              int(t['overlap'])>0 and int(t['transient'])>0 and int(t['transient'])+int(t['stable'])==32,
              'IMAGE_SNAPSHOT_CONCURRENT_LIFETIMES')
    E.require(int(t['first_status'])==1 and int(t['reason'])==8 and int(t['final'])==0 and
              1<=int(t['attempts'])<=4 and int(t['sequence_after'])>int(t['sequence_before']),
              'IMAGE_SNAPSHOT_CONSISTENCY_CAUSE')
    E.require(len({int(r['index']) for r in children})==8 and
              {int(r['index']) for r in children}==set(range(8)) and
              len({(r['task'],r['lifecycle']) for r in children})==8 and
              all(int(r['task'])>0 and int(r['lifecycle'])>0 and int(r['generation'])>0 for r in children),
              'IMAGE_SNAPSHOT_CHILD_IDENTITY')
    E.require(any(r['slot']==t['slot'] and int(r['generation'])>=int(t['generation']) for r in children),
              'IMAGE_SNAPSHOT_OWNER_CAUSAL_LINK')
    cpus=int(t['reader_cpus'],16)|int(t['writer_cpus'],16)|int(t['child_cpus'],16)
    E.require(cpus and cpus&(cpus-1),'IMAGE_SNAPSHOT_CPU_PARTICIPATION')
    return {'status':'PASS','test':t,'children':children,
        'scope':'Real guest tasks and reaper. The first interval deliberately admits a writer after owner capture; remaining observations have no injected wait. CPU masks are participation, not cycle-exact parallel timing.'}


def controls(segment):
    good=decode(segment);results=[]
    for name,key,value,reason in [('no-retirement','retired','0','CONCURRENT_LIFETIMES'),
        ('no-instability','transient','0','CONCURRENT_LIFETIMES'),
        ('unchanged-version','sequence_after',good['test']['sequence_before'],'CONSISTENCY_CAUSE'),
        ('foreign-owner','slot','99999','OWNER_CAUSAL_LINK')]:
        lines=[]
        for line in segment.splitlines():
            if line.startswith('[IMAGE_SNAPSHOT][TEST]'):
                raw=line.rsplit(' crc=',1)[0];raw=re.sub(r'(?<= )'+key+r'=\S+',key+'='+value,raw)
                line=raw+' crc='+format(zlib.crc32(raw.encode()),'08x')
            lines.append(line)
        try:decode('\n'.join(lines))
        except ValueError as error:E.require(str(error)=='IMAGE_SNAPSHOT_'+reason,'IMAGE_SNAPSHOT_CONTROL_CAUSE')
        else:raise ValueError('IMAGE_SNAPSHOT_FALSE_ACCEPTANCE')
        results.append({'case':name,'status':'EXPECTED_REJECTION'})
    return results


def fixtures():
    lines=[f'[IMAGE_SNAPSHOT][CHILD] index={i} task={100+i} lifecycle={200+i} slot={128+i} generation=2 physical=100200000'
           for i in range(8)]
    lines.append('[IMAGE_SNAPSHOT][TEST] observations=32 children=8 created=8 entered=8 retired=8 overlap=1 transient=1 stable=31 first_status=1 reason=8 consistency=8 slot=128 generation=1 sequence_before=2 sequence_after=8 epoch_before=2 epoch_after=4 final=0 attempts=1 reader_cpus=1 writer_cpus=2 child_cpus=3 status=PASS')
    raw='\n'.join(line+' crc='+format(zlib.crc32(line.encode()),'08x') for line in lines)
    return {'status':'PASS','synthetic_positive':decode(raw),'negative':controls(raw),'new_boots':0}


def host(evidence):
    fixture=fixtures();target=evidence/'snapshot-decoder-fixtures.json'
    if not target.exists():E.write(target,fixture)
    E.require(read(target)==fixture,'IMAGE_SNAPSHOT_DECODER_FIXTURES')
    path=evidence/'snapshot-host'
    if not path.exists():V.module('test-image-snapshot').run(path)
    V.module('test-image-snapshot').verify(path)
    capture=evidence/'snapshot-collector-host'
    if not capture.exists():V.module('test-host-snapshot-capture').run(capture)
    result=read(capture/'result.json')
    E.require(result['status']=='PASS' and len(result['cases'])==7,'IMAGE_SNAPSHOT_COLLECTOR_COVERAGE')
    for name,digest in result['source'].items():E.require(E.sha(E.ROOT/name)==digest,'IMAGE_SNAPSHOT_COLLECTOR_SOURCE')
    return {'status':'PASS','c':read(path/'result.json'),'collector':result}


def guest(evidence,collect=True):
    candidate=evidence/'candidates/selftest';gate=V.module('memory-observation-gate')
    identity=gate.verify_local_candidate(candidate)
    plan={'schema':1,'candidate_id':identity,'build_input_sha256':E.identity(E.manifest()),
          'commands':COMMANDS,'profiles':PROFILES,'boots':2,'retries':0,
          'test':{'children':8,'observations':32,'deadline_ms':60000,'snapshot_attempts':4}}
    target=evidence/'image-snapshot-plan.json'
    if collect and not target.exists():E.write(target,plan)
    E.require(read(target)==json.loads(json.dumps(plan)),'IMAGE_SNAPSHOT_PLAN_CHANGED')
    results=[]
    for accel,cpus,profile in PROFILES:
        directory=evidence/'image-snapshot-guests'/f'q35-{accel}-smp{cpus}-{profile}'
        if not directory.exists():
            E.require(collect,'IMAGE_SNAPSHOT_GUEST_MISSING')
            argv=['python3','-B','scripts/memory-qemu.py','--evidence',str(directory),'--candidate',str(candidate),
                  '--machine','q35','--accel',accel,'--smp',str(cpus),'--control-profile',profile,'--serial-backend','file']
            for command in COMMANDS:argv+=['--command',command]
            gate.run(evidence,'image-snapshot-'+directory.name,argv)
        envelope=V.module('verify-device-mapping-cache').envelope(directory,COMMANDS,cpus,profile,accel)
        foundation=V.module('verify-memory-observation').FOUNDATION
        row=envelope['commands'][0];segment='\n'.join(foundation.transaction_segment(envelope['serial'].splitlines(),row))
        proof=decode(segment);negative=controls(segment)
        serial=envelope['serial']
        E.require(serial.count('[IMAGE_PROTECTION] SCAN stage=DEVICES ')==1 and
                  read(directory/'result.json')['candidate_id']==identity,'IMAGE_SNAPSHOT_BOOT_IDENTITY')
        result={'status':'PASS','proof':proof,'decoder_negatives':negative,'candidate_id':identity,
                'vm_id':read(directory/'result.json')['vm_id'],'boot_id':read(directory/'result.json')['boot_id']}
        result_path=directory/'snapshot-proof.json'
        if collect and not result_path.exists():E.write(result_path,result)
        E.require(read(result_path)==result,'IMAGE_SNAPSHOT_GUEST_REPLAY');results.append(result)
    E.require(len({r['vm_id'] for r in results})==2 and len({r['boot_id'] for r in results})==2,'IMAGE_SNAPSHOT_UNIQUE_GUESTS')
    return {'status':'PASS','boots':2,'commands':8,'proofs':results}


def verify(evidence):
    return {'status':'PASS','host':host(evidence),'guest':guest(evidence,False)}


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('mode',choices=('host','guest','verify'))
    parser.add_argument('--evidence',required=True,type=Path);args=parser.parse_args()
    V.module('tsc-clocksource').inherited().inherited().environment()
    print(json.dumps(globals()[args.mode](args.evidence.resolve())))
