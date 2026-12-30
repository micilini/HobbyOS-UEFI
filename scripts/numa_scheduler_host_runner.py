#!/usr/bin/env python3
"""Run the existing actual-C populations, compiling once per identical variant.

Every case remains a fresh process. Source snapshots, full compiler commands,
binary hashes, exact exit status, causal oracle and raw streams are retained.
No case is inferred from another and no unsuccessful attempt is overwritten.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import subprocess
import time
import per_cpu_evidence as V
from numa_verify import require
from validation_resources import before_step

def sha(p):return hashlib.sha256(Path(p).read_bytes()).hexdigest()
def write(p,obj):Path(p).write_text(json.dumps(obj,indent=2)+'\n')

def producer(suite):
    if suite=='focal':return V.module('test-numa-scheduler-host').producer()
    if suite=='placement':return V.module('load-balance-host').producer()
    n=V.module('task-lifecycle-host').producer()
    # C15 exercises all lifecycle positives and terminal guards. Timer OOM and
    # unrelated legacy mutants remain C16 integration work, not claimed here.
    original=n.population
    n.population=lambda:[r for r in original() if r[6] is None]
    n.MUTANTS=[]
    return n

def spec(n):
    rows=n.population();variants={}
    for name,target,mode,args,status,oracle,mutation in rows:
        key=(target,mode,tuple(mutation) if mutation else None)
        if key not in variants:variants[key]=f'build{len(variants):03d}'
    return rows,variants

def run(suite,out):
    out=out.resolve();out.mkdir(parents=True,exist_ok=False);before_step(out,'fixtures')
    resource.setrlimit(resource.RLIMIT_CORE,(0,0));n=producer(suite);inputs=n.inputs();rows,variants=spec(n)
    env=dict(os.environ,ASAN_OPTIONS='detect_leaks=1:halt_on_error=1:abort_on_error=1',UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
    for path,digest in inputs.items():
        target=out/'source'/path;target.parent.mkdir(parents=True,exist_ok=True)
        target.write_bytes((n.ROOT/path).read_bytes());require(sha(target)==digest,'HOST_INPUT_COPY')
    plan=dict(schema=1,suite=suite,inputs=inputs,population=rows,source_root=str(n.ROOT),
              runner_sha256=sha(__file__),sanitizers={k:env[k] for k in ('ASAN_OPTIONS','UBSAN_OPTIONS')})
    write(out/'plan.json',plan);commands=[];builds={};executions=[]
    def call(name,argv):
        start=time.time_ns()
        try:
            r=subprocess.run(argv,cwd=n.ROOT,env=env,capture_output=True,timeout=120)
            code,stdout,stderr=r.returncode,r.stdout,r.stderr
        except subprocess.TimeoutExpired as exc:code,stdout,stderr='HOST_TIMEOUT',exc.stdout or b'',exc.stderr or b''
        (out/(name+'.stdout')).write_bytes(stdout);(out/(name+'.stderr')).write_bytes(stderr)
        row=dict(name=name,argv=argv,exit=code,started=start,ended=time.time_ns(),stdout=sha(out/(name+'.stdout')),stderr=sha(out/(name+'.stderr')))
        commands.append(row);write(out/'commands.json',commands)
        return row,stdout.decode(errors='replace'),stderr.decode(errors='replace')
    try:
        for key,label in variants.items():
            target,mode,mutation=key;local=None
            if mutation:
                path,filename=mutation;matches=[m for m in n.MUTANTS if m[0]+'.c'==filename and m[1]==path]
                require(len(matches)==1,'HOST_MUTANT_SPEC');_,_,before,after,*_=matches[0]
                raw=(n.ROOT/path).read_text();require(raw.count(before)==1,'HOST_MUTANT_ANCHOR '+label)
                (out/filename).write_text(raw.replace(before,after,1));local=(path,out/filename)
            binary=out/label;argv=n.compile_arguments(target,mode,binary,local)
            receipt,_,stderr=call(label+'-compile',argv);require(receipt['exit']==0,'HOST_COMPILE '+label+' '+stderr[-1800:])
            builds[label]=dict(target=target,mode=mode,mutation=mutation,binary_sha256=sha(binary))
            print(suite,label,'compiled',mode,mutation or 'original',flush=True)
        for name,target,mode,args,status,oracle,mutation in rows:
            label=variants[target,mode,tuple(mutation) if mutation else None]
            receipt,stdout,stderr=call(name+'-execute',[str(out/label),*args])
            require(receipt['exit']==status,'HOST_EXIT '+name+' '+stderr[-1800:])
            marker=n.MARKERS[target]+(' case='+args[0]+' guest_boots=0' if target=='scheduler' else '')
            require(oracle in stderr if oracle else marker in stdout,'HOST_ORACLE '+name)
            if suite=='lifecycle' and status==0:
                pulls=3 if tuple(args)==('callbacks',) else 1
                expected=f'LIFECYCLE_HOST PASS case={args[0]} guest_boots=0 task=8 life=8 pulls={pulls} cleanup=1 notified=1 claims=1 retired=1 freed=1 runtime=31000\n'
                require(stdout==expected and not stderr,'HOST_EXACT_LIFECYCLE '+name)
            executions.append(dict(name=name,build=label,status='PASS'));print(suite,name,'PASS',flush=True)
        require(inputs==n.inputs(),'HOST_INPUT_CHANGED')
        result=dict(schema=1,status='PASS_ACTUAL_C',suite=suite,builds=builds,executions=executions,guest_boots=0)
    except BaseException as exc:
        write(out/'result.json',dict(status='FAIL',suite=suite,builds=builds,executions=executions,reason=str(exc)));raise
    write(out/'result.json',result);return verify(suite,out)

def verify(suite,out):
    out=out.resolve();n=producer(suite);rows,variants=spec(n);plan=json.loads((out/'plan.json').read_text())
    require(plan['schema']==1 and plan['suite']==suite and plan['inputs']==n.inputs() and
            plan['population']==json.loads(json.dumps(rows)) and plan['runner_sha256']==sha(__file__),'HOST_PLAN')
    require(plan['sanitizers']==dict(ASAN_OPTIONS='detect_leaks=1:halt_on_error=1:abort_on_error=1',
                                   UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1'),'HOST_SANITIZERS')
    for path,digest in plan['inputs'].items():require(sha(out/'source'/path)==digest,'HOST_SNAPSHOT '+path)
    commands=json.loads((out/'commands.json').read_text());lookup={r['name']:r for r in commands}
    require(len(lookup)==len(commands)==len(variants)+len(rows),'HOST_COMMAND_POPULATION')
    result=json.loads((out/'result.json').read_text())
    require(result['schema']==1 and result['status']=='PASS_ACTUAL_C' and result['suite']==suite and result['guest_boots']==0,'HOST_RESULT')
    for row in commands:
        for stream in ('stdout','stderr'):require(sha(out/(row['name']+'.'+stream))==row[stream],'HOST_RAW')
    require(set(result['builds'])==set(variants.values()),'HOST_BUILD_POPULATION')
    for key,label in variants.items():
        target,mode,mutation=key;record=lookup[label+'-compile'];binary=Path(record['argv'][-1]);local=None
        if mutation:
            path,filename=mutation;local=(path,binary.parent/filename)
            m=next(m for m in n.MUTANTS if m[0]+'.c'==filename and m[1]==path)
            original=(n.ROOT/path).read_text();require(original.count(m[2])==1 and
                (out/filename).read_text()==original.replace(m[2],m[3],1),'HOST_MUTANT_BYTES')
        require(record['exit']==0 and record['argv']==n.compile_arguments(target,mode,binary,local,plan['source_root']),'HOST_BUILD_COMMAND')
        require(result['builds'][label]==dict(target=target,mode=mode,mutation=list(mutation) if mutation else None,
                    binary_sha256=sha(out/label)),'HOST_BINARY_IDENTITY')
    expected=[]
    for name,target,mode,args,status,oracle,mutation in rows:
        label=variants[target,mode,tuple(mutation) if mutation else None]
        row=lookup[name+'-execute'];binary=lookup[label+'-compile']['argv'][-1]
        require(row['argv']==[binary,*args] and row['exit']==status,'HOST_EXECUTION')
        stdout=(out/(name+'-execute.stdout')).read_text();stderr=(out/(name+'-execute.stderr')).read_text()
        marker=n.MARKERS[target]+(' case='+args[0]+' guest_boots=0' if target=='scheduler' else '')
        require(oracle in stderr if oracle else marker in stdout,'HOST_REPLAY_ORACLE')
        if suite=='lifecycle' and status==0:
            pulls=3 if tuple(args)==('callbacks',) else 1
            require(stdout==f'LIFECYCLE_HOST PASS case={args[0]} guest_boots=0 task=8 life=8 pulls={pulls} cleanup=1 notified=1 claims=1 retired=1 freed=1 runtime=31000\n' and not stderr,'HOST_EXACT_LIFECYCLE')
        expected.append(dict(name=name,build=label,status='PASS'))
    require(result['executions']==expected,'HOST_CASE_CLOSURE')
    return dict(status='PASS',suite=suite,executions=len(rows),compilations=len(variants),
                positives=sum(r[4]==0 for r in rows),mutants=sum(r[6] is not None for r in rows),
                terminal_guards=sum(r[4]!=0 and r[6] is None for r in rows),guest_boots=0)

if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('mode',choices=('run','verify'))
    p.add_argument('--suite',choices=('focal','placement','lifecycle'),required=True);p.add_argument('--evidence',type=Path,required=True)
    a=p.parse_args();print(json.dumps((run if a.mode=='run' else verify)(a.suite,a.evidence),sort_keys=True))
