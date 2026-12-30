#!/usr/bin/env python3
"""Bounded cache roles using the existing candidate and framed VM collectors."""
import importlib.util
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import uuid
import memory_evidence as E
import validation_resources as R

def module(name):
    spec=importlib.util.spec_from_file_location('device_collect_'+name.replace('-','_'),E.ROOT/'scripts'/(name+'.py'))
    value=importlib.util.module_from_spec(spec);sys.modules[spec.name]=value;spec.loader.exec_module(value);return value

def read(path):return json.loads(path.read_text())

def run(evidence,name,candidate,commands,accel='kvm',cpus=8,profile='normal'):
    R.before_step(evidence,'runtime')
    target=evidence/'cache-runs'/(R.stamp()+'-'+name)
    target.parent.mkdir(exist_ok=True)
    argv=['python3','-B','scripts/memory-qemu.py','--evidence',str(target),'--candidate',str(candidate),
          '--machine','q35','--accel',accel,'--smp',str(cpus),'--cache-profile',profile,'--serial-backend','file']
    for command in commands:argv+=['--command',command]
    module('memory-observation-gate').run(evidence,name,argv)
    return target

def measured_commands(payload,report=False):
    # The deferred TLB buffer is configured to admit the unchanged observer.
    # This workload does not call tlbtest and does not claim its export predicate.
    return [f'irqlatency proof deferred {uuid.uuid4().hex[:16]} 1','irqlatency begin',payload,
            'irqlatency finish','irqlatency audit']+(['mappingtest cache-report'] if report else [])

def collect(evidence,name,candidate,commands,predicate,**profile):
    """Resume the same completed raw boot after a harness repair. A failed
    guest is not retried or silently replaced by selecting an earlier PASS."""
    paths=sorted((evidence/'cache-runs').glob('*-'+name));path=paths[-1] if paths else None
    E.require(len(paths)<=1,'cache planned boot has multiple attempts; preserve an explicit successor plan')
    if path is not None:
        result=read(path/'result.json')
        E.require(result['candidate_id']==E.identity(read(candidate/'candidate.json')) and
                  result['status']=='COLLECTED' and result['cleanup'],'cache predecessor needs a diagnosed successor')
        previous=[r['payload'] for r in map(json.loads,(path/'framed.jsonl').read_text().splitlines())]
        shape=lambda values:[re.sub(r'^irqlatency proof deferred [0-9a-f]{16} 1$','proof-session',c) for c in values]
        E.require(shape(previous)==shape(commands),'cache resumed command plan changed')
        commands=previous
    else:path=run(evidence,name,candidate,commands,**profile)
    proof=predicate(path,commands)
    if (path/'cache-proof.json').exists():
        E.require(read(path/'cache-proof.json')==json.loads(E.canonical(proof)),'cache resumed raw predicate differs')
    else:E.write(path/'cache-proof.json',proof)
    __import__('validation_retention').retire_run(path)
    return path,commands

def cache_series(evidence):
    """An explicitly planned whole-series successor preserves the failed set.

    There is no automatic retry or selection of the best three measurements.
    An incomplete or failed active series still fails the gate.
    """
    path=evidence/'cache-series-plan.json'
    if not path.exists():return 'cache-kvm',None
    plan=read(path)
    E.require(plan['schema']==1 and plan['prefix']=='cache-kvm-successor' and plan['boots']==3 and
              plan['reason']=='POST_OBSERVER_REJECTION' and plan['automatic_retries']==0 and
              plan['source_sha256']==read(evidence/'candidates/latency/candidate.json')['source_sha256'],
              'cache successor plan geometry/source differs')
    previous=plan['previous']
    E.require(len(previous)==3,'cache incomplete predecessor series history')
    for repeat,row in enumerate(previous,1):
        E.safe(row['path']);directory=evidence/row['path']
        E.require(directory.name.endswith('-cache-kvm-'+str(repeat)) and
                  E.sha(directory/'result.json')==row['result_sha256'] and
                  E.sha(directory/'qemu-serial.log')==row['serial_sha256'] and
                  read(directory/'result.json')['finished_ns']<plan['planned_ns'],
                  'cache predecessor bytes or successor chronology changed')
    failed=evidence/previous[-1]['path']
    commands=[json.loads(line) for line in (failed/'framed.jsonl').read_text().splitlines()]
    E.require(commands[-1]['payload']=='irqlatency finish' and commands[-1]['handler_status']==1,
              'cache successor does not preserve its actual observer failure')
    import irq_latency_evidence as observer
    raw=observer.records((failed/'qemu-serial.log').read_text())
    cpus=observer.number(raw['BEGIN'][0],'cpus')
    clocks=observer.clocks(raw,cpus)
    E.require(cpus==8 and any(clocks[(1,cpu)]['observer_errors'] for cpu in range(cpus)),
              'cache predecessor observer rejection is not reproduced')
    return plan['prefix'],plan

def independent_cache(evidence):
    verifier=module('verify-device-mapping-cache');rows=[]
    for profile in ('clflush','no-lines'):
        commands=['mappingtest cache-report','mappingtest cache']
        path,commands=collect(evidence,'cache-'+profile,evidence/'candidates/selftest',commands,
                              lambda p,c:verifier.probe(p,c,4,profile),accel='tcg',cpus=4,profile=profile)
        rows.append({'path':path.relative_to(evidence).as_posix(),'role':'tcg-'+profile,'repeat':1,'commands':commands})
    commands=['mappingtest cache-timeout']
    path,commands=collect(evidence,'cache-late',evidence/'candidates/selftest',commands,verifier.late,cpus=4)
    rows.append({'path':path.relative_to(evidence).as_posix(),'role':'kvm-late','repeat':1,'commands':commands})
    return rows

def cache(evidence):
    verifier=module('verify-device-mapping-cache');rows=[]
    other=independent_cache(evidence)
    prefix,plan=cache_series(evidence)
    for repeat in range(3):
        commands=measured_commands('mappingtest cache',True)
        path,commands=collect(evidence,prefix+'-'+str(repeat+1),evidence/'candidates/latency',commands,
                              lambda p,c:verifier.probe(p,c,8,'normal',measured=True))
        E.require(plan is None or read(path/'result.json')['started_ns']>plan['planned_ns'],
                  'cache active series was not planned before collection')
        rows.append({'path':path.relative_to(evidence).as_posix(),'role':'kvm-native','repeat':repeat+1,'commands':commands})
    rows+=other
    E.write(evidence/'cache-runs.json',{'runs':rows})
    return {'status':'PASS','boots':len(rows)}

def reference_build(evidence):
    import device_cache_current as C
    source=E.ROOT/'backups/device-mapping-cache-reference/source'
    proof=read(E.ROOT/'scripts/device-mapping-cache-reference.json')
    E.require(E.manifest(source)==proof['reference_inputs'],'reference build source changed')
    target=evidence/'candidates/reference';E.require(not target.exists(),'reference candidate already frozen')
    # The authentic Git export retains its original collector. No synthetic Git
    # repository or parent is created in the export.
    driver='''import importlib.util,sys,json
from pathlib import Path
sys.path.insert(0,str(Path.cwd()/"scripts"))
import memory_evidence as E
s=importlib.util.spec_from_file_location("reference_build","scripts/memory-observation-gate.py")
g=importlib.util.module_from_spec(s);s.loader.exec_module(g)
e=Path(sys.argv[1]);out=Path(sys.argv[2]);flags=["DEBUG_ASSERT=1","SELFTEST=1","SELFTEST_AUTORUN=0","IRQ_LATENCY=1"]
before=E.identity(E.manifest());attempts=[]
for subject,args in [("clean",["clean"]),("deps",["deps-check"]),("kernel",["kernel-check",*flags]),("image",["image",*flags])]:
 attempts.append(g.run(e,"reference-"+subject,["make",*args,"JOBS=4"]))
g.save_candidate(out,flags,before,attempts)
import concurrency_current as c
c.freeze_build_details(out,flags)
a=g.run(e,"reference-stack",["make","stack-check",*flags,"JOBS=4"])
E.write(out/"stack-usage.json",{"files":{p.relative_to(E.ROOT).as_posix():p.read_text() for p in (E.ROOT/"kernel").rglob("*.su")},"command_receipt":str(a/"command.json"),"command_sha256":E.sha(a/"command.json"),"elf_sha256":E.sha(out/"kernel.elf")})
'''
    env=dict(os.environ)
    for key in ('DEVICE_MAPPING_CACHE_CONTRACT','CONCURRENCY_VALIDATION_CONTRACT','CONCURRENCY_BASE_COMMIT',
                'HOBBYOS_MEMORY_OBSERVER_ROLE','HOBBYOS_VALIDATION_CONTRACT'):env.pop(key,None)
    proc=subprocess.run(['python3','-B','-c',driver,str(evidence),str(target)],cwd=source,env=env,
                        stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
    (evidence/'reference-build.log').write_bytes(proc.stdout)
    E.require(proc.returncode==0,'reference build failed; preserved reference-build.log')
    module('memory-observation-gate').verify_local_candidate(target)

def latency(evidence):
    if not (evidence/'candidates/reference').exists():reference_build(evidence)
    verifier=module('verify-device-mapping-cache');rows=[]
    for role in ('reference','latency'):
        for repeat in range(3):
            commands=measured_commands('mappingtest cache-acquire',role=='latency')
            path,commands=collect(evidence,'mapping-'+role+'-'+str(repeat+1),evidence/'candidates'/role,commands,
                                  lambda p,c:verifier.mapping_time(p,c,role=='reference'))
            rows.append({'path':path.relative_to(evidence).as_posix(),'role':role,'repeat':repeat+1,'commands':commands})
    E.write(evidence/'cache-latency.json',{'runs':rows})
    return {'status':'PASS','boots':len(rows),'physical':'PENDING_PHYSICAL_CAPTURE'}

def fixtures(evidence):return module('verify-device-mapping-cache').fixtures(evidence)
