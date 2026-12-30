#!/usr/bin/env python3
"""Offline C13 evidence replay and fresh actual-C controls; never starts a guest."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import zipfile
from numa_verify import check, require

RUNS=('qemu05-c13-absent','qemu06-c13-single','qemu07-c13-pair','qemu08-c13-asymmetric',
      'qemu09-production-asymmetric','qemu10-production-absent')
PAYLOADS={'kernel.elf':'::/kernel.elf','BOOTX64.EFI':'::/EFI/BOOT/BOOTX64.EFI',
          'font':'::/EFI/fonts/zap-light16.psf','logo':'::/EFI/images/logo.bmp','startup':'::/startup.nsh'}


def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream,'sha256').hexdigest()


def disk_payloads(image, work):
    work.mkdir()
    listing=subprocess.check_output(['mdir','-a','-b','-/','-i',str(image),'::'],text=True).splitlines()
    allowed=set(PAYLOADS.values())|{'::/EFI/','::/EFI/BOOT/','::/EFI/fonts/','::/EFI/images/','::/NvVars'}
    require(len(listing)==len(set(listing)) and set(PAYLOADS.values())<=set(listing)<=allowed,'FAT_CONTENTS')
    result={}
    for name,guest in PAYLOADS.items():
        target=work/name
        subprocess.run(['mcopy','-i',str(image),guest,str(target)],check=True,capture_output=True)
        result[name]=dict(bytes=target.stat().st_size,sha256=sha(target))
    if '::/NvVars' in listing:
        target=work/'NvVars'
        subprocess.run(['mcopy','-i',str(image),'::/NvVars',str(target)],check=True,capture_output=True)
        result['NvVars']=dict(bytes=target.stat().st_size,sha256=sha(target))
    return result


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bundle',type=Path,default=Path.cwd())
    parser.add_argument('--output',type=Path,required=True)
    parser.add_argument('--retained-only',action='store_true')
    a=parser.parse_args()
    root=a.bundle.resolve();out=a.output.resolve();out.mkdir(parents=True,exist_ok=False)
    source=root/'source';evidence=root/'evidence'
    manifest=json.loads((root/'manifest.json').read_text())
    for name,expected in manifest['files'].items():
        path=root/name
        require(path.resolve().is_relative_to(root) and not path.is_symlink() and path.is_file(),'MANIFEST_PATH')
        require(path.stat().st_size==expected['bytes'] and sha(path)==expected['sha256'],'MANIFEST_FILE '+name)
    actual={str(p.relative_to(root)) for p in root.rglob('*') if p.is_file()}
    require(actual==set(manifest['files'])|{'manifest.json'},'MANIFEST_CLOSURE')
    results=[];disks=[]
    candidates={role:evidence/('candidate-'+role) for role in ('lab','production')}
    payloads={}
    for role,candidate in candidates.items():
        identity=json.loads((candidate/'identity.json').read_text())
        for name,digest in identity['files'].items():
            require(sha(candidate/name)==digest,'CANDIDATE_IDENTITY')
        payloads[role]=disk_payloads(candidate/'hobbyos.img',out/('payload-'+role))
        require(payloads[role]['kernel.elf']['sha256']==sha(candidate/'kernel.elf'),'IMAGE_ELF')
    for name in RUNS:
        directory=evidence/name
        result=check(directory);retained=json.loads((directory/'result.json').read_text())
        require(result==retained,'RETAINED_RESULT '+name)
        meta=json.loads((directory/'launch.json').read_text())
        for path,digest in meta['source_files'].items():
            require(sha(source/path)==digest,'RUNTIME_SOURCE '+path)
        role='production' if meta.get('production') else 'lab'
        require(sha(candidates[role]/'hobbyos.img')==meta['image'] and sha(candidates[role]/'kernel.elf')==meta['kernel'],'RUN_CANDIDATE')
        receipt=json.loads((directory/'postrun-image.json').read_text())
        with tempfile.TemporaryDirectory(prefix='disk-',dir=out) as temp:
            temp=Path(temp)
            with zipfile.ZipFile(directory/'postrun-image.zip') as archive:
                require(archive.namelist()==['guest.img'] and archive.testzip() is None,'POSTRUN_ARCHIVE')
                with archive.open('guest.img') as src,(temp/'guest.img').open('xb') as dst:
                    shutil.copyfileobj(src,dst)
            image=temp/'guest.img'
            require(sha(image)==receipt['sha256'] and image.stat().st_size==receipt['bytes'],'POSTRUN_IMAGE')
            observed=disk_payloads(image,temp/'payloads')
            require({k:observed[k] for k in PAYLOADS}=={k:payloads[role][k] for k in PAYLOADS},'POSTRUN_PAYLOADS')
            disks.append(dict(run=name,sha256=receipt['sha256'],payloads=observed))
        results.append(result)
    # Required build/check attempts keep their raw logs and exit receipts.
    for name in ('deps01','stack02','image02','production01','command-policy01'):
        row=json.loads((evidence/(name+'.json')).read_text())
        require(row['exit']==0 and (evidence/(name+'.log')).stat().st_size>0,'REQUIRED_GATE '+name)
    hosted=json.loads((evidence/'host05/result.json').read_text())
    require(hosted['status']=='PASS' and len(hosted['cases'])==23 and all(x['status']=='PASS' for x in hosted['cases']), 'HOSTED_CLOSURE')
    producer_root=Path(json.loads((evidence/RUNS[0]/'receipt.json').read_text())['cwd'])
    for name,digest in hosted['inputs'].items():
        # Python 3.12 records __file__ as an absolute producer path. Resolve
        # that identity inside this extraction, never by reopening its origin.
        logical=Path(name)
        if logical.is_absolute():
            require(logical.is_relative_to(producer_root),'HOSTED_PRODUCER_PATH')
            logical=logical.relative_to(producer_root)
        require((source/logical).resolve().is_relative_to(source),'HOSTED_INPUT_PATH')
        require(sha(source/logical)==digest,'HOSTED_INPUT '+name)
    for row in hosted['cases']:
        for phase in ('build','run'):
            prefix=evidence/'host05'/(row['name']+'-'+phase)
            receipt=json.loads(prefix.with_suffix('.json').read_text())
            require(receipt['exit']==(-6 if phase=='run' and row['compiling_mutant'] else 0),'HOSTED_EXIT')
            for stream in ('stdout','stderr'):
                require(sha(prefix.with_suffix('.'+stream))==receipt[stream],'HOSTED_RAW')
    # Recheck the inherited CPUID suite without rewriting its original receipts.
    spec=importlib.util.spec_from_file_location('c13_topology_host',source/'scripts/cpu-topology-host.py')
    topology=importlib.util.module_from_spec(spec);spec.loader.exec_module(topology)
    topology_result=topology.verify(evidence/'cpu-topology01')
    commands=[]
    def invoke(name,argv,cwd):
        with (out/(name+'.log')).open('xb') as log:
            result=subprocess.run(argv,cwd=cwd,stdout=log,stderr=subprocess.STDOUT,timeout=300)
        commands.append(dict(name=name,argv=argv,exit=result.returncode))
        require(result.returncode==0,'FRESH_CONTROL '+name)
    invoke('records',[sys.executable,'-B',str(source/'scripts/test-numa-records.py'),'--capture',
        str(evidence/'qemu08-c13-asymmetric'),'--output',str(out/'record-controls')],source)
    if not a.retained_only:
        # These tests build only explicit hosted fixtures, not a new kernel or image.
        invoke('hosted',[sys.executable,'-B','scripts/test-numa-host.py','--output',str(out/'hosted')],source)
        invoke('command-policy',[sys.executable,'-B','scripts/test-command-policy.py'],source)
    report=dict(status='PASS_C13_OFFLINE_REPLAY',scope='retained guests and build records; fresh record controls'+
                ('; fresh hosted C/sanitizers and command policy' if not a.retained_only else ''),
                runtime_commit=manifest['runtime_commit'],guest_results=results,disks=disks,
                retained_hosted_cases=len(hosted['cases']),topology=topology_result,commands=commands,
                new_guest_boots=0,new_kernel_builds=0,new_physical_runs=0)
    (out/'result.json').write_text(json.dumps(report,indent=2)+'\n')
    print(json.dumps(dict(status=report['status'],guests=len(results),fresh_commands=len(commands)),sort_keys=True))
    return 0


if __name__=='__main__':
    raise SystemExit(main())
