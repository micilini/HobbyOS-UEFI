#!/usr/bin/env python3
"""Independent controls for the current causal migration record contract."""
import argparse
import copy
import json
import os
from pathlib import Path

import memory_evidence as E
import per_cpu_evidence as V


def controls():
    prior=os.environ.get('PER_CPU_RUNQUEUE_CONTRACT')
    topology={0:(16,'BSP'),1:(20,'AP')}
    workers=[dict(index=i,task=10+i,lifecycle=100+i,slots=3 if i==0 else 1+(i%2),
                  samples=128,errors=0) for i in range(4)]
    pressure=dict(schema=1,task=10,lifecycle=100,holder=20,holder_lifecycle=200,
        origin=0,holder_cpu=0,resumed=1,sample=64,entered=1,released=1,done=1,
        error=0,begin_ns=100,witness_ns=110,end_ns=120,valid=1)
    def records(ws,ps):
        return ['[CPU_LOCAL]['+kind+'] '+' '.join(f'{k}={v}' for k,v in row.items())
                for kind,group in (('MIGRATION_PRESSURE',ps),('MIGRATION',ws)) for row in group]+[
                '[CPU_LOCAL][MIGRATION_CHECK] PASS']
    def check(ws,ps):return V.segment_proof(records(ws,ps),'cpulocal migration',topology,{})
    cases=[]
    try:
        os.environ['PER_CPU_RUNQUEUE_CONTRACT']='cpu-owned-runqueues'
        check(workers,[pressure]);cases.append(dict(name='current-complete',status='PASS'))
        changes=[('missing',lambda p:p.clear(),'LOCAL_MIGRATION_PRESSURE_POPULATION'),
            ('duplicate',lambda p:p.append(copy.deepcopy(p[0])),'LOCAL_MIGRATION_PRESSURE_POPULATION'),
            ('unknown-field',lambda p:p[0].update(ignored=1),'LOCAL_MIGRATION_PRESSURE_FIELDS')]
        for field,value,reason in [
            ('schema',2,'IDENTITY'),('task',11,'IDENTITY'),('lifecycle',101,'IDENTITY'),
            ('holder',10,'IDENTITY'),('holder_lifecycle',0,'IDENTITY'),
            ('origin',2,'MOVEMENT'),('holder_cpu',1,'MOVEMENT'),('resumed',0,'MOVEMENT'),
            ('sample',65,'MOVEMENT'),('entered',0,'COMPLETION'),('released',0,'COMPLETION'),
            ('done',0,'COMPLETION'),('error',3,'COMPLETION'),('begin_ns',0,'COMPLETION'),
            ('witness_ns',121,'COMPLETION'),('end_ns',109,'COMPLETION'),('valid',0,'COMPLETION')]:
            changes.append((field,lambda p,k=field,v=value:p[0].update({k:v}),
                            'LOCAL_MIGRATION_PRESSURE_'+reason))
        for name,change,reason in changes:
            values=[copy.deepcopy(pressure)];change(values)
            try:check(workers,values)
            except ValueError as error:E.require(str(error)==reason,'MIGRATION_CONTROL_WRONG_REASON: '+name)
            else:raise ValueError('MIGRATION_CONTROL_ACCEPTED: '+name)
            cases.append(dict(name=name,status='REJECTED',reason=reason))
        omitted=copy.deepcopy(workers);omitted[0]['slots']=1;omitted[1]['slots']=3
        try:check(omitted,[pressure])
        except ValueError as error:E.require(str(error)=='LOCAL_MIGRATION_PRESSURE_MOVEMENT','MIGRATION_CONTROL_WRONG_SUBJECT')
        else:raise ValueError('MIGRATION_CONTROL_OTHER_TASK_MOVED')
        cases.append(dict(name='other-task-migrated',status='REJECTED',reason='LOCAL_MIGRATION_PRESSURE_MOVEMENT'))
        os.environ.pop('PER_CPU_RUNQUEUE_CONTRACT')
        legacy=check(workers,[])
        E.require('pressure' not in legacy,'MIGRATION_HISTORICAL_FORMAT_CHANGED')
        cases.append(dict(name='historical-without-pressure',status='PASS_HISTORICAL_FORMAT_ONLY'))
        return dict(schema=1,status='PASS',producer_sha256=E.sha(Path(__file__)),
            verifier_sha256=E.sha(E.ROOT/'scripts/per_cpu_evidence.py'),cases=cases,
            guest_boots=0,authority='Synthetic record controls; hosted C and guest execution are separate obligations.')
    finally:
        if prior is None:os.environ.pop('PER_CPU_RUNQUEUE_CONTRACT',None)
        else:os.environ['PER_CPU_RUNQUEUE_CONTRACT']=prior


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output',type=Path)
    args=parser.parse_args();result=controls()
    if args.output:E.write(args.output,result)
    print(json.dumps(result,sort_keys=True))
