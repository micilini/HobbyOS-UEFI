#!/usr/bin/env python3
"""Run and replay the complete permanent IRQ and timer campaigns on C16.

The existing native semantic readers remain authoritative. Relocation maps
only retained paths; real kernel/EFI/disk bytes and exact launch receipts are
required. This adapter neither supplies missing legacy evidence nor boots a
guest during replay.
"""
import argparse
import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time
import zipfile
import numa_integration_current as current
from numa_replay import disk_payloads, PAYLOADS
from numa_verify import require
from validation_resources import admit, before_step

ROOT=Path(__file__).resolve().parents[1]
FAMILIES={'interrupts':'interrupt-bringup','clockevent':'timer-clockevent'}


def write(path,value):
    with Path(path).open('x') as stream:json.dump(value,stream,indent=2);stream.write('\n')


class Transport:
    def __init__(self,source,evidence):
        self.source=source;self.evidence=evidence
        self.run=json.loads((evidence/'campaign.json').read_text())
        self.original=Path(self.run['artifact'])

    def mapped(self,path):
        path=Path(path)
        if not path.is_absolute():path=Path(self.run['source_root'])/path
        require(path.is_relative_to(self.original),'BRINGUP_UNLISTED_PATH '+str(path))
        name=path.relative_to(self.original)
        require('..' not in name.parts,'BRINGUP_PARENT_PATH')
        result=self.evidence/name
        require(result.is_file() and not result.is_symlink(),'BRINGUP_MISSING_PATH '+str(name))
        return result

    def source_manifest(self,path):
        rows={}
        for line in Path(path).read_text().splitlines():
            digest,separator,name=line.partition('  ')
            require(separator and re.fullmatch('[0-9a-f]{64}',digest) and
                    name not in rows and not Path(name).is_absolute() and '..' not in Path(name).parts,
                    'BRINGUP_SOURCE_MANIFEST')
            rows[name]=digest
            require(current.sha(self.source/name)==digest,'BRINGUP_SOURCE_BYTES '+name)
        require(rows,'BRINGUP_EMPTY_SOURCE_MANIFEST')
        return rows

    def verify_source_identity(self):
        contract=current.contract(self.source)
        require(self.run['runtime_commit']==contract['runtime_commit'] and
                self.run['source_files']==contract['files'],'BRINGUP_RUNTIME')
        for name,digest in self.run['harness_files'].items():
            require(current.sha(self.source/name)==digest,'BRINGUP_HARNESS '+name)
        self.source_manifest(self.evidence/'source-before.sha256')

    def elf_tool(self,digest,kind):
        require(kind in ('undefined','strings'),'BRINGUP_ELF_TOOL')
        binaries=list((self.evidence/'candidates').glob('*/kernel.elf'))
        binaries+=list((self.evidence/'negative-kernels').glob('*.elf'))
        matches=[p for p in binaries if current.sha(p)==digest]
        require(matches,'BRINGUP_ELF_MISSING')
        argv=['nm','-u',str(matches[0])] if kind=='undefined' else ['strings',str(matches[0])]
        return subprocess.check_output(argv,text=True)


def launch_geometry(argv):
    require(all(argv.count(option)==1 for option in ('-smp','-machine','-accel','-m')),
            'BRINGUP_LAUNCH_OPTIONS')
    # qemu-agent passes a complete topology. Check every field before
    # comparing the population with the numeric column in the native ledger.
    geometry=argv[argv.index('-smp')+1]
    match=re.fullmatch(r'(1|2|4|8|24),sockets=1,cores=\1,threads=1',geometry)
    require(match is not None and argv[argv.index('-m')+1]=='2G','BRINGUP_GEOMETRY')
    machine=argv[argv.index('-machine')+1]
    accel=argv[argv.index('-accel')+1]
    require(machine in ('q35','pc') and accel in ('kvm','tcg,thread=multi'),'BRINGUP_MACHINE')
    return match[1],machine,accel.split(',')[0]


def launch_proofs(transport,rows):
    evidence=transport.evidence;result=[];seen=set();ordinary=set();negative=set()
    negative_images=json.loads((evidence/'negative-images.json').read_text())
    directories=sorted((evidence/'launch-admissions').iterdir())
    require(directories,'BRINGUP_NO_LAUNCHES')
    for directory in directories:
        admission=json.loads((directory/'admission.json').read_text())
        receipt=json.loads((directory/'receipt.json').read_text())
        live=json.loads((directory/'launched.json').read_text())
        stop=json.loads((directory/'stopped.json').read_text())
        cmdline=(directory/'cmdline.bin').read_bytes()
        require(admission['source_files']==transport.run['source_files'] and
                admission['runtime_commit']==transport.run['runtime_commit'],'BRINGUP_LAUNCH_SOURCE')
        require(cmdline==b'\0'.join(os.fsencode(x) for x in receipt['argv'])+b'\0' and
                current.sha(directory/'cmdline.bin')==live['cmdline_sha256'],'BRINGUP_LIVE_ARGV')
        require(stop['owned_process_stopped'] and stop['pid']==live['pid'] and
                stop['start_ticks']==live['start_ticks'] and
                admission['before_ns']<live['started_ns']<stop['stopped_ns'],'BRINGUP_PROCESS_CLOSURE')
        storage=list((directory/'resource-attempts').glob('*/storage.json'))
        require(len(storage)==1,'BRINGUP_STORAGE_POPULATION')
        resource=json.loads(storage[0].read_text())
        require(resource['status']=='AVAILABLE' and resource['purpose']=='before-native' and
                resource['admission_floor_bytes']==4*1024**3 and
                resource['temporary_peak_bytes']==128*1024**2 and
                resource['emergency_receipt_bytes']==64*1024**2 and not resource['failed_filesystems'] and
                all(fs['filesystem']['free_bytes']>=fs['required_bytes'] and
                    fs['filesystem']['free_inodes']>=fs['required_inodes'] and not fs['filesystem']['read_only']
                    for fs in resource['filesystems'].values()),'BRINGUP_STORAGE')
        original_image=Path(receipt['image']['path'])
        require(original_image.is_relative_to(transport.original),'BRINGUP_DISK_PATH')
        relative=original_image.relative_to(transport.original)
        require('..' not in relative.parts and str(relative) not in seen,'BRINGUP_DUPLICATE_BOOT')
        seen.add(str(relative))
        if relative.parts[0]=='negatives':
            require(original_image.name in ('hobbyos.img','reset-hobbyos.img'),'BRINGUP_NEGATIVE_IMAGE')
            image=transport.mapped(original_image);key=str(relative);negative.add(key)
            require(key in negative_images,'BRINGUP_NEGATIVE_RECEIPT')
            disk=negative_images[key]
            require(disk['admission']==directory.name and image.stat().st_size==disk['bytes'] and
                    current.sha(image)==disk['sha256'],'BRINGUP_NEGATIVE_BYTES')
            binary=evidence/'negative-kernels'/(receipt['elf']['sha256']+'.elf')
            require(current.sha(binary)==disk['kernel']==receipt['elf']['sha256'],'BRINGUP_NEGATIVE_KERNEL')
            with tempfile.TemporaryDirectory(prefix='bringup-negative-') as temporary:
                payloads=disk_payloads(image,Path(temporary)/'payloads')
                require(payloads['kernel.elf']['sha256']==disk['kernel'],'BRINGUP_NEGATIVE_FAT')
            stage=relative.parent.name+('-reset' if original_image.name=='reset-hobbyos.img' else '')
            name=relative.parent
        else:
            require(relative.parts[0]=='qemu' and original_image.name=='hobbyos.img','BRINGUP_DISK_PATH')
            name=relative.parent;ordinary.add(str(name));stage=name.name
            disk=verify_retained_disk(evidence,name,directory,receipt)
        cpus,machine,accel=launch_geometry(receipt['argv'])
        linked=[r for r in rows if r.get('scenario')==stage or r.get('stage')==stage]
        require(linked or (relative.parts[0]=='negatives' and original_image.name=='reset-hobbyos.img'
                           and (cpus,machine,accel)==('1','q35','tcg')
                           and receipt['elf']['sha256']==current.sha(evidence/'candidates/selftest/kernel.elf')),
                'BRINGUP_UNLINKED_LAUNCH')
        for row in linked:
            key='kernel_sha256' if 'kernel_sha256' in row else 'kernel_hash'
            require(row[key]==receipt['elf']['sha256'] and row['smp']==cpus and
                    row['machine']==machine and row['accel']==accel,'BRINGUP_ROW_LAUNCH')
        result.append(dict(stage=stage,cpus=cpus,machine=machine,accel=accel,
                           kernel=receipt['elf']['sha256'],postrun=disk['sha256']))
    actual={str(p.parent.relative_to(evidence)) for p in (evidence/'qemu').glob('*/launch.env')}
    require(actual==ordinary and negative==set(negative_images),'BRINGUP_BOOT_COVERAGE')
    return result


def verify_retained_disk(evidence,name,directory,receipt):
    folder=evidence/name;disk=json.loads((folder/'postrun-image.json').read_text())
    require(disk['status']=='LOSSLESS_RETAINED' and disk['admission']==directory.name and
            current.sha(folder/'postrun-image.zip')==disk['archive_sha256'],'BRINGUP_DISK_RECEIPT')
    with tempfile.TemporaryDirectory(prefix='bringup-disk-') as temporary:
        temporary=Path(temporary)
        with zipfile.ZipFile(folder/'postrun-image.zip') as archive:
            require(archive.namelist()==['guest.img'] and archive.testzip() is None,'BRINGUP_DISK_CRC')
            with archive.open('guest.img') as src,(temporary/'guest.img').open('xb') as dst:
                shutil.copyfileobj(src,dst)
        image=temporary/'guest.img'
        require(image.stat().st_size==disk['bytes'] and current.sha(image)==disk['sha256'],'BRINGUP_DISK_BYTES')
        payloads=disk_payloads(image,temporary/'payloads')
        require(payloads['kernel.elf']['sha256']==receipt['elf']['sha256']==
                current.sha(folder/'kernel.payload.elf'),'BRINGUP_DISK_KERNEL')
    return disk


def seal_negative_images(evidence):
    """Retain the real negative/reset FAT disks and their actual ELF payloads."""
    result={};binaries=evidence/'negative-kernels';binaries.mkdir()
    for path in sorted((evidence/'launch-admissions').glob('*/receipt.json')):
        receipt=json.loads(path.read_text());image=Path(receipt['image']['path'])
        if not image.is_relative_to(evidence/'negatives'):continue
        require(image.is_file() and not image.is_symlink(),'BRINGUP_NEGATIVE_IMAGE')
        key=str(image.relative_to(evidence));require(key not in result,'BRINGUP_NEGATIVE_DUPLICATE')
        require(json.loads((path.parent/'stopped.json').read_text())['owned_process_stopped'],
                'BRINGUP_NEGATIVE_STILL_RUNNING')
        with tempfile.TemporaryDirectory(prefix='bringup-negative-') as temporary:
            folder=Path(temporary)/'payloads';payloads=disk_payloads(image,folder)
            digest=payloads['kernel.elf']['sha256'];require(digest==receipt['elf']['sha256'],'BRINGUP_NEGATIVE_FAT')
            target=binaries/(digest+'.elf')
            if target.exists():require(current.sha(target)==digest,'BRINGUP_NEGATIVE_ELF')
            else:shutil.copyfile(folder/'kernel.elf',target)
        result[key]=dict(admission=path.parent.name,bytes=image.stat().st_size,
                         sha256=current.sha(image),kernel=digest)
    write(evidence/'negative-images.json',result)


def verify(family,evidence,source):
    require(source==ROOT,'BRINGUP_READER_SOURCE')
    os.environ['HOBBYOS_NUMA_INTEGRATION']=current.NAME
    for key in ('HOBBYOS_TEST_ARTIFACT','HOBBYOS_TIMER_ARTIFACT','HOBBYOS_TIMER_FAIR_ARTIFACT',
                'HOBBYOS_TIMER_AUTONOMOUS_ARTIFACT'):
        os.environ.pop(key,None)
    transport=Transport(source,evidence)
    require(transport.run['family']==family and transport.run['argv']==
            ['bash','scripts/test-'+FAMILIES[family]+'.sh','all'],'BRINGUP_CAMPAIGN')
    completion=json.loads((evidence/'campaign-exit.json').read_text())
    require(completion['exit']==0 and current.sha(evidence/'campaign.log')==completion['log_sha256'] and
            transport.run['started_ns']<completion['ended_ns'],'BRINGUP_COMPLETION')
    name='verify-'+FAMILIES[family]
    spec=importlib.util.spec_from_file_location(name.replace('-','_'),source/'scripts'/(name+'.py'))
    reader=importlib.util.module_from_spec(spec);spec.loader.exec_module(reader)
    reader.ROOT=source;reader.ARTIFACT=evidence
    if family=='clockevent':
        reader.FAIR_ARTIFACT=evidence/'fair-dispatch';reader.AUTONOMOUS_ARTIFACT=evidence/'boot-to-shell'
    raw_rows=reader.read_rows()
    require(len(raw_rows)==len({r['stage'] for r in raw_rows}),'BRINGUP_DUPLICATE_STAGE')
    reader.read_rows=lambda:[dict(r,log=str(transport.mapped(r['log']))) if r.get('log') else r for r in raw_rows]
    for row in raw_rows:
        if row.get('log'):require(current.sha(transport.mapped(row['log']))==row['sha256'],'BRINGUP_ROW_LOG')
    with contextlib.redirect_stdout(io.StringIO()) as log:reader.verify('matrix',portable=transport)
    launches=launch_proofs(transport,raw_rows)
    return dict(status='PASS_FULL_PERMANENT_CAMPAIGN',family=family,stages=len(raw_rows),
                launches=launches,semantic_reader_output=log.getvalue(),guest_boots_during_replay=0)


def run(family,evidence):
    require(evidence.is_relative_to(ROOT/'backups'),'BRINGUP_DESTINATION')
    evidence.mkdir(parents=True,exist_ok=False)
    runtime=Path(tempfile.mkdtemp(prefix='hobbyos-c16-bringup-'))
    value=current.contract()
    admit(evidence,stages={'full-family':{'state':'MISSING'}},durable={'full-family':2*1024**3},
          temporary=128*1024**2,minimum=4*1024**3,purpose='before-permanent-'+family)
    env={k:os.environ[k] for k in ('PATH','HOME','LANG','LC_ALL','TMPDIR') if k in os.environ}
    env.update(HOBBYOS_NUMA_INTEGRATION=current.NAME,HOBBYOS_EXPECTED_BRANCH='feat/smp-concurrency',
               HOBBYOS_TEST_ARTIFACT=str(evidence),HOBBYOS_TEST_RUNTIME=str(runtime),PYTHONDONTWRITEBYTECODE='1')
    harness={str(p.relative_to(ROOT)):current.sha(p) for p in (ROOT/'scripts').rglob('*')
             if p.is_file() and p.suffix not in ('.pyc','.o','.d','.su')}
    argv=['bash','scripts/test-'+FAMILIES[family]+'.sh','all']
    write(evidence/'campaign.json',dict(schema=1,family=family,argv=argv,source_root=str(ROOT),
        artifact=str(evidence),runtime=str(runtime),started_ns=time.time_ns(),
        runtime_commit=value['runtime_commit'],source_files=value['files'],harness_files=harness))
    before_step(evidence,'build')
    with (evidence/'prepare-clean.log').open('xb') as log:
        subprocess.run(['make','clean'],cwd=ROOT,env=env,stdout=log,stderr=subprocess.STDOUT,check=True)
    with (evidence/'campaign.log').open('xb') as log:
        result=subprocess.run(argv,cwd=ROOT,env=env,stdout=log,stderr=subprocess.STDOUT)
    write(evidence/'campaign-exit.json',dict(exit=result.returncode,ended_ns=time.time_ns(),
                                           log_sha256=current.sha(evidence/'campaign.log')))
    require(not any(p.is_socket() or p.suffix=='.pid' for p in runtime.rglob('*')),'BRINGUP_CLEANUP')
    write(evidence/'cleanup.json',dict(runtime=str(runtime),owned_process_stopped=True))
    require(result.returncode==0,'BRINGUP_NATIVE_FAILURE')
    seal_negative_images(evidence)
    proof=verify(family,evidence,ROOT);write(evidence/'result.json',proof)
    return proof


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode',choices=('run','verify'))
    parser.add_argument('--family',choices=FAMILIES,required=True)
    parser.add_argument('--evidence',type=Path,required=True)
    parser.add_argument('--source-root',type=Path,default=ROOT)
    args=parser.parse_args();evidence=args.evidence.resolve()
    proof=run(args.family,evidence) if args.mode=='run' else verify(args.family,evidence,args.source_root.resolve())
    print(json.dumps(proof,sort_keys=True))
