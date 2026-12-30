#!/usr/bin/env python3
"""One local QEMU at a time. No physical disks or serial endpoints."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time
import uuid
import zlib

def require(ok, reason):
    if not ok:
        raise ValueError(reason)

def sha(path):
    with path.open('rb') as src:
        return hashlib.file_digest(src,'sha256').hexdigest()

def high_pages(out,raw,total,span):
    report=re.findall(rb'\[RAM_MAP_TRACE\]\[COMPLETE\] generation=1 channel=debugcon port=0x402 bytes=(\d+) records=(\d+) fnv64=0x([a-fA-F0-9]+) high=1 status=PASS',raw)
    require(len(report)==1,'HIGH_REPORT')
    size,records,digest=report[0]
    debug=(out/'qemu-debugcon.log').read_bytes()
    start=debug.index(b'[RAM_MAP][BEGIN]')
    payload=debug[start:start+int(size)]
    lines=payload.splitlines(keepends=True)
    require(len(lines)==int(records) and lines[-1].startswith(b'[RAM_MAP][END] generation=1 status=PASS '),'HIGH_END')
    fnv=14695981039346656037
    for byte in payload:
        fnv=((fnv^byte)*1099511628211)&0xffffffffffffffff
    require(fnv==int(digest,16),'HIGH_FNV')
    for line in lines:
        content,crc=line.rsplit(b' crc=',1)
        require(zlib.crc32(content)==int(crc,16),'HIGH_CRC')
    ranges=[(int(a,16),int(b,16),int(t)) for a,b,t in re.findall(
        rb'\[RAM_MAP\]\[DESCRIPTOR\] index=\d+ first=0x(\w+) end=0x(\w+) type=(\d+) ',payload)]
    ram=[(a,b) for a,b,t in ranges if t in (1,2,3,4,5,6,7,9,10)]
    require(total==sum(b-a for a,b in ram) and span==max(b for _,b in ram),'HIGH_RAM')
    sample=[l for l in lines if l.startswith(b'[RAM_MAP][HIGH] ')]
    require(len(sample)==1,'HIGH_SAMPLE')
    f={k:int(v,0) for k,v in re.findall(rb'(\w+)=(0x[0-9a-fA-F]+|\d+) ',sample[0])}
    phys=f[b'physical']
    table=f[b'table']
    base=0xffff800000000000
    for addr,length in ((phys,12288),(table,4096)):
        require(addr>=1<<32 and addr%4096==0 and
                any(t==7 and a<=addr and addr+length<=b for a,b,t in ranges),'HIGH_ADDRESS')
    require(f[b'bytes']==12288 and f[b'cpu']==base+phys and f[b'table_cpu']==base+table and
            phys==f[b'inverse']==f[b'reallocated'] and f[b'released']==f[b'valid']==1 and
            f[b'first']==0x686967686672616d and f[b'last']==0x7461696c61636365,'HIGH_ACCESS')
    return phys

def check_capacity(out):
    meta=json.loads((out/'launch.json').read_bytes())
    cpus=meta['cpus']
    size=meta['mib']<<20
    argv=(out/'cmdline.bin').read_bytes().rstrip(b'\0').decode().split('\0')
    for k,v in [('-smp',str(cpus)),('-m',f"{meta['mib']}M"),('-uuid',meta['uuid']),('-accel',meta['accel'])]:
        require(argv[argv.index(k)+1].split(',')[0]==v,k)
    smt=meta.get('smt',False)
    geometry=(f'{cpus},sockets=2,cores={cpus//4},threads=2' if smt else
              f'{cpus},sockets=1,cores={cpus},threads=1')
    if meta.get('campaign')=='c16-integration-v1':
        from numa_profiles import geometry as numa_geometry, machine, arguments
        geometry=numa_geometry(meta['profile'])
        require(argv[argv.index('-machine')+1]==machine(meta['profile']),'NUMA_MACHINE')
        actual=[v for i,a in enumerate(argv[:-1]) if a in ('-numa','-object') for v in (a,argv[i+1])]
        require(actual==arguments(meta['profile'],cpus,f"{meta['mib']}M"),'NUMA_ARGUMENTS')
    require(argv[argv.index('-smp')+1]==geometry,'GEOMETRY')
    require('via=HMP' in (out/'stop.log').read_text(),'STOP')
    if meta.get('campaign')=='c16-integration-v1':
        pass # Explicit per-node backends were checked above.
    elif size>=16<<30:
        require('memory-backend-ram,id=capacity.ram,size=%dM,prealloc=off,reserve=off'%meta['mib'] in argv
                and argv[argv.index('-machine')+1]=='q35,memory-backend=capacity.ram','RAM_BACKEND')
    else:
        require(argv[argv.index('-machine')+1]=='q35','MACHINE')
    launch=(out/'launch.env').read_text()
    require('KERNEL_SHA256='+meta['kernel'] in launch and 'IMAGE_SHA256='+meta['image'] in launch,'IMAGE')
    n=meta.get('admitted',cpus)
    raw=(out/'qemu-serial.log').read_bytes()
    require(b'PANIC' not in raw and b'[BOOT][RUNTIME_READY] PASS cpus=%d/%d '%(n,n) in raw,'READY')
    if 'limit' in meta:
        require(raw.count(b'[SMP][CAPACITY] detected=%d admitted=%d excluded=%d unreachable=0 limit=%d'%(cpus,n,cpus-n,meta['limit']))==1,'DISCOVERY')
    online=re.findall(rb'\[SMP\]\[CPU\] ONLINE slot=(\d+) apic=(\d+) role=(BSP|AP)\b',raw)
    ready=re.findall(rb'\[IRQ\]\[CPU_READY\] PASS slot=(\d+) apic=(\d+) timer_us=1000 handoff=1 preempt=1 stage=READY',raw)
    require(len(online)==len(ready)==n and sorted((a,b) for a,b,c in online)==sorted(ready)
            and sum(c==b'BSP' for _,_,c in online)==1 and len(set(b for _,b in ready))==n
            and sorted(int(i) for i,_ in ready)==list(range(n)),'PER_CPU')
    if smt:
        require(cpus%4==0 and cpus==n,'SMT_COUNT')
        topology=re.findall(rb'\[CPU_TOPOLOGY\]\[READY\] schema=1 generation=1 source=\d+ cpus=(\d+) cores=(\d+) packages=(\d+) reason=0 ',raw)
        require(len(topology)==1 and tuple(map(int,topology[0]))==(n,n//2,2),'SMT_TOPOLOGY')
        if n&(n-1):require(max(int(apic) for _,apic in ready)>=n,'SPARSE_APIC')
    require(b'[IRQ][CPU_READY_SUMMARY] expected=%d ready=%d failed=0 waiting=0 deadline_us=10000000 abort=0'%(n,n) in raw,'IRQ')
    counts=re.findall(rb'\[PMM\]\[CAPACITY\] ram_bytes=(\d+) span_bytes=(\d+) bitmap_bytes=(\d+)',raw)
    require(len(counts)==1,'CAPACITY')
    total,span,bitmap=map(int,counts[0])
    require(size-(16<<20) <= total <= size and span>=total and
            bitmap==(((span//4096+7)//8*2+4095)//4096)*4096,'RAM_MAP')
    plan=re.findall(rb'\[RAM_MAP\] PRELOAD verified=1 root=([a-f0-9]+) tables=\d+ ram_bytes=(\d+) leaves_4k=(\d+) leaves_2m=(\d+) leaves_1g=(\d+)',raw)
    active=re.findall(rb'\[RAM_MAP\] ACTIVE root=([a-f0-9]+) base=ffff800000000000 span=0000400000000000 ceiling=([a-f0-9]+) epoch=2 bitmap_rebased=1 identity_retained=0',raw)
    require(len(plan)==len(active)==1 and plan[0][0]==active[0][0] and int(active[0][1],16)==span,'DIRECT_MAP')
    mapped,pages,large,huge=map(int,plan[0][1:])
    require(mapped==total==pages*4096+large*(2<<20)+huge*(1<<30),'LEAVES')
    rows=re.findall(rb'\[MEM\]\[SUMMARY\] PASS pmm_total=(\d+) pmm_free=(\d+) pmm_used=(\d+) .*pmm_integrity=1 heap_integrity=1',raw)
    require(len(rows)==1,'MEM')
    ram,free,used=map(int,rows[0])
    require(total==ram==free+used and free>0 and used>0,'ACCOUNTING')
    pools=re.findall(rb'\[MEM\]\[RESERVES\] global_frames=(\d+) eligible_free=(\d+) cached_frames=(\d+) clients=(\d+) eligible=(\d+)',raw)
    require(len(pools)==1,'RESERVES')
    available,eligible_free,cached,clients,eligible=map(int,pools[0])
    require(free==(available+cached)*4096 and eligible==eligible_free+cached+clients
            and eligible_free<=available and eligible*4096<=total,'FRAMES')
    high=high_pages(out,raw,total,span) if meta.get('high') else None
    return dict(status='PASS',cpus=cpus,online=n,mib=meta['mib'],total=total,span=span,high=high,
                free=free,used=used,bitmap=bitmap,kernel=meta['kernel'],uuid=meta['uuid'])

def check(out):
    meta=json.loads((out/'launch.json').read_bytes())
    if meta.get('campaign')=='c16-integration-v1':
        from numa_integration_verify import check as integrated
        return integrated(out)
    return check_capacity(out)

def run(a):
    out=a.output
    out.mkdir(parents=True)
    run=a.runtime.resolve()
    run.mkdir(parents=True)
    img=run/'guest.img'
    shutil.copyfile(a.build/'hobbyos.img',img)
    elf=(a.build/'kernel.elf').resolve()
    uid=str(uuid.uuid4())
    env={k:os.environ[k] for k in ('PATH','HOME','LANG','LC_ALL','TMPDIR') if k in os.environ}
    env.update(QEMU_RUNTIME=str(run),QEMU_VM_ID=uid,HOBBYOS_IMAGE=str(img),HOBBYOS_KERNEL=str(elf),
               SMP=str(a.cpus),MEM=f'{a.mib}M',OVMF_FD='/usr/share/ovmf/OVMF.fd',MACHINE='q35',ACCEL=a.accel)
    if a.smt:
        require(a.cpus%4==0 and a.cpus<=a.limit,'SMT_COUNT')
        env['QEMU_CAPACITY_SMT']='1'
    if a.mib>=16384: env["QEMU_CAPACITY_RAM"]="demand"
    meta=dict(cpus=a.cpus,smt=a.smt,admitted=min(a.cpus,a.limit),limit=a.limit,high=a.high,mib=a.mib,accel=a.accel,image=sha(img),kernel=sha(elf),uuid=uid)
    (out/'launch.json').write_text(json.dumps(meta,indent=2)+'\n')
    def agent(action):
        with (out/(action+'.log')).open('xb') as log:
            subprocess.run(['bash','scripts/qemu-agent.sh',action],env=env,
                           stdout=log,stderr=subprocess.STDOUT,check=True,timeout=30)
    def wait(marker,seconds):
        end=time.monotonic()+seconds
        while time.monotonic()<end:
            raw=(run/'qemu-serial.log').read_bytes()
            require(b'PANIC' not in raw and b'[UEFI] ERROR' not in raw,'BOOT_FAULT')
            if marker in raw:
                return
            require(proc.exists(),'QEMU_EXIT')
            avail=int(re.search(r'MemAvailable:\s+(\d+)',Path('/proc/meminfo').read_text())[1])
            require(avail>4*1024*1024,'HOST_RAM')
            time.sleep(.15)
        raise TimeoutError(marker)
    started=False
    try:
        agent('start')
        started=True
        proc=Path('/proc')/(run/'qemu.pid').read_text().strip()
        (out/'cmdline.bin').write_bytes((proc/'cmdline').read_bytes())
        wait(b'[BOOT][RUNTIME_READY] PASS',300)
        print('READY',a.cpus,a.mib,flush=True)
        def command(name):
            with (out/(name+'.log')).open('xb') as log:
                subprocess.run([sys.executable,'-B','scripts/qemu_hmp.py','--socket',str(run/'hmp.sock'),
                            'text',name,'--profile','stress','--enter'],check=True,timeout=10,stdout=log,stderr=subprocess.STDOUT)
        command('mem')
        wait(b'pmm_integrity=1 heap_integrity=1',120)
        if a.high:
            time.sleep(.25)
            command('rammap high')
            wait(b'[RAM_MAP_TRACE][COMPLETE]',120)
            wait(b' high=1 status=',5)
    finally:
        if (run/'qemu.pid').exists():
            agent('stop')
        for name in ('launch.env','qemu-serial.log','qemu-debugcon.log','qemu-trace.log'):
            if (run/name).exists(): shutil.copyfile(run/name,out/name)
        if not started and not (run/'qemu.pid').exists():
            for sock in (run/'hmp.sock',run/'qmp.sock'):
                if sock.is_socket(): sock.unlink()
        require(not any(p.is_socket() or p.suffix=='.pid' for p in run.iterdir()),'CLEANUP')
    result=check(out)
    (out/'result.json').write_text(json.dumps(result,indent=2)+'\n')
    return result

if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--runtime',type=Path)
    parser.add_argument('--build',type=Path,default=Path.cwd())
    parser.add_argument('--cpus',type=int)
    parser.add_argument('--mib',type=int)
    parser.add_argument('--accel',choices=['kvm','tcg'],default='kvm')
    parser.add_argument('--output',type=Path,required=True)
    parser.add_argument('--high',action='store_true')
    parser.add_argument('--smt',action='store_true',help='Two sockets and two logical threads per core')
    parser.add_argument('--limit',type=int,default=2048)
    parser.add_argument('--verify',action='store_true')
    parser.add_argument('--numa-profile',help='Explicit frozen C16 profile, with integrated command/record checks')
    parser.add_argument('--production',action='store_true')
    parser.add_argument('--wide-topology-export',action='store_true',help='Explicit bounded large export for C16 129-CPU topology')
    args=parser.parse_args()
    if args.numa_profile and not args.verify:
        from numa_profiles import PROFILES
        require(args.numa_profile in PROFILES and args.numa_profile.startswith('c16-'),'C16_PROFILE')
        require(args.cpus is None and args.mib is None and not args.smt and not args.high and
                args.limit==2048 and args.runtime is None,'C16_EXPLICIT_PROFILE_ONLY')
        from numa_integration_qemu import run as integrated
        args.profile=args.numa_profile
        integrated(args)
    else:
        require(not args.wide_topology_export,'WIDE_EXPORT_REQUIRES_C16_PROFILE')
        require(not args.production or args.verify,'PRODUCTION_REQUIRES_C16_PROFILE')
        print(json.dumps(check(args.output) if args.verify else run(args),sort_keys=True))
