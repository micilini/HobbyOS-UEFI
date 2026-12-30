#!/usr/bin/env python3
"""Refuse truncated, missing-CPU and resealed semantic C16 TLB corruptions."""
import argparse
import copy
import hashlib
import json
from pathlib import Path
import re
import zlib
from numa_verify import require
from tlb_capacity_verify import decode,verify,verify_trace
from numa_integration_verify import capacity_schema

def render(rows):
    result=[]
    for tag,r in rows:
        if tag=='X':
            keys='invocation window round pte old new frame_a frame_b marker_a marker_b readers'.split()
            text='data='+':'.join(str(r[k]) if k in ('invocation','window','round','readers') else format(r[k],'x') for k in keys)
        else:text=' '.join(k+'='+str(v) for k,v in r.items())
        body=('[TLB]['+tag+'] '+text).encode()
        result.append(body+f' crc={zlib.crc32(body):08x}\n'.encode())
    return b''.join(result)

def run(capture,out):
    out.mkdir(parents=True,exist_ok=False)
    raw=(capture/'qemu-serial.log').read_bytes();debug=(capture/'qemu-debugcon.log').read_bytes()
    topology={int(a):(int(b),) for a,b in re.findall(rb'\[SMP\]\[CPU\] ONLINE slot=(\d+) apic=(\d+)',raw)}
    meta=json.loads((capture/'launch.json').read_text())
    require(capacity_schema(meta)==2,'CAPACITY_CONTROL_SCHEMA')
    positive=verify(debug,raw,topology)
    at=debug.index(b'[TLB][CAPBEGIN]');end=re.search(rb'\[TLB\]\[CAPEND\][^\n]+\n',debug[at:])
    require(end,'CAPACITY_CONTROL_TRACE')
    trace=debug[at:at+end.end()];rows=decode(trace);cases=[]
    for name,bad in [('wrong-schema',dict(meta,tlb_capacity_schema=1)),
                     ('missing-schema',{k:v for k,v in meta.items() if k!='tlb_capacity_schema'}),
                     ('foreign-source',dict(meta,source_files={})),
                     ('legacy-with-groups',dict(meta,source_files={'kernel/src/memory/tlb_fixture.c':
                         'f874be4b003a255d704a3c250b66cba971e46033c6e1ee5dc5b7a628cae60aac'}))]:
        try:capacity_schema(bad)
        except ValueError as exc:require(str(exc)=='INTEGRATION_TLB_SCHEMA_SOURCE',name)
        else:raise ValueError('accepted '+name)
        cases.append(dict(name=name,refusal='INTEGRATION_TLB_SCHEMA_SOURCE'))
    def reject(name,bad,reason):
        (out/(name+'.trace')).write_bytes(bad)
        try:verify_trace(bad,topology)
        except ValueError as exc:require(str(exc)==reason,name+': '+str(exc))
        else:raise ValueError('accepted '+name)
        cases.append(dict(name=name,refusal=reason,sha256=hashlib.sha256(bad).hexdigest()))
    def mutate(name,edit,reason):
        damaged=copy.deepcopy(rows);edit(damaged);reject(name,render(damaged),reason)
    def row(items,tag):return next(r for t,r in items if t==tag)
    require(verify_trace(render(rows),topology)==positive,'CAPACITY_RESEALED_CONTROL')
    if len(topology)>1:
        for count in (0,len(topology)):
            migrated=copy.deepcopy(rows);row(migrated,'CAPACITY')['notifications']=count
            require(verify_trace(render(migrated),topology)==positive,'CAPACITY_MIGRATION_CONTROL')
    def change(items,edit):
        first=row(items,'CAPSET')
        members=first['members'].split(',')
        edit(members)
        first['members']=','.join(members)
    mutate('missing-cpu',lambda x:change(x,lambda m:m.pop(1)),'TLB_CAP_POPULATION')
    mutate('duplicate-slot',lambda x:change(x,lambda m:m.__setitem__(0,m[1])),'TLB_CAP_CPU_POPULATION')
    mutate('wrong-apic',lambda x:change(x,lambda m:m.__setitem__(0,'0:999999')),'TLB_CAP_CPU_IDENTITY')
    mutate('wrong-root',lambda x:row(x,'CAPSET').update(root=0),'TLB_CAP_CPU_IDENTITY')
    mutate('failed-response',lambda x:row(x,'CAPSET').update(success=0),'TLB_CAP_CPU_IDENTITY')
    mutate('malformed-member',lambda x:row(x,'CAPSET').update(members='1::1'),'TLB_CAP_MEMBER')
    mutate('member-overflow',lambda x:row(x,'CAPSET').update(members='1:4294967296'),'TLB_CAP_MEMBER')
    mutate('oversized-group',lambda x:row(x,'CAPSET').update(members=','.join(['1:1']*17)),'TLB_CAP_GROUP')
    mutate('schema-downgrade',lambda x:row(x,'CAPBEGIN').update(schema=1),'TLB_CAP_CONTRACT')
    def legacy_response(items):
        index=next(i for i,(t,_) in enumerate(items) if t=='CAPSET')
        cpu=items[index][1]
        del cpu['members']
        items[index]=('CAPCPU',dict(cpu,slot=0,apic=0))
    mutate('mixed-encoding',legacy_response,'TLB_CAP_ENCODING')
    def last_cpu(items):
        last=next(r for t,r in reversed(items) if t=='CAPSET')
        last['members']=last['members'].rsplit(':',1)[0]+':999999'
    mutate('wrong-last-apic',last_cpu,'TLB_CAP_CPU_IDENTITY')
    mutate('missing-high-ack',lambda x:row(x,'CAPACITY').update(ack=len(topology)-1),'TLB_CAP_COMPLETE_SET')
    mutate('high-send-failure',lambda x:row(x,'CAPACITY').update(send_failed=1),'TLB_CAP_COMPLETE_SET')
    mutate('duplicate-notification-count',lambda x:row(x,'CAPACITY').update(notifications=len(topology)+1),'TLB_CAP_COMPLETE_SET')
    mutate('negative-notification-count',lambda x:row(x,'CAPACITY').update(notifications=-1),'TLB_CAP_FIELD_TYPES')
    mutate('truncated-count',lambda x:row(x,'CAPACITY').update(targets=0),'TLB_CAP_COMPLETE_SET')
    mutate('late-request',lambda x:row(x,'CAPACITY').update(elapsed_ns=1000000000),'TLB_CAP_COMPLETE_SET')
    mutate('negative-time',lambda x:row(x,'CAPACITY').update(elapsed_ns=-1),'TLB_CAP_FIELD_TYPES')
    mutate('wrong-phase',lambda x:row(x,'CAPACITY').update(phase=1),'TLB_CAP_OPERATION_ORDER')
    mutate('wrong-strategy',lambda x:row(x,'CAPACITY').update(strategy=2),'TLB_CAP_INTERVAL')
    mutate('missing-deferred-release',lambda x:row(x,'DEFERRED').update(handle_released=0),'TLB_CAP_DEFERRED')
    mutate('early-reuse',lambda x:row(x,'RETIRE').update(released=0),'TLB_CAP_RETIREMENT')
    mutate('retained-quarantine',lambda x:row(x,'CAPEND').update(quarantined=1),'TLB_CAP_END')
    mutate('unknown-field',lambda x:row(x,'CAPSET').update(unknown=1),'TLB_CAP_FIELDS')
    # Keep the right CPU, root, CRC and generation; only the real loaded value changes.
    def stale_value(items):
        index=next(i for i,(t,r) in enumerate(items) if t=='CAPACITY' and r['phase']==3)
        items[index+1][1]['value']=0
    mutate('stale-mapping',stale_value,'TLB_CAP_REMOTE_LOAD')
    reject('truncated',trace[:-1],'TLB_CAP_LINE')
    reject('corrupt-crc',trace.replace(b'[CAPSET]',b'[CAPSEX]',1),'TLB_CAP_CRC')
    result=dict(status='PASS',positive=positive,negative_controls=cases,resealed_semantics=True,
                serial_sha256=hashlib.sha256(raw).hexdigest(),debug_sha256=hashlib.sha256(debug).hexdigest())
    (out/'result.json').write_text(json.dumps(result,indent=2)+'\n')
    print(json.dumps(dict(status='PASS',negative_controls=len(cases),cpus=len(topology))))

if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--capture',type=Path,required=True);p.add_argument('--output',type=Path,required=True)
    a=p.parse_args();run(a.capture,a.output)
