"""Explicit C16 continuation of the permanent interrupt/timer campaigns.

The integrated runtime includes the grouped capacity trace, the simultaneous
reader fixture and a fresh row when the shared wake observer is armed. This fence
binds every current runtime input; it does not relax a guest
predicate, deadline, population, source continuity check or negative control.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import time
import uuid
import zipfile
from numa_verify import require

ROOT = Path(__file__).resolve().parents[1]
NAME = 'c16-v1'
BASE = 'e52fae8e0a66578dc17d60eb236eb5bc1abb88f9'
RUNTIME = '1f4691b2051b21583c7cdec045986dc2445a1030'


def sha(path):
    with Path(path).open('rb') as stream:
        return hashlib.file_digest(stream,'sha256').hexdigest()


def enabled():
    selected = os.environ.get('HOBBYOS_NUMA_INTEGRATION')
    require(selected in (None,NAME),'C16_UNKNOWN_CONTRACT')
    return selected==NAME


def contract(root=ROOT):
    root = Path(root)
    value = json.loads((root/'scripts/numa-integration-runtime.json').read_text())
    require(value['schema']==1 and value['name']==NAME and value['base_commit']==BASE and
            value['runtime_commit']==RUNTIME, 'C16_RUNTIME_IDENTITY')
    paths = [Path('makefile')]
    for parent in ('kernel','bootloader','shared'):
        paths += [p.relative_to(root) for p in (root/parent).rglob('*') if p.suffix in ('.c','.h','.S','.ld')]
    require(len(paths)==len(value['files']) and set(map(str,paths))==set(value['files']), 'C16_RUNTIME_INVENTORY')
    for path,digest in value['files'].items():
        require(sha(root/path)==digest,'C16_RUNTIME_SOURCE '+path)
    require(set(value['changes_since_accepted_c15'])=={
        'kernel/src/memory/tlb_fixture.c','kernel/src/memory/tlb_fixture.h',
        'kernel/src/shell/commands/cmd_tlbtest.c','kernel/src/core/registry_contention_test.c',
        'kernel/src/shell/commands/cmd_taskdiag.c','kernel/src/memory/kernel_stack.c',
        'kernel/src/memory/numa_alloc.c','kernel/src/shell/serial_console.c',
        'kernel/src/core/scheduler.c','kernel/src/drivers/serial.c',
        'kernel/src/core/scheduler.h','kernel/src/core/lock_graph.c',
        'kernel/src/core/rcu_test.c','kernel/src/memory/kernel_stack.h',
        'kernel/src/drivers/serial.h','kernel/src/shell/commands/allocator_test.h'},'C16_RUNTIME_DELTA')
    return value


def scheduler_source():
    contract()
    text = subprocess.check_output(['gcc','-E','-P','-fdirectives-only','-ffreestanding',
        '-DHOBBYOS_SELFTEST=1','-DHOBBYOS_DEBUG_ASSERT=1','-DHOBBYOS_CONCURRENCY_MEASURE=0',
        'kernel/src/core/scheduler.c'],cwd=ROOT,text=True)
    text = re.sub(r'\s+\)',')',text)
    import runqueue_codegen
    runqueue_codegen.dispatch_lock_contract(text,(ROOT/'kernel/src/core/scheduler_runqueue.c').read_text())
    return text


def capture_role(artifact,role):
    require(enabled() and role in ('selftest','production'),'C16_CAPTURE_ROLE')
    value = contract(); artifact = Path(artifact).resolve()
    require(artifact.is_relative_to(ROOT/'backups'),'C16_CAPTURE_DESTINATION')
    directory = artifact/'candidates'/role
    files = {name:dict(bytes=(ROOT/name).stat().st_size,sha256=sha(ROOT/name)) for name in
             ('kernel.elf','BOOTX64.EFI','hobbyos.img')}
    identity = dict(role=role,runtime_commit=RUNTIME,source_files=value['files'],files=files)
    if directory.exists():
        old = json.loads((directory/'identity.json').read_text())
        require(old['role']==role and old['runtime_commit']==RUNTIME and old['source_files']==value['files'] and
                all(old['files'][p]==files[p] for p in ('kernel.elf','BOOTX64.EFI')),'C16_ROLE_CHANGED')
        native_role_binary(artifact,role,files['kernel.elf']['sha256'])
        return
    directory.mkdir(parents=True)
    for name in files: shutil.copyfile(ROOT/name,directory/name)
    (directory/'identity.json').write_text(json.dumps(identity,indent=2)+'\n')


def native_role_binary(artifact,role,digest):
    require(enabled() and role in ('selftest','production'),'C16_NATIVE_ROLE')
    value = contract(); directory = Path(artifact)/'candidates'/role
    identity = json.loads((directory/'identity.json').read_text())
    require(identity['role']==role and identity['runtime_commit']==RUNTIME and
            identity['source_files']==value['files'],'C16_ROLE_SOURCE')
    for name,row in identity['files'].items():
        require(sha(directory/name)==row['sha256'] and (directory/name).stat().st_size==row['bytes'],
                'C16_ROLE_BYTES')
    binary = directory/'kernel.elf'
    require(sha(binary)==digest,'C16_ROLE_ELF')
    symbols = {line.split()[-1] for line in subprocess.check_output(['nm','-an',str(binary)],text=True).splitlines()
               if line.strip()}
    for name in ('cmd_irq','cmd_taskdiag','cmd_tlbtest','rcu_test_report'):
        require((name in symbols)==(role=='selftest'),'C16_ROLE_SURFACE '+name)
    return binary


def admit_launch(artifact,runtime):
    from validation_resources import before_step
    require(enabled(),'C16_CONTRACT_NOT_SELECTED')
    value=contract(); artifact=Path(artifact).resolve(); runtime=Path(runtime).resolve()
    require(artifact.is_relative_to(ROOT/'backups'),'C16_ADMISSION_DESTINATION')
    directory=artifact/'launch-admissions'/str(uuid.uuid4());directory.mkdir(parents=True)
    before_step(directory,'native')
    record=dict(runtime=str(runtime),runtime_commit=RUNTIME,source_files=value['files'],before_ns=time.time_ns())
    (directory/'admission.json').write_text(json.dumps(record,indent=2)+'\n')
    return directory


def launched(directory,runtime):
    directory=Path(directory).resolve();runtime=Path(runtime).resolve()
    require(directory.is_relative_to(ROOT/'backups'),'C16_LAUNCH_DESTINATION')
    admission=json.loads((directory/'admission.json').read_text())
    require(admission['runtime']==str(runtime),'C16_LAUNCH_RUNTIME')
    pid=int((runtime/'qemu.pid').read_text());proc=Path('/proc')/str(pid)
    cmdline=(proc/'cmdline').read_bytes()
    receipt=json.loads((directory/'receipt.json').read_text())
    require(cmdline==(b'\0'.join(os.fsencode(s) for s in receipt['argv'])+b'\0'),'C16_LAUNCH_ARGV')
    record=dict(pid=pid,start_ticks=int((proc/'stat').read_text().rsplit(')',1)[1].split()[19]),
                executable_sha256=sha(proc/'exe'),started_ns=time.time_ns(),cmdline_sha256=hashlib.sha256(cmdline).hexdigest())
    (directory/'cmdline.bin').write_bytes(cmdline)
    (directory/'launched.json').write_text(json.dumps(record,indent=2)+'\n')


def stopped(directory):
    directory=Path(directory).resolve()
    require(directory.is_relative_to(ROOT/'backups'),'C16_STOP_DESTINATION')
    record=json.loads((directory/'launched.json').read_text());proc=Path('/proc')/str(record['pid'])
    if proc.exists():
        ticks=int((proc/'stat').read_text().rsplit(')',1)[1].split()[19])
        require(ticks!=record['start_ticks'],'C16_OWNED_PROCESS_STILL_RUNNING')
    (directory/'stopped.json').write_text(json.dumps(dict(pid=record['pid'],start_ticks=record['start_ticks'],
        stopped_ns=time.time_ns(),owned_process_stopped=True),indent=2)+'\n')


def retain_disk(artifact,image):
    artifact=Path(artifact).resolve();image=Path(image).absolute()
    require(enabled() and artifact.is_relative_to(ROOT/'backups') and
            image.is_relative_to(artifact/'qemu') and image.name=='hobbyos.img' and
            image.is_file() and not image.is_symlink(),'C16_POSTRUN_PATH')
    matches=[]
    for receipt in (artifact/'launch-admissions').glob('*/receipt.json'):
        row=json.loads(receipt.read_text())
        if row['image']['path']==str(image.resolve()):matches.append(receipt.parent)
    require(len(matches)==1,'C16_POSTRUN_LAUNCH')
    stop=json.loads((matches[0]/'stopped.json').read_text())
    require(stop['owned_process_stopped'],'C16_POSTRUN_LIVE')
    digest=sha(image);size=image.stat().st_size;archive=image.with_name('postrun-image.zip')
    with zipfile.ZipFile(archive,'x',compression=zipfile.ZIP_DEFLATED) as z:
        z.write(image,'guest.img')
    with zipfile.ZipFile(archive) as z:
        require(z.namelist()==['guest.img'] and z.testzip() is None,'C16_POSTRUN_CRC')
        with z.open('guest.img') as stream:
            require(hashlib.file_digest(stream,'sha256').hexdigest()==digest,'C16_POSTRUN_HASH')
    value=dict(status='LOSSLESS_RETAINED',sha256=digest,bytes=size,
               admission=matches[0].name,archive_sha256=sha(archive))
    image.with_name('postrun-image.json').write_text(json.dumps(value,indent=2)+'\n')
    require(image.stat().st_size==size and sha(image)==digest,'C16_POSTRUN_SOURCE_CHANGED')
    image.unlink()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode',choices=('source','capture','admit','launched','stopped','retain-disk'))
    parser.add_argument('--artifact',type=Path)
    parser.add_argument('--role',choices=('selftest','production'))
    parser.add_argument('--runtime',type=Path)
    parser.add_argument('--admission',type=Path)
    parser.add_argument('--image',type=Path)
    args = parser.parse_args()
    require(enabled(),'C16_CONTRACT_NOT_SELECTED')
    if args.mode=='capture': capture_role(args.artifact,args.role)
    elif args.mode=='admit': print(admit_launch(args.artifact,args.runtime))
    elif args.mode=='launched': launched(args.admission,args.runtime)
    elif args.mode=='stopped': stopped(args.admission)
    elif args.mode=='retain-disk': retain_disk(args.artifact,args.image)
    else:
        value = contract()
        print(json.dumps(dict(status='PASS',runtime_commit=RUNTIME,runtime_files=len(value['files']))))


if __name__=='__main__': main()
