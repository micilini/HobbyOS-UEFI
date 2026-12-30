#!/usr/bin/env python3
"""Collect or replay the frozen allocator workload through the framed transport."""
import argparse
import copy
import json
from pathlib import Path
import re
import zlib

import memory_evidence as E
import per_cpu_evidence as V

COMMANDS = ['cpu topology','irq check','mem','alloctest hardening','alloctest census',
            'alloctest cache','alloctest census','taskdiag check','irq check']

def roles():
    return [dict(name=f'{key}-{i+1}',cpus=n,accel=accel,commands=COMMANDS,
                 pressure_range_pages=1 if n>1 else 0,rounds=1024)
            for key,n,accel,reps in [('up',1,'kvm',3),('parallel',8,'kvm',3),
                                     ('emulated',4,'tcg',3),('broad',24,'kvm',1),
                                     ('pressure',8,'kvm',1)] for i in range(reps)]

def decode(lines):
    rows=[]
    for line in lines:
        if '[ALLOCATOR]' not in line: continue
        body,sep,crc=line.rpartition(' crc=')
        E.require(sep and re.fullmatch(r'[0-9a-f]{8}',crc) and
                  int(crc,16)==zlib.crc32(body.encode('ascii')), 'ALLOCATOR_CRC')
        tag,*fields=body.split()
        row=dict(tag=tag)
        for field in fields:
            key,value=field.split('=')
            E.require(key not in row and re.fullmatch(r'0|[1-9][0-9]*',value),'ALLOCATOR_FIELD')
            row[key]=int(value)
        E.require(row['seq']==len(rows)+1 and row['run'] and
                  (not rows or row['run']==rows[0]['run']),'ALLOCATOR_SEQUENCE')
        rows.append(row)
    return rows

def census(r,tag='CENSUS',capacity=32):
    E.require(type(capacity) is int and 1<=capacity<=2048,'ALLOCATOR_CAPACITY')
    E.require(r['tag']=='[ALLOCATOR]['+tag+']' and r['valid']==1 and r['transfers']==0 and
              r['eligible']==r['global']+r['clients']+r['cached'] and
              r['heap']==r['used']+r['reserved']+r['available']+r['headers'] and
              r['cached']<=capacity*8 and r['blocks']<=capacity*4*8 and
              r['blocks']*32<=r['reserved']<=r['blocks']*688 and
              not r['reserved']%16 and r['reserved']<=capacity*8*(32+112+272+688),'ALLOCATOR_CUT')

def validate(rows,n,topology,capacity=32,budget_profile=None):
    E.require(1<=n<=capacity<=2048,'ALLOCATOR_ADMITTED_CAPACITY')
    if budget_profile is not None:
        import allocator_budget_evidence as budget
        E.require(budget_profile == budget.PROFILE, 'ALLOCATOR_BUDGET_PROFILE')
        budget.validate(rows,n)
        rows=rows[:-1]
    E.require(len(rows)==n+5,'ALLOCATOR_POPULATION')
    seen=set()
    for slot,w in enumerate(rows[:n]):
        E.require(w['tag']=='[ALLOCATOR][WORKER]' and w['slot']==slot and
                  w['apic']==topology[slot][0] and w['task'] and w['life'] and
                  w['task'] not in seen and w['rounds']==1024 and w['error']==0 and
                  w['cross']==int(n>1) and w['warm_objects']<=8 and w['warm_frames']<=2 and
                  w['objects']<=8192 and w['frames']<=2048,'ALLOCATOR_WORKER')
        seen.add(w['task'])
    obj,frame,warm,active,result=rows[-5:]
    for i,r in enumerate((warm,active)):
        census(r,'SAMPLE',capacity)
        E.require(r['index']==i and r['blocks']<=r['registered']<=capacity*4*8 and
                  r['cached']<=8*n and r['registered']<=32*n, 'ALLOCATOR_DIRECTORY')
    E.require(warm['cached'] and warm['reserved'], 'ALLOCATOR_RESERVATIONS')
    E.require(result['tag']=='[ALLOCATOR][RESULT]' and result['status']==1 and
              result['ready']==result['gone']==result['cpus']==n and bool(result['recovered'])==(n>1) and
              result['recovered']%4096==0,'ALLOCATOR_COMPLETION')
    for tag,r,field,denominator,scale in [('OBJECT',obj,'objects','object_ops',8),
                                         ('FRAME',frame,'frames','frame_ops',2)]:
        ops=scale*n*1024
        E.require(r['tag']=='[ALLOCATOR]['+tag+']' and ops==result[denominator] and
                  result[field]==sum(w[field] for w in rows[:n]) and result[field]*2>ops,
                  'ALLOCATOR_MAJORITY')
        E.require(r['refills'] and 0<r['refilled']<=3*r['refills'] and r['drained'] and
                  r['hits']<=r['eligible']+2<=r['allocations'] and
                  r['local']+r['remote']<=r['releases'] and
                  r['backend']>=r['allocations']-r['hits']+r['releases']-r['local'] and
                  r['hits']+r['local']>=result[field] and r['allocations']+r['releases']>=ops,
                  'ALLOCATOR_EVENTS')
    E.require(n==1 or (obj['remote']>=n and frame['pressure']>=2 and frame['failures']>=1),
              'ALLOCATOR_PEER')

def check_boot(directory,role):
    n=role['cpus']
    env=V.module('verify-device-mapping-cache').envelope(directory,role['commands'],n,'normal',role['accel'])
    frames=env['commands']
    lines=env['serial'].splitlines()
    E.require([x['payload'] for x in frames]==role['commands'] and
              all(x['handler_status']==0 and x['checksum_verified'] and x['deadline_seconds']==180
                  for x in frames),'ALLOCATOR_HANDLER')
    if role['accel']=='tcg':
        E.require(lines.count('[LAPIC] System using XAPIC')==1,'ALLOCATOR_XAPIC')
    segment=V.module('verify-memory-observation').FOUNDATION.transaction_segment
    cuts=[]
    for index in (4,6):
        cut=decode(segment(lines,frames[index]))
        E.require(len(cut)==1,'ALLOCATOR_CENSUS')
        census(cut[0])
        cuts+=cut
    rows=decode(segment(lines,frames[5]))
    validate(rows,n,env['topology'])
    E.require(len(rows)+2==env['serial'].count('[ALLOCATOR]'),'ALLOCATOR_BOUNDARIES')
    for index,key,value in [(0,'rounds',0),(-1,'object_ops',1),(-1,'frames',0),
                            (-4,'drained',0),(-1,'gone',0),(-5,'backend',0),
                            (-3,'registered',0),(-2,'transfers',1),(-1,'ready',0)]:
        bad=copy.deepcopy(rows)
        bad[index][key]=value
        try: validate(bad,n,env['topology'])
        except ValueError: continue
        raise ValueError('accepted altered '+key)
    bad=dict(cuts[0],transfers=1)
    try: census(bad)
    except ValueError: pass
    else: raise ValueError('accepted transfer')
    bad=dict(cuts[0],blocks=1,reserved=704)
    bad['available']=bad['heap']-bad['used']-bad['reserved']-bad['headers']
    try: census(bad)
    except ValueError: pass
    else: raise ValueError('accepted oversized cached block')
    return dict(role=role,identity=env['identity'],cuts=cuts,rows=rows,
                serial=E.sha(directory/'qemu-serial.log'),start=env['result']['started_ns'],
                end=env['result']['finished_ns'])

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode',choices=['collect','verify'])
    parser.add_argument('evidence',type=Path)
    args=parser.parse_args()
    V.module('reschedule-ipi').inherited()
    root=args.evidence.resolve()
    plan=dict(roles=roles(),build=E.identity(E.manifest()),reader=E.sha(Path(__file__)))
    if args.mode=='collect':
        root.mkdir(parents=True,exist_ok=False)
        E.write(root/'plan.json',plan)
    E.require(json.loads((root/'plan.json').read_text())==plan,'ALLOCATOR_PLAN')
    candidate=root.parent/'candidates/selftest'
    identity=E.verify_candidate(json.loads((candidate/'candidate.json').read_text()),
                                json.loads((candidate/'build-receipt.json').read_text()))
    results=[]
    for role in roles():
        folder=root/'boots'/role['name']
        if args.mode=='collect':
            argv=['python3','-B','scripts/memory-qemu.py','--evidence',str(folder),
                  '--candidate',str(candidate),'--machine','q35','--accel',role['accel'],
                  '--smp',str(role['cpus']),'--serial-backend','file','--settle-serial']
            for command in role['commands']: argv.extend(['--command',command])
            V.module('memory-observation-gate').run(root,role['name'],argv)
        result=check_boot(folder,role)
        E.require(result['identity']['candidate_id']==identity and
                  all(r['end']<result['start'] and all(r['identity'][k]!=result['identity'][k]
                      for k in ('vm_id','boot_id')) for r in results),'ALLOCATOR_BOOT')
        results.append(result)
    E.require({x.name for x in (root/'boots').iterdir()}=={r['name'] for r in roles()},'ALLOCATOR_SET')
    path=root/'results.json'
    if args.mode=='collect': E.write(path,results)
    E.require(json.loads(path.read_text())==results,'ALLOCATOR_REPLAY')
    print('PASS allocator',len(results),'boots',sum(len(r['role']['commands']) for r in results),'commands')

if __name__=='__main__':
    main()
