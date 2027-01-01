#!/usr/bin/env python3
"""Observe production power commands over USB and QMP in isolated q35/KVM guests."""
import argparse
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import socket
import subprocess
import sys
import time
import uuid

HERE = Path(__file__).resolve().parent
BOOT = runpy.run_path(str(HERE/'test-platform-boot.py'))
sha, check = BOOT['sha'], BOOT['require']
BASE = {
    'disk.img': '48cbd61311040dfa34c7f1261a318b14ef6835c55508e8047db58416f3b43d9c',
    'kernel.elf': '00605e14f993a3a889e59640c2c9601ecf8254ad359922253d2248eff4ab09ae',
    'BOOTX64.EFI': '1ade4b849e01c948d69aaad0a7f3af4f3bb191204c6e6b62a55eb98fca2ff846',
}
NS = 1_000_000_000
BOOT_NS, ACTION_NS, EXIT_NS = 90*NS, 30*NS, 5*NS
PLAN = '[POWER_PLAN] reset=ok port=0xcf9 value=0xf control=ok pm1a=0x604 pm1b=0x0 s5=ok a=0 b=0'
IMAGE = r'^\[BOOT\]\[IMAGE\] schema=2 profile=production source=([0-9a-f]{16}) rx=0$'
READY = r'^\[KERNEL\] Entering Main Loop\.$'
MEM = r'^\[MEM\]\[SUMMARY\] PASS .*pmm_integrity=1 heap_integrity=1$'
FATAL = r'PANIC|\[EXCEPTION\]|\bFAIL(?:ED)?\b|ERROR'


def save(path, data):
    path.write_text(json.dumps(data,sort_keys=True,indent=2)+'\n')


def decode(data):
    return data.decode('ascii').replace('\r','')


def remaining(deadline):
    left = deadline-time.monotonic_ns()
    if left<=0:
        raise TimeoutError('power observation deadline')
    return left/NS


class Monitor:
    """Record exact QMP lines and the serial length observed at each transfer."""
    def __init__(self, sock, stream, records, folder, start):
        self.sock, self.stream, self.records = sock, stream, records
        self.folder, self.start = folder, start
        self.log = folder/'console.log'
        self.seq = 0
        self.events = []

    def record(self, direction, raw):
        row = dict(ns=time.monotonic_ns()-self.start,direction=direction,
                   serial=self.log.stat().st_size if self.log.exists() else 0,
                   wire=raw.decode('ascii'))
        self.records.write(json.dumps(row)+'\n')
        self.records.flush()
        return row

    def receive(self, deadline):
        self.sock.settimeout(remaining(deadline))
        line = self.stream.readline(65536)
        if not line:
            return None
        row = self.record('rx',line)
        check(line.endswith(b'\n'),'partial QMP message')
        msg = json.loads(line)
        if 'event' in msg:
            self.events.append((msg,row))
        return msg

    def call(self, cmd, args=None, deadline=None):
        deadline = min(deadline or 2**63,time.monotonic_ns()+3*NS)
        self.seq += 1
        request = dict(execute=cmd,id=self.seq)
        if args is not None:
            request['arguments'] = args
        data = (json.dumps(request)+'\n').encode()
        self.sock.settimeout(remaining(deadline))
        self.record('tx',data)
        self.sock.sendall(data)
        while True:
            msg = self.receive(deadline)
            check(msg is not None,cmd+' lost QMP connection')
            if 'event' in msg:
                continue
            check(msg.get('id')==self.seq and 'return' in msg,cmd+' '+str(msg))
            return msg['return']

    def word(self, word, deadline):
        for key in [*word,'ret']:
            self.call('send-key',dict(keys=[dict(type='qcode',data=key)],**{'hold-time':50}),deadline)
            if key!='ret':
                time.sleep(.18)

    def sendall(self, raw):
        # Adapt only the shared readback helper's two unprivileged memory
        # observations to QMP. Filenames are relative to the private guest.
        cmd = raw.decode('ascii').strip()
        match = re.fullmatch(r'((?:p?memsave) 0x[0-9a-f]+ [0-9]+ )([a-z0-9-]+\.bin)',cmd)
        check(match is not None,'unexpected readback command')
        scoped = match[1]+self.destination+'/'+match[2]
        check(self.call('human-monitor-command',{'command-line':scoped},self.boot_deadline)=='',
              'memory readback rejected '+cmd)

    def guest_event(self, role, deadline):
        expected = 'RESET' if role=='restart' else 'SHUTDOWN'
        while True:
            for msg,row in self.events:
                if msg['event'] in ('SHUTDOWN','RESET'):
                    check(msg['event']==expected and msg['data'].get('guest') is True and
                          msg['data']['reason']=='guest-'+expected.lower(),'wrong guest event '+str(msg))
                    return row
            check(self.receive(deadline) is not None,'QMP EOF without guest event')


def verify_boot(data, smp, image, baseline=False, fixture=None):
    check(data.count('[BOOT][IMAGE]')==1 and re.findall(IMAGE,data,re.M)==[image],
          'different or non-production image')
    plan = fixture.plan if fixture else PLAN
    check(data.split('\n').count(plan)==1 and data.count('[POWER_PLAN]')==1,'unexpected ACPI plan')
    check(not re.search(FATAL,data),'unexpected boot failure')
    BOOT['verify_log']('production',data,cpus=smp,legacy=baseline)
    if fixture:
        fixture.verify(data,image)
    milestones = ['[UEFI] kernel.elf loaded.','[KERNEL] ENTRY OK','[BOOT][IMAGE]',
                  '[IRQ][BOOTSTRAP] SERVICES_ACTIVE','[BOOT][SHELL_READY] PASS',
                  '[BOOT][RUNTIME_READY] PASS','[BOOT][TEST_READY] PASS',
                  '[KERNEL] Entering Main Loop.','[MEM][SUMMARY] PASS','[CPU][SUMMARY] PASS']
    positions = [data.index(tag) for tag in milestones]
    check(positions==sorted(positions),'boot milestone order')


def observe_boot(q, proc, role, smp, image, index, start, first_byte, baseline, fixture):
    deadline = q.boot_deadline = start+BOOT_NS
    def text():
        return decode(q.log.read_bytes()[first_byte:]) if q.log.exists() else ''

    def wait(pattern):
        while time.monotonic_ns()<deadline:
            check(proc.poll() is None,'guest exited before shell proof')
            data = text()
            check(not re.search(FATAL,data),'fatal output, inspect '+str(q.log))
            if re.search(pattern,data,re.M):
                return
            time.sleep(.05)
        raise TimeoutError('missing '+pattern)

    wait(READY)
    q.word('mem',deadline)
    wait(MEM)
    q.word('cpu',deadline)
    wait(r'^\[CPU_TOPOLOGY\]\[CPU\] .* slot='+str(smp-1)+r' .* native_model=\d+ .*llc_index=\d+$')
    q.destination = 'boot'+str(index)
    folder = q.folder/q.destination
    folder.mkdir()
    shutil.copyfile(q.folder/'kernel.elf',folder/'kernel.elf')
    def inspect(capture,root,regions):
        fixture.inspect(folder,text(),capture,root,regions)
    captures = BOOT['readback'](folder,q,text(),role,extra=inspect if fixture else None,legacy=baseline)
    verify_boot(text(),smp,image,baseline,fixture)
    status = q.call('query-status',deadline=deadline)
    check(status.get('status')=='running' and status.get('running') is True,'inactive guest')
    remaining(deadline)
    return dict(index=index,first_byte=first_byte,captures=captures,
                complete_ns=time.monotonic_ns()-q.start)


def run_guest(q, proc, role, smp, image, ident, baseline, fixture):
    deadline = q.start+10*NS
    greeting = q.receive(deadline)
    check(greeting and 'QMP' in greeting,'QMP greeting absent')
    q.call('qmp_capabilities')
    check(q.call('query-uuid')['UUID']==ident,'wrong VM')
    check(q.call('query-status')['status']=='prelaunch','expected paused guest')
    q.call('cont')
    boots = [observe_boot(q,proc,role,smp,image,1,q.start,0,baseline,fixture)]
    check(not any(m['event'] in ('RESET','SHUTDOWN') for m,_ in q.events),'unsolicited power event')
    q.word(role,q.start+BOOT_NS)
    event = q.guest_event(role,time.monotonic_ns()+ACTION_NS)
    if role=='restart':
        boots.append(observe_boot(q,proc,role,smp,image,2,q.start+event['ns'],event['serial'],
                                  baseline,fixture))
        # This is the sole host shutdown and it follows the second shell proof.
        q.call('quit')
    end = time.monotonic_ns()+EXIT_NS
    rc = proc.wait(timeout=remaining(end))
    check(rc==0,'unclean QEMU exit')
    eof = 'eof'
    try:
        while q.receive(end) is not None:
            pass
    except ConnectionResetError:
        # Some QEMU versions close a local socket this way on quit. All
        # requests and final events still have to match in replay.
        eof = 'peer-reset-after-exit'
    return dict(boots=boots,exit=rc,transport_end=eof,closed_ns=time.monotonic_ns()-q.start)


def launch(args, role, fixture=None):
    folder = args.output/role
    folder.mkdir()
    inputs = BOOT['prepare'](folder,args.image,role,None)
    if args.baseline:
        check(inputs==BASE,'baseline must match the archived image')
    else:
        check(inputs['kernel.elf']!=BASE['kernel.elf'],'baseline kernel requires --baseline')
    marker = re.findall(IMAGE.replace('^','').replace('$',''),(folder/'kernel.elf').read_bytes().decode('latin1'))
    check(len(marker)==1,'production ELF marker')
    code,variables = [args.firmware/name for name in ('OVMF_CODE_4M.fd','OVMF_VARS_4M.fd')]
    shutil.copyfile(variables,folder/'vars.fd')
    inputs.update({p.name:sha(p) for p in (code,variables)})
    ident = str(uuid.uuid4())
    argv = ['qemu-system-x86_64','-machine','q35,accel=kvm,i8042=off','-cpu','host',
            '-smp',str(args.smp),'-m','1024M','-S','-uuid',ident,
            '-drive',f'if=pflash,format=raw,unit=0,readonly=on,file={code}',
            '-drive','if=pflash,format=raw,unit=1,file=vars.fd',
            '-drive','format=raw,file=disk.img','-display','none','-net','none',
            '-monitor','none','-qmp','unix:qmp,server=on,wait=off','-serial','file:console.log',
            '-device','qemu-xhci,id=xhci','-device','usb-kbd,bus=xhci.0']
    if fixture:
        check(not args.baseline,'baseline cannot use a fixture')
        argv.extend(fixture.options(folder,inputs))
    save(folder/'launch.json',dict(inputs=inputs,command=argv))
    started = time.monotonic_ns()
    with (folder/'qemu.log').open('wb') as err, (folder/'qmp.jsonl').open('w') as trace, \
         socket.socket(socket.AF_UNIX) as sock:
        proc = subprocess.Popen(argv,cwd=folder,stdin=subprocess.DEVNULL,stdout=err,stderr=err)
        try:
            sock.settimeout(3)
            while not (folder/'qmp').exists():
                check(proc.poll() is None,'QEMU launch failed')
                remaining(started+10*NS)
                time.sleep(.02)
            sock.connect(f'/proc/{proc.pid}/cwd/qmp')
            with sock.makefile('rb') as stream:
                q = Monitor(sock,stream,trace,folder,started)
                row = run_guest(q,proc,role,args.smp,marker[0],ident,args.baseline,fixture)
        finally:
            cleanup = proc.poll() is None
            if cleanup:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5)
            save(folder/'process.json',dict(exit=proc.returncode,forced_cleanup=cleanup,pid=proc.pid,
                                            elapsed_ns=time.monotonic_ns()-started))
    check(inputs[code.name]==sha(code) and inputs[variables.name]==sha(variables),'firmware changed')
    row.update(role=role,uuid=ident,inputs=inputs,image_source=marker[0])
    return row


def power_proof(boot, tail, role, smp, baseline, fixture=None):
    check('[POWER]' not in boot and not re.search(FATAL,tail),'early action or fatal output')
    # The proof comes from the driver's retained reservation, not a new scan.
    ready = re.findall(r'^\[USB_DRIVER\] owner=([1-9]\d*) reservation=([1-9]\d*) generation=1 '
                       r'state=ready failure=none step=none error=0 failed_generation=0 .* '
                       r'quarantined=0 dma_known=1 buffers=([1-9]\d*) bytes=([1-9]\d*) .*$',boot,re.M)
    check(len(ready)==1 and boot.count('[USB_DRIVER')==1,'USB owner absent or repeated')
    owner,reservation,buffers,size = ready[0]
    markers = [line for line in tail.split('\n') if '[POWER]' in line or '[USB_DRIVER' in line]
    if baseline:
        check(not markers,'baseline emitted new shutdown protocol')
    else:
        method = 'acpi-reset port=0xcf9' if role=='restart' else 'acpi-s5 port=0x604'
        prefix = '[POWER] request='+role+' stage='
        mode = prefix+'mode method=smi port=0xb2 polls=200000'
        stopped = (f'[USB_DRIVER] owner={owner} reservation={reservation} generation=1 state=stopped '
                   'failure=none step=none error=0 failed_generation=0 irq=0 work=0 masked=1 '
                   'drained=1 halted=1 master_off=1 released=1 quarantined=0 dma_known=1 '
                   'buffers=0 bytes=0 persistent=0 inflight=0 uncertain=0 users=0')
        expected = [prefix+'plan method='+(fixture.planned if fixture else method)]
        if not fixture and role=='shutdown' and mode in markers:
            expected.append(mode)
        expected += [stopped,prefix+'drained usb=stopped',prefix+f'parked online={smp} peers={smp-1}',
                     prefix+'execute method='+(fixture.executed if fixture else method+' polls=1000000')]
        check(markers==expected,'wrong power sequence '+repr(markers))
    return dict(markers=markers,owner=int(owner),reservation=int(reservation),
                buffers_before=int(buffers),bytes_before=int(size))


def replay(row, records, raw, smp, baseline, fixture=None):
    role = row['role']
    restart = role=='restart'
    actions, events, keys = [], [], []
    last = serial = 0
    outstanding = None
    for i,item in enumerate(records):
        check(last<=item['ns']<=row['closed_ns'] and serial<=item['serial']<=len(raw),
              'nonmonotone QMP observation')
        last,serial = item['ns'],item['serial']
        msg = json.loads(item['wire'])
        if item['direction']=='tx':
            check(not outstanding and msg['id']==len(actions)+1,'QMP request sequence')
            outstanding = msg
            actions.append((msg['execute'],i))
            if msg['execute']=='send-key':
                key = msg['arguments']['keys'][0]['data']
                check(msg['arguments']=={'keys':[dict(type='qcode',data=key)],'hold-time':50},
                      'unexpected key injection')
                keys.append((key,i))
            if msg['execute']=='human-monitor-command':
                check(re.fullmatch(r'p?memsave 0x[0-9a-f]+ \d+ boot[12]/[a-z0-9-]+\.bin',
                                   msg['arguments']['command-line']),'unexpected monitor operation')
        elif i==0:
            check('QMP' in msg,'missing greeting')
        elif 'event' in msg:
            check(msg['event'] in ('RESET','SHUTDOWN','RESUME','RTC_CHANGE'),'unexpected '+str(msg))
            if msg['event'] in ('RESET','SHUTDOWN'):
                events.append((msg,i))
        else:
            check(outstanding and 'return' in msg and msg.get('id')==outstanding['id'],'QMP reply')
            if outstanding['execute']=='query-uuid':
                check(msg['return']['UUID']==row['uuid'],'UUID mismatch')
            if outstanding['execute']=='query-status':
                check(msg['return']['status']==('prelaunch' if msg['id']==3 else 'running'),'VM state')
            outstanding = None
    check(not outstanding and row['exit']==0,'unfinished QMP session')
    commands = ['qmp_capabilities','query-uuid','query-status','cont']
    words = ['mem','cpu',role]+(['mem','cpu'] if restart else [])
    expected = [v for word in words for v in [*word,'ret']]
    check([v for v,_ in keys]==expected,'keyboard transcript')
    check(len(row['boots'])==(2 if restart else 1),'wrong boot count')
    for j,b in enumerate(row['boots']):
        commands += ['send-key']*8+['human-monitor-command']*len(b['captures'])+['query-status']
        commands += ['send-key']*(len(role)+1) if not j else ['quit']
    check([a for a,_ in actions]==commands,'unexpected QMP command sequence')
    check(len(events)==(2 if restart else 1),'wrong number of power events')
    event,e = events[0]
    expected_event = 'RESET' if restart else 'SHUTDOWN'
    check(event['event']==expected_event and event['data'].get('guest') is True and
          event['data']['reason']=='guest-'+expected_event.lower(),'not a guest action')
    enter = keys[8+len(role)][1]
    check(enter<e and records[e]['ns']-records[enter]['ns']<=ACTION_NS,'late or unsolicited action')
    check(row['boots'][0]['complete_ns']<records[keys[8][1]]['ns'] and records[enter]['ns']<=BOOT_NS,
          'action before shell checks or after deadline')
    if restart:
        end,i = events[1]
        check(end['event']=='SHUTDOWN' and end['data'].get('guest') is False and
              end['data']['reason']=='host-qmp-quit' and actions[-1][1]<i,'unexpected host exit')
        check(e<keys[9+len(role)][1] and row['boots'][1]['first_byte']==records[e]['serial'] and
              row['boots'][1]['complete_ns']<records[actions[-1][1]]['ns']<=records[e]['ns']+BOOT_NS,
              'second shell proof missing')
    end_ns = records[actions[-1][1] if restart else e]['ns']
    check(row['closed_ns']-end_ns<=EXIT_NS,'late QEMU exit')
    cut = records[enter]['serial']
    observed = records[e]['serial']
    # A QMP cursor must not split a marker and hide its second half in the
    # next boot. Check the intact wire as well as the parsed boot segments.
    check(records[-1]['serial']==len(raw),'unobserved terminal serial bytes')
    check(raw[:observed].endswith(b'\r\n'),'power event split a serial record')
    boundary = observed if restart else len(raw)
    text = decode(raw[:cut])
    verify_boot(text,smp,row['image_source'],baseline,fixture)
    tail = decode(raw[cut:boundary])
    proof = power_proof(text,tail,role,smp,baseline,fixture)
    lines = proof['markers']
    check(raw.count(b'[POWER]')==sum(line.startswith('[POWER]') for line in lines),
          'power marker crosses a boot boundary')
    if not baseline:
        # The checked action grammar can prescribe the same execute line
        # twice for an ACPI retry. Require every prescribed CRLF record.
        check(all(raw.count(line.encode()+b'\r\n')==lines.count(line) for line in set(lines)),
              'missing, incomplete or duplicate wire record')
        check(raw[:observed].endswith(lines[-1].encode()+b'\r\n'),'action was not terminal')
        check(restart or observed==len(raw),'serial data after guest shutdown')
    if restart:
        second = decode(raw[boundary:])
        verify_boot(second,smp,row['image_source'],baseline,fixture)
        check('[POWER]' not in second and second.count('[USB_DRIVER')==1,'action repeated after reset')
    check(decode(raw).count('[UEFI] kernel.elf loaded.')==len(row['boots']),'extra boot')
    return dict(events=[m for m,_ in events],power=proof,serial_at_enter=cut,serial_at_event=records[e]['serial'],
                action_ns=records[e]['ns']-records[enter]['ns'])


def collect(args, role, fixture=None):
    folder = args.output/role
    try:
        row = launch(args,role,fixture)
        transcript = [json.loads(s) for s in (folder/'qmp.jsonl').read_text().splitlines()]
        raw = (folder/'console.log').read_bytes()
        row['proof'] = replay(row,transcript,raw,args.smp,args.baseline,fixture)
        for boot in row['boots']:
            check(all(sha(folder/('boot'+str(boot['index']))/name)==expected
                      for name,expected in boot['captures'].items()),'readback changed')
        row['hashes'] = {key:sha(folder/key) for key in
                         ('launch.json','console.log','qmp.jsonl','qemu.log','process.json')}
        save(folder/'receipt.json',row)
        print(role,'guest event',row['proof']['events'][0]['event'],'boots',len(row['boots']),flush=True)
        return row
    except Exception as exc:
        save(folder/'refusal.json',dict(error=str(exc),hashes={
            str(p.relative_to(folder)):sha(p) for p in folder.rglob('*') if p.is_file()}))
        raise


def main():
    parser = argparse.ArgumentParser(description=__doc__,allow_abbrev=False)
    parser.add_argument('--image',type=Path,required=True)
    parser.add_argument('--output',type=Path,required=True)
    parser.add_argument('--baseline',action='store_true',help='archived production image only')
    parser.add_argument('--smp',type=int,choices=[1,4],default=4)
    parser.add_argument('--firmware',type=Path,default=Path('/usr/share/OVMF'))
    args = parser.parse_args()
    args.image = args.image.resolve(strict=True)
    args.firmware = args.firmware.resolve(strict=True)
    args.output = args.output.resolve()
    os.umask(0o077)
    args.output.mkdir(parents=True,exist_ok=False)
    image = sha(args.image)
    tools = {p.name:sha(p) for p in (Path(__file__),HERE/'test-platform-boot.py',HERE/'boot_protocol.py',
                                     Path(shutil.which('qemu-system-x86_64')))}
    result = dict(image_sha256=image,tools=tools,baseline=args.baseline,smp=args.smp,rows=[],failures={})
    for role in ('restart','shutdown'):
        try:
            row = collect(args,role)
            check(image==row['inputs']['disk.img']==sha(args.image),'source changed')
            result['rows'].append(row)
        except Exception as exc:
            result['failures'][role] = str(exc)
            print('REFUSED',role,exc,file=sys.stderr,flush=True)
    if result['failures']:
        result['status'] = 'REFUSED'
        save(args.output/'refusal.json',result)
        return 1
    first,last = result['rows']
    check(first['inputs']==last['inputs'] and first['uuid']!=last['uuid'],'guest provenance')
    result['status'] = 'BASELINE_POWER_OBSERVED' if args.baseline else 'PASS_PLATFORM_POWER'
    save(args.output/'receipt.json',result)
    print(result['status'],sha(args.output/'receipt.json'))
    return 0


if __name__=='__main__':
    sys.exit(main())
