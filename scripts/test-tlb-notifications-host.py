#!/usr/bin/env python3
"""Qualify request notification counts when the initiator migrates between targets."""
import argparse
import json
import os
from pathlib import Path
import resource
import subprocess
import time
from numa_integration_current import contract,sha
from numa_verify import require
from validation_resources import before_step

ROOT=Path(__file__).resolve().parents[1]
COUNTS=(1,4,33,65,129,2048)
SOURCES=('scripts/tlb-notification-host.c','kernel/src/memory/tlb_interval.c',
         'kernel/src/smp/cpu_request_state.c','kernel/src/smp/cpu_request.c',
         'kernel/src/smp/cpu_request_pair.c')
FLAGS=['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-fno-pie','-no-pie',
       '-DHOBBYOS_SELFTEST=1','-DHOBBYOS_DEBUG_ASSERT=0','-DHOBBYOS_MAX_CPUS=2048']
MODES={'normal':[],'ubsan':['-fsanitize=undefined','-fno-sanitize-recover=all'],
       'asan':['-fsanitize=address','-fno-omit-frame-pointer']}
MUTANTS={
    'duplicate-send':('if (lapic_send_ipi(spec->apic[slot], INT_VECTOR_CPU_REQUEST)',
                      '(void)lapic_send_ipi(spec->apic[slot], INT_VECTOR_CPU_REQUEST);\n            if (lapic_send_ipi(spec->apic[slot], INT_VECTOR_CPU_REQUEST)',
                      '++sent[slot]==1'),
    'uncounted-send':('++result.notifications;','result.notifications += 0;','result.notifications==notifications'),
    'fixed-actor':('uint32_t actor_apic=lapic_get_id();','uint32_t actor_apic=g_cpus[0].apic_id;',
                   'actor==next_slot'),
}
SANITIZERS=dict(ASAN_OPTIONS='detect_leaks=1:halt_on_error=1:abort_on_error=1',
                UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')

def write(path,value):path.write_text(json.dumps(value,indent=2)+'\n')
def inputs():
    paths=[*SOURCES,'scripts/test-tlb-notifications-host.py',
           *(str(p.relative_to(ROOT)) for p in sorted((ROOT/'kernel').rglob('*.h')))]
    return {p:sha(ROOT/p) for p in paths}
def expected(cpus,pattern):
    count=0 if cpus==1 else cpus-1 if pattern==0 else cpus if pattern==1 else 0 if pattern==2 else cpus//2
    return f'TLB_NOTIFICATION_HOST PASS cpus={cpus} mode={pattern} notifications={count} requests=2 privileged=SUBSTITUTED migration=IF_ENABLED\n'

def run(out):
    out.mkdir(parents=True,exist_ok=False);before_step(out,'fixtures')
    resource.setrlimit(resource.RLIMIT_CORE,(0,0));frozen=contract(ROOT);source=inputs()
    write(out/'plan.json',dict(runtime=frozen['runtime_commit'],inputs=source,counts=COUNTS,
         patterns=[0,1,2,3],sanitizers=SANITIZERS,source_root=str(ROOT),output=str(out)))
    records=[];env=dict(os.environ,**SANITIZERS)
    def call(name,argv):
        started=time.time_ns();result=subprocess.run(argv,cwd=ROOT,env=env,capture_output=True,timeout=60)
        (out/(name+'.out')).write_bytes(result.stdout);(out/(name+'.err')).write_bytes(result.stderr)
        records.append(dict(name=name,argv=argv,exit=result.returncode,started=started,ended=time.time_ns(),
            stdout=sha(out/(name+'.out')),stderr=sha(out/(name+'.err'))))
        write(out/'commands.json',records);return result
    for mode,flags in MODES.items():
        for mutation in (None,*MUTANTS):
            label=mode+('-'+mutation if mutation else '');sources=list(SOURCES)
            if mutation:
                old,new,_=MUTANTS[mutation];text=(ROOT/SOURCES[3]).read_text()
                require(text.count(old)==1,'NOTIFY_MUTANT_ANCHOR '+mutation)
                local=out/(label+'.c');local.write_text(text.replace(old,new,1));sources[3]=str(local)
            binary=out/label
            built=call(label+'-build',FLAGS+flags+['-I',str(ROOT/'kernel/src/smp'),*sources,'-o',str(binary)])
            require(built.returncode==0,'NOTIFY_BUILD '+label+' '+built.stderr.decode(errors='replace')[-1500:])
            for cpus,pattern in ([(65,1)] if mutation else [(n,p) for n in COUNTS for p in range(4)]):
                name=label+f'-{cpus}-{pattern}';ran=call(name,[str(binary),str(cpus),str(pattern)])
                require(ran.returncode==(-6 if mutation else 0),'NOTIFY_EXIT '+name+' '+ran.stderr.decode(errors='replace')[-1000:])
                require(MUTANTS[mutation][2].encode() in ran.stderr if mutation else
                        ran.stdout.decode()==expected(cpus,pattern) and not ran.stderr,'NOTIFY_ORACLE '+name)
            print(label,'PASS',flush=True)
    require(source==inputs() and frozen==contract(ROOT),'NOTIFY_INPUT_CHANGED')
    write(out/'result.json',dict(status='PASS_ACTUAL_C_MIGRATING_NOTIFICATIONS',positives=72,mutants=9,
        counts=COUNTS,patterns=[0,1,2,3],requests_per_case=2,guest_boots=0,
        privileged='SUBSTITUTED',scheduling='DIRECTED_IF_ENABLED',
        binaries={r['name'][:-6]:sha(out/r['name'][:-6]) for r in records if r['name'].endswith('-build')}))
    return verify(out)

def verify(out):
    plan=json.loads((out/'plan.json').read_text());result=json.loads((out/'result.json').read_text())
    require(plan['inputs']==inputs() and plan['runtime']==contract(ROOT)['runtime_commit'] and
            plan['counts']==list(COUNTS) and plan['patterns']==[0,1,2,3] and plan['sanitizers']==SANITIZERS,'NOTIFY_PLAN')
    records=json.loads((out/'commands.json').read_text());lookup={r['name']:r for r in records};names=[]
    origin=Path(plan['output']);source=Path(plan['source_root'])
    for mode,flags in MODES.items():
        for mutation in (None,*MUTANTS):
            label=mode+('-'+mutation if mutation else '');sources=list(SOURCES)
            if mutation:
                old,new,_=MUTANTS[mutation];text=(ROOT/SOURCES[3]).read_text()
                require(text.count(old)==1 and (out/(label+'.c')).read_text()==text.replace(old,new,1),'NOTIFY_MUTANT')
                sources[3]=str(origin/(label+'.c'))
            names.append(label+'-build');built=lookup[names[-1]]
            require(built['exit']==0 and built['argv']==FLAGS+flags+['-I',str(source/'kernel/src/smp'),*sources,'-o',str(origin/label)],'NOTIFY_BUILD_COMMAND')
            require(sha(out/label)==result['binaries'][label],'NOTIFY_BINARY')
            for cpus,pattern in ([(65,1)] if mutation else [(n,p) for n in COUNTS for p in range(4)]):
                name=label+f'-{cpus}-{pattern}';names.append(name);row=lookup[name]
                require(row['argv']==[str(origin/label),str(cpus),str(pattern)] and row['exit']==(-6 if mutation else 0),'NOTIFY_EXECUTION')
                require(MUTANTS[mutation][2] in (out/(name+'.err')).read_text() if mutation else
                        (out/(name+'.out')).read_text()==expected(cpus,pattern) and not (out/(name+'.err')).read_bytes(),'NOTIFY_REPLAY_ORACLE')
    require(len(lookup)==len(records)==len(names) and list(lookup)==names,'NOTIFY_POPULATION')
    for row in records:
        require(row['started']<row['ended'] and sha(out/(row['name']+'.out'))==row['stdout'] and
                sha(out/(row['name']+'.err'))==row['stderr'],'NOTIFY_RAW')
    require(result==dict(status='PASS_ACTUAL_C_MIGRATING_NOTIFICATIONS',positives=72,mutants=9,
        counts=list(COUNTS),patterns=[0,1,2,3],requests_per_case=2,guest_boots=0,
        privileged='SUBSTITUTED',scheduling='DIRECTED_IF_ENABLED',
        binaries={name[:-6]:sha(out/name[:-6]) for name in names if name.endswith('-build')}),'NOTIFY_RESULT')
    return {k:v for k,v in result.items() if k!='binaries'}

if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('--output',type=Path,required=True)
    parser.add_argument('--verify',action='store_true');args=parser.parse_args();out=args.output.resolve()
    print(json.dumps(verify(out) if args.verify else run(out)))
