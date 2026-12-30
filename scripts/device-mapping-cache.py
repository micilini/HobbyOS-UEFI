#!/usr/bin/env python3
"""Current cache gate composed from the native build, VM and family collectors."""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import memory_evidence as E
import device_cache_current as C
import validation_resources as R

MODES=('plan','host','build','functional','cache','latency','production','fixtures','verify','report','all')

def module(name):
    s=importlib.util.spec_from_file_location('cache_gate_'+name.replace('-','_'),E.ROOT/'scripts'/(name+'.py'))
    m=importlib.util.module_from_spec(s);sys.modules[s.name]=m;s.loader.exec_module(m);return m

def environment():
    baseline=module('concurrency-baseline');baseline.controlled_environment()
    os.environ.update(DEVICE_MAPPING_CACHE_CONTRACT=C.NAME,CONCURRENCY_BASE_COMMIT=C.BASE)
    return {k:os.environ[k] for k in ('HOBBYOS_VALIDATION_CONTRACT','DEVICE_MAPPING_CACHE_CONTRACT',
                                    'SELFTEST','IRQ_LATENCY','CONCURRENCY_MEASURE','DEBUG_ASSERT')}

def read(path):return json.loads(path.read_text())

def plan(evidence):
    C.scope(C.NAME);C.audit_sites();C.source_guard()
    baseline=module('concurrency-baseline');stack=module('stack-guard-gate')
    value={'schema':1,'name':C.NAME,'base_commit':C.BASE,'base_tree':C.TREE,'reviewed_kernel':C.KERNEL,
        'source':E.manifest(),'harness':E.manifest(harness=True),
        'conditions':[{'machine':m,'accel':a,'cpus':n,'profile':p,'memory':'2G','boots':3}
                      for m,a,n,p in baseline.CONDITIONS],
        'commands':stack.DEVICE.V.COMMANDS,'functional_boots':39,
        'families':read(E.ROOT/'scripts/memory-current-requirements.json')['requirements'],
        'profiles':{'selftest':['SELFTEST=1','DEBUG_ASSERT=1','IRQ_LATENCY=0'],
                    'latency':['SELFTEST=1','DEBUG_ASSERT=1','IRQ_LATENCY=1'],
                    'production':['SELFTEST=0','DEBUG_ASSERT=0','IRQ_LATENCY=0'],
                    'debug':['SELFTEST=0','DEBUG_ASSERT=1','IRQ_LATENCY=0'],
                    'framebuffer-reference':['SELFTEST=1','DEBUG_ASSERT=1','FRAMEBUFFER_REFERENCE=1','IRQ_LATENCY=0']},
        'threshold':{'unique_lines_per_executor':256,'line_bytes':'validated common CPUID geometry',
                     'dirty_sizes_at_64_byte_lines':[12288,16384,20480],'clean_size':4096,
                     'samples_per_size_per_boot':3,'limit_authority':'bounded work; not a universal crossover'},
        'cache_roles':['kvm-native','tcg-clflush','tcg-no-lines','kvm-late-claimed-handler'],
        'timing':{'machine':'q35','accel':'kvm','cpus':8,'boots_per_side':3,'retries':0,
                  'reference':'approved runtime plus identical observation-only acquisition workload',
                  'quantities':['complete acquisition','complete request','continuous IF=0 window']},
        'fixture':'hosted real transition plus guest primitive on owned WB RAM; no end-to-end device type transition claim',
        'approved_progress':'1/13','physical':'PENDING_PHYSICAL_CAPTURE'}
    if not (evidence/'cache-plan.json').exists():
        host=__import__('irq_latency_host_authority').snapshot(8)
        durable={'candidates':2*R.GIB,'functional':3*R.GIB,'native':2*R.GIB,'latency':R.GIB,
                 'fixtures':512*R.MIB,'cache':512*R.MIB}
        R.admit(evidence,stages={k:{'state':'MISSING'} for k in durable},durable=durable,
                temporary=256*R.MIB,scratch=4*R.GIB,packaging=2*R.GIB,minimum=R.NATIVE_FLOOR)
        E.write(evidence/'cache-plan.json',value);E.write(evidence/'plan-host.json',host)
    else:
        old=read(evidence/'cache-plan.json')
        E.require({k:v for k,v in old.items() if k!='harness'}=={k:v for k,v in value.items() if k!='harness'},
                  'frozen cache plan/source changed; preserve this campaign and use a successor')
    storage=[read(p) for p in sorted((evidence/'resource-attempts').glob('*/storage.json'))]
    admission=next(r for r in storage if r['purpose']=='complete-campaign')
    captured_host=read(evidence/'plan-host.json')
    return dict(value, candidate_paths={role:str(evidence/'candidates'/role) for role in
                (*value['profiles'],'reference')},
        host_capabilities={key:captured_host[key] for key in ('online','affinity','usable_cpus','guest_cpus',
            'capacity_numerator','capacity_denominator','capacity_sufficient','kvm_open')},
        resource_admission=admission,
        collection_modes=[['scripts/test-device-mapping-cache.sh',mode,'--evidence',str(evidence)] for mode in
                          ('host','build','functional','cache','latency','production','fixtures','verify')])

def select_host(evidence,target):
    selection={'path':target.relative_to(evidence).as_posix()}
    result=read(target/'cache-host.json')
    E.require(result['status']=='PASS' and result['source']==E.manifest() and
              result['harness']==E.manifest(harness=True),'cache host selection is incomplete or stale')
    path=evidence/'cache-host-selection.json'
    if path.exists():
        previous=read(path);E.safe(previous['path'])
        history=evidence/'cache-host-selection-history'/R.stamp();history.mkdir(parents=True,exist_ok=False)
        E.write(history/'previous.json',previous);E.write(history/'selected.json',selection)
        E.write(history/'revision.json',{'status':'PASS','reason':'Explicit completed host recollection',
            'previous_sha256':E.sha(path),'selected_sha256':E.sha(history/'selected.json'),
            'result_sha256':E.sha(target/'cache-host.json'),'new_qemu_boots':0})
        temporary=history/'selector.pending';E.write(temporary,selection);os.replace(temporary,path)
    else:E.write(path,selection)
    return {'status':'PASS','executions':len(result['runs']),'causal_mutations':len(result['mutations']),
            'native_codegen_mutations':result['native_codegen']['native_mutations']}

def host(evidence):
    stack=module('stack-guard-gate');stack.static(evidence)
    if (stack.S.host_base(evidence)/'stack-host.json').is_file():
        stack.verify_host(evidence)
    else:stack.host(evidence)
    target=evidence/'cache-host'/R.stamp();module('device-cache-host').run(target)
    return select_host(evidence,target)

def build(evidence):
    stack=module('stack-guard-gate');stack.build(evidence)
    flags=['DEBUG_ASSERT=1','SELFTEST=1','SELFTEST_AUTORUN=0','IRQ_LATENCY=1']
    g=stack.G;source=E.identity(E.manifest());attempts=[g.run(evidence,'latency-clean',['make','clean'])]
    for target in ('kernel-check','image'):
        attempts.append(g.run(evidence,'latency-'+target,['make',target,'JOBS=4',*flags]))
    g.save_candidate(evidence/'candidates/latency',flags,source,attempts)
    g.run(evidence,'latency-stack',['make','stack-check','JOBS=4',*flags])
    g.run(evidence,'command-policy',['python3','-B','scripts/test-command-policy.py'])

def functional(evidence):module('concurrency-baseline').functional(evidence)
def production(evidence):module('concurrency-baseline').production(evidence)
def cache(evidence):return module('device-cache-collect').cache(evidence)
def latency(evidence):return module('device-cache-collect').latency(evidence)
def fixtures(evidence):
    module('device-cache-fixtures').collect(evidence)
    return module('device-cache-collect').fixtures(evidence)
def verify(evidence):return module('verify-device-mapping-cache').verify(evidence)

def report(evidence):
    try:return verify(evidence)
    except (ValueError,KeyError,OSError,RuntimeError) as error:
        return {'status':'NOT_COMPLETE','reason':str(error),'approved_progress':'1/13',
                'physical':'PENDING_PHYSICAL_CAPTURE'}

def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('mode',choices=MODES)
    p.add_argument('--evidence',type=Path,required=True);a=p.parse_args();environment()
    a.evidence=a.evidence.resolve();a.evidence.relative_to(E.ROOT/'backups');a.evidence.mkdir(parents=True,exist_ok=True)
    R.configure_scratch(Path(os.environ.get('HOBBYOS_REVIEW_SCRATCH','/dev/shm/hobbyos-device-mapping-cache')))
    if a.mode=='all':
        for name in MODES[:-4]:globals()[name](a.evidence)
        result=fixtures(a.evidence);result=verify(a.evidence)
    else:result=globals()[a.mode](a.evidence)
    print(json.dumps(result,sort_keys=True))
    return int(a.mode=='report' and result['status']=='NOT_COMPLETE')

if __name__=='__main__':sys.exit(main())
