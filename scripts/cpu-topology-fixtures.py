#!/usr/bin/env python3
"""Causal offline controls for the independent topology consumer and role plan."""
import json
from pathlib import Path
import re
import subprocess
import memory_evidence as E
import per_cpu_evidence as V
import cpu_topology_evidence as O
import cpu_topology_profiles as P

INPUTS=('scripts/cpu-topology-fixtures.py','scripts/cpu_topology_evidence.py',
        'scripts/cpu_topology_profiles.py','scripts/cpu-topology-host.py')
MUTATIONS=(
    ('missing-self','[DOMAIN] schema=1 slot=0 domain=0 word=0 bits=0x3',
     '[DOMAIN] schema=1 slot=0 domain=0 word=0 bits=0x2','TOPOLOGY_RECOMPUTED_DOMAINS'),
    ('fabricated-cache-group','[DOMAIN] schema=1 slot=0 domain=1 word=0 bits=0x3',
     '[DOMAIN] schema=1 slot=0 domain=1 word=0 bits=0xff','TOPOLOGY_RECOMPUTED_DOMAINS'),
    ('wrong-summary','source=2 cpus=8 cores=4 packages=1',
     'source=2 cpus=8 cores=8 packages=1','TOPOLOGY_RECOMPUTED_SUMMARY'),
    ('fabricated-fallback','source=2 cpus=8 cores=4 packages=1',
     'source=0 cpus=8 cores=4 packages=1','TOPOLOGY_RECOMPUTED_SUMMARY'),
    ('wrong-generation','[CPU] schema=1 generation=1 slot=0',
     '[CPU] schema=1 generation=2 slot=0','TOPOLOGY_RECOMPUTED_CPUS'),
    ('local-key-loses-package','core_id=0 core_key=4 package_key=1',
     'core_id=0 core_key=0 package_key=1','TOPOLOGY_RECOMPUTED_CPUS'),
    ('cloned-bsp-apic','leaf=31 subleaf=0 queried=1 eax=0x1 ebx=0x2 ecx=0x100 edx=0x9',
     'leaf=31 subleaf=0 queried=1 eax=0x1 ebx=0x2 ecx=0x100 edx=0x8',
     'TOPOLOGY_ARCHITECTURAL_APIC_CONTRADICTION'),
    ('wrong-subleaf','index=4 leaf=31 subleaf=0',
     'index=4 leaf=31 subleaf=1','TOPOLOGY_RAW_QUERY_ID'),
    ('fabricated-cache-size','bytes=262144 flags=0',
     'bytes=524288 flags=0','TOPOLOGY_RECOMPUTED_CACHES'),
    ('unsafe-record-prefix','[CPU_TOPOLOGY][SUMMARY]',
     'foreign[CPU_TOPOLOGY][SUMMARY]','TOPOLOGY_RECORD_BOUNDARY'),
)


def expected_rejection(text, reason):
    try: O.verify(text,8,geometry=(1,4,2))
    except ValueError as error:
        E.require(str(error)==reason, 'TOPOLOGY_FIXTURE_WRONG_CAUSE: '+str(error))
        return
    raise ValueError('TOPOLOGY_FIXTURE_ACCEPTED_BAD_INPUT')


def controls(text):
    O.verify(text,8,geometry=(1,4,2))
    frozen=json.loads(json.dumps(P.roles()))
    P.verify_roles(frozen)
    for kind in ('population','order','command'):
        altered=json.loads(json.dumps(frozen))
        if kind=='population': altered.pop()
        elif kind=='order': altered.reverse()
        else: altered[0]['commands'][0]='cpu'
        try: P.verify_roles(altered)
        except ValueError as error: E.require(str(error)=='TOPOLOGY_FOCAL_PLAN','TOPOLOGY_ROLE_CONTROL_CAUSE')
        else: raise ValueError('TOPOLOGY_ALTERED_PLAN_ACCEPTED')
    mutants=[]
    for name,before,after,reason in MUTATIONS:
        E.require(before in text,'TOPOLOGY_FIXTURE_ANCHOR: '+name)
        mutated=text.replace(before,after,1)
        expected_rejection(mutated,reason)
        mutants.append((name,mutated,reason))
    for name,kind,reason in (
        ('missing-cpu','CPU','TOPOLOGY_CPU_COVERAGE'),
        ('missing-raw','RAW','TOPOLOGY_RAW_COVERAGE')):
        lines=text.splitlines(keepends=True)
        index=next(i for i,line in enumerate(lines) if line.startswith('[CPU_TOPOLOGY]['+kind+'] '))
        del lines[index];mutated=''.join(lines)
        expected_rejection(mutated,reason);mutants.append((name,mutated,reason))
    line=next(line for line in text.splitlines(keepends=True) if line.startswith('[CPU_TOPOLOGY][CPU] '))
    mutated=text+line;reason='TOPOLOGY_DUPLICATE_RECORD'
    expected_rejection(mutated,reason);mutants.append(('duplicate-cpu',mutated,reason))
    for profile in P.GEOMETRIES:
        for accel in ('kvm','tcg'):
            geometry=P.GEOMETRIES[profile];cpus=geometry[0]*geometry[1]*geometry[2]
            cpu,smp=P.launch(profile,accel,cpus)
            E.require(smp==f'{cpus},sockets={geometry[0]},cores={geometry[1]},threads={geometry[2]}',
                      'TOPOLOGY_FIXTURE_LAUNCH_GEOMETRY')
            E.require(cpu.startswith('host') if accel=='kvm' else cpu.startswith('max,vendor=GenuineIntel'),
                      'TOPOLOGY_FIXTURE_LAUNCH_VENDOR')
    for values,reason in ((('intel-main','tcg',4),'TOPOLOGY_LAUNCH_POPULATION'),
                          (('invented','kvm',8),'TOPOLOGY_LAUNCH_PROFILE'),
                          (('intel-main','unknown',8),'TOPOLOGY_LAUNCH_PROFILE')):
        try: P.launch(*values)
        except ValueError as error: E.require(str(error)==reason,'TOPOLOGY_PROFILE_WRONG_CAUSE')
        else: raise ValueError('TOPOLOGY_PROFILE_ACCEPTED_INVALID_INPUT')
    return mutants


def model_controls(evidence):
    rows=json.loads((Path(evidence)/'topology-model-properties.json').read_text())
    E.require([row['profile'] for row in rows]==['intel-leaf-b','intel-no-leaves'],
              'TOPOLOGY_MODEL_POPULATION')
    for row in rows:
        profile=row['profile']
        E.require(row['argv']==['qemu-system-x86_64','-machine','none','-accel','tcg',
            '-nodefaults','-display','none','-qmp','stdio','-S'] and row['exit_status']==0 and
            row['booted'] is False and row['launch']==list(P.launch(profile,'tcg',4)),
            'TOPOLOGY_MODEL_INVOCATION')
        properties={'vendor':'GenuineIntel','level':11 if profile=='intel-leaf-b' else 7,
            'min-level':11 if profile=='intel-leaf-b' else 7,'full-cpuid-auto-level':False,
            'xlevel':0x8000000a,'min-xlevel':0x8000000a}
        if profile=='intel-no-leaves': properties['cpuid-0xb']=False
        E.require(row['queries']==[{'execute':'qmp_capabilities'},
            {'execute':'query-cpu-model-expansion','arguments':{'type':'full',
                'model':{'name':'max','props':properties}}},{'execute':'quit'}],
            'TOPOLOGY_MODEL_QUERY')
        values=[item['return']['model']['props'] for item in row['stdout']
                if 'model' in item.get('return',{})]
        E.require(len(values)==1 and not any('error' in item for item in row['stdout']),
                  'TOPOLOGY_MODEL_RESPONSE')
        P.model_properties(profile,values[0])
        for key,value,reason in (('xlevel',0,'TOPOLOGY_MODEL_EXTENDED_RANGE'),
                                ('lm',False,'TOPOLOGY_MODEL_REQUIRED_FEATURES'),
                                ('level',0,'TOPOLOGY_MODEL_BASIC_RANGE')):
            mutant=dict(values[0]);mutant[key]=value
            try: P.model_properties(profile,mutant)
            except ValueError as error: E.require(str(error)==reason,'TOPOLOGY_MODEL_CONTROL_CAUSE')
            else: raise ValueError('TOPOLOGY_MODEL_ACCEPTED_BAD_INPUT')
    return dict(positive_models=2,negative_models=6)


def capture_models(evidence):
    target=Path(evidence)/'topology-model-properties.json'
    if target.exists(): return model_controls(evidence)
    rows=[]
    for profile in ('intel-leaf-b','intel-no-leaves'):
        props={'vendor':'GenuineIntel','level':11 if profile=='intel-leaf-b' else 7,
            'min-level':11 if profile=='intel-leaf-b' else 7,'full-cpuid-auto-level':False,
            'xlevel':0x8000000a,'min-xlevel':0x8000000a}
        if profile=='intel-no-leaves': props['cpuid-0xb']=False
        argv=['qemu-system-x86_64','-machine','none','-accel','tcg',
              '-nodefaults','-display','none','-qmp','stdio','-S']
        queries=[{'execute':'qmp_capabilities'},
            {'execute':'query-cpu-model-expansion','arguments':{'type':'full',
                'model':{'name':'max','props':props}}},{'execute':'quit'}]
        done=subprocess.run(argv,input='\n'.join(json.dumps(q) for q in queries)+'\n',
                            capture_output=True,text=True,timeout=15)
        rows.append(dict(profile=profile,argv=argv,queries=queries,exit_status=done.returncode,
            stdout=[json.loads(line) for line in done.stdout.splitlines()],stderr=done.stderr,
            booted=False,launch=list(P.launch(profile,'tcg',4))))
    E.write(target,rows)
    return model_controls(evidence)


def run(evidence):
    directory=Path(evidence)/'topology-oracle-fixtures'
    if directory.exists(): return verify(evidence)
    host=Path(evidence)/'topology-host'
    V.module('cpu-topology-host').verify(host)
    text=(host/'boot-normal-execute.stdout').read_text()
    mutants=controls(text)
    models=capture_models(evidence)
    directory.mkdir()
    (directory/'positive.txt').write_text(text)
    rows=[]
    for name,mutated,reason in mutants:
        path=directory/(name+'.txt');path.write_text(mutated)
        rows.append(dict(name=name,file=path.name,sha256=E.sha(path),reason=reason))
    E.write(directory/'result.json',dict(schema=1,status='PASS',inputs={p:E.sha(E.ROOT/p) for p in INPUTS},
        positive_sha256=E.sha(directory/'positive.txt'),host_result_sha256=E.sha(host/'result.json'),
        model_sha256=E.sha(Path(evidence)/'topology-model-properties.json'),**models,
        negatives=rows,positive_profiles=14,negative_profiles=3,plan_roundtrip=1,plan_negatives=3,new_guest_boots=0))
    return verify(evidence)


def verify(evidence):
    directory=Path(evidence)/'topology-oracle-fixtures'
    result=json.loads((directory/'result.json').read_text())
    E.require(result['schema']==1 and result['status']=='PASS' and
              result['inputs']=={p:E.sha(E.ROOT/p) for p in INPUTS}, 'TOPOLOGY_FIXTURE_SOURCE')
    host=Path(evidence)/'topology-host'
    V.module('cpu-topology-host').verify(host)
    E.require(E.sha(host/'result.json')==result['host_result_sha256'] and
              E.sha(directory/'positive.txt')==result['positive_sha256']==E.sha(host/'boot-normal-execute.stdout'),
              'TOPOLOGY_FIXTURE_ACTUAL_C_INPUT')
    mutants=controls((directory/'positive.txt').read_text())
    models=model_controls(evidence)
    E.require(result['model_sha256']==E.sha(Path(evidence)/'topology-model-properties.json') and
              all(result[key]==value for key,value in models.items()),'TOPOLOGY_MODEL_BINDING')
    E.require(len(result['negatives'])==len(mutants),'TOPOLOGY_FIXTURE_POPULATION')
    for row,(name,mutated,reason) in zip(result['negatives'],mutants):
        E.require(row['name']==name and row['reason']==reason and row['file']==name+'.txt' and
                  (directory/row['file']).read_text()==mutated and E.sha(directory/row['file'])==row['sha256'],
                  'TOPOLOGY_FIXTURE_CAUSAL_INPUT')
    return dict(status='PASS',oracle_negatives=len(mutants),positive_profiles=14,negative_profiles=3,
                plan_roundtrip=1,plan_negatives=3,new_guest_boots=0,**models)
