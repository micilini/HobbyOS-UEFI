#!/usr/bin/env python3
"""Two q35 xHCI functions and two independently targeted USB keyboards, with no PS/2."""
import argparse
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import socket
import struct
import subprocess
import sys
import time
import uuid

HERE = Path(__file__).resolve().parent
POWER = runpy.run_path(str(HERE/'test-platform-power.py'))
BOOT = POWER['BOOT']
sha, check, save = POWER['sha'], POWER['check'], POWER['save']
NS = 1_000_000_000
OLD = {
    'disk.img':'be72239f864af5176ec8601291b9a7231e8484f43966f9242df8643959f92fc6',
    'kernel.elf':'9539f56d75d1b489f5e4de39055a9ed7c16de87f52a13ef729f257b235d9f15a',
    'BOOTX64.EFI':'1ade4b849e01c948d69aaad0a7f3af4f3bb191204c6e6b62a55eb98fca2ff846',
}
KEYBOARD = '[XHCI] Keyboard ready! Press keys to test.'
SUCCESS = '[SUCCESS] XHCI Init Done.'
CPU_END = r'^\[CPU_TOPOLOGY\]\[CPU\] .* slot=3 .* native_model=\d+ .*llc_index=\d+$'
FATAL = POWER['FATAL']+r'|USB service unavailable|\[USB_TEST\] failed'
COMMANDS = {
    'mem':POWER['MEM'], 'cpu':CPU_END, 'pci':r'^\[PCI\]\[END\] source=command ',
    'diag':r'^\[DIAG\]\[END\] status=complete$',
    'usbdiag isolate':r'^\[USB_TEST\] complete$', 'usbdiag recover':r'^\[USB_TEST\] complete$',
}
IDS = (131074,131075)
BARS = (0x7000004000,0x7000000000)
HID = {chr(97+i):4+i for i in range(26)} | {'spc':44,'ret':40}


def keys(word):
    return ['spc' if c==' ' else c for c in word]+['ret']


def input_args(hc, key, down):
    return dict(device='video'+str(hc),events=[dict(type='key',data=dict(
                down=down,key=dict(type='qcode',data=key)))])


def registers(read, hc, mode):
    """The ECAM function determines the aperture. Follow RAM pointers only on live rings."""
    def ram(label, address, size, alignment=4096):
        check(4096<=address<=1024**3-size and not address%alignment,'bad DMA pointer '+label)
        return read(label,address,size)

    pci = read('ecam',0xe0000000+(hc+2)*0x8000,64)
    ident,cmd = struct.unpack_from('<IH',pci)
    bar, = struct.unpack_from('<Q',pci,16)
    check(ident==0x000d1b36 and pci[9:12]==b'\x30\x03\x0c' and bar==BARS[hc]+4,
          'unexpected PCI function')
    bar &= ~15
    reg = read('regs',bar,128)
    cap = reg[0]
    check(cap==64 and reg[7]==1,'expected one physical root port')
    control,status = struct.unpack_from('<II',reg,cap)
    dcbaa, = struct.unpack_from('<Q',reg,cap+0x30)
    runtime, = struct.unpack_from('<I',reg,24)
    check(runtime%32==0 and 128<=runtime<=16384-64,'runtime register range')
    intr = read('intr',bar+runtime+32,32)
    iman,_,count,_,erst,erdp = struct.unpack('<IIIIQQ',intr)
    port, = struct.unpack('<I',read('port',bar+cap+0x400,4))
    info = dict(hc=hc,mode=mode,bar=bar,command=cmd,usbcmd=control,usbsts=status,
                dcbaa=dcbaa,iman=iman,erst=erst,erdp=erdp,port=port)
    if mode=='firmware':
        return info
    live = mode=='live'
    check(cmd&0x406==(0x406 if live else 0x402),'PCI master, memory or INTx disable')
    check(control&7==(5 if live else 0) and bool(status&1)!=live and
          bool(iman&2)==live and status!=0xffffffff,'controller run, reset, interrupt or halt')
    if not live:
        return info
    check(count==1 and port&3==3,'port or event interrupt configuration')
    segment,length,reserved = struct.unpack('<QII',ram('erst',erst,16))
    check(length==256 and not reserved and segment<=(erdp&~15)<segment+4096,'event ring')
    _,slot = struct.unpack('<QQ',ram('dcbaa',dcbaa,16))
    stride = 64 if reg[16]&4 else 32
    contexts = ram('slot',slot,4*stride)
    root = contexts[6]
    check(root==1 and contexts[15]>>3==3,'slot one is not configured on port one')
    ep0, = struct.unpack_from('<Q',contexts,stride+8)
    ep = contexts[3*stride:]
    deq, = struct.unpack_from('<Q',ep,8)
    ring = deq & ~4095
    check(ep[0]&7==1 and (ep[4]>>3)&7==7,'DCI 3 must be interrupt IN')
    link,_,flags = struct.unpack_from('<QII',ram('keyboard',ring,4096),255*16)
    check(link==ring and (flags>>10)&63==6 and flags&2,'keyboard link TRB')
    # These short runs never wrap the 256-entry event ring. Follow the
    # controller's completions, not an address reported by the guest.
    events=ram('events',segment,4096)
    commands,transfers=[],[]
    for address,result,flags in struct.iter_unpack('<QII',events):
        kind=(flags>>10)&63
        if kind==33:
            check(flags&1 and result>>24==1,'command completion')
            commands.append(address)
        if kind==32 and (flags>>16)&31==3:
            check(flags>>24==1 and flags&5==1 and result>>24 in (1,13),'slot or event completion')
            transfers.append(address)
    check(commands and len({p&~4095 for p in commands})==1,'missing or split command ring')
    command=commands[0]&~4095
    link,_,flags=struct.unpack_from('<QII',ram('commands',command,512),31*16)
    check(link==command and (flags>>10)&63==6 and flags&2 and
          all(not p%16 and command<=p<command+31*16 for p in commands),'command link TRB')
    check(transfers==[ring+16*i for i in range(len(transfers))],'keyboard event points outside its ring')
    pages = [dcbaa,erst,segment,slot,ep0&~4095,ring,command]
    check(len(set(pages))==len(pages) and
          all(4096<=p<1024**3 and p%4096==0 for p in pages),'DMA ring alias')
    info.update(slot=slot,ep0=ep0&~4095,keyboard=ring,event=segment,pages=pages,
                command_ring=command,completions=len(commands),reports=len(transfers))
    return info


def reports(raw):
    """QEMU USB memory-mapped PCAP. An IN completion contains the actual HID report
    and the xHCI transfer descriptor address used as the request identifier."""
    check(len(raw)>=24 and raw[:8]==bytes.fromhex('d4c3b2a102000400') and
          struct.unpack_from('<I',raw,20)[0]==220,'expected USB capture')
    pos,out = 24,[]
    while pos<len(raw):
        check(pos+16<=len(raw),'incomplete packet header')
        _,_,size,total = struct.unpack_from('<IIII',raw,pos)
        pos += 16
        check(total==size and size>=64 and pos+size<=len(raw),'short USB packet')
        packet = raw[pos:pos+size]
        pos += size
        if packet[8:11]!=b'C\x01\x81':
            continue
        check(size==72 and packet[11]==1 and struct.unpack_from('<iI',packet,28)==(0,8),
              'invalid USB interrupt completion')
        trb, = struct.unpack_from('<Q',packet)
        report = packet[64:]
        check(report[:2]==b'\0\0' and not any(report[3:]),'unexpected keyboard chord')
        out.append((trb,report[2]))
    return out


class Session:
    def __init__(self, q, proc, mode):
        self.q,self.proc,self.mode = q,proc,mode
        self.deadline = q.start+135*NS
        self.commands,self.observations = [],{}
        self.folder = q.folder
        self.hw = self.folder/'hardware'
        self.hw.mkdir()

    def raw(self):
        return self.q.log.read_bytes() if self.q.log.exists() else b''

    def wait(self, prefix, offset=0, drivers=0):
        while time.monotonic_ns()<self.deadline:
            check(self.proc.poll() is None,'QEMU exited early')
            data = POWER['decode'](self.raw()[offset:])
            check(not re.search(FATAL,data),'unexpected guest error')
            if re.search(prefix,data,re.M) and len(re.findall(r'^\[USB_DRIVER\] .+ users=\d+$',data,re.M))>=drivers:
                return
            time.sleep(.05)
        raise TimeoutError('missing '+prefix)

    def send(self, hc, word, absent=False):
        start = len(self.raw())
        first = self.q.seq+1
        for key in keys(word):
            for down in (True,False):
                if word=='shutdown' and key=='ret' and not down:
                    break
                self.q.call('input-send-event',input_args(hc,key,down),self.deadline)
                if word!='shutdown' or key!='ret':
                    time.sleep(.09)
        if word=='shutdown':
            self.q.guest_event('shutdown',min(self.deadline,time.monotonic_ns()+30*NS))
        else:
            if absent:
                time.sleep(1.5)
                check(b'[PCI][END] source=command' not in self.raw()[start:],'unexpected second input')
            else:
                drivers = (1 if self.mode=='baseline' else 2) if word=='pci' else 0
                self.wait(COMMANDS[word],start,drivers)
        self.commands.append(dict(hc=hc,word=word,first=first,last=self.q.seq,
                                  start=start,stop=len(self.raw()),absent=absent))
        save(self.folder/'commands.json',self.commands)

    def snapshot(self, label, isolated=False):
        seen = []
        for hc in (0,1):
            def read(name,address,size):
                path = self.hw/f'{label}-{hc}-{name}.bin'
                check(not path.exists(),'duplicate register read')
                cmd = f'pmemsave {address:#x} {size} hardware/{path.name}'
                check(self.q.call('human-monitor-command',{'command-line':cmd},self.deadline)=='',
                      'physical read failed '+cmd)
                check(path.stat().st_size==size,'incomplete register read')
                return path.read_bytes()
            mode = 'firmware' if hc==1 and self.mode=='baseline' else (
                   'halted' if hc==0 and isolated else 'live')
            seen.append(registers(read,hc,mode))
        self.observations[label]=seen
        save(self.folder/'hardware.json',self.observations)

    def census(self,hc):
        for command in ('pci','mem','cpu'):
            self.send(hc,command)

    def exercise(self):
        self.wait(POWER['READY'])
        self.snapshot('initial')
        if self.mode=='baseline':
            self.send(1,'pci',absent=True)
            self.snapshot('inactive')
        self.census(0 if self.mode=='baseline' else 1)
        data = POWER['decode'](self.raw())
        check(data.count(KEYBOARD)==(1 if self.mode=='baseline' else 2),'keyboard count at boot')
        BOOT['verify_log']('production',data if self.mode=='baseline' else data.replace(KEYBOARD,'',1))
        self.q.destination = 'boot'
        self.q.boot_deadline = self.deadline
        folder = self.folder/'boot'
        folder.mkdir()
        shutil.copyfile(self.folder/'kernel.elf',folder/'kernel.elf')
        captures = BOOT['readback'](folder,self.q,data,'production')
        self.snapshot('before')
        if self.mode=='lab':
            self.send(1,'usbdiag isolate')
            self.snapshot('fault',True)
            self.send(1,'diag')
            self.census(1)
            self.snapshot('isolated',True)
            self.send(1,'usbdiag recover')
            self.snapshot('recovered')
            self.send(1,'diag')
        if self.mode!='baseline':
            self.census(0)
            self.snapshot('primary')
            self.census(1)
            self.snapshot('final')
        if self.mode=='production':
            self.send(1,'shutdown')
        else:
            check(self.q.call('query-status')['status']=='running','guest stopped')
            self.q.call('quit')
        return captures


def launch(folder,image,firmware,mode):
    inputs = BOOT['prepare'](folder,image,'dual',None)
    symbols=subprocess.check_output(['nm','--defined-only',folder/'kernel.elf'],timeout=10)
    (folder/'symbols.txt').write_bytes(symbols)
    names={line.split()[-1] for line in symbols.splitlines() if line.split()}
    check((b'selftest_run_all' in names)==(mode!='production') and
          (b'xhci_test_isolate' in names)==(mode=='lab') and
          not any(name.startswith((b'serial_console_',b'serial_workload_control_',
                                   b'serial_proof_control_')) for name in names),'wrong kernel profile')
    if mode=='baseline':
        check(inputs==OLD,'baseline must be the previous laboratory image')
    else:
        check(inputs['kernel.elf']!=OLD['kernel.elf'],'old laboratory kernel')
    code,variables = [firmware/name for name in ('OVMF_CODE_4M.fd','OVMF_VARS_4M.fd')]
    inputs.update({p.name:sha(p) for p in (code,variables)})
    shutil.copyfile(variables,folder/'vars.fd')
    ident = str(uuid.uuid4())
    argv = ['qemu-system-x86_64','-machine','q35,accel=kvm,i8042=off','-cpu','host',
            '-smp','4','-m','1024M','-S','-uuid',ident,'-net','none','-vga','none',
            '-display','none','-monitor','none','-qmp','unix:qmp,server=on,wait=off',
            '-serial','file:console.log',
            '-drive',f'if=pflash,format=raw,unit=0,readonly=on,file={code}',
            '-drive','if=pflash,format=raw,unit=1,file=vars.fd',
            '-drive','format=raw,file=disk.img',
            '-device','VGA,id=video0,addr=1','-device','secondary-vga,id=video1,addr=4']
    for i in (0,1):
        argv+=['-device',f'qemu-xhci,id=hc{i},addr={i+2},p2=1,p3=0']
    for i in (0,1):
        argv+=['-device',f'usb-kbd,bus=hc{i}.0,id=k{i},port=1,display=video{i},pcap=k{i}.pcap']
    save(folder/'launch.json',dict(command=argv,inputs=inputs))
    start = time.monotonic_ns()
    with (folder/'qemu.log').open('wb') as err,(folder/'qmp.jsonl').open('w') as trace, \
         socket.socket(socket.AF_UNIX) as sock:
        proc = subprocess.Popen(argv,cwd=folder,stdin=subprocess.DEVNULL,stdout=err,stderr=err)
        try:
            while not (folder/'qmp').exists():
                check(proc.poll() is None,'QEMU launch failed')
                POWER['remaining'](start+10*NS)
                time.sleep(.02)
            sock.settimeout(3)
            sock.connect(f'/proc/{proc.pid}/cwd/qmp')
            with sock.makefile('rb') as stream:
                q = POWER['Monitor'](sock,stream,trace,folder,start)
                check('QMP' in q.receive(start+10*NS),'missing greeting')
                q.call('qmp_capabilities')
                check(q.call('query-uuid')['UUID']==ident,'guest UUID')
                q.call('cont')
                s = Session(q,proc,mode)
                s.wait(POWER['READY'])
                info=q.call('human-monitor-command',{'command-line':'info usb'})
                check(all(f'Port 1, Speed 480 Mb/s, Product QEMU USB Keyboard, ID: k{i}' in info
                          for i in (0,1)),'unexpected USB geometry')
                devices=q.call('query-pci')[0]['devices']
                for i in (0,1):
                    dev=[d for d in devices if d['qdev_id']=='hc'+str(i)]
                    check(len(dev)==1 and dev[0]['slot']==i+2 and
                          dev[0]['regions'][0]['address']==BARS[i] and
                          dev[0]['regions'][0]['size']==16384,'aperture mismatch')
                captures = s.exercise()
                check(proc.wait(timeout=5)==0,'unclean QEMU exit')
                try:
                    while q.receive(time.monotonic_ns()+NS) is not None:
                        pass
                except ConnectionResetError:
                    pass
        finally:
            forced = proc.poll() is None
            if forced:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5)
            save(folder/'process.json',dict(exit=proc.returncode,forced=forced,
                                            elapsed_ns=time.monotonic_ns()-start))
    check(sha(code)==inputs[code.name] and sha(variables)==inputs[variables.name],'firmware changed')
    return dict(inputs=inputs,captures=captures,uuid=ident)


def main():
    parser=argparse.ArgumentParser(description=__doc__,allow_abbrev=False)
    parser.add_argument('--image',required=True,type=Path)
    parser.add_argument('--output',required=True,type=Path)
    parser.add_argument('--firmware',type=Path,default=Path('/usr/share/OVMF'))
    group=parser.add_mutually_exclusive_group()
    group.add_argument('--baseline',action='store_true')
    group.add_argument('--production',action='store_true')
    args=parser.parse_args()
    mode='baseline' if args.baseline else 'production' if args.production else 'lab'
    folder=args.output.resolve()
    os.umask(0o077)
    folder.mkdir(parents=True,exist_ok=False)
    try:
        image=args.image.resolve(strict=True)
        digest=sha(image)
        scripts=[Path(__file__),HERE/'test-platform-power.py',HERE/'test-platform-boot.py',HERE/'boot_protocol.py']
        hashes={p.name:sha(p) for p in scripts}
        row=launch(folder,image,args.firmware.resolve(strict=True),mode)
        check(sha(image)==digest==row['inputs']['disk.img'] and
              all(sha(p)==hashes[p.name] for p in scripts),'changed input')
        result=verify(folder,mode,row)
        save(folder/'receipt.json',dict(mode=mode,scripts=hashes,**row,**result))
        print(result['status'],sha(folder/'receipt.json'))
    except Exception as exc:
        save(folder/'refusal.json',dict(status='REFUSED',error=str(exc)))
        print('REFUSED',exc,file=sys.stderr)
        return 1
    return 0


def plan(mode):
    def census(hc):
        return [(hc,word) for word in ('pci','mem','cpu')]

    if mode=='baseline':
        return ['initial','inactive','before'],[(1,'pci')]+census(0)
    labels = ['initial','before']
    steps = census(1)
    if mode=='lab':
        labels += ['fault','isolated','recovered']
        steps += [(1,'usbdiag isolate'),(1,'diag')]+census(1)+[(1,'usbdiag recover'),(1,'diag')]
    return labels+['primary','final'],steps+census(0)+census(1)+(
        [(1,'shutdown')] if mode=='production' else [])


def verify_registers(labels,mode,read):
    states={}
    counts={'initial':(0,0),'before':(0,24),'fault':(None,56),'isolated':(None,90),
            'recovered':(0,122),'primary':(24,132),'final':(24,156)}
    if mode=='baseline':
        counts.update(initial=(0,None),inactive=(0,None),before=(24,None))
    if mode=='production':
        counts.update(primary=(24,24),final=(24,48))
    for label in labels:
        pair=[]
        for hc in (0,1):
            state='live'
            if hc==1 and mode=='baseline':
                state='firmware'
            elif hc==0 and label in ('fault','isolated'):
                state='halted'
            def sample(name,addr,size):
                return read(f'{label}-{hc}-{name}.bin',addr,size)
            pair.append(registers(sample,hc,state))
        states[label]=pair
        check(tuple(h.get('reports') for h in pair)==counts[label],
              label+' unexpected transfer event count')
        if all(h['mode']=='live' for h in pair):
            check(not set(pair[0]['pages']).intersection(pair[1]['pages']),'shared physical rings')
        if mode=='baseline':
            check(pair[1]['usbcmd']&5==0 and pair[1]['usbsts']&1,'inactive firmware HC is running')
        else:
            check(pair[1]['pages']==states['initial'][1]['pages'],'secondary DMA moved')
    check(states['initial'][0]['pages']==states['before'][0]['pages'],'initial primary changed')
    if mode!='baseline':
        base='recovered' if mode=='lab' else 'before'
        check(states[base][0]['pages']==states['primary'][0]['pages']==states['final'][0]['pages'],
              'active primary DMA moved')
        check(states[base][0]['erdp']!=states['primary'][0]['erdp'],'no primary events')
        check(states['primary'][1]['erdp']!=states['final'][1]['erdp'],'no final secondary events')
        if mode=='lab':
            check(states['fault'][1]['erdp']!=states['isolated'][1]['erdp'],
                  'no physical secondary progress during fault')
    return states


def verify_hid(mode,steps,states,caps):
    output=[]
    for hc,packets in enumerate(caps):
        if mode=='baseline' and hc==1:
            # OVMF can leave one interrupt request on the halted, unclaimed
            # controller. It must not have completed an entire command.
            check(len(packets)<=1 and (not packets or packets[0][1]==HID['p']),
                  'unclaimed keyboard processed a command')
            output.append(dict(hc=hc,reports=len(packets),ring=None))
            continue
        ring=states['before' if mode=='baseline' else 'final'][hc]['keyboard']
        expected=[]
        for index,word in steps:
            if index==hc:
                for key in keys(word):
                    expected.append(HID[key])
                    if word!='shutdown' or key!='ret':
                        expected.append(0)
        check(len(packets)==len(expected),f'keyboard {hc} expected {len(expected)} reports, got {len(packets)}')
        for n,((addr,usage),want) in enumerate(zip(packets,expected,strict=True)):
            check(addr==ring+16*n and usage==want,f'keyboard {hc} wrong TRB/report {n}')
        output.append(dict(hc=hc,reports=len(packets),ring=ring))
    return output


def fields(line,tag):
    check(line.startswith(tag+' '),'expected '+tag)
    pairs=[s.split('=',1) for s in line[len(tag)+1:].split(' ')]
    check(all(len(p)==2 for p in pairs),'missing key')
    result=dict(pairs)
    check(len(result)==len(pairs),'repeated key')
    return result


def reservations(data,mode,source):
    records=[fields(s,'[PCI_INSTANCE]') for s in data.splitlines()
             if s.startswith('[PCI_INSTANCE] ') and ' driver=xhci ' in s]
    check(len(records)==2,'expected two PCI instances')
    owners=[]
    for i,r in enumerate(records):
        unclaimed=mode=='baseline' and i==1
        expected=dict(source=source,bdf=f'0000:00:0{i+2}.0',id=IDS[i],
                      state='refused' if unclaimed else 'ready',reason='driver_busy' if unclaimed else 'none',
                      owner=0 if unclaimed else IDS[i],claimed=int(not unclaimed),mmio=hex(BARS[i]),
                      bytes='0x100000' if mode=='baseline' else '0x4000',
                      vector=64 if mode=='baseline' else 64+i)
        check(all(r[k]==str(v) for k,v in expected.items()),'wrong PCI identity or reservation '+str(r))
        check(int(r['generation'])>0,'zero PCI generation')
        owners.append((r['id'],r['generation']))
    check(owners[0][1]!=owners[1][1],'reservation generations alias')
    end=[fields(s,'[PCI][END]') for s in data.splitlines() if s.startswith('[PCI][END] ')]
    check(end==[dict(source=source,status='COMPLETE',records='1',windows='1',functions='8',omitted='0',
                     errors='0',xhci_deferred='1' if mode=='baseline' else '0')],'PCI summary '+str(end))
    return owners


def driver(line,owner,generation,status):
    row=fields(line,'[USB_DRIVER]')
    live=status=='ready'
    quiet=int(status=='stopped')
    fault=generation>=2
    count=17 if live else 0
    expected=dict(owner=owner[0],reservation=owner[1],generation=generation,state=status,
                  failure='driver' if fault else 'none',step='reset' if fault else 'none',
                  error=int(fault),failed_generation=2 if fault else 0,masked=quiet,drained=quiet,
                  halted=quiet,master_off=quiet,released=quiet,quarantined=0,dma_known=int(generation!=2),
                  buffers=count,bytes=4096*count,persistent=count,inflight=0,uncertain=0,users=0)
    for k in ('irq','work'):
        value=int(row.pop(k))
        check(0<=value<=32767 and (live or not value),'active callback while stopped')
    check(row=={k:str(v) for k,v in expected.items()},'bad driver state '+line)


def verify_log(mode,commands,raw):
    text=POWER['decode'](raw)
    check(not re.search(FATAL,text) and '[USB_DRIVER_RETRY]' not in text and '[USB_POWER]' not in text,
          'unexpected failure or boot retry')
    old=mode=='baseline'
    initial=POWER['decode'](raw[:commands[0]['start']])
    count=1 if old else 2
    check(initial.count(KEYBOARD)==initial.count(SUCCESS)==count and
          initial.count('[PORT 1] CONNECTED.')==count,'wrong number of initial devices')
    check(initial.count('[IRQ][BOOTSTRAP] SERVICES_ACTIVE')==1 and
          initial.index('[BOOT][DEVICE_OWNER]')<initial.index('[IRQ][BOOTSTRAP] SERVICES_ACTIVE')<
          initial.index('[BOOT][USB_SERVICE_OWNER]')<initial.index(SUCCESS),'service order')
    ids=reservations(initial,mode,'boot')
    health=[line for line in initial.splitlines() if line.startswith('[USB_DRIVER] ')]
    check(len(health)==count,'initial driver count')
    for i,line in enumerate(health):
        driver(line,ids[i],1,'ready')
    startup=POWER['decode'](raw[:next(c['stop'] for c in commands if c['word']=='cpu')])
    BOOT['verify_log']('production',startup if old else startup.replace(KEYBOARD,'',1))
    production=mode=='production'
    check(len(re.findall(POWER['IMAGE'],initial,re.M))==int(production),'wrong image profile')
    check(text.count('[UEFI] kernel.elf loaded.')==1 and text.count('[KERNEL] ENTRY OK')==1,
          'unexpected reboot')
    totals=[0,0]
    primary=1
    instances=[]
    for c in commands:
        hc,word=c['hc'],c['word']
        part=POWER['decode'](raw[c['start']:c['stop']])
        if c['absent']:
            check('[PCI][END]' not in part and '[USB_DRIVER]' not in part,'inactive input')
            continue
        totals[hc]+=2*len(keys(word))
        if word!='shutdown':
            check(len(re.findall(COMMANDS[word],part,re.M))==1,'missing command '+word)
        if word=='cpu':
            check(re.search(r'^\[CPU\]\[SUMMARY\] PASS .* logical_cpus=4 ',part,re.M) and
                  re.findall(r'^\[CPU_TOPOLOGY\]\[CPU\] .*? slot=(\d+) ',part,re.M)==list('0123'),
                  'post-command CPU inventory')
        logs=[s for s in part.splitlines() if s.startswith('[USB_DRIVER] ')]
        if word=='pci':
            check(reservations(part,mode,'command')==ids,'changed PCI reservations')
            check(len(logs)==count,'missing driver report')
            for i,line in enumerate(logs):
                g=primary if not i else 1
                driver(line,ids[i],g,'stopped' if g==2 else 'ready')
                if old:
                    continue
                marker=part[:part.index(line)].splitlines()[-1]
                instance=fields(marker,'[USB_INSTANCE]')
                reports_seen=int(instance.pop('reports'))
                check(instance==dict(hc=str(i),owner=ids[i][0],vector=str(64+i),port='1',
                      slot='0' if g==2 else '1',dci='0' if g==2 else '3'),'slot owner '+marker)
                # The shell may run before the submitting Enter key is released.
                check(totals[i]-int(i==hc)<=reports_seen<=totals[i],
                      f'report counter on HC{i}: got {reports_seen}, expected {totals[i]}')
                instances.append(marker)
        elif word=='diag':
            check(not logs and primary in (2,3),'diagnostic command order')
            down=primary==2
            current='limited reason=driver-unavailable' if down else 'normal reason=none'
            status='stopped available=0' if down else 'ready available=1'
            expected=[
                f'[DIAG][CURRENT] source=current mode={current} video=1 ps2=0 usb={1 if down else 2} rx=off',
                '[DIAG][PREVIOUS] source=firmware status=absent reason=none entries=0',
                f'[DIAG][LAST] source=current owner={ids[0][0]} generation=2 failure=driver step=reset error=1',
                None, '[DIAG][CPU] online=4 failed=0',
                '[DIAG][PCI] status=COMPLETE functions=8 omitted=0 errors=0 deferred=0',
                f'[DIAG][DRIVER] type=xhci hc=0 owner={ids[0][0]} generation={primary} state={status} '
                'last_failure=driver step=reset error=1',
                f'[DIAG][DRIVER] type=xhci hc=1 owner={ids[1][0]} generation=1 state=ready available=1 '
                'last_failure=none step=none error=0',
                '[DIAG][END] status=complete']
            rows=[s for s in part.splitlines() if s.startswith('[DIAG]')]
            check(len(rows)==len(expected),'incomplete diagnostic')
            memory=fields(rows[3],'[DIAG][MEM]')
            check(set(memory)=={'total','global_free','cached'} and memory['cached']=='excluded' and
                  0<int(memory['global_free'])<=int(memory['total']),'diagnostic free memory')
            rows[3]=None
            check(rows==expected,'inconsistent diagnostic '+str(rows))
        elif word=='usbdiag isolate':
            check(len(logs)==3,'isolation unwind')
            for line,(g,state) in zip(logs,[(1,'stopped'),(2,'failed'),(2,'stopped')],strict=True):
                driver(line,ids[0],g,state)
            check(part.index(logs[-1])<part.index('[USB_TEST] complete'),'early isolation result')
            primary=2
        elif word=='usbdiag recover':
            check(len(logs)==1 and part.count(SUCCESS)==part.count(KEYBOARD)==1 and
                  part.index(KEYBOARD)<part.index(SUCCESS)<part.index(logs[0])<part.index('[USB_TEST] complete'),
                  'unexpected recovery')
            driver(logs[0],ids[0],3,'ready')
            primary=3
        elif word=='shutdown':
            check(len(logs)==2,'two USB stops are required')
            for i,line in enumerate(logs):
                driver(line,ids[i],1,'stopped')
            prefix='[POWER] request=shutdown stage='
            markers=[s for s in part.splitlines() if '[POWER]' in s or '[USB_DRIVER]' in s]
            wanted=[prefix+'plan method=acpi-s5 port=0x604']
            mode_line=prefix+'mode method=smi port=0xb2 polls=200000'
            if mode_line in markers:
                wanted.append(mode_line)
            wanted+=logs+[prefix+'drained usb=stopped',prefix+'parked online=4 peers=3',
                          prefix+'execute method=acpi-s5 port=0x604 polls=1000000']
            check(markers==wanted and raw.endswith(wanted[-1].encode()+b'\r\n') and
                  text.count('[POWER]')==len(wanted)-2,'unexpected power sequence')
        else:
            check(not logs,'unsolicited driver report')
    check(text.count('[USB_INSTANCE]')==len(instances),'unexpected instance')
    check(text.count('[USB_TEST]')==(2 if mode=='lab' else 0),'extra test')
    n=sum(c['word']=='cpu' for c in commands)
    check(text.count('[MEM][SUMMARY]')==text.count('[CPU][SUMMARY]')==n,'extra response')
    check(text.count('[PCI][END] source=command')==n,'extra enumeration')
    check(text.count('[USB_DRIVER]')==count*(1+n)+(4 if mode=='lab' else 2 if production else 0),
          'extra driver transition')
    check(text.count(SUCCESS)==text.count(KEYBOARD)==count+int(mode=='lab'),'extra activation')
    check(production or '[POWER]' not in text,'unrequested power action')
    return dict(reservations=ids,instances=instances,censuses=n)


def check_qmp(mode,records,commands,raw,ident):
    last=cursor=seq=0
    pending=None
    tx={}
    reads={}
    events=[]
    control=[]
    snapshots={}
    for i,row in enumerate(records):
        check(last<=row['ns'] and cursor<=row['serial']<=len(raw),'QMP ordering')
        last,cursor=row['ns'],row['serial']
        m=json.loads(row['wire'])
        if i==0:
            check(row['direction']=='rx' and 'QMP' in m,'QMP greeting')
        elif row['direction']=='tx':
            seq+=1
            check(not pending and m['id']==seq,'QMP request identity')
            pending=m
            op=m['execute']
            if op=='input-send-event':
                tx[seq]=(m['arguments'],cursor)
            elif op=='human-monitor-command':
                cmd=m['arguments']['command-line']
                if cmd!='info usb':
                    match=re.fullmatch(r'(p?memsave) (0x[0-9a-f]+) (\d+) (boot|hardware)/([a-z0-9-]+\.bin)',cmd)
                    check(match is not None,'unexpected HMP action')
                    key=match[5]
                    check(key not in reads,'duplicate memory sample')
                    reads[key]=(match[1],int(match[2],16),int(match[3]),match[4])
                    if match[4]=='hardware':
                        snapshots.setdefault(key.split('-')[0],[]).append(seq)
                else:
                    control.append('info usb')
            else:
                check(op in ('qmp_capabilities','query-uuid','cont','query-pci','query-status','quit'),
                      'unexpected QMP operation')
                control.append(op)
        elif 'event' in m:
            check(m['event'] in ('RESUME','RTC_CHANGE','SHUTDOWN'),'unexpected VM transition')
            if m['event']=='SHUTDOWN':
                events.append((m['data'],seq,cursor))
        else:
            check(pending and 'return' in m and m.get('id')==pending['id'],'bad QMP reply')
            if pending['execute']=='query-uuid':
                check(m['return']['UUID']==ident,'VM identity')
            if pending['execute']=='query-status':
                check(m['return']['status']=='running','inactive guest')
            pending=None
    check(not pending and cursor==len(raw) and len(events)==1,'missing terminal event')
    production=mode=='production'
    check(control==['qmp_capabilities','query-uuid','cont','info usb','query-pci']+
          ([] if production else ['query-status','quit']),'unexpected VM control sequence')
    check(events[0]==(dict(guest=production,reason='guest-shutdown' if production else 'host-qmp-quit'),
                      seq,len(raw)),'wrong terminal action')
    labels,steps=plan(mode)
    check(len(commands)==len(steps),'command count')
    after={'baseline':[0,1,4],'lab':[0,3,4,8,9,13,16],'production':[0,3,6,9]}[mode]
    check(list(snapshots)==labels,'hardware snapshot order')
    for label,completed in zip(labels,after,strict=True):
        lo=commands[completed-1]['last'] if completed else 0
        hi=commands[completed]['first'] if completed<len(commands) else seq
        check(lo<min(snapshots[label])<=max(snapshots[label])<hi,'wrong snapshot phase '+label)
    previous=0
    for n,(c,(hc,word)) in enumerate(zip(commands,steps,strict=True)):
        check(c['word']==word and c['hc']==hc and c['absent']==(mode=='baseline' and n==0),
              'wrong keyboard or command')
        check(previous<=c['start']<=c['stop']<=len(raw),'serial interval')
        previous=c['stop']
        want=[input_args(hc,key,pressed) for key in keys(word) for pressed in (True,False)]
        if word=='shutdown':
            want.pop()
        sent=[tx.pop(i) for i in range(c['first'],c['last']+1)]
        check([item for item,_ in sent]==want and all(c['start']<=b<=c['stop'] for _,b in sent),
              'keyboard routing')
    check(not tx,'unaccounted key injection')
    if production:
        check(commands[-1]['stop']==len(raw),'shutdown response incomplete')
    return reads


def controls(folder,mode,row,records,commands,raw,states,caps):
    """Mutate one evidence source in memory at a time. Never change the originals."""
    refused={}
    def reject(label,fn,*args):
        try:
            fn(*args)
        except (ValueError,RuntimeError,KeyError,IndexError,struct.error) as exc:
            refused[label]=str(exc)
            return
        raise RuntimeError('negative control accepted '+label)

    def change(label,old,new):
        a,b=old.encode(),new.encode()
        check(a in raw and len(a)==len(b),'bad negative anchor '+label)
        reject(label,verify_log,mode,commands,raw.replace(a,b,1))

    def wire(label,index,edit):
        changed=records.copy()
        msg=json.loads(changed[index]['wire'])
        edit(msg)
        changed[index]=dict(changed[index],wire=json.dumps(msg))
        reject(label,check_qmp,mode,changed,commands,raw,row['uuid'])

    first=next(i for i,r in enumerate(records) if json.loads(r['wire']).get('execute')=='input-send-event')
    wire('keyboard redirected',first,lambda m:m['arguments'].update(device='video0'))
    wire('key released early',first,lambda m:m['arguments']['events'][0]['data'].update(down=False))
    wire('host reset',first,lambda m:m.update(execute='system_reset'))
    end=next(i for i,r in enumerate(records) if json.loads(r['wire']).get('event')=='SHUTDOWN')
    wire('wrong shutdown origin',end,lambda m:m['data'].update(guest=mode!='production'))
    reject('missing event',check_qmp,mode,records[:end]+records[end+1:],commands,raw,row['uuid'])
    reject('unknown serial tail',check_qmp,mode,records,commands,raw+b'X',row['uuid'])
    steps=plan(mode)[1]
    reject('swapped captures',verify_hid,mode,steps,states,caps[::-1])
    hc=int(mode!='baseline')
    for label,packets in [('missing HID completion',caps[hc][:-1]),
                          ('duplicate HID completion',caps[hc]+caps[hc][:1]),
                          ('wrong transfer address',[(caps[hc][0][0]+16,caps[hc][0][1])]+caps[hc][1:]),
                          ('wrong usage',[(caps[hc][0][0],0)]+caps[hc][1:])]:
        changed=caps.copy()
        changed[hc]=packets
        reject(label,verify_hid,mode,steps,states,changed)

    def altered(label,which,part,offset,mask,stage='before'):
        def read(name,address,size):
            data=bytearray((folder/'hardware'/f'{stage}-{which}-{name}.bin').read_bytes())
            if name==part:
                data[offset]^=mask
            return bytes(data)
        reject(label,registers,read,which,states[stage][which]['mode'])

    altered('PCI master lost',hc,'ecam',4,4)
    altered('wrong aperture',hc,'ecam',17,64)
    altered('keyboard on another root',hc,'slot',6,2)
    altered('broken TRB link',hc,'keyboard',255*16,16)
    altered('command link points elsewhere',hc,'commands',31*16,16)
    data=(folder/'hardware'/f'before-{hc}-events.bin').read_bytes()
    i=next(i for i,(_,_,flags) in enumerate(struct.iter_unpack('<QII',data))
           if (flags>>10)&63==32 and (flags>>16)&31==3)
    altered('foreign transfer event',hc,'events',16*i,16)
    change('wrong PCI owner','id=131074 generation=','id=131077 generation=')
    change('memory mismatch','pmm_integrity=1','pmm_integrity=0')
    change('wrong CPU count','logical_cpus=4','logical_cpus=5')
    if mode!='baseline':
        change('wrong DCI','slot=1 dci=3 reports=','slot=1 dci=5 reports=')
        change('wrong vector','vector=65 port=1','vector=64 port=1')
        change('stale reports','dci=3 reports=0','dci=3 reports=9')
        secondary=re.search(rb'owner=131075 reservation=\d+ generation=1 state=ready',raw)[0].decode()
        change('second activation changed',secondary,secondary.replace('generation=1','generation=9'))
    if mode=='lab':
        altered('first HC still running',0,'regs',64,1,'isolated')
        altered('second HC halted',1,'regs',68,1,'isolated')
        change('prior misattributed','source=firmware status=absent','source=currentx status=absent')
        change('wrong latest owner','[DIAG][LAST] source=current owner=131074',
               '[DIAG][LAST] source=current owner=131075')
        change('unavailable driver revived','state=stopped available=0','state=stopped available=1')
        change('lost failure reason','step=reset','step=other')
        change('stale recovery','generation=3 state=ready','generation=2 state=ready')
        change('incomplete unwind','released=1 quarantined=0','released=0 quarantined=1')
    if mode=='production':
        change('power without drain','stage=drained','stage=skipped')
        change('missing peer','online=4 peers=3','online=4 peers=2')
        change('unreturned DMA','buffers=0 bytes=0','buffers=1 bytes=9')
    return refused


def verify(folder,mode,row):
    process=json.loads((folder/'process.json').read_text())
    check(not process['forced'] and process['exit']==0 and not (folder/'qemu.log').read_bytes(),
          'unclean QEMU session')
    raw=(folder/'console.log').read_bytes()
    commands=json.loads((folder/'commands.json').read_text())
    records=[json.loads(line) for line in (folder/'qmp.jsonl').read_text().splitlines()]
    labels,steps=plan(mode)
    reads=check_qmp(mode,records,commands,raw,row['uuid'])
    for name,digest in row['captures'].items():
        source=folder/'boot'/name
        check(sha(source)==digest and reads.pop(name)[2:]==(source.stat().st_size,'boot'),
              'boot readback')
    def read(name,address,size):
        check(reads.pop(name)==('pmemsave',address,size,'hardware'),'read address differs')
        data=(folder/'hardware'/name).read_bytes()
        check(len(data)==size,'short hardware read')
        return data
    states=verify_registers(labels,mode,read)
    check(not reads and states==json.loads((folder/'hardware.json').read_text()),'changed physical evidence')
    caps=[reports((folder/f'k{i}.pcap').read_bytes()) for i in (0,1)]
    hid=verify_hid(mode,steps,states,caps)
    proof=verify_log(mode,commands,raw)
    refused=controls(folder,mode,row,records,commands,raw,states,caps)
    return dict(status='BASELINE_SINGLE_XHCI' if mode=='baseline' else 'PASS_XHCI_ISOLATION',
                proof=proof,hid=hid,hardware=states,refused=refused,hashes={str(p.relative_to(folder)):sha(p)
                for p in sorted(folder.rglob('*')) if p.is_file() and p.name!='receipt.json'})


if __name__=='__main__':
    sys.exit(main())
