#!/usr/bin/env python3
"""Portable C15 replay with fresh hosted controls; never boots a guest."""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import zipfile
from numa_replay import sha,disk_payloads,PAYLOADS
from numa_scheduler_verify import check
from numa_verify import require

EXPECTED={('c15-pair',False),('c15-four',False),('c15-single',False),
          ('c13-absent',False),('c15-four',True),('c13-absent',True)}

def module(path,name):
    spec=importlib.util.spec_from_file_location(name,path);value=importlib.util.module_from_spec(spec);spec.loader.exec_module(value);return value

def receipt(directory,name,expected_exit):
    r=json.loads((directory/(name+'.json')).read_text())
    require(r['exit']==expected_exit,'NATIVE_EXIT '+name)
    for stream in ('stdout','stderr'):
        require(sha(directory/(name+'.'+stream))==r[stream],'NATIVE_BYTES '+name)
    return r

def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--bundle',type=Path,default=Path.cwd())
    p.add_argument('--output',type=Path,required=True);p.add_argument('--retained-only',action='store_true')
    a=p.parse_args();root=a.bundle.resolve();out=a.output.resolve();out.mkdir(parents=True,exist_ok=False)
    source=root/'source';evidence=root/'evidence';manifest=json.loads((root/'manifest.json').read_text())
    for name,expected in manifest['files'].items():
        f=root/name
        require(f.resolve().is_relative_to(root) and f.is_file() and not f.is_symlink(),'MANIFEST_PATH')
        require(f.stat().st_size==expected['bytes'] and sha(f)==expected['sha256'],'MANIFEST_BYTES '+name)
    require({str(f.relative_to(root)) for f in root.rglob('*') if f.is_file()}==set(manifest['files'])|{'manifest.json'},'MANIFEST_CLOSURE')
    runtime=(evidence/'final-runtime-commit.txt').read_text().strip()
    require(manifest['runtime_commit']==runtime,'RUNTIME_COMMIT')
    for name,digest in json.loads((evidence/'final-runtime-sources.json').read_text()).items():
        require(sha(source/name)==digest,'RUNTIME_SOURCE '+name)
    runs=json.loads((evidence/'final-runs.json').read_text());require(len(runs)==6 and len(set(runs))==6,'RUN_POPULATION')
    results=[];disks=[];roles=set();payloads={};candidates={}
    selected=json.loads((evidence/'candidate-selection.json').read_text());require(set(selected)=={'lab','production'},'CANDIDATE_ROLES')
    for role in ('lab','production'):
        name=selected[role];require(Path(name).name==name and name.startswith('candidate-'),'CANDIDATE_PATH')
        candidate=evidence/name;candidates[role]=candidate
        identity=json.loads((evidence/(name+'.json')).read_text())
        for name,row in identity['files'].items():
            require(sha(candidate/name)==row['sha256'] and (candidate/name).stat().st_size==row['bytes'],'CANDIDATE_BYTES')
        payloads[role]=disk_payloads(candidate/'hobbyos.img',out/('payload-'+role))
        require(payloads[role]['kernel.elf']['sha256']==sha(candidate/'kernel.elf') and
                payloads[role]['BOOTX64.EFI']['sha256']==sha(candidate/'BOOTX64.EFI'),'IMAGE_PAYLOAD_IDENTITY')
    for name in runs:
        directory=evidence/name;result=check(directory)
        require(result==json.loads((directory/'result.json').read_text()),'NATIVE_RESULT '+name)
        meta=json.loads((directory/'launch.json').read_text());roles.add((meta['profile'],meta['production']))
        role='production' if meta['production'] else 'lab'
        require(sha(candidates[role]/'hobbyos.img')==meta['image'] and sha(candidates[role]/'kernel.elf')==meta['kernel'],'GUEST_IDENTITY')
        for path,digest in meta['source_files'].items():require(sha(source/path)==digest,'GUEST_SOURCE '+path)
        r=json.loads((directory/'postrun-image.json').read_text())
        with tempfile.TemporaryDirectory(prefix='disk-',dir=out) as temp:
            temp=Path(temp)
            with zipfile.ZipFile(directory/'postrun-image.zip') as z:
                require(z.namelist()==['guest.img'] and z.testzip() is None,'POSTRUN_ARCHIVE')
                with z.open('guest.img') as src,(temp/'guest.img').open('xb') as dst:shutil.copyfileobj(src,dst)
            image=temp/'guest.img';require(sha(image)==r['sha256'] and image.stat().st_size==r['bytes'],'POSTRUN_DISK')
            observed=disk_payloads(image,temp/'payloads')
            require({k:observed[k] for k in PAYLOADS}=={k:payloads[role][k] for k in PAYLOADS},'POSTRUN_PAYLOADS')
            disks.append(dict(run=name,sha256=r['sha256'],payloads=observed))
        results.append(result)
    require(roles==EXPECTED,'REQUIRED_ROLES')
    gates=json.loads((evidence/'final-gates.json').read_text())
    expected_gates={'deps':('[INFO] scope=all',['make','deps-check']),
        'stack':('stack-check: PASS',['make','stack-check','SELFTEST=1','DEBUG_ASSERT=1','SERIAL_CONSOLE=1']),
        'image':('mcopy',['make','image','SELFTEST=1','DEBUG_ASSERT=1','SERIAL_CONSOLE=1','KERNEL_EXTRA_CFLAGS=-fstack-usage']),
        'command-policy':('actual_registry_executions=33',['python3','-B','scripts/test-command-policy.py']),
        'production':('production',['make','production-image'])}
    require(set(gates)==set(expected_gates),'GATE_POPULATION')
    for role,(marker,argv) in expected_gates.items():
        name=gates[role];r=json.loads((evidence/(name+'.json')).read_text());log=evidence/(name+'.log')
        require(r['exit']==0 and r['argv']==argv and sha(log)==r['log_sha256'] and
                marker in log.read_text() and r['started']<r['ended'],'REQUIRED_GATE '+name)
    producer=Path(json.loads((evidence/runs[0]/'receipt.json').read_text())['cwd'])
    def inputs(record):
        for name,digest in record['inputs'].items():
            logical=Path(name)
            if logical.is_absolute():
                require(logical.is_relative_to(producer),'PRODUCER_PATH');logical=logical.relative_to(producer)
            require((source/logical).resolve().is_relative_to(source) and sha(source/logical)==digest,'HOSTED_INPUT '+name)
    old=json.loads((evidence/'cache-host01/results.json').read_text())
    old_spec=module(source/'scripts/per-cpu-allocator-host.py','c14_cache_spec')
    require(old['executions']==len(old['rows'])==123 and old['mutations']==24 and old['scenarios']==17,'CACHE_POPULATION')
    expected={(m,v,c) for m in old_spec.MODES for v,c in
        [('original',c) for c in old_spec.CASES]+[(r[0],r[4]) for r in old_spec.MUTANTS]}
    require({(r['mode'],r['variant'],r['case']) for r in old['rows']}==expected,'CACHE_CASES')
    for r in old['rows']:
        d=evidence/'cache-host01'/r['mode']/r['variant'];receipt(d,'compile',0)
        require(sha(d/'test')==r['binary'],'CACHE_BINARY')
        code=41 if r['variant']!='original' else 17 if r['case'] in ('owned','pending') else 0
        require(r['exit']==code,'CACHE_RECORDED_EXIT')
        receipt(d,r['case'],code)
        expected_out='DETECTED live-embedded-lock\n' if code==17 else 'PASS '+r['case']+'\n' if code==0 else ''
        expected_err='REFUSED '+next(x[5] for x in old_spec.MUTANTS if x[0]==r['variant'])+'\n' if code==41 else ''
        require((d/(r['case']+'.stdout')).read_text()==expected_out and (d/(r['case']+'.stderr')).read_text()==expected_err,'CACHE_ORACLE')
    inherited=json.loads((evidence/'discovery-host01/result.json').read_text());inputs(inherited)
    require(inherited['status']=='PASS' and len(inherited['cases'])==23,'DISCOVERY_POPULATION')
    for r in inherited['cases']:
        require(r['status']=='PASS','DISCOVERY_STATUS')
        receipt(evidence/'discovery-host01',r['name']+'-build',0)
        receipt(evidence/'discovery-host01',r['name']+'-run',-6 if r['compiling_mutant'] else 0)
    commands=[]
    def invoke(name,argv,seconds=300):
        with (out/(name+'.log')).open('xb') as log:
            r=subprocess.run(argv,cwd=source,stdout=log,stderr=subprocess.STDOUT,timeout=seconds)
        commands.append(dict(name=name,argv=argv,exit=r.returncode));require(r.returncode==0,'FRESH_'+name)
    for suite,directory in [('focal','host03'),('placement','placement01'),('lifecycle','lifecycle01')]:
        invoke('retained-'+suite,[sys.executable,'-B','scripts/numa_scheduler_host_runner.py','verify',
            '--suite',suite,'--evidence',str(evidence/directory)])
    invoke('retained-stack',[sys.executable,'-B','scripts/test-numa-stack-regressions.py','verify',
        '--output',str(evidence/'stack-regression11')])
    stack=json.loads((evidence/'stack-node01/result.json').read_text());inputs(stack)
    require(stack['status']=='PASS' and [r['mode'] for r in stack['cases']]==['normal','ubsan','asan'],'STACK_NODE_POPULATION')
    import per_cpu_evidence as V
    current,proof=V.module('stack-guard-host').paging_source()
    require(stack['paging_source']==proof and (evidence/'stack-node01/stack-paging-extracted.h').read_text()==current,'STACK_NODE_EXTRACTED')
    for case in stack['cases']:
        mode=case['mode'];d=evidence/'stack-node01';compiled=receipt(d,mode+'-compile',0)
        executed=receipt(d,mode+'-execute',0)
        require(case['status']=='PASS' and sha(d/mode)==case['binary_sha256'] and
            executed['argv']==[compiled['argv'][-1]] and '-Werror' in compiled['argv'] and
            ('-fsanitize=address' in compiled['argv'])==(mode=='asan') and
            ('-fsanitize=undefined' in compiled['argv'])==(mode=='ubsan') and
            (d/(mode+'-execute.stdout')).read_text()=='NUMA_STACK_HOST PASS actual_stack_mapper=1 nodes=2 retirement=2 rollback=1 boundary=HOSTED\n' and
            not (d/(mode+'-execute.stderr')).read_bytes(),'STACK_NODE_ORACLE')
    capture=next(evidence/n for n in runs if json.loads((evidence/n/'launch.json').read_text())['profile']=='c15-four' and
                 not json.loads((evidence/n/'launch.json').read_text())['production'])
    invoke('records',[sys.executable,'-B','scripts/test-numa-scheduler-records.py','--capture',str(capture),'--output',str(out/'records')])
    if not a.retained_only:
        for suite in ('focal','placement','lifecycle'):
            invoke('fresh-'+suite,[sys.executable,'-B','scripts/numa_scheduler_host_runner.py','run',
                '--suite',suite,'--evidence',str(out/('fresh-'+suite))],seconds=1800)
        invoke('stack-node',[sys.executable,'-B','scripts/test-numa-stack-host.py','--output',str(out/'stack-node')])
        invoke('stack-regression',[sys.executable,'-B','scripts/test-numa-stack-regressions.py','run','--output',str(out/'stack-regression')])
        invoke('cache-hosted',[sys.executable,'-B','scripts/per-cpu-allocator-host.py',str(out/'cache-hosted')])
        invoke('discovery-hosted',[sys.executable,'-B','scripts/test-numa-host.py','--output',str(out/'discovery-hosted')])
        invoke('command-policy',[sys.executable,'-B','scripts/test-command-policy.py'])
    report=dict(status='PASS_C15_OFFLINE_REPLAY',runtime_commit=runtime,guest_results=results,disks=disks,
        retained_hosted_executions=515,fresh_commands=commands,new_guest_boots=0,new_kernel_builds=0,new_physical_runs=0,
        timing_authority=False)
    (out/'result.json').write_text(json.dumps(report,indent=2)+'\n')
    print(json.dumps(dict(status=report['status'],guests=len(results),fresh_commands=len(commands))))
    return 0

if __name__=='__main__':raise SystemExit(main())
