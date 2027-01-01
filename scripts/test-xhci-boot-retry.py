#!/usr/bin/env python3
"""Bounded xHCI boot retry from two private SELFTEST images, with USB-only KVM input."""
import argparse
import difflib
from functools import partial
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
XHCI = 'kernel/src/drivers/usb/xhci/xhci.c'
HARNESS = 'scripts/test-platform-boot.py'
MAKE = ['make','-j4','image','SELFTEST=1','SELFTEST_AUTORUN=0']
RETRY = '[USB_DRIVER_RETRY] source=boot previous=1'
KEYBOARD = '[XHCI] Keyboard ready! Press keys to test.'
SUCCESS = '[SUCCESS] XHCI Init Done.'
SERVICES = '[IRQ][BOOTSTRAP] SERVICES_ACTIVE'
FIELDS = ('owner reservation generation state failure step error failed_generation irq work '
          'masked drained halted master_off released quarantined dma_known buffers bytes '
          'persistent inflight uncertain users').split()


def check(condition, detail):
    if not condition:
        raise ValueError(detail)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def digest(path):
    with path.open('rb') as f:
        return hashlib.file_digest(f,'sha256').hexdigest()


def save(path, obj):
    path.write_text(json.dumps(obj,sort_keys=True,indent=2)+'\n')


def snapshot():
    paths = [ROOT/'makefile', ROOT/HARNESS, ROOT/'scripts/boot_protocol.py',
             ROOT/'scripts/serial-build-id.py', Path(__file__).resolve()]
    # Include new sources too. Never import built images, objects or dependency files.
    for sub in ('kernel','shared','bootloader'):
        paths.extend(p for p in (ROOT/sub).rglob('*')
                     if p.suffix in ('.c','.h','.S','.ld','.nsh','.psf','.bmp'))
    return {p.relative_to(ROOT).as_posix():p.read_bytes() for p in sorted(paths)}


def derive(folder, original, role, *, boot_menu=False):
    tree = folder/'source'
    old = b'static uint32_t refused_step[XHCI_CONTROLLER_LIMIT];'
    new = b'static uint32_t refused_step[XHCI_CONTROLLER_LIMIT] = {HC_'+role.upper().encode()+b'};'
    check(original[XHCI].count(old)==1,'injection anchor')
    changed = dict(original)
    changed[XHCI] = original[XHCI].replace(old,new)
    for key,data in changed.items():
        dst = tree/key
        dst.parent.mkdir(parents=True,exist_ok=True)
        dst.write_bytes(data)
    patch = folder/'injection.diff'
    patch.write_text(''.join(difflib.unified_diff(original[XHCI].decode().splitlines(True),
                      changed[XHCI].decode().splitlines(True),'a/'+XHCI,'b/'+XHCI)))
    inputs = {k:sha(v) for k,v in changed.items()}
    check([k for k,d in inputs.items() if d!=sha(original[k])]==[XHCI], 'wrong derivative')
    save(folder/'inputs.json',inputs)
    command = MAKE + (['BOOT_MENU=1'] if boot_menu else [])
    save(folder/'build.json',dict(command=command,before=sha(original[XHCI]),after=inputs[XHCI],
                                   patch_sha256=digest(patch)))
    env = dict(PATH='/usr/bin:/bin',LC_ALL='C',TMPDIR=str(folder),HOME=str(folder),
               PYTHONDONTWRITEBYTECODE='1')
    with (folder/'build.log').open('wb') as output:
        built = subprocess.run(command,cwd=tree,env=env,stdout=output,stderr=subprocess.STDOUT,timeout=300)
    check(built.returncode==0,role+' image build failed')
    log = (folder/'build.log').read_bytes()
    compile_lines = [line for line in log.splitlines() if b'-c '+XHCI.encode()+b' ' in line]
    check(len(compile_lines)==1 and b'-DHOBBYOS_SELFTEST=1 ' in compile_lines[0] and
          b'HOBBYOS_SELFTEST_AUTORUN' not in log,role+' wrong SELFTEST profile')
    check(all(digest(tree/k)==d for k,d in inputs.items()), role+' build changed source')
    return tree


def state(line):
    tokens = line.removeprefix('[USB_DRIVER] ').split(' ')
    check([t.partition('=')[0] for t in tokens]==FIELDS,'driver record schema')
    row = {}
    for key,token in zip(FIELDS,tokens):
        value = token.partition('=')[2]
        if key not in ('state','failure','step'):
            check(re.fullmatch('0|[1-9][0-9]*',value),'driver numeric field '+key)
            value = int(value)
        row[key] = value
    return row


def verify_retry(role, data):
    check(role in ('run','msi'), 'unknown role')
    lines = data.split('\n')

    def rows(prefix):
        return [i for i,line in enumerate(lines) if line.startswith(prefix)]

    def once(marker):
        check(data.count(marker)==1 and lines.count(marker)==1,'missing or repeated '+marker)
        return lines.index(marker)

    def first(prefix):
        found = rows(prefix)
        check(len(found)==1,'expected once '+prefix)
        return found[0]

    def task(name):
        marker = '[BOOT]['+name+']'
        idx = first(marker)
        m = re.fullmatch(re.escape(marker)+r' id=([1-9][0-9]*) generation=([1-9][0-9]*)',lines[idx])
        check(m and data.count(marker)==1 and all(int(n)<1<<64 for n in m.groups()),
              'invalid task identity '+name)
        return dict(line=idx+1,id=int(m[1]),generation=int(m[2]))

    device = task('DEVICE_OWNER')
    service = task('USB_SERVICE_OWNER')
    check(device['id']!=service['id'] and device['generation']!=service['generation'],
          'service task reused initialization identity')
    active = once(SERVICES)
    retry = once(RETRY)
    success = once(SUCCESS)
    check(data.count('[USB_DRIVER_RETRY')==1 and data.count('[USB_DRIVER')==4,
          'unexpected driver marker')
    check(data.count('XHCI Init Done')==1 and 'USB service unavailable' not in data,
          'unexpected USB service outcome')
    idx = rows('[USB_DRIVER] ')
    check(len(idx)==3,'expected exactly three driver snapshots')
    failed, stopped, ready = idx
    events = [state(lines[i]) for i in idx]
    owner, reservation = events[0]['owner'], events[0]['reservation']
    check(owner>0 and reservation>0,'missing controller identity')
    for row,generation,status in zip(events,(1,1,2),('failed','stopped','ready')):
        expected = dict(owner=owner,reservation=reservation,generation=generation,state=status,
                        failure='driver',step=role,error=1,failed_generation=1,irq=0,work=0,
                        quarantined=0,dma_known=1,inflight=0,uncertain=0,users=0)
        for k in ('masked','drained','halted','master_off','released'):
            expected[k] = int(status=='stopped')
        check(all(row[k]==v for k,v in expected.items()),'incorrect '+status+' snapshot')
        if status=='stopped':
            check(not any(row[k] for k in ('buffers','bytes','persistent')),'stopped DMA')
        else:
            check(0<row['buffers']==row['persistent'] and row['bytes']>=4096*row['buffers']
                  and not row['bytes']%4096, 'live DMA inventory')
    counts = [r['buffers'] for r in events]
    check((counts[0]<counts[2] if role=='run' else counts[0]==counts[2]),
          'wrong DMA population at failure')
    instance = [i for i in rows('[PCI_INSTANCE] source=boot ') if ' driver=xhci ' in lines[i]]
    check(len(instance)==1 and f' id={owner} generation={reservation} ' in lines[instance[0]] and
          f' owner={owner} ' in lines[instance[0]] and ' claimed=1 ' in lines[instance[0]],
          'owner differs from PCI reservation')
    key = rows(KEYBOARD)
    check(len(key)==data.count('[XHCI] Keyboard ready!')==(1 if role=='run' else 2) and
          all(lines[i]==KEYBOARD for i in key),'keyboard count')
    dma = rows('[PCI][DMA] policy=coherent-snooped ')
    check(len(dma)==2 and all(lines[i].endswith(' status=PASS') for i in dma),'DMA admission')
    check(once('[IRQ][BOOTSTRAP] CLOCKEVENT_ACTIVE cpus=4')<device['line']-1<
          dma[0]<failed<stopped<retry<dma[1]<key[-1]<success<ready and
          instance[0]<active<service['line']-1<retry,'driver order')
    if role=='run':
        check(stopped<instance[0],'RUN failure must stop during PCI initialization')
    else:
        check(dma[0]<key[0]<instance[0]<service['line']-1<failed,
              'MSI failure must follow service task admission')
    check(ready<once('[BOOT][SHELL_READY] PASS')<first('[BOOT][RUNTIME_READY] PASS ')<
          once('[BOOT][TEST_READY] PASS autorun=0 selftests=0')<once('[KERNEL] Entering Main Loop.')<
          first('[MEM][SUMMARY] PASS ')<first('[CPU][SUMMARY] PASS '),'runtime order')
    return dict(rows=events,device_task=device,usb_service_task=service,
                lines=dict(failed=failed+1,stopped=stopped+1,services=active+1,
                retry=retry+1,success=success+1,ready=ready+1,keyboard=[k+1 for k in key]),
                pci=lines[instance[0]],scan=lines[first('[PCI][END] source=boot ')],
                polling='[PCI] IRQ sources disabled. Using timer polling.' in lines,
                msi_enable_logged='[PCI] MSI service release complete.' in lines)


def verify_boot(verify_log, role, data, ps2_only=False, *, cpus=4):
    check(not ps2_only and cpus==4, 'retry requires USB and four CPUs')
    report = verify_retry(role,data)
    # The common verifier expects one keyboard configuration. Validate the
    # complete failed prefix above before counting only the successful probe
    # there. All original bytes remain in console.log for both checks.
    prefix,marker,continuation = data.partition(RETRY)
    if role=='msi':
        prefix = prefix.replace(KEYBOARD,'',1)
    verify_log(role,prefix+marker+continuation,ps2_only,cpus=cpus)
    return report


def controls(role, data):
    rows = [line for line in data.split('\n') if line.startswith('[USB_DRIVER] ')]
    init = next(line for line in data.split('\n') if line.startswith('[BOOT][DEVICE_OWNER] '))
    task = next(line for line in data.split('\n') if line.startswith('[BOOT][USB_SERVICE_OWNER] '))
    worker = data[data.index(SERVICES):data.index(task)+len(task)]
    mutations = {
        'same_task':(task,init.replace('DEVICE_OWNER','USB_SERVICE_OWNER')),
        'missing_task':(task,''),
        'early_task':(worker,task+'\n'+SERVICES),
        'extra_task':(task,task+'\n'+task),
        'extra_retry':(RETRY,RETRY+'\n'+RETRY),
        'missing_retry':(RETRY,''),
        'early_success':(rows[0],SUCCESS+'\n'+rows[0]),
        'wrong_failure':('step='+role+' ','step=reset '),
        'dma_leak':('buffers=0 bytes=0 persistent=0','buffers=1 bytes=4096 persistent=1'),
        'unknown_dma':(rows[1],rows[1].replace('dma_known=1','dma_known=0')),
        'lost_mask':('masked=1 drained=1','masked=0 drained=1'),
        'missing_halt':('halted=1 master_off=1','halted=0 master_off=1'),
        'wrong_owner':(rows[2],rows[2].replace('owner=','owner=9')),
        'stale_ready':(rows[2],rows[2].replace('generation=2','generation=1')),
        'extra_keyboard':(KEYBOARD,KEYBOARD+'\n'+KEYBOARD),
        'omitted_keyboard':(KEYBOARD,''),
    }
    refused = {}
    for name,(old,new) in mutations.items():
        check(old in data,'missing control anchor '+name)
        try:
            verify_retry(role,data.replace(old,new,1))
        except ValueError as exc:
            refused[name] = str(exc)
        else:
            raise ValueError('accepted '+name)
    return refused


def boot_image(args, role, tree):
    boot = runpy.run_path(str(tree/HARNESS))
    run, verify_log = boot['run'], boot['verify_log']
    config = argparse.Namespace(output=args.output,image=tree/'hobbyos.img',firmware=args.firmware,
                                timeout=90,accel='kvm',legacy_loader=None)
    images = {name:digest(tree/name) for name in ('hobbyos.img','kernel.elf','BOOTX64.EFI')}
    # This isolated runpy namespace belongs to this role only.
    run.__globals__['verify_log'] = partial(verify_boot,verify_log)
    folder = args.output/role
    try:
        row = run(config,role,usb_only=True)
    finally:
        run.__globals__['verify_log'] = verify_log
        save(folder/'capture.json',{k:digest(folder/k) for k in
             ('launch.json','console.log','qemu.log') if (folder/k).is_file()})
    log = folder/'console.log'
    check(row['qemu_exit']==0 and digest(log)==row['serial_sha256'],'open or changed capture')
    check(row['inputs']['disk.img']==images['hobbyos.img']==digest(config.image) and
          all(row['inputs'][name]==images[name] for name in ('kernel.elf','BOOTX64.EFI')),
          'guest payload mismatch')
    launch = json.loads((folder/'launch.json').read_text())
    check('q35,accel=kvm,i8042=off' in launch['command'] and 'usb-kbd,bus=xhci.0' in launch['command'],
          'USB-only input required')
    text = log.read_bytes().decode('ascii').replace('\r','')
    row.update(proof=verify_boot(verify_log,role,text),refusals=controls(role,text),
               build_log_sha256=digest(tree.parent/'build.log'),inputs_sha256=digest(tree.parent/'inputs.json'),
               patch_sha256=digest(tree.parent/'injection.diff'),qemu_log_sha256=digest(folder/'qemu.log'))
    save(folder/'result.json',row)
    return row


def main():
    parser = argparse.ArgumentParser(description=__doc__,allow_abbrev=False)
    parser.add_argument('--output',type=Path,required=True,help='fresh directory outside source')
    parser.add_argument('--firmware',type=Path,default=Path('/usr/share/OVMF'))
    parser.add_argument('--boot-menu',action='store_true',help='build both EFI loaders with BOOT_MENU=1')
    args = parser.parse_args()
    args.firmware = args.firmware.resolve(strict=True)
    args.output = out = args.output.resolve()
    check(not out.is_relative_to(ROOT),'output must be outside source')
    os.umask(0o077)
    out.mkdir(parents=True,exist_ok=False)
    try:
        src = snapshot()
        check(src==snapshot(),'sources changed during snapshot')
        save(out/'inputs.json',{k:sha(v) for k,v in src.items()})
        for ext in ('c','h'):
            check(b'bool pci_xhci_verify_stopped(' in src['kernel/src/drivers/pci.'+ext],
                  'missing PCI stop verification')
        check(b'!pci_xhci_verify_stopped(' in src[XHCI],'missing PCI stop consumer')
        binaries = {tool:digest(Path(shutil.which(tool))) for tool in
                    ('make','gcc','ld','objcopy','qemu-system-x86_64','mcopy','mformat')}
        results = []
        for role in ('run','msi'):
            folder = out/('build-'+role)
            folder.mkdir()
            tree = derive(folder,src,role,boot_menu=args.boot_menu)
            results.append(boot_image(args,role,tree))
        one,two = [r['inputs'] for r in results]
        check({k for k in one if one[k]!=two[k]}=={'kernel.elf','disk.img'},'unexpected payload delta')
        latest = snapshot()
        drift = sorted(k for k in src.keys()|latest.keys() if src.get(k)!=latest.get(k))
        save(out/'receipt.json',dict(status='PASS_XHCI_BOOT_RETRY',tools=binaries,
             inputs_sha256=digest(out/'inputs.json'),checkout_changes_since_snapshot=drift,rows=results))
        print('PASS_XHCI_BOOT_RETRY',digest(out/'receipt.json'),'checkout_changes',len(drift))
        return 0
    except Exception as exc:
        save(out/'refusal.json',dict(status='REFUSED',reason=str(exc)))
        print('REFUSED',exc,file=sys.stderr)
        return 1


if __name__=='__main__':
    sys.exit(main())
