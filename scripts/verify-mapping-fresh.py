#!/usr/bin/env python3
"""Replay actual fresh-acquire counts and per-CPU old/new-PFN reuse observations.

No wall-time or IF=0 qualification is granted by this mechanism predicate.
Historical candidates retain their original source and verifier contracts.
"""
import argparse
import copy
import importlib.util
import json
from pathlib import Path
import memory_evidence as E

spec=importlib.util.spec_from_file_location('fresh_cache',E.ROOT/'scripts/verify-device-mapping-cache.py')
V=importlib.util.module_from_spec(spec);spec.loader.exec_module(V)

def reuse(serial,topology,root):
    begin=V.nums(V.one(serial,'MAPPING_REUSE','BEGIN'))
    cpus=len(topology);mask=(1<<cpus)-1
    E.require(set(begin)=={'rounds','phases','cpus','frame_a','frame_b'} and
              (begin['rounds'],begin['phases'],begin['cpus'])==(32,2,cpus) and
              begin['frame_a']!=begin['frame_b'] and all(0<begin[n]<1<<48 and not begin[n]%4096
              for n in ('frame_a','frame_b')),'fresh distinct retained backing/CPU population')
    E.require(V.one(serial,'MAPPING_REUSE','END')=={'status':'PASS','cycles':'64'},'fresh reuse terminal result')
    cycles=[V.nums(r) for r in V.rows(serial,'MAPPING_REUSE','CYCLE')]
    samples=[V.nums(r) for r in V.rows(serial,'MAPPING_REUSE','CPU')]
    E.require([(r['round'],r['phase']) for r in cycles]==[(i,j) for i in range(32) for j in range(2)],
              'fresh reuse complete cycles')
    E.require(len(samples)==64*cpus,'fresh per-CPU loads missing or duplicated')
    prior=None;handles=set()
    for index,r in enumerate(cycles):
        E.require(set(r)==set('round phase va physical pages handle before acquired sampled released targets ack'.split()),
                  'fresh cycle field inventory')
        pages=(1,2,63,64,65)[r['round']%5]
        E.require(r['pages']==pages and r['physical']==begin['frame_b' if r['phase'] else 'frame_a'] and
                  0xffffd00000000000<=r['va']<r['va']+pages*4096<=0xffffd00040000000 and not r['va']%4096,
                  'fresh reuse exact managed VA/PFN/extent')
        E.require(r['handle']>0 and r['handle'] not in handles,'fresh lifecycle generation reused')
        handles.add(r['handle'])
        E.require(r['acquired']==r['before'] and r['sampled']==r['acquired']+1 and
                  r['released']==r['sampled']+1 and r['targets']==r['ack']==mask,
                  'fresh acquire/sample/retirement chronology or ACK')
        if prior:
            E.require(r['va']==prior['va'] and r['before']==prior['released'] and
                      r['handle']>prior['handle'],'fresh VA reuse without completed preceding retirement')
        for cpu,s in enumerate(samples[index*cpus:(index+1)*cpus]):
            E.require(set(s)==set('round phase cpu apic generation va loads value root'.split()) and
                      (s['round'],s['phase'],s['cpu'],s['apic'])==
                      (r['round'],r['phase'],cpu,topology[cpu][0]) and
                      s['generation']==r['sampled'] and s['va']==r['va'] and s['root']==root and
                      s['loads']==pages and s['value']==0xd18b000000000000|(r['round']<<16)|r['phase'],
                      'fresh causal CPU read returned old/missing content')
        prior=r
    return {'cycles':len(cycles),'cpu_observations':len(samples),
            'page_loads':sum(r['loads'] for r in samples),'same_va':cycles[0]['va'],
            'creation_invalidations':0,'retirement_invalidations_per_cycle':1}

def verify(directory,commands,cpus,profile,accel):
    e=V.envelope(directory,commands,cpus,profile,accel);serial=e['serial']
    decisions=V.decisions(e);bound={r['generation']:r for r in decisions['decisions']}
    E.require(V.one(serial,'DEVICE_MAPPING_TIME','BEGIN')=={'version':'1','clock':'guest-monotonic',
              'operation':'complete-acquire','repetitions':'3'} and
              V.one(serial,'DEVICE_MAPPING_TIME','END')=={'status':'PASS'},'fresh mapping workload endpoints')
    samples=[V.nums(r) for r in V.rows(serial,'DEVICE_MAPPING_TIME','SAMPLE')]
    E.require([(r['index'],r['origin'],r['repetition']) for r in samples]==
              [(i,o,j) for i,(o,j) in enumerate((o,j) for o in (6,7) for j in range(3))],
              'fresh ECAM/BAR acquisition population')
    prior=None
    for r in samples:
        E.require(r['acquired']==r['before'] and r['after']==r['before']+1 and
                  r['begin_ns']<r['end_ns']<r['released_ns'] and
                  0<=r['first_cpu']<cpus and 0<=r['last_cpu']<cpus,'fresh mapping service counts/endpoints')
        if prior:E.require(r['before']==prior['after'],'fresh unexplained inter-sample request')
        d=bound[r['generation']]
        E.require(all(d[a]==r[b] for a,b in [('slot','slot'),('physical','physical'),('requested','bytes'),('origin','origin')]) and
                  d['va']==r['va']&~4095 and d['sealed']==1 and
                  not any(d[k] for k in ('retired','installed','method','requests','dirty_bytes')),
                  'fresh request counts lack exact clean owned-decision binding')
        prior=r
    observed=reuse(serial,e['topology'],e['root'])
    primitive=V.probe(directory,commands,cpus,profile,accel=accel)
    return {'schema':1,'status':'PASS_MECHANISM','identity':e['identity'],'acquisitions':samples,
            'reuse':observed,'cache_primitives':primitive,'timing':'NOT_QUALIFIED_BY_THIS_PREDICATE'}

def main():
    p=argparse.ArgumentParser();p.add_argument('--evidence',type=Path,required=True)
    p.add_argument('--run',required=True);p.add_argument('--mutations',action='store_true');a=p.parse_args()
    plan=json.loads((a.evidence/'qemu-plan.json').read_text());row=next(r for r in plan['boots'] if r['name']==a.run)
    directory=a.evidence/'runs'/row['name'];result=verify(directory,plan['commands'],row['cpus'],row['profile'],row['accel'])
    if a.mutations:
        e=V.envelope(directory,plan['commands'],row['cpus'],row['profile'],row['accel']);serial=e['serial']
        line=next(s for s in serial.splitlines() if s.startswith('[MAPPING_REUSE][CPU] round=0 phase=1 cpu=0 '))
        cycle=next(s for s in serial.splitlines() if s.startswith('[MAPPING_REUSE][CYCLE] round=0 phase=1 '))
        mutations={'stale-pfn-value':serial.replace(line,line.replace('value=0xd18b000000000001','value=0xd18b000000000000')),
                   'missing-cpu':serial.replace(line+'\r\n','').replace(line+'\n',''),
                   'missing-retirement-ack':serial.replace(cycle,cycle.replace(' ack=0x'+format((1<<row['cpus'])-1,'x'),' ack=0x0'))}
        rejected=[]
        for name,text in mutations.items():
            E.require(text!=serial,'fresh mutation did not change input')
            try:reuse(text,e['topology'],e['root'])
            except ValueError as error:rejected.append({'name':name,'reason':str(error)})
            else:raise ValueError('fresh mutation accepted: '+name)
        result['negative_controls']=rejected
    target=directory/'fresh-proof.json'
    if target.exists():E.require(json.loads(target.read_text())==result,'fresh original proof changed')
    else:E.write(target,result)
    print(json.dumps({'status':result['status'],'run':a.run,'reuse':result['reuse']}))

if __name__=='__main__':main()
