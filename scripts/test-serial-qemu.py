#!/usr/bin/env python3
"""Four C11.5 R1 boots. QMP is a read-only observer. HMP types only the local controls."""
import argparse
import hashlib
import os
from pathlib import Path
import pty
import re
import secrets
import shutil
import socket
import subprocess
import sys
import threading
import time
import uuid
import zipfile

import per_cpu_evidence
from serial_session import LIMIT, boot_hello, read, remaining, require, save, send
from serial_qemu_review import (HUMAN, LOCAL, SHELL, negative_data, ROLES, DEFAULT_ROLES, SMP_ROLES,
                                image_role, automatic_plan,
                                inspect_elf, shell_state, verify, verify_role)

F = per_cpu_evidence.module('foundation-qemu')
CLI = [sys.executable, '-B', 'scripts/hobbyos-serial.py']


def wait_for(check, desc, timeout=60):
    end = time.monotonic() + timeout
    while not check():
        if time.monotonic() >= end:
            raise TimeoutError(desc)
        time.sleep(.02)


def file_bytes(path):
    if not path.exists():
        return b''
    require(path.stat().st_size <= 16*LIMIT, 'LOG_SIZE')
    buf = path.read_bytes()
    require(b'[PANIC' not in buf and b'KERNEL PANIC' not in buf, 'GUEST_PANIC')
    return buf


def human_prompt(screen, uart, screen_start, uart_start):
    # Picocom can already display the prompt while the bridge is still
    # buffering its last RX observation. Keep both cursors per command.
    return (b'hobby> ' in file_bytes(screen)[screen_start:] and
            b'hobby> ' in file_bytes(uart)[uart_start:])


def sha(path):
    with path.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


class Drain:
    """Drain a real socket or terminal while the shell and VM are running."""
    def __init__(self, fd, path):
        self.fd, self.path = fd, path
        self.failure = None
        self.reset_ns = None
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def run(self):
        try:
            with self.path.open('xb') as raw, self.path.with_suffix('.tsv').open('x') as events:
                while True:
                    try:
                        block = os.read(self.fd, 16384)
                    except ConnectionResetError as exc:
                        self.reset_ns = time.monotonic_ns()
                        self.failure = exc
                        break
                    except OSError as exc:
                        if exc.errno == 5 and os.isatty(self.fd):  # closed PTY slave
                            break
                        raise
                    if not block:
                        break
                    events.write(f'{time.monotonic_ns()} {raw.tell()} {len(block)}\n')
                    raw.write(block)
                    raw.flush()
                    require(raw.tell() <= 16*LIMIT, 'DRAIN_SIZE')
        except Exception as exc:
            self.failure = exc

    def finish(self, stopping=None):
        self.thread.join(5)
        require(not self.thread.is_alive(), 'DRAIN_EOF')
        if self.failure:
            # A TX-only guest can leave host input unread at HMP quit.
            # Only accept reset after the last running observation and quit.
            if stopping is None or self.reset_ns is None or self.reset_ns < stopping:
                raise self.failure
            save(self.path.with_suffix('.close.json'),dict(quit_ns=stopping,reset_ns=self.reset_ns))


class Terminal:
    def __init__(self, folder, runtime, role):
        self.d, self.r, self.role = folder, runtime, role
        self.first = str(runtime/'first.sock')
        self.second = str(runtime/'second.sock')
        self.raw = folder/('bridge/rx.bin' if role=='human' else 'first.bin')
        self.children = {}
        self.server = self.port = self.master = None
        self.drains = []
        self.codes = {}
        self.stopping = None

    def spawn(self, name, argv, **opts):
        save(self.d/(name+'-argv.json'), argv)
        with (self.d/(name+'.log')).open('xb') as log:
            p = subprocess.Popen(argv, stdout=opts.pop('stdout', log),
                                 stderr=subprocess.STDOUT, **opts)
        self.children[name] = p
        return p

    def until(self, name, text, timeout=60):
        path = self.d/(name+'.log')
        def seen():
            if text in file_bytes(path).splitlines():
                return True
            require(self.children[name].poll() is None, str(file_bytes(path)[-300:]))
            return False
        wait_for(seen, name+' '+repr(text), timeout)

    def start(self):
        if self.role == 'human':
            self.spawn('bridge', CLI+['bridge', '--listen', self.first, '--duration', '240',
                                      '--output', str(self.d/'bridge')])
            self.until('bridge', b'LISTEN '+os.fsencode(self.first), 10)
            path = file_bytes(self.d/'bridge.log').splitlines()[0].split()[1].decode()
            require(re.fullmatch('/dev/pts/[0-9]+',path), 'PTY')
            self.master, slave = pty.openpty()
            try:
                self.spawn('picocom', ['picocom','--baud','115200','--flow','n','--noreset',path],
                           stdin=slave, stdout=slave, start_new_session=True)
            finally:
                os.close(slave)
            self.drains.append(Drain(self.master,self.d/'screen.bin'))
            wait_for(lambda: b'Terminal ready' in file_bytes(self.d/'screen.bin'), 'PICOCOM', 5)
            return
        self.server = socket.socket(socket.AF_UNIX)
        self.server.bind(self.first)
        self.server.listen(1)
        self.server.settimeout(10)
        if self.role in ('automatic',*SMP_ROLES):
            save(self.d/'cases.json', automatic_plan(self.role))
            self.controller = self.spawn('client', CLI+['plan',str(self.d/'cases.json'),
                '--output', str(self.d/'session'), '--listen',self.second,'--step'],stdin=subprocess.PIPE)
            self.until('client', b'LISTEN '+os.fsencode(self.second), 10)

    def connected(self):
        if self.server:
            self.port,_ = self.server.accept()
            self.port.setblocking(True)
            self.drains.append(Drain(self.port.fileno(),self.raw))

    def finish(self, name):
        self.codes[name] = self.children[name].wait(timeout=10)
        require(self.codes[name] == 0, name+' exit '+str(self.codes[name]))

    def type_terminal(self, data):
        require(os.write(self.master,data)==len(data), 'PICOCOM_WRITE')

    def close(self):
        try:
            for name,p in reversed(self.children.items()):
                if name not in self.codes:
                    try:
                        self.codes[name] = p.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        p.terminate()
                        self.codes[name] = p.wait(timeout=5)
            for drain in self.drains:
                drain.finish(self.stopping)
        finally:
            if self.master is not None:
                os.close(self.master)
            if self.port:
                self.port.close()
            if self.server:
                self.server.close()
                Path(self.first).unlink(missing_ok=True)
            save(self.d/'exits.json',self.codes)


class Boot:
    def __init__(self, role, candidates, runtime, folder, integration=False):
        self.role, self.d, self.r = role, folder, runtime
        self.integration = integration
        self.d.mkdir(parents=True)
        if integration:
            from validation_resources import before_step
            before_step(self.d,'native')
        self.r.mkdir(parents=True)
        self.terminal = t = Terminal(folder, runtime, role)
        self.qmp = None
        self.events = []
        smp, accel, _ = ROLES[role]
        self.boot_id = str(uuid.uuid4())
        elf = candidates/image_role(role)/'kernel.elf'
        image = runtime/'working.img'
        shutil.copyfile(candidates/image_role(role)/'hobbyos.img', image)
        self.mapping = inspect_elf(F,elf,role)
        self.env = dict(QEMU_RUNTIME=str(runtime), QEMU_VM_ID=self.boot_id,
                        HOBBYOS_IMAGE=str(image), HOBBYOS_KERNEL=str(elf),
                        QEMU_SERIAL_SOCKET=t.first, MACHINE='q35', ACCEL=accel, SMP=str(smp), MEM='2G',
                        OVMF_FD='/usr/share/ovmf/OVMF.fd')
        if role in ('automatic',*SMP_ROLES):
            self.env['QEMU_SERIAL_SECOND_SOCKET'] = t.second
        self.identity = dict(role=role, uuid=self.boot_id, env=self.env, image=sha(image),
                             kernel=sha(elf), symbols=self.mapping, firmware=sha(Path(self.env['OVMF_FD'])),
                             source_id=subprocess.check_output([sys.executable,'-B',
                                         'scripts/serial-build-id.py'],text=True).strip())
        if integration:
            paths=[Path('makefile')]
            for root in ('kernel','bootloader','shared'):
                paths.extend(p for p in Path(root).rglob('*') if p.suffix in ('.c','.h','.S','.ld'))
            save(self.d/'source.json',dict(campaign='c16-integration-v1',
                files={str(p):sha(p) for p in sorted(paths)},collector_sha256=sha(Path(__file__))))

    def log(self, kind, **fields):
        self.events.append(dict(ns=time.monotonic_ns(),kind=kind,**fields))
        save(self.d/'events.json',self.events)

    def agent(self, action):
        env = {k:os.environ[k] for k in ('PATH','HOME','LANG','LC_ALL','TMPDIR') if k in os.environ}
        with (self.d/(action+'.log')).open('xb') as out:
            subprocess.run(['bash','scripts/qemu-agent.sh',action],env={**env,**self.env},
                           stdout=out, stderr=subprocess.STDOUT, check=True, timeout=10 if action=='stop' else 30)

    def observe(self, label, count, edit=''):
        at, width = self.mapping['at'], self.mapping['width']
        expected = dict(count=count, length=len(edit), cursor=len(edit), text=edit, active=1)
        end = time.monotonic()+5
        while True:
            raw, detail = F.qmp_physical_read(self.qmp, at, width, end)
            state = shell_state(self.mapping, raw)
            require(state['count'] <= count, 'EXTRA_DISPATCH '+repr(state))
            if state == expected:
                self.log('observe', label=label, state=state, qmp=detail['request_id'],
                         uart_bytes=self.terminal.raw.stat().st_size)
                print(self.role,label,state,flush=True)
                return
            if time.monotonic() >= end:
                raise RuntimeError(('STATE',label,expected,state))
            time.sleep(.05)

    def keyboard(self, text, enter):
        self.log('keyboard',text=text,enter=enter,uart_bytes=self.terminal.raw.stat().st_size)
        cmd = [sys.executable,'-B','scripts/qemu_hmp.py','--socket',str(self.r/'hmp.sock'),
               'text',text,'--profile','stress'] + (['--enter'] if enter else [])
        with (self.d/'keyboard.log').open('ab') as out:
            out.write((repr(cmd)+'\n').encode())
            out.flush()
            subprocess.run(cmd,check=True,timeout=10,stdout=out,stderr=subprocess.STDOUT)

    def local(self, text, count):
        start = self.terminal.raw.stat().st_size
        self.keyboard(text, True)
        wait_for(lambda: LOCAL in file_bytes(self.terminal.raw)[start:], 'LOCAL_MEM')
        self.observe('local', count)

    def human(self):
        t = self.terminal
        wait_for(lambda:human_prompt(self.d/'screen.bin', t.raw, 0, 0) and
                 b'[BOOT][RUNTIME_READY] PASS' in file_bytes(t.raw),'HUMAN_BOOT',180)
        hello = boot_hello(file_bytes(t.raw))
        self.check_startup(file_bytes(t.raw))
        require(hello['port']=='03f8' and hello['build']==self.identity['source_id'], 'COM1')
        self.observe('ready',0)
        count = 0
        for index,(line,marker) in enumerate(HUMAN,1):
            start = t.raw.stat().st_size
            screen = (self.d/'screen.bin').stat().st_size
            self.log('human',index=index,uart_bytes=start,screen_bytes=screen,tx=line.hex())
            t.type_terminal(line)
            wait_for(lambda:human_prompt(self.d/'screen.bin', t.raw, screen, start), 'PROMPT')
            reply = file_bytes(t.raw)[start:]
            require(marker in reply, str(reply[-350:]))
            if index != 6:
                count += 1
                require(f'[SERIAL] status=0 lost=0 completed={count}'.encode() in reply,
                        'BAD_HUMAN_STATUS')
            self.observe('human-'+str(index), count)
        self.local('mem', count+1)
        t.type_terminal(b'\x01\x18')
        t.finish('picocom')

    def negative(self):
        t = self.terminal
        data = negative_data(self.role, secrets.token_hex(16))
        self.observe('ready',0)
        with (self.d/'tx.bin').open('xb') as out:
            def sent(buf):
                out.write(buf)
                self.log('first-tx',data=buf.hex())
            send(t.port.fileno(), data, time.monotonic()+60, sent)
        time.sleep(1)
        self.observe('no-dispatch',0)
        require(LOCAL not in file_bytes(t.raw), 'UART_LEAK')

    def check_startup(self, raw):
        # These new builds explicitly release the reader after the last
        # boot log. Keep replay of earlier builds independent of that order.
        port = ROLES[self.role][2].encode()
        route = re.findall(rb'\[SERIAL\]\[ROUTE\] requested=([0-9a-f]{4}) selected=([0-9a-f]{4})\r\n', raw)
        require(len(route)==1 and route[0][0] in (b'0000',port) and route[0][1]==port,
                'UART_SELECTION')
        markers = (b'[BOOT][TEST_READY] PASS', b'[KERNEL] Entering Main Loop.',
                   b'[SERIAL] ready io='+port, b'@H2 B ', b'hobby> ')
        require(all(raw.count(m)==1 for m in markers) and
                all(raw.index(a)<raw.index(b) for a,b in zip(markers,markers[1:])),
                'UART_BOOT_ORDER')

    def automatic(self):
        t = self.terminal
        t.until('client',b'WAIT 1',180)
        self.check_startup(file_bytes(self.d/'session/boot.bin'))
        hello = read(self.d/'session/000/result.json')['response']
        require(hello['port']=='02f8' and hello['build']==self.identity['source_id'], 'COM2')
        if self.role=='automatic':
            self.negative()
        else:
            self.observe('ready',0)
        count = 0
        cases = automatic_plan(self.role)
        for index,case in enumerate(cases,1):
            if index == 10:
                self.keyboard('m', False)
                self.observe('partial',count,'m')
            self.log('step',index=index)
            t.controller.stdin.write(b'\n')
            t.controller.stdin.flush()
            if index < len(cases):
                t.until('client',f'WAIT {index+1}'.encode(),
                        900 if case['command']=='cpu topology' else 60)
            else:
                t.codes['client'] = t.controller.wait(timeout=60)
                require(t.codes['client']==0, 'CLIENT_EXIT')
            count += int('reject' not in case)
            self.observe('case-'+str(index),count,'m' if index==10 else '')
            if index == 10:
                count += 1
                self.local('em',count)

    def run(self):
        self.terminal.start()
        self.log('start')
        self.agent('start')
        self.terminal.connected()
        pid = int((self.r/'qemu.pid').read_text())
        proc = Path('/proc')/str(pid)
        cmdline = (proc/'cmdline').read_bytes()
        (self.d/'cmdline.bin').write_bytes(cmdline)
        self.identity.update(pid=pid, start_ticks=int((proc/'stat').read_text().rsplit(')',1)[1].split()[19]),
                             binary=sha(proc/'exe'), argv=os.fsdecode(cmdline).split('\0')[:-1])
        save(self.d/'identity.json',self.identity)
        deadline = time.monotonic()+10
        self.qmp = F.QmpInputClient(self.r/'qmp.sock',self.d/'qmp.jsonl',deadline)
        _, response = self.qmp.command('query-uuid', {}, deadline)
        require(response['return']['UUID'].lower()==self.boot_id, 'VM_UUID')
        if self.role=='human':
            self.human()
        else:
            wait_for(lambda:b'[BOOT][RUNTIME_READY] PASS' in file_bytes(self.terminal.raw),'RUNTIME_READY',180)
            if self.role=='production':
                self.negative()
                self.local('mem',1)
            else:
                self.automatic()
        _, response = self.qmp.command('query-status', {}, time.monotonic()+5)
        require(response['return']['running'], 'VM_HALTED')
        self.log('running')

    def close(self):
        try:
            if self.qmp:
                self.qmp.close()
            if (self.r/'qemu.pid').exists():
                if self.role=='production' and self.events[-1]['kind']=='running':
                    self.terminal.stopping = time.monotonic_ns()
                self.agent('stop')
                self.log('stop')
        finally:
            for name in ('launch.env','qemu-debugcon.log','qemu-trace.log'):
                if (self.r/name).exists():
                    shutil.copyfile(self.r/name,self.d/name)
            self.terminal.close()
            if self.integration:
                require(not (self.r/'qemu.pid').exists() and
                        not any(p.is_socket() for p in self.r.iterdir()),'INTEGRATION_RUNTIME_CLEANUP')
                image=self.r/'working.img';post_hash=sha(image)
                with zipfile.ZipFile(self.d/'postrun-image.zip','x',compression=zipfile.ZIP_DEFLATED) as archive:
                    archive.write(image,'guest.img')
                with zipfile.ZipFile(self.d/'postrun-image.zip') as archive:
                    require(archive.testzip() is None,'INTEGRATION_DISK_CRC')
                    with archive.open('guest.img') as stream:
                        require(hashlib.file_digest(stream,'sha256').hexdigest()==post_hash,'INTEGRATION_DISK_BYTES')
                save(self.d/'postrun-image.json',dict(sha256=post_hash,bytes=image.stat().st_size,
                    unchanged_from_launch=post_hash==self.identity['image'],status='LOSSLESS_RETAINED'))
                shutil.rmtree(self.r)


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output',type=Path,required=True)
    p.add_argument('--candidates',type=Path)
    p.add_argument('--runtime',type=Path)
    p.add_argument('--role',choices=ROLES)
    p.add_argument('--with-wide',action='store_true',help='Also exercise the second 64-bit CPU mask word')
    p.add_argument('--integration',action='store_true',help='C16 admission, source binding and lossless post-run disk retention')
    p.add_argument('--verify',action='store_true')
    a=p.parse_args()
    roles=tuple(ROLES) if a.with_wide else DEFAULT_ROLES
    if a.verify:
        print(verify(F,a.output,a.candidates,roles))
        return
    require(a.runtime and a.candidates, 'MISSING_ARGUMENTS')
    for role in ([a.role] if a.role else roles):
        boot=Boot(role,a.candidates.resolve(),a.runtime.resolve()/role,a.output/role,a.integration)
        try:
            boot.run()
        finally:
            boot.close()
        result=verify_role(F,boot.d,a.candidates/image_role(role))
        save(boot.d/'verification.json',result)
        print(result,flush=True)


if __name__=='__main__':
    main()
