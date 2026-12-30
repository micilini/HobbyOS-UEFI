#!/usr/bin/env python3
"""C14 local NUMA allocation campaign; observed dispatch returns, no physical COM."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import uuid
import zipfile
from numa_profiles import PROFILES
from numa_verify import require
from numa_allocation_verify import check
from validation_resources import before_step


def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream,'sha256').hexdigest()


def run(a):
    out=a.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    before_step(out,'native')
    runtime=Path(tempfile.mkdtemp(prefix='hobbyos-c14-'))
    p=PROFILES[a.profile]
    image=runtime/'guest.img'
    shutil.copyfile(a.build/'hobbyos.img',image)
    elf=(a.build/'kernel.elf').resolve()
    uid=str(uuid.uuid4())
    env={k:os.environ[k] for k in ('PATH','HOME','LANG','LC_ALL','TMPDIR') if k in os.environ}
    env.update(QEMU_RUNTIME=str(runtime),QEMU_VM_ID=uid,HOBBYOS_IMAGE=str(image),HOBBYOS_KERNEL=str(elf),
               SMP=str(p['cpus']),MEM=f"{p['mib']}M",OVMF_FD='/usr/share/ovmf/OVMF.fd',MACHINE='q35',
               ACCEL=a.accel,NUMA_CONTRACT='discovery-v1',QEMU_NUMA_PROFILE=a.profile,
               QEMU_LAUNCH_RECEIPT=str(out/'receipt.json'))
    env['QEMU_GDB_SOCKET']=str(runtime/'gdb.sock')
    sources=[Path('makefile')]
    for path in ('kernel','bootloader','shared'):
        sources += sorted(p for p in Path(path).rglob('*') if p.suffix in ('.c','.h','.S','.ld'))
    meta=dict(profile=a.profile,production=a.production,accel=a.accel,uuid=uid,runtime=str(runtime),image=sha(image),kernel=sha(elf),
              source_head=subprocess.check_output(['git','rev-parse','HEAD'],text=True).strip(),
              source_files={str(p):sha(p) for p in sources})
    (out/'launch.json').write_text(json.dumps(meta,indent=2)+'\n')
    def agent(action):
        with (out/(action+'.log')).open('xb') as log:
            subprocess.run(['bash','scripts/qemu-agent.sh',action],env=env,stdout=log,
                           stderr=subprocess.STDOUT,check=True,timeout=60)
    command_sequence=0
    def command(text):
        nonlocal command_sequence
        command_sequence+=1
        with (out/(text.replace(' ','-')+'.log')).open('xb') as log:
            subprocess.run([sys.executable,'-B','scripts/foundation-qemu.py','production-command',
                '--root',str(Path.cwd()),'--runtime',str(runtime),'--gdb-socket',str(runtime/'gdb.sock'),
                '--elf',str(elf),'--record',str(out/'commands.jsonl'),
                '--gdb-log',str(out/(text.replace(' ','-')+'-gdb.log')),'--transport-log',str(out/(text.replace(' ','-')+'-transport.log')),
                '--profile-id',a.profile,'--vm-id',uid,'--candidate-sha256',meta['kernel'],
                '--sequence',str(command_sequence),'--payload',text,'--timeout','180',
                '--allowed-status','0','--input-profile','stress'],env=env,
                stdout=log,stderr=subprocess.STDOUT,check=True,timeout=190)
    def wait(marker, seconds, offset=0):
        until=time.monotonic()+seconds
        while time.monotonic()<until:
            raw=(runtime/'qemu-serial.log').read_bytes()
            require(b'PANIC' not in raw and b'[NUMA][ERROR]' not in raw and b'[UEFI] ERROR' not in raw,'GUEST_FAULT')
            if marker in raw[offset:]:
                return
            require(proc.exists(),'QEMU_EXIT')
            time.sleep(.2)
        raise TimeoutError(marker.decode())
    try:
        agent('start')
        proc=Path('/proc')/(runtime/'qemu.pid').read_text().strip()
        (out/'cmdline.bin').write_bytes((proc/'cmdline').read_bytes())
        wait(b'[BOOT][RUNTIME_READY] PASS',180)
        print('READY',a.profile,flush=True)
        offset=(runtime/'qemu-serial.log').stat().st_size
        command('mem')
        wait(b'[NUMA][SUMMARY]',60,offset)
        if a.production:
            command('cpu') # Existing observer confirms exact input and handler return.
        else:
            command('cpu topology')
            wait(b'[NUMA][END]',90)
            # Require a complete END line, including its CRC, before closing the VM.
            until=time.monotonic()+5
            while time.monotonic()<until:
                raw=(runtime/'qemu-serial.log').read_bytes()
                if any(line.startswith(b'[NUMA][END]') and b' crc=' in line and line.endswith(b'\n')
                       for line in raw.splitlines(keepends=True)):
                    break
                time.sleep(.1)
            else:
                raise TimeoutError('END line completion')
            if a.profile.startswith('c14-'):
                command('alloctest numa')
                command('alloctest cache')
                command('alloctest hardening')
                command('irq check')
    except BaseException as exc:
        (out/'failure.json').write_text(json.dumps(dict(type=type(exc).__name__,message=str(exc)),indent=2)+'\n')
        raise
    finally:
        if (runtime/'qemu.pid').exists():
            agent('stop')
        for name in ('launch.env','qemu-serial.log','qemu-debugcon.log','qemu-trace.log'):
            if (runtime/name).exists():
                shutil.copyfile(runtime/name,out/name)
        require(not any(p.is_socket() or p.suffix=='.pid' for p in runtime.iterdir()),'RUNTIME_CLEANUP')
        # Retain the complete post-run disk even when OVMF wrote variables.
        # Verify lossless retention before removing this owned working copy.
        post_hash=sha(image)
        with zipfile.ZipFile(out/'postrun-image.zip','x',compression=zipfile.ZIP_DEFLATED) as archive:
            archive.write(image,'guest.img')
        with zipfile.ZipFile(out/'postrun-image.zip') as archive:
            require(archive.testzip() is None,'POSTRUN_ZIP_CRC')
            with archive.open('guest.img') as stream:
                require(hashlib.file_digest(stream,'sha256').hexdigest()==post_hash,'POSTRUN_DISK_HASH')
        (out/'postrun-image.json').write_text(json.dumps(dict(sha256=post_hash,bytes=image.stat().st_size,
            unchanged_from_launch=post_hash==meta['image'],status='LOSSLESS_RETAINED'),indent=2)+'\n')
        (out/'cleanup.json').write_text(json.dumps(dict(runtime=str(runtime),owned_process_stopped=True),indent=2)+'\n')
        shutil.rmtree(runtime)
    try:
        result=check(out)
    except BaseException as exc:
        (out/'verification-failure.json').write_text(json.dumps(dict(type=type(exc).__name__,message=str(exc)),indent=2)+'\n')
        raise
    (out/'result.json').write_text(json.dumps(result,indent=2)+'\n')
    print(json.dumps(result,sort_keys=True))


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--profile',choices=PROFILES,required=True)
    parser.add_argument('--output',type=Path,required=True)
    parser.add_argument('--build',type=Path,default=Path.cwd())
    parser.add_argument('--accel',choices=['kvm','tcg'],default='kvm')
    parser.add_argument('--production',action='store_true')
    run(parser.parse_args())
