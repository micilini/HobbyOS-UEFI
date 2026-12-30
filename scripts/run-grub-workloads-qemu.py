#!/usr/bin/env python3
"""Five serial-selected SMP24 roles in one VM, four evidence-gated R1 resets."""
import argparse
import datetime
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

TOOLS = Path(__file__).resolve().parents[1]
ORDER = ['c3','current','prebalance','postbalance','production']
REFS = {'c3':'0797bbbf','prebalance':'c9ad7dbb','postbalance':'3e7f87cf'}


def sha(path): return hashlib.sha256(path.read_bytes()).hexdigest()
def save(path, value):
    with path.open('x') as f: json.dump(value,f,indent=2);f.write('\n')


def run(args):
    bundle, out = args.bundle.resolve(), args.output.resolve()
    assert len(os.sched_getaffinity(0)) >= 24
    for p in Path('/proc').glob('[0-9]*'):
        try: name=(p/'cmdline').read_bytes().split(b'\0')[0]
        except (FileNotFoundError,PermissionError,ProcessLookupError): continue
        assert not Path(os.fsdecode(name)).name.startswith('qemu-system-'), 'Another guest active'
    menu=json.loads((bundle/'menu/receipt.json').read_text())
    assert sha(bundle/'menu/qemu.img')==menu['images']['qemu.img']['sha256']
    roles={}
    for name in ORDER:
        folder=bundle/'references'/REFS[name] if name in REFS else bundle/name
        receipt=json.loads((folder/'receipt.json').read_text())
        assert receipt['source_id']==menu['roles'][name]['source_id']
        for artifact in ['kernel.elf','BOOTX64.EFI','hobbyos.img']:
            assert sha(folder/'source'/artifact)==receipt['artifacts'][artifact]['sha256']
        roles[name]=(folder/'source',receipt)
    out.mkdir(parents=True,exist_ok=False)
    runtime=out/'runtime';runtime.mkdir()
    working=out/'working.img';shutil.copy2(bundle/'menu/qemu.img',working)
    short=Path('/tmp')/('hobbyos-grub-'+uuid.uuid4().hex[:10]);short.symlink_to(runtime,target_is_directory=True)
    env={k:v for k,v in os.environ.items() if not k.startswith(('QEMU_','HOBBYOS_'))}
    env.update(QEMU_RUNTIME=str(short),HOBBYOS_IMAGE=str(working),HOBBYOS_KERNEL=str(roles['c3'][0]/'kernel.elf'),
        QEMU_SERIAL_SOCKET=str(short/'com.sock'),QEMU_CAPACITY_RAM='demand',QEMU_CLOCK_PROFILE='capacity-native-tsc',
        QEMU_I8042='off',QEMU_FAULT_TRACE='0',SMP='24',ACCEL='kvm',MACHINE='q35',MEM='16384M',
        HOBBYOS_PICOCOM=str(bundle/'tools/bin/picocom'),PYTHONDONTWRITEBYTECODE='1')
    save(out/'plan.json',dict(order=ORDER,cpus=24,memory_mib=16384,ps2_enabled=False,
        menu_identity=menu['identity'],menu_image_sha256=sha(working),role_source_ids={n:r[1]['source_id'] for n,r in roles.items()},
        per_role_seconds=900,reset_boot_seconds=240,whole_campaign_seconds=6000,
        preserve_before_reset=True,authority='Virtual functional cycle; no physical comparison credit'))
    bridge=capture=None;handles=[];failure=None;cleanup=[];results=[];resets=[];tty=None
    start=time.monotonic();last_notice=start

    def command(folder,label,argv,cwd=TOOLS,timeout=90):
        with (folder/(label+'.out')).open('xb') as a,(folder/(label+'.err')).open('xb') as b:
            p=subprocess.run(argv,cwd=cwd,env=env,stdout=a,stderr=b,timeout=timeout)
        save(folder/(label+'-invocation.json'),dict(argv=argv,exit=p.returncode,cwd=str(cwd)))
        assert p.returncode==0,(label,p.returncode)

    def spawn(folder,label,argv):
        f=(folder/(label+'.log')).open('xb');handles.append(f)
        save(folder/(label+'-invocation.json'),dict(argv=argv))
        return subprocess.Popen(argv,cwd=TOOLS,env=env,stdout=f,stderr=subprocess.STDOUT)

    def wait(predicate,child,seconds,label):
        nonlocal last_notice
        deadline=time.monotonic()+seconds
        while not predicate():
            assert child.poll() is None,(label,child.returncode)
            assert time.monotonic()<deadline and time.monotonic()-start<6000,label+' deadline'
            available=next(int(r.split()[1])*1024 for r in Path('/proc/meminfo').read_text().splitlines() if r.startswith('MemAvailable:'))
            assert available>1024**3,'Host memory availability'
            if time.monotonic()-last_notice>=20:
                print('GRUB_CAMPAIGN_WAIT',label,flush=True);last_notice=time.monotonic()
            time.sleep(.05)

    def capture_start(folder,source_id,extra):
        argv=[sys.executable,'-B',str(TOOLS/'scripts/capture-serial-proof.py'),
              '--tty',tty,'--by-path',tty,'--rdev',str(os.stat(tty).st_rdev),
              '--output',str(folder/'capture'),'--source-id',source_id,
              '--workload-environment','qemu','--grub-menu-id',menu['identity'][:16],*extra]
        child=spawn(folder,'collector',argv)
        wait(lambda:(folder/'capture/ready.json').exists(),child,20,'capture readiness')
        return child

    def stop_capture(folder,child):
        ready=json.loads((folder/'capture/ready.json').read_text())
        (folder/'capture/request-stop').write_text(str(ready['picocom'])+'\n')
        assert child.wait(timeout=15)==0,'Capture failure'
        end=json.loads((folder/'capture/exit.json').read_text())
        assert end['failure'] is None and not end['cleanup_failures']

    def bridge_binding(folder):
        # The persistent bridge preserves bytes between closed captures too.
        time.sleep(.1)
        rx=(folder/'capture/boot.log').read_bytes();tx=(folder/'capture/tx.bin').read_bytes()
        full_rx=(out/'bridge/rx.bin').read_bytes();full_tx=(out/'bridge/tx.bin').read_bytes()
        pos=full_rx.find(rx);send=full_tx.find(tx)
        assert rx and tx and pos>=0 and send>=0 and full_rx.find(rx,pos+1)<0 and full_tx.find(tx,send+1)<0,'Original bridge bytes differ or are ambiguous'
        save(folder/'bridge-binding.json',dict(rx_start=pos,rx_end=pos+len(rx),tx_start=send,tx_end=send+len(tx),serial_sha256=sha(folder/'capture/boot.log')))

    try:
        bridge=spawn(out,'bridge',[sys.executable,'-B',str(TOOLS/'scripts/hobbyos-serial.py'),'bridge',
            '--listen',str(short/'com.sock'),'--output',str(out/'bridge'),'--duration','6000'])
        wait(lambda:(short/'com.sock').is_socket() and 'PTY ' in (out/'bridge.log').read_text(),bridge,15,'bridge readiness')
        tty=next(r.split()[1] for r in (out/'bridge.log').read_text().splitlines() if r.startswith('PTY '))
        for index,name in enumerate(ORDER):
            source,receipt=roles[name];folder=out/name;folder.mkdir()
            extra=['--grub-role',name]
            if index:extra.append('--grub-resume')
            if name=='production':extra.append('--hold-after-grub')
            else:extra.extend(['--workload-cpus','24','--hold-after-workloads'])
            capture=capture_start(folder,receipt['source_id'],extra)
            if index==0:
                command(out,'start',['make','-o','hobbyos.img','qemu-agent-start','SMP=24','ACCEL=kvm','MACHINE=q35','MEM=16384M'])
                pid=int((runtime/'qemu.pid').read_text());proc=Path('/proc')/str(pid)
                argv=[os.fsdecode(x) for x in (proc/'cmdline').read_bytes().split(b'\0') if x]
                assert argv[argv.index('-machine')+1]=='q35,memory-backend=capacity.ram,i8042=off'
                assert 'usb-kbd,bus=xhci.0' in argv and '-no-reboot' not in argv
                save(out/'process.json',dict(pid=pid,argv=argv,affinity=sorted(os.sched_getaffinity(pid)),qemu_sha256=sha(proc/'exe')))
            print('GRUB_ROLE_STARTED',name,receipt['source_id'],flush=True)
            raw=lambda:(folder/'capture/boot.log').read_bytes()
            ready=b'[BOOT][TEST_READY] PASS autorun=0 selftests=0' if name=='production' else b'[WORKLOAD_RX] LOCAL_READY'
            wait(lambda:ready in raw(),capture,900,name+' completion')
            if name!='production':
                wait(lambda:b'@R1 B ' in raw(),capture,15,name+' restart capability')
            inputs=[]
            for cmd,marker in [('mem',b'[MEM][SUMMARY] PASS')]+([('cpu',b'[CPU_TOPOLOGY][SUMMARY]')] if name=='production' else []):
                offset=len(raw())
                command(folder,'keyboard-'+cmd,[sys.executable,'-B',str(TOOLS/'scripts/qemu_hmp.py'),
                        '--socket',str(short/'hmp.sock'),'text',cmd,'--enter','--profile','sync'])
                wait(lambda:marker in raw()[offset:],capture,60,name+' keyboard '+cmd)
                inputs.append(dict(command=cmd,offset=offset,observed_bytes=len(raw())))
            time.sleep(.5)
            stop_capture(folder,capture);capture=None
            save(folder/'local-inputs.json',inputs);bridge_binding(folder)
            data=raw()
            mem=list(re.finditer(rb'^\[MEM\]\[SUMMARY\] PASS pmm_total=(\d+) pmm_free=(\d+) pmm_used=(\d+) .*pmm_integrity=1 heap_integrity=1\r?$',data,re.M))
            assert len(mem)==1 and int(mem[0][1])==int(mem[0][2])+int(mem[0][3])
            if name=='production':
                verifier=[sys.executable,'-B',str(source/'scripts/verify-bare-metal.py'),'log','production',
                    str(folder/'capture/boot.log'),'--cpus','24','--iterations','2000','--environment','qemu',
                    '--schema-version','2','--source-id',receipt['source_id']]
            else:
                stats=list(re.finditer(rb'^@W1 S .*$',data,re.M));local=list(re.finditer(rb'^\[WORKLOAD_RX\] LOCAL_READY\r?$',data,re.M))
                assert len(stats)==len(local)==1 and stats[0].end()<local[0].start()<mem[0].start()
                script='verify-serial-workload-reference.py' if name in REFS else 'verify-serial-workloads.py'
                verifier=[sys.executable,'-B',str(TOOLS/'scripts'/script),str(folder/'capture/boot.log'),
                    '--control-receipt',str(folder/'capture/control.json'),'--source-id',receipt['source_id'],'--cpus','24']
                if name in REFS:
                    verifier.extend(['--source',str(source),'--reference',receipt['reference'],
                                     '--reference-source',str(bundle/'originals'/REFS[name]/'source')])
                else:verifier.extend(['--event-capacity','65536'])
                if 'SERIAL_WORKLOAD_MEASURE=1' in receipt['flags']:
                    verifier.extend(['--measurement-profile','lock-window-v1'])
            command(folder,'replay',verifier,cwd=source if name=='production' else TOOLS,timeout=90)
            replay=json.loads((folder/'replay.out').read_text());assert replay['serial_sha256']==sha(folder/'capture/boot.log')
            result=dict(status='PASS_GRUB_ROLE_WORKLOAD_OR_PRODUCTION_REPLAY_AND_USB_INPUT',role=name,
                source_id=receipt['source_id'],serial_sha256=replay['serial_sha256'],serial_bytes=len(data),physical_credit=False)
            save(folder/'result.json',result);results.append(result)
            print('GRUB_ROLE_PASS',name,flush=True)
            if name!='production':
                reset=out/(name+'-reset');reset.mkdir()
                capture=capture_start(reset,receipt['source_id'],['--restart-from',str(folder/'capture'),
                    '--restart-replay',str(folder/'replay.out')])
                assert capture.wait(timeout=260)==0,'R1 reset collector failed'
                capture=None
                control=json.loads((reset/'capture/control.json').read_text())
                assert control['stage']=='DONE' and control['previous_serial_sha256']==result['serial_sha256']
                bridge_binding(reset);resets.append(control)
                print('R1_RESET_RETURNED_TO_GRUB',name,flush=True)
        assert len(results)==5 and len(resets)==4
    except BaseException as error:
        failure=repr(error)
    finally:
        if capture and capture.poll() is None:
            capture.terminate()
            try:capture.wait(timeout=15)
            except subprocess.TimeoutExpired:capture.kill();capture.wait();cleanup.append('capture SIGKILL')
        try:
            if (runtime/'qemu.pid').exists():command(out,'stop',['bash','scripts/qemu-agent.sh','stop'])
        except BaseException as error:cleanup.append(repr(error))
        if bridge:
            try:bridge.wait(timeout=15)
            except subprocess.TimeoutExpired:bridge.terminate();bridge.wait(timeout=15);cleanup.append('bridge SIGTERM')
        if short.is_symlink():short.unlink()
        for f in handles:f.close()
        save(out/'execution-exit.json',dict(failure=failure,cleanup=cleanup,utc=datetime.datetime.now(datetime.timezone.utc).isoformat()))
    assert not failure and not cleanup,(failure,cleanup)
    result=dict(status='PASS_GRUB_FIVE_ROLES_FOUR_TERMINAL_RESETS',roles=results,resets=len(resets),guest_stopped=True,physical_credit=False)
    save(out/'result.json',result);print(json.dumps(result),flush=True)


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--bundle',type=Path,required=True);p.add_argument('--output',type=Path,required=True)
    run(p.parse_args())
