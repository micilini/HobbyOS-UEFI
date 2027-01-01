#!/usr/bin/env python3
"""Exercise the laboratory UART with and without the PSF file. Only local q35/KVM sockets are used."""
import argparse
import json
import os
from pathlib import Path
import re
import runpy
import select
import shutil
import socket
import subprocess
import sys
import time
import uuid

HERE = Path(__file__).resolve().parent
BASE = runpy.run_path(str(HERE / 'test-diagnostic-paths.py'))
import serial_session as h2

BOOT, POWER, KEYS = (BASE[name] for name in ('BOOT', 'POWER', 'KEYS'))
sha, save, check, read_json = (BASE[name] for name in ('sha', 'save', 'check', 'read_json'))
decode = POWER['decode']
NS = 1_000_000_000
FONT = '::/EFI/fonts/zap-light16.psf'
ROLES = ('font', 'no-font')
SCRIPTS = (*BASE['SCRIPTS'], 'test-diagnostic-serial.py', 'serial_session.py', 'serial_topology.py')
# Only this development pair had the earlier lab label before reader release.
PRIOR = ('8a45875329b63965d40bd850475313791acedd6c6c38492a2975dc24136e069d',
         'b15952b4e330553ba13854ebb5b4d0dc149735b8c768475f0a8008e141efcce4')
WORDS = ('diag', 'mem', 'cpu', 'pci', 'diag extra')
PLAN = [dict(command='@2?'), *[dict(command=s) for s in WORDS[:-1]],
        dict(command='diag extra', reject='POLICY'), dict(command='diag'), dict(command='@2#')]
STATS = [dict(command='@2?'), dict(command='@2#')]


def batch(fd, root, plan, boot=None):
    """Use the regular lab controller's transaction boundaries, command CRCs and replay."""
    root.mkdir()
    save(root / 'plan.json', plan)
    if boot:
        (root / 'boot.bin').write_bytes(boot)
    results = []
    session = completed = None
    for index, case in enumerate(plan):
        result = h2.operation(fd, root / f'{index:03}', case, session, 60, completed)
        results.append(result)
        check(result['status'] == 'PASS', f"H2 {case['command']} {result['reason']}")
        if not index:
            session = result['response']
            if boot:
                check(h2.boot_hello(boot) == session, 'different boot')
                completed = 0
        elif result['reason'] == 'END':
            completed = result['response']['completed']
            session = dict(session, next=session['next'] + 1)
    save(root / 'summary.json', dict(status='PASS', reason=None, version=h2.VERSION, results=results,
                                     boot=bool(boot), stepped=False, transport='unix', port='uart'))


def receive(fd, incoming, ready, deadline):
    """Read through the last required row and a quiet interval, even for a one-byte read."""
    settled = None
    while True:
        left = h2.remaining(deadline)
        if settled is not None:
            if time.monotonic() >= settled:
                return
            left = min(left, settled - time.monotonic())
        if not select.select([fd], [], [], max(left, 0))[0]:
            continue
        data = os.read(fd, 8192)
        check(data, 'UART closed')
        incoming(data)
        if b'\n' in data or data.endswith(b' '):
            settled = time.monotonic() + h2.QUIET if ready() else None
        elif settled:
            settled = time.monotonic() + h2.QUIET


def startup(fd, path):
    data = bytearray()

    def incoming(chunk):
        check(len(data) + len(chunk) <= h2.LIMIT, 'boot limit')
        data.extend(chunk)

    def ready():
        check(b'[PANIC][DUMP_END]' not in data and data.count(b'[KERNEL] ENTRY OK') <= 1,
              'panic or second boot before UART release')
        return (b'[KERNEL] Entering Main Loop.' in data and b'[DIAG][END]' in data and b'hobby> ' in data
                and data.count(b'[REAPER] FREE id=') >= 2 and data.count(b'[STACK_GUARD][RETIRE]') >= 2)

    try:
        receive(fd, incoming, ready, time.monotonic() + 90)
    finally:
        path.write_bytes(data)
    return bytes(data)


def human(fd, root, word):
    """Preserve the editor echo observed while sending the command, before CR."""
    root.mkdir()
    start = time.monotonic_ns()
    deadline = start / NS + 60
    data = {'tx': bytearray(), 'rx': bytearray()}
    events = []

    def append(kind, chunk):
        buf = data[kind]
        check(len(buf) + len(chunk) <= h2.LIMIT and len(events) < h2.MAX_EVENTS, 'human capture limit')
        events.append([time.monotonic_ns(), kind, len(buf), len(chunk)])
        buf.extend(chunk)

    def incoming(chunk):
        append('rx', chunk)

    try:
        h2.send(fd, word.encode() + b'\r', deadline, lambda chunk: append('tx', chunk), incoming=incoming)
        receive(fd, incoming, lambda: data['rx'].endswith(b'hobby> '), deadline)
    finally:
        for name in data:
            (root / (name + '.bin')).write_bytes(data[name])
        save(root / 'events.json', dict(start=start, end=time.monotonic_ns(), events=events))


def human_read(root, word):
    data = {name: (root / (name + '.bin')).read_bytes() for name in ('rx', 'tx')}
    tx, rx = data['tx'], data['rx']
    check(tx == word.encode() + b'\r' and len(rx) <= h2.LIMIT, 'wrong typed request')
    trace = read_json(root / 'events.json')
    cursor = dict(tx=0, rx=0)
    last = trace['start']
    check(0 < trace['end'] - last <= 60 * NS and len(trace['events']) <= h2.MAX_EVENTS, 'text deadline')
    for at, kind, offset, size in trace['events']:
        check(last <= at <= trace['end'] and kind in cursor and cursor[kind] == offset and
              0 < size <= len(data[kind]) - offset, 'text trace boundary')
        last = at
        cursor[kind] += size
        if kind == 'tx':
            check(size == 1, 'text pacing')
        elif cursor['tx'] < len(tx):
            check(tx[:cursor['tx']].startswith(rx[:cursor['rx']]), 'reply before CR')
    check(cursor == dict(tx=len(tx), rx=len(rx)) and trace['end'] - last >= h2.QUIET * NS,
          'incomplete text transaction')
    return tx, rx, trace


def h2_read(root, plan):
    check(read_json(root / 'plan.json') == plan, 'H2 plan')
    results = h2.replay(root)['results']
    for i in range(len(plan)):
        check(read_json(root / f'{i:03}' / 'result.json')['timeout'] == 60, 'unexpected H2 timeout')
    return results


class Lab(BASE['Trial']):
    """Reuse the production observer for PCI, the disk chain, q35 geometry and QMP closure."""
    def __init__(self, folder, role, q, proc=None):
        self.folder, self.role, self.q, self.proc = folder, role, q, proc
        self.path, self.usb, self.remove = 'none', False, False
        self.changes, self.seen = {}, set()
        self.deadline = q.start + 135 * NS if proc else 0
        self.info = read_json(folder / 'launch.json')
        self.disk_size = (folder / 'disk.img').stat().st_size
        self.kernel_size = (folder / 'kernel.elf').stat().st_size
        self.record = dict(disk={}, inventory={})

    def boot(self):
        target = self.folder / 'boot.bin'
        self.raw = startup(self.q.uart.fileno(), target) if self.proc else target.read_bytes()
        hello = h2.boot_hello(self.raw)
        check(hello['port'] == '03f8' and hello['next'] == 1, 'expected UART and initial sequence')
        self.record['hello'] = hello

    def exercise(self):
        if not self.proc:
            return
        fd = self.q.uart.fileno()
        batch(fd, self.folder / 'framed', PLAN, self.raw)
        for i, word in enumerate(WORDS):
            human(fd, self.folder / f'text-{i}', word)
        batch(fd, self.folder / 'final', STATS)

    def inspect_boot(self, raw):
        text = decode(raw)
        check(text.count('[UEFI] WARN: font not found.') == int(self.role == 'no-font'), 'font state')
        check(not re.search(KEYS['FATAL'], text) and '[XHCI]' not in text and '[USB_DRIVER]' not in text,
              'boot error or USB path')
        pos = -1
        for marker in ('[UEFI] kernel.elf loaded.', '[KERNEL] ENTRY OK',
                       '[PHYSICAL][HANDOFF] READY version=2 reservations=checked', BASE['BERT'],
                       '[IRQ][BOOTSTRAP] SERVICES_ACTIVE', '[BOOT][SHELL_READY] PASS',
                       '[BOOT][RUNTIME_READY] PASS cpus=4/4 scheduler=1 dpc=1 shell=1 input=1',
                       '[DIAG][END] status=complete', '[BOOT][TEST_READY] PASS autorun=0 selftests=0',
                       '[SERIAL] ready io=03f8 115200 8N1', '@H2 B ', 'hobby> '):
            check(text.count(marker) == 1 and text.index(marker) > pos, 'boot order ' + marker)
            pos = text.index(marker)
        self.pci_report(text, 'boot')
        caps = re.findall(r'^\[PMM\]\[CAPACITY\] ram_bytes=(\d+) span_bytes=1073741824 bitmap_bytes=65536$',
                          text, re.M)
        check(len(caps) == 1 and 900*1024**2 < int(caps[0]) <= 1024**3, 'RAM geometry')
        self.total = int(caps[0])
        return BASE['diagnostic'](text, 'none', self.total, int(self.role == 'font'),
                                  'lab' if self.info['prior'] else 'pending')

    def content(self, word, raw, output, count):
        text = decode(raw)
        check(not re.search(KEYS['FATAL'], text), 'UART failure')
        if output is None:
            check(text.startswith(word) and '@H' not in text, 'editor echo')
            if word == 'diag extra':
                check(text == word + '\n[SERIAL] refused=POLICY\nhobby> ', 'text rejection')
                return
            check(text.startswith(word + '\n') and
                  text.endswith(f'\n[SERIAL] status=0 lost=0 completed={count}\nhobby> ') and
                  text.count('[SERIAL]') == 1, 'text completion')
            body = text
        else:
            body = decode(output)
            if word == 'diag extra':
                check(not body and '[DIAG]' not in text and '@H2 N ' in text, 'H2 rejection')
                return
            check(body and not re.search(KEYS['FATAL'], body), 'empty or failed decoded output')
        if word == 'diag':
            report = BASE['diagnostic'](text, 'none', self.total, int(self.role == 'font'), 'lab')
            if output is not None:
                # shell_serial_dispatch first emits the Enter newline to the
                # console capture, then cmd_diag emits one row per line.
                check(output == ('\n' + '\n'.join(report) + '\n').encode(),
                      'H2 diagnostic and direct UART differ')
            return report
        check('[DIAG]' not in text and '[DIAG]' not in body, 'unexpected diagnostic')
        if word == 'mem':
            summary = re.findall(r'^\[MEM\]\[SUMMARY\] PASS pmm_total=(\d+) pmm_free=(\d+) pmm_used=(\d+) '
                                 r'heap_total=(\d+) heap_used=(\d+) heap_free=(\d+) .* '
                                 r'pmm_integrity=1 heap_integrity=1$', text, re.M)
            check(len(summary) == 1, 'memory integrity')
            a, b, c, d, e, f = map(int, summary[0])
            check(a == self.total == b+c and d == e+f and min(a,b,c,d,e,f) > 0 and
                  '[PMM]' in body and '[HEAP]' in body and all(f'{n} bytes (' in body
                  for n in (a, b, c, d, e, f)), 'wrong memory census')
        elif word == 'cpu':
            vendors = re.findall(r'^\[CPU\]\[SUMMARY\] PASS vendor=(\S+) .* logical_cpus=4 ', text, re.M)
            check(len(vendors) == 1 and 'CPU / Platform' in body and 'Vendor: ' + vendors[0] in body and
                  re.findall(r'^\[CPU_TOPOLOGY\]\[CPU\] .*? slot=(\d+) apic=(\d+) ', text, re.M) ==
                  [(str(i), str(i)) for i in range(4)], 'wrong CPU population')
        elif word == 'pci':
            self.pci_report(text, 'command')
            if output is not None:
                check('PCI - Boot inventory' in body and re.search(BASE['ENDS']['pci'], body, re.M),
                      'H2 PCI response')
                for bdf, (vendor, device, _) in self.record['functions'].items():
                    check(body.count(f'{bdf}  {vendor:04x}:{device:04x}  ') == 1, 'decoded PCI identity')

    def closed(self):
        check(self.q.seq == len(self.q.calls) and self.q.events == ['RESUME', 'SHUTDOWN'], 'QMP closure')
        reports = [self.inspect_boot(self.raw)]
        root = self.folder
        first = h2_read(root / 'framed', PLAN)
        last = h2_read(root / 'final', STATS)
        check((root / 'framed' / 'boot.bin').read_bytes() == self.raw and
              first[0]['response'] == self.record['hello'] and
              last[0]['response'] == dict(first[0]['response'], next=6) and
              len({row['request_id'] for row in first + last}) == len(first + last), 'session identity')
        rx = bytearray(self.raw)
        sent = 0
        ns = read_json(root / 'process.json')['start_ns']
        epoch = ns
        for mode, plan in (('framed', PLAN), ('text', WORDS), ('final', STATS)):
            for i, case in enumerate(plan):
                if mode == 'text':
                    tx, raw, trace = human_read(root / f'text-{i}', case)
                    start, end = trace['start'], trace['end']
                    report = self.content(case, raw, None, 6 + i)
                else:
                    path = root / mode / f'{i:03}'
                    timing = read_json(path / 'result.json')
                    start, end = timing['start_ns'], timing['end_ns']
                    tx, raw = [(path / s).read_bytes() for s in ('tx.bin', 'rx.bin')]
                    report = None
                    if not case['command'].startswith('@'):
                        report = self.content(case['command'], raw, (path / 'output.bin').read_bytes(), 0)
                check(ns <= start <= end <= epoch + self.q.calls[-1][2], 'transaction ordering')
                ns = end
                rx.extend(raw)
                sent += len(tx)
                if report:
                    reports.append(report)
            if mode != 'text':
                stats = (first if mode == 'framed' else last)[-1]['response']
                check(stats == dict(bytes=sent, errors=0, discarded=0, refused=1 if mode == 'framed' else 2,
                                    completed=5 if mode == 'framed' else 9, lost=0), 'wrong RX census')
        check(rx == (root / 'console.log').read_bytes() and len(reports) == 4 and
              rx.count(b'[DIAG]') == 8 * len(reports) and rx.count(b'[KERNEL] ENTRY OK') == 1 and
              not re.search(KEYS['FATAL'], decode(rx)), 'UART stream differs or restarted')
        return dict(reports=reports, initial=first[-1]['response'], final=stats,
                    refusals=negative_controls(self, root))


def negative_controls(trial, root):
    errors = {}

    def refuse(label, function, *args):
        try:
            function(*args)
        except (ValueError, RuntimeError) as e:
            errors[label] = str(e)
            return
        raise RuntimeError('negative control accepted ' + label)

    refuse('early receiver', trial.inspect_boot, trial.raw.replace(
        b'rx=lab' if trial.info['prior'] else b'rx=pending', b'rx=off'))
    refuse('false BERT', trial.inspect_boot, trial.raw.replace(b'tables=0 region=0', b'tables=1 region=0'))
    data = (root / 'text-0' / 'rx.bin').read_bytes()
    for tag in ('CURRENT', 'PREVIOUS', 'LAST', 'MEM', 'CPU', 'PCI', 'DRIVER', 'END'):
        refuse('missing ' + tag, trial.content, 'diag', data.replace(f'[DIAG][{tag}]'.encode(), b'-'), None, 6)
    refuse('text duplicate', trial.content, 'diag', data + data, None, 6)
    refuse('text policy', trial.content, 'diag extra',
           (root / 'text-4' / 'rx.bin').read_bytes().replace(b'POLICY', b'BUSY'), None, 10)
    for i, token in enumerate((b'rx=lab', b'[PMM]', b'Vendor: ', b'1af4:1004'), 1):
        folder = root / 'framed' / f'{i:03}'
        raw, out = [(folder / f).read_bytes() for f in ('rx.bin', 'output.bin')]
        refuse('H2 ' + WORDS[i-1], trial.content, WORDS[i-1], raw, out.replace(token, b'?'), 0)
    hello = trial.record['hello']
    record = read_json(root / 'framed' / '001' / 'result.json')
    msg = (root / 'framed' / '001' / 'rx.bin').read_bytes()
    refuse('early response', h2.before_terminator,
           h2.Decoder(PLAN[1], hello, record['request_id']), msg)
    refuse('wrong H2 CRC', h2.Decoder(PLAN[1], hello, record['request_id']).feed,
           msg.replace(b'@H2 D ', b'@H2 E ', 1))
    refuse('duplicate H2', h2.Decoder(PLAN[1], hello, record['request_id']).feed, msg + msg)
    return errors


def prepared(folder, image, role, prior):
    folder.mkdir()
    (folder / 'samples').mkdir()
    inputs = BOOT['prepare'](folder, image, 'normal', None)
    disk = folder / 'disk.img'
    inputs['original'] = inputs['disk.img']
    check(((inputs['original'], inputs['kernel.elf']) == PRIOR) == prior, 'wrong RX pilot')
    subprocess.run(['mcopy', '-i', disk, FONT, folder / 'font.psf'], check=True, timeout=10)
    inputs['font.psf'] = sha(folder / 'font.psf')
    if role == 'no-font':
        subprocess.run(['mdel', '-i', disk, FONT], check=True, timeout=10)
        inputs['disk.img'] = sha(disk)
    disk.chmod(0o400)
    return inputs


def launch(folder, image, role, prior, firmware):
    inputs = prepared(folder, image, role, prior)
    code, variables = [firmware / p for p in ('OVMF_CODE_4M.fd', 'OVMF_VARS_4M.fd')]
    inputs.update({p.name: sha(p) for p in (code, variables)})
    shutil.copyfile(variables, folder / 'vars.fd')
    ident = str(uuid.uuid4())
    argv = BASE['command']('no-input', ident, code, laboratory=True)
    save(folder / 'launch.json', dict(command=argv, uuid=ident, inputs=inputs, code=str(code), prior=prior))
    start = time.monotonic_ns()
    with (folder / 'qemu.log').open('xb') as err, (folder / 'qmp.jsonl').open('x') as trace, \
         socket.socket(socket.AF_UNIX) as sock, socket.socket(socket.AF_UNIX) as uart:
        proc = subprocess.Popen(argv, cwd=folder, stdin=subprocess.DEVNULL, stdout=err, stderr=err)
        try:
            while not (folder / 'qmp').exists():
                check(proc.poll() is None, 'launch failed')
                POWER['remaining'](start + 10 * NS)
                time.sleep(.02)
            sock.settimeout(3)
            sock.connect(f'/proc/{proc.pid}/cwd/qmp')
            with sock.makefile('rb') as stream:
                q = POWER['Monitor'](sock, stream, trace, folder, start)
                check('QMP' in q.receive(start + 10 * NS), 'missing greeting')
                uart.settimeout(3)
                uart.connect(f'/proc/{proc.pid}/cwd/uart')
                uart.setblocking(False)
                q.uart = uart
                save(folder / 'observed.json', Lab(folder, role, q, proc).run())
                check(proc.wait(timeout=5) == 0, 'QEMU exit')
                try:
                    while q.receive(time.monotonic_ns() + NS) is not None:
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
            save(folder / 'process.json', dict(exit=proc.returncode, forced=forced, start_ns=start,
                                               elapsed_ns=time.monotonic_ns() - start))
    check(sha(code) == inputs[code.name] and sha(variables) == inputs[variables.name], 'firmware changed')


def verify(folder, role, prior):
    process = read_json(folder / 'process.json')
    check(not process['forced'] and process['exit'] == 0 and not (folder / 'qemu.log').read_bytes(),
          'unclean exit')
    info = read_json(folder / 'launch.json')
    inputs = info['inputs']
    check(info['prior'] == prior == ((inputs['original'], inputs['kernel.elf']) == PRIOR) and
          info['command'] == BASE['command']('no-input', info['uuid'], info['code'], laboratory=True) and
          all(sha(folder / k) == inputs[k] for k in ('disk.img', 'kernel.elf', 'BOOTX64.EFI', 'font.psf')),
          'launch mismatch or changed media')
    disk = folder / 'disk.img'
    check((inputs['disk.img'] == inputs['original']) == (role == 'font'), 'wrong disk derivative')
    for path, name in (('::/kernel.elf', 'kernel.elf'), ('::/EFI/BOOT/BOOTX64.EFI', 'BOOTX64.EFI')):
        data = subprocess.check_output(['mtype', '-i', disk, path], timeout=10)
        check(data == (folder / name).read_bytes(), 'changed ' + name)
    files = subprocess.check_output(['mdir', '-b', '-i', disk, '::/EFI/fonts/'], timeout=10)
    check((FONT.lower().encode() in files.lower().splitlines()) == (role == 'font'), 'PSF listing')
    symbols = subprocess.check_output(['nm', '-S', '--defined-only', folder / 'kernel.elf'], timeout=10)
    profile = b'serial_console_is_enabled' if prior else b'serial_console_rx_status'
    check(all(b' T ' + name + b'\n' in symbols for name in
              (b'cmd_diag', b'selftest_run_all', profile, b'serial_console_service', b'cmd_taskdiag')) and
          b'serial_proof_control_' not in symbols and b'serial_workload_control_' not in symbols,
          'unexpected laboratory profile')
    rows = [json.loads(line) for line in (folder / 'qmp.jsonl').read_text().splitlines()]
    check(rows[-1]['ns'] <= process['elapsed_ns'] <= 145 * NS, 'process timing')
    trial = Lab(folder, role, KEYS['Replay'](rows, (folder / 'console.log').stat().st_size))
    observed = trial.run()
    check(read_json(folder / 'observed.json') == observed, 'closed samples differ')
    results = trial.closed()
    hashes = {str(p.relative_to(folder)): sha(p) for p in sorted(folder.rglob('*')) if p.is_file()}
    return dict(role=role, inputs=inputs, observed=observed, results=results, hashes=hashes)


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--image', type=Path)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--firmware', type=Path, default=Path('/usr/share/OVMF'))
    parser.add_argument('--prior', action='store_true', help='only the identified early RX label pilot')
    parser.add_argument('--replay', type=Path)
    args = parser.parse_args()
    os.umask(0o077)
    scripts = {name: sha(HERE / name) for name in SCRIPTS}
    if args.replay:
        if args.image or args.output or args.prior:
            parser.error('use --replay on its own')
        root = args.replay.resolve(strict=True)
        saved = read_json(root / 'receipt.json')
        digest = saved['image']
        prior = digest == PRIOR[0]
        check(not (root / 'refusal.json').exists(), 'refused guest')
    else:
        if not args.image or not args.output or not args.image.is_file():
            parser.error('provide --image and a new --output')
        root = args.output.resolve()
        check(not root.is_relative_to(HERE.parent), 'use a new evidence directory outside the project')
        root.mkdir(parents=True)
        digest = sha(args.image)
        prior = args.prior
        save(root / 'inputs.json', dict(image=digest, scripts=scripts))
    check(read_json(root / 'inputs.json') == dict(image=digest, scripts=scripts), 'input changed')
    results = []
    for role in ROLES:
        try:
            folder = root / role
            if not args.replay:
                launch(folder, args.image, role, prior, args.firmware.resolve(strict=True))
            result = verify(folder, role, prior)
            check(result['inputs']['original'] == digest and (args.replay or sha(args.image) == digest) and
                  all(sha(HERE / name) == scripts[name] for name in scripts), 'changed input')
            results.append(result)
            print(role, 'replayed', flush=True)
        except Exception as exc:
            if not args.replay:
                save(root / 'refusal.json', dict(role=role, status='REFUSED', error=str(exc)))
            print(role, 'REFUSED', exc, file=sys.stderr)
            return 1
    a, b = results
    check(a['observed']['hello']['build'] == b['observed']['hello']['build'] and
          a['observed']['hello']['session'] != b['observed']['hello']['session'] and
          a['inputs']['font.psf'] == b['inputs']['font.psf'], 'wrong guest pair')
    status = 'PRIOR_DIAGNOSTIC_SERIAL' if prior else 'PASS_DIAGNOSTIC_SERIAL'
    receipt = dict(status=status, scripts=scripts, image=digest, roles=results)
    if args.replay:
        check(receipt == saved, 'evidence changed')
    else:
        save(root / 'receipt.json', receipt)
    print('REPLAY' if args.replay else 'COLLECT', status, sha(root / 'receipt.json'))
    return 0


if __name__ == '__main__':
    sys.exit(main())
