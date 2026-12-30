#!/usr/bin/env python3
"""Portable C14 replay with fresh hosted controls; never boots a guest."""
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
from numa_allocation_verify import check
from numa_verify import require

EXPECTED={('c14-pair',False),('c14-four',False),('c14-inverted',False),
          ('c13-absent',False),('c14-four',True),('c13-absent',True)}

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
    runtime=(evidence/'runtime-commit.txt').read_text().strip()
    require(manifest['runtime_commit']==runtime,'RUNTIME_COMMIT')
    for name,digest in json.loads((evidence/'runtime-sources.json').read_text()).items():
        require(sha(source/name)==digest,'RUNTIME_SOURCE '+name)
    runs=json.loads((evidence/'final-runs.json').read_text());require(len(runs)==6 and len(set(runs))==6,'RUN_POPULATION')
    results=[];disks=[];roles=set();payloads={};candidates={}
    for role in ('lab','production'):
        candidate=evidence/('candidate-'+role);candidates[role]=candidate
        identity=json.loads((evidence/('candidate-'+role+'.json')).read_text())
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
    alternate={r['discovery']['profile']:r['allocation']['remote'] for r in results if 'allocation' in r}
    require(alternate=={'c14-pair':1,'c14-four':1,'c14-inverted':2},'DISTANCE_INVERSION')
    for name,marker in [('deps01','[INFO] scope=all'),('stack01','stack-check: PASS'),
                        ('image01','mcopy'),('command-policy01','actual_registry_executions=33'),('production01','production')]:
        r=json.loads((evidence/(name+'.json')).read_text());log=evidence/(name+'.log')
        require(r['exit']==0 and sha(log)==r['log_sha256'] and marker in log.read_text(),'REQUIRED_GATE '+name)
    producer=Path(json.loads((evidence/runs[0]/'receipt.json').read_text())['cwd'])
    def inputs(record):
        for name,digest in record['inputs'].items():
            logical=Path(name)
            if logical.is_absolute():
                require(logical.is_relative_to(producer),'PRODUCER_PATH');logical=logical.relative_to(producer)
            require((source/logical).resolve().is_relative_to(source) and sha(source/logical)==digest,'HOSTED_INPUT '+name)
    focal=json.loads((evidence/'host03/result.json').read_text());inputs(focal)
    require(focal['status']=='PASS' and focal['executions']==len(focal['cases'])==84,'FOCAL_POPULATION')
    focal_module=module(source/'scripts/test-numa-allocation-host.py','c14_host_spec')
    expected={(m,v,c) for m in focal_module.MODES for v,c in
        [('original',c) for c in focal_module.CASES]+[(r[0],r[3]) for r in focal_module.MUTANTS]}
    require({(r['mode'],r['variant'],r['case']) for r in focal['cases']}==expected,'FOCAL_CASES')
    for r in focal['cases']:
        d=evidence/'host03'/r['mode']/r['variant'];receipt(d,'compile',0)
        require(r['status']=='PASS' and sha(d/'test')==r['binary'],'FOCAL_BINARY')
        code=0 if r['variant']=='original' else 41
        require(r['exit']==code,'FOCAL_RECORDED_EXIT');receipt(d,r['case'],code)
        if r['variant']=='original':expected_out='PASS numa-allocation '+r['case']+'\n';expected_err=''
        else:expected_out='';expected_err='REFUSED '+next(x[4] for x in focal_module.MUTANTS if x[0]==r['variant'])+'\n'
        require((d/(r['case']+'.stdout')).read_text()==expected_out and
                (d/(r['case']+'.stderr')).read_text()==expected_err,'FOCAL_ORACLE')
    old=json.loads((evidence/'cache-regression01/results.json').read_text())
    old_spec=module(source/'scripts/per-cpu-allocator-host.py','c14_cache_spec')
    require(old['executions']==len(old['rows'])==123 and old['mutations']==24 and old['scenarios']==17,'CACHE_POPULATION')
    expected={(m,v,c) for m in old_spec.MODES for v,c in
        [('original',c) for c in old_spec.CASES]+[(r[0],r[4]) for r in old_spec.MUTANTS]}
    require({(r['mode'],r['variant'],r['case']) for r in old['rows']}==expected,'CACHE_CASES')
    for r in old['rows']:
        d=evidence/'cache-regression01'/r['mode']/r['variant'];receipt(d,'compile',0)
        require(sha(d/'test')==r['binary'],'CACHE_BINARY')
        code=41 if r['variant']!='original' else 17 if r['case'] in ('owned','pending') else 0
        require(r['exit']==code,'CACHE_RECORDED_EXIT')
        receipt(d,r['case'],code)
        expected_out='DETECTED live-embedded-lock\n' if code==17 else 'PASS '+r['case']+'\n' if code==0 else ''
        expected_err='REFUSED '+next(x[5] for x in old_spec.MUTANTS if x[0]==r['variant'])+'\n' if code==41 else ''
        require((d/(r['case']+'.stdout')).read_text()==expected_out and (d/(r['case']+'.stderr')).read_text()==expected_err,'CACHE_ORACLE')
    inherited=json.loads((evidence/'discovery-regression01/result.json').read_text());inputs(inherited)
    require(inherited['status']=='PASS' and len(inherited['cases'])==23,'DISCOVERY_POPULATION')
    for r in inherited['cases']:
        require(r['status']=='PASS','DISCOVERY_STATUS')
        receipt(evidence/'discovery-regression01',r['name']+'-build',0)
        receipt(evidence/'discovery-regression01',r['name']+'-run',-6 if r['compiling_mutant'] else 0)
    commands=[]
    def invoke(name,argv,seconds=300):
        with (out/(name+'.log')).open('xb') as log:
            r=subprocess.run(argv,cwd=source,stdout=log,stderr=subprocess.STDOUT,timeout=seconds)
        commands.append(dict(name=name,argv=argv,exit=r.returncode));require(r.returncode==0,'FRESH_'+name)
    capture=next(evidence/n for n in runs if json.loads((evidence/n/'launch.json').read_text())['profile']=='c14-four' and
                 not json.loads((evidence/n/'launch.json').read_text())['production'])
    invoke('records',[sys.executable,'-B','scripts/test-numa-allocation-records.py','--capture',str(capture),'--output',str(out/'records')])
    if not a.retained_only:
        invoke('allocation-hosted',[sys.executable,'-B','scripts/test-numa-allocation-host.py','--output',str(out/'allocation-hosted')])
        invoke('cache-hosted',[sys.executable,'-B','scripts/per-cpu-allocator-host.py',str(out/'cache-hosted')])
        invoke('discovery-hosted',[sys.executable,'-B','scripts/test-numa-host.py','--output',str(out/'discovery-hosted')])
        invoke('command-policy',[sys.executable,'-B','scripts/test-command-policy.py'])
    report=dict(status='PASS_C14_OFFLINE_REPLAY',runtime_commit=runtime,guest_results=results,disks=disks,
        retained_hosted_executions=230,fresh_commands=commands,new_guest_boots=0,new_kernel_builds=0,new_physical_runs=0,
        timing_authority=False)
    (out/'result.json').write_text(json.dumps(report,indent=2)+'\n')
    print(json.dumps(dict(status=report['status'],guests=len(results),fresh_commands=len(commands))))
    return 0

if __name__=='__main__':raise SystemExit(main())
