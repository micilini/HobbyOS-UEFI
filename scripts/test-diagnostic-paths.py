#!/usr/bin/env python3
"""Exercise diagnostics with independently removable SCSI media and optional xHCI on q35/KVM."""
import argparse
from contextlib import contextmanager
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
KEYS = runpy.run_path(str(HERE / 'test-keyboard-paths.py'))
USB = runpy.run_path(str(HERE / 'test-xhci-isolation.py'))
BOOT, POWER = KEYS['BOOT'], KEYS['POWER']
sha, save, check, read_json = (KEYS[name] for name in ('sha', 'save', 'check', 'read_json'))
NS = 1_000_000_000
# Role -> (input path, remove boot medium after loading).
ROLES = {'control': ('usb', False), 'no-disk': ('usb', True), 'no-xhci': ('ps2', False),
         'combined': ('ps2', True), 'no-input': ('none', False)}
OLD = {
    'production': ('1b8a77e587f964bd21d3129ff8a9c1b4cad1b34454888c278e1fa57dd8d28651',
                   'ff0e2731b5cd89a4b00aeed8d2e932bbb80d53289d60ea52ac3f09f425de1f75'),
    'laboratory': ('a043017d95a95989c84828c780580d2682b98d39cca176497e1d5e77d488f2ab',
                   '41a4d7c1e3c9b3e590e34ceb49497d11501a1808bd7a4e8ae2b496ec35fd15db'),
}
SCRIPTS = ('test-diagnostic-paths.py', 'test-keyboard-paths.py', 'test-xhci-isolation.py',
           'test-platform-power.py', 'test-platform-boot.py', 'boot_protocol.py')
DISK = 'systemdisk'
DELETED = dict(device=DISK, path='/machine/peripheral/' + DISK)
BERT = ('[BOOT][BERT] status=absent reason=none tables=0 region=0 copied=0 '
        'block=0 severity=0 entries=0 data=0 raw=0')
ENDS = {'mem': POWER['MEM'], 'cpu': KEYS['CPU'],
        'pci': r'^\[PCI\]\[END\] source=command status=COMPLETE .* xhci_deferred=0$',
        'diag': r'^\[DIAG\]\[END\] status=complete$'}


def command(role, ident, code, laboratory=False):
    path, _ = ROLES[role]
    serial = ['-serial', 'file:console.log']
    if path == 'none':
        channel = ('socket,id=uart,path=uart,server=on,wait=off' if laboratory else
                   'file,id=uart,path=readback.bin,input-path=uart.in,append=off')
        serial = ['-chardev', channel + ',logfile=console.log,logappend=off', '-serial', 'chardev:uart']
    args = ['qemu-system-x86_64', '-machine', 'q35,accel=kvm,i8042=' + ('on' if path == 'ps2' else 'off'),
            '-cpu', 'host', '-smp', '4', '-m', '1024M', '-S', '-uuid', ident, '-net', 'none',
            '-vga', 'none', '-display', 'none', '-monitor', 'none', '-qmp', 'unix:qmp,server=on,wait=off',
            *serial, '-drive', f'if=pflash,format=raw,unit=0,readonly=on,file={code}',
            '-drive', 'if=pflash,format=raw,unit=1,file=vars.fd', '-device', 'VGA,id=video0,addr=1']
    if path == 'usb':
        args += ['-device', 'qemu-xhci,id=hc0,addr=2,p2=1,p3=0',
                 '-device', 'usb-kbd,bus=hc0.0,port=1,id=k0,display=video0,pcap=keyboard.pcap']
    return args + ['-device', 'virtio-scsi-pci,id=bus0,addr=3',
                   '-blockdev', 'driver=file,node-name=source,filename=disk.img,read-only=on',
                   '-blockdev', 'driver=raw,node-name=media,file=source,read-only=on',
                   '-device', 'scsi-hd,bus=bus0.0,id=systemdisk,drive=media,removable=on,'
                              'bootindex=1,serial=HOBBYOS-DIAG']


def block_view(qom, block, nodes, counters, stage, loaded, code, size):
    """device_del and blockdev-del discharge different obligations. Check both."""
    attached = stage in ('cold', 'loaded', 'retained')
    backing = attached or stage == 'unbound'
    objects = {(o['name'], o['type']) for o in qom}
    check(('bus0', 'child<virtio-scsi-pci>') in objects and
          (('systemdisk', 'child<scsi-hd>') in objects) == attached and
          sum(o['name'] == DISK for o in qom) == int(attached), 'disk object mismatch ' + stage)
    disks = [x for x in block if x.get('qdev') == DISK]
    check(len(disks) == int(attached), 'disk frontend mismatch ' + stage)
    expected_files = {code, 'vars.fd'} | ({'disk.img'} if attached else set())
    mounted = [x['inserted'] for x in block if 'inserted' in x]
    check(len(mounted) == len(expected_files) and {r['file'] for r in mounted} == expected_files,
          'unexpected inserted medium ' + stage)
    if attached:
        disk = disks[0]
        media = disk['inserted']
        check(disk['removable'] and not disk['tray_open'] and disk['io-status'] == 'ok' and
              media['ro'] and media['file'] == 'disk.img' and media['node-name'] == 'media' and
              media['image']['virtual-size'] == size, 'writable, open, or mismatched boot disk')
    names = {n['node-name']: n for n in nodes}
    check(len(names) == len(nodes) == 4 + 2 * backing, 'unexpected block nodes')
    for name, driver in [('media', 'raw'), ('source', 'file')]:
        check((name in names) == backing, 'backing node ' + name + ' at ' + stage)
        if backing:
            node = names.pop(name)
            check(node['file'] == 'disk.img' and node['ro'] and node['drv'] == driver and
                  node['image']['virtual-size'] == size, 'wrong backend ' + name)
    check({(node['file'], node['drv']) for node in names.values()} ==
          {(file, drv) for file in (code, 'vars.fd') for drv in ('raw', 'file')},
          'unexpected storage after accounting for firmware')
    stats = [row for row in counters if row.get('node-name') == 'media' or row.get('qdev') == DISK]
    check(len(stats) == int(attached), 'storage statistics ' + stage)
    result = dict(attached=attached, backing=backing, nodes=len(nodes))
    if attached:
        check(stats[0]['parent']['node-name'] == 'source', 'wrong block chain')
        values = stats[0]['stats']
        check(not any(values[k] for k in ('wr_bytes', 'wr_operations', 'failed_wr_operations',
                  'failed_rd_operations', 'unmap_bytes', 'unmap_operations')), 'disk writes or failed I/O')
        count = values['rd_bytes']
        check((count == values['rd_operations'] == 0) if stage == 'cold' else
              (count >= loaded and values['rd_operations'] > 0), 'no observed firmware disk reads')
        result.update(read_bytes=count, read_ops=values['rd_operations'], write_bytes=values['wr_bytes'])
    return result


def diagnostic(text, path, total, video=1, rx='off'):
    rows = [line for line in text.splitlines() if '[DIAG]' in line]
    state = 'limited reason=input-unconfirmed' if path == 'none' else 'normal reason=none'
    if not video:
        state = 'limited reason=text-unavailable'
    usb = int(path == 'usb')
    driver = ('hc=0 owner=131074 generation=1 state=ready available=1 last_failure=none step=none error=0'
              if usb else 'state=unbound')
    check(len(rows) == text.count('[DIAG]') == 8, 'diagnostic cardinality')
    m = re.fullmatch(r'\[DIAG\]\[MEM\] total=(\d+) global_free=(\d+) cached=excluded', rows[3])
    check(m and int(m[1]) == total and 0 < int(m[2]) < total and not int(m[2]) % 4096,
          'diagnostic memory')
    check(rows == [
        f'[DIAG][CURRENT] source=current mode={state} video={video} ps2={int(path == "ps2")} usb={usb} rx={rx}',
        '[DIAG][PREVIOUS] source=firmware status=absent reason=none entries=0',
        '[DIAG][LAST] source=current cause=unknown',
        rows[3],
        '[DIAG][CPU] online=4 failed=0',
        f'[DIAG][PCI] status=COMPLETE functions={6 + usb} omitted=0 errors=0 deferred=0',
        '[DIAG][DRIVER] type=xhci ' + driver,
        '[DIAG][END] status=complete',
    ], 'unexpected diagnostic source, order or state')
    return rows


class Trial(KEYS['Trial']):
    def __init__(self, folder, role, old, monitor, proc=None, changes=None):
        self.path, self.remove = ROLES[role]
        self.usb = self.path == 'usb'
        # Both the pinned prior build and the candidate use the typed keyboard queues.
        super().__init__(folder, 'dual' if self.usb else 'ps2', False, monitor, proc, changes)
        self.baseline = old
        self.info = read_json(folder / 'launch.json')
        self.record = dict(profile=self.record['profile'], disk={}, inventory={}, commands={}, shell={})
        profile = self.record['profile']
        hashes = self.info['inputs']
        check(((hashes['disk.img'], hashes['kernel.elf']) == OLD[profile]) == old, 'wrong baseline')
        self.disk_size = (folder / 'disk.img').stat().st_size
        self.kernel_size = (folder / 'kernel.elf').stat().st_size

    def disk(self, key, stage):
        qom = self.call('qom-list', {'path': '/machine/peripheral'})
        view = block_view(qom, self.call('query-block'), self.call('query-named-block-nodes'),
                          self.call('query-blockstats'), stage, self.kernel_size,
                          self.info['code'], self.disk_size)
        if stage == 'retained':
            check(view == self.record['disk']['loaded'], 'unexpected post-boot media access')
        self.record['disk'][key] = view

    def detach(self):
        check(self.call('device_del', dict(id=DISK)) == {}, 'unplug request')
        if self.proc:
            end = min(self.deadline, time.monotonic_ns() + 5 * NS)
            while not any(e.get('event') == 'DEVICE_DELETED' and e.get('data') == DELETED
                          for e, _ in self.q.events):
                check(self.q.receive(end) is not None, 'missing removal event')
        self.disk('unbound', 'unbound')
        for name in ('media', 'source'):
            check(self.call('blockdev-del', {'node-name': name}) == {}, 'backend deletion')

    def hardware(self, stage):
        check(self.call('qom-get', dict(path='/machine', property='i8042')) is (self.path == 'ps2'),
              'i8042 mismatch')
        tree = self.call('query-pci')
        check(len(tree) == 1 and tree[0]['bus'] == 0, 'unexpected PCI tree')
        devices = tree[0]['devices']
        functions = {}
        for item in devices:
            key = f"0000:00:{item['slot']:02x}.{item['function']}"
            check(item['bus'] == 0 and key not in functions, 'duplicate PCI identity')
            functions[key] = [item['id']['vendor'], item['id']['device'], item['class_info']['class']]
        check(len(functions) == 6 + int(self.usb) and
              functions['0000:00:03.0'] == [0x1af4, 0x1004, 0x100] and
              ('0000:00:02.0' in functions) == self.usb and
              sum(x[2] == 0xc03 for x in functions.values()) == int(self.usb), 'PCI geometry')
        scsi = self.read(stage + '-scsi', 0xe0018000, 64, True)
        check(KEYS['u32'](scsi) == 0x10041af4 and scsi[9:12] == b'\0\0\1', 'SCSI ECAM')
        if self.usb:
            def read(name, address, size):
                return self.read(stage + '-' + name, address, size, True)
            regs = USB['registers'](read, 0, 'live')
            check(functions['0000:00:02.0'] == [0x1b36, 0xd, 0xc03] and
                  len(self.hid[0]) == regs['reports'], 'xHCI transfer count')
            check(self.rings.setdefault(0, regs['keyboard']) == regs['keyboard'], 'keyboard moved')
            self.record.setdefault('usb', {})[stage] = regs
        else:
            check(self.read(stage + '-ecam', 0xe0010000, 64, True) == b'\xff' * 64, 'unexpected xHCI')
        check(self.record.setdefault('functions', functions) == functions, 'changed PCI census')
        self.record['inventory'][stage] = self.q.seq

    def boot(self):
        text = self.wait(POWER['READY'])
        check(len(re.findall(POWER['IMAGE'], text, re.M)) == int(self.production), 'image profile')
        for marker in ('[UEFI] kernel.elf loaded.', '[KERNEL] ENTRY OK',
                       '[PHYSICAL][HANDOFF] READY version=2 reservations=checked',
                       '[IRQ][BOOTSTRAP] SERVICES_ACTIVE', '[BOOT][SHELL_READY] PASS',
                       '[BOOT][RUNTIME_READY] PASS cpus=4/4 scheduler=1 dpc=1 shell=1 input=1',
                       '[BOOT][TEST_READY] PASS autorun=0 selftests=0'):
            check(text.count(marker) == 1, 'boot marker ' + marker)
        check(text.count('[XHCI] Keyboard ready') == text.count('[SUCCESS] XHCI Init Done.') ==
              int(self.usb), 'keyboard presence')
        for owner in ('DEVICE', 'USB_SERVICE'):
            ids = re.findall(r'\[BOOT\]\[' + owner + r'_OWNER\] id=(\d+) generation=\d+', text)
            check(len(ids) == 1, 'boot owner')
            text = self.wait(r'\[REAPER\] FREE id=' + ids[0] + r' generation=\d+ reason=NORMAL stack_bytes=16384')
            if not self.production:
                text = self.wait(r'\[STACK_GUARD\]\[RETIRE\] .* task=' + ids[0] + r' .* status=COMPLETE crc=[0-9a-f]+$')
        self.record['automatic'] = text.count('[DIAG][END]')

    def tx_only(self):
        """Verify delivery to the emulated FIFO and retention until the observer reads it."""
        def observe(port, byte):
            data = self.call('human-monitor-command', {'command-line': f'i /b {port:#x}'})
            check(data == f'portb[0x{port:04x}] = 0x{byte:02x}\r\n', 'UART status or byte mismatch')

        observe(0x3fd, 0x60)
        ports = [p for p in self.call('query-chardev') if p['label'] == 'uart']
        check(len(ports) == 1 and ports[0]['frontend-open'] and
              ports[0]['filename'] == 'file', 'UART not open')
        payload = b'diag\r'
        if self.proc:
            check(os.write(self.q.uart, payload) == len(payload), 'short UART stimulus')
            save(self.folder / 'uart.json', dict(after=self.q.seq, payload=payload.hex(),
                                                 ns=time.monotonic_ns() - self.q.start))
        evidence = read_json(self.folder / 'uart.json')
        n = self.q.seq
        check(evidence['after'] == n and evidence['payload'] == payload.hex(), 'UART stimulus')
        if not self.proc:
            check(self.q.calls[n-1][2] <= evidence['ns'] <= self.q.calls[n][2] - NS//10,
                  'stimulus outside observation window')
            check(self.q.calls[n-1][1] == len(self.text), 'unexpected serial output during stimulus')
        self.pause(.1)
        observe(0x3fd, 0x61)
        self.pause(1.5)
        observe(0x3fd, 0x61)
        for index, byte in enumerate(payload):
            observe(0x3f8, byte)
            observe(0x3fd, 0x61 if index + 1 < len(payload) else 0x60)
        self.record['uart'] = evidence

    def exercise(self):
        if self.path == 'none':
            if not self.baseline:
                self.wait(ENDS['diag'])
            if self.production:
                self.tx_only()
            self.line('empty', '')
        else:
            for word in (['mem', 'cpu', 'pci'] if self.baseline else list(ENDS)):
                start = self.q.seq
                self.type(0, word)
                self.wait(ENDS[word], 1 + (self.record['automatic'] if word == 'diag' else 0))
                self.completed(word)
                self.record['commands'][word] = [start, self.q.seq]
        for name in ('keyboard', 'default', 'modal'):
            self.queue(name, name)
        data = self.variable('stats', 'g_keyboard_stats', 104)
        actual = dict(zip(KEYS['STATS'], struct.unpack('<13Q', data), strict=True))
        expected = dict.fromkeys(KEYS['STATS'], 0)
        if self.usb:
            expected.update(usb_attaches=1, usb_events=len(self.expected), usb_reports=len(self.hid[0]))
        else:
            expected.update(ps2_bytes=self.ps2_bytes, ps2_events=len(self.expected))
        check(actual == expected, f'input counters {actual} != {expected}')
        self.record['stats'] = actual

    def run(self):
        self.call('qmp_capabilities')
        check(self.call('query-uuid')['UUID'] == self.info['uuid'], 'wrong VM')
        self.disk('cold', 'cold')
        self.call('cont')
        self.boot()
        self.disk('loaded', 'loaded')
        self.hardware('loaded')
        if self.remove:
            self.detach()
        phase = 'removed' if self.remove else 'retained'
        self.disk('before', phase)
        self.exercise()
        self.disk('after', phase)
        self.hardware('after')
        check(self.call('query-status')['status'] == 'running', 'inactive VM')
        self.call('quit')
        return self.record

    def pci_report(self, text, source):
        functions = self.record['functions']
        n = len(functions)
        end = (f'[PCI][END] source={source} status=COMPLETE records=1 windows=1 functions={n} '
               'omitted=0 errors=0 xhci_deferred=0')
        check(text.splitlines().count(end) == 1 and
              text.count(f'[PCI][FUNCTION] source={source} ') == n and
              text.count(f'[PCI_INSTANCE] source={source} ') == n, 'PCI census')
        for i, (bdf, (vendor, device, cls)) in enumerate(sorted(functions.items())):
            regs = int(bdf[-4:-2], 16) * 0x8000 + int(bdf[-1]) * 4096 + 0xe0000000
            expect = (f'[PCI][FUNCTION] source={source} index={i} bdf={bdf} '
                      f'vendor=0x{vendor:04x} device=0x{device:04x} class=0x{cls >> 8:02x} '
                      f'subclass=0x{cls & 255:02x} progif=')
            matches = [line for line in text.splitlines() if line.startswith(expect)]
            check(len(matches) == 1 and f' physical={regs:#x} ' in matches[0], 'PCI readback ' + bdf)
            if cls == 0xc03:
                check(f'progif=0x30 physical={regs:#x} xhci=started ' in matches[0], 'xHCI binding')
        # The guest has no virtio-scsi driver. This tests independence from the
        # boot medium, not a driver uninstall or a mounted filesystem removal.
        storage = [s for s in text.splitlines() if s.startswith(
            f'[PCI_INSTANCE] source={source} bdf=0000:00:03.0 ')]
        check(len(storage) == 1 and
              ' state=refused reason=no_driver owner=0 supplier=0 claimed=0 driver=none ' in storage[0],
              'unexpected SCSI driver')

    def closed(self):
        q = self.q
        check(q.seq == len(q.calls) and q.events == ['RESUME'] + ([DISK] if self.remove else []) +
              ['SHUTDOWN'], 'QMP sequence')
        text = POWER['decode'](self.text)
        active = int(self.path != 'none')
        check(not re.search(KEYS['FATAL'], text) and self.text.endswith(b'\n') and
              text.count('[KERNEL] ENTRY OK') == text.count('[KERNEL] Entering Main Loop.') == 1 and
              text.count('[MEM][SUMMARY]') == text.count('[CPU][SUMMARY]') == active and
              text.count('[CPU_TOPOLOGY][CPU]') == 4 * active and
              text.count('[PCI][END]') == active + 1, 'incomplete, failed or duplicate report')
        capacities = re.findall(r'^\[PMM\]\[CAPACITY\] ram_bytes=(\d+) span_bytes=1073741824 bitmap_bytes=65536$',
                                text, re.M)
        check(len(capacities) == 1 and 900 * 1024**2 < int(capacities[0]) <= 1024**3, 'RAM geometry')
        total = int(capacities[0])
        # QMP records the raw byte count at request time. A response must occur
        # after the corresponding Enter make and before the next operation.
        parts = {}
        for word, (start, stop) in self.record['commands'].items():
            enter = start + len(word) * 2
            lo, hi = q.calls[enter][1], q.calls[stop][1]
            parts[word] = POWER['decode'](self.text[lo:hi])
            check(len(re.findall(ENDS[word], parts[word], re.M)) == 1 and
                  q.calls[stop][2] - q.calls[enter][2] <= 14 * NS, 'uncorrelated response ' + word)
        boot = POWER['decode'](self.text[:q.calls[self.record['inventory']['loaded']][1]])
        check(text.count('[BOOT][BERT]') == boot.splitlines().count(BERT) == int(not self.baseline),
              'unexpected firmware record')
        self.pci_report(boot, 'boot')
        if active:
            self.pci_report(parts['pci'], 'command')
            m = re.search(r'^\[MEM\]\[SUMMARY\] PASS pmm_total=(\d+) pmm_free=(\d+) pmm_used=(\d+) '
                          r'heap_total=(\d+) heap_used=(\d+) heap_free=(\d+) ', parts['mem'], re.M)
            check(m and int(m[1]) == total == int(m[2]) + int(m[3]) and
                  int(m[4]) == int(m[5]) + int(m[6]) and min(map(int, m.groups())) > 0, 'memory census')
            check(re.search(r'^\[CPU\]\[SUMMARY\] PASS .* logical_cpus=4 ', parts['cpu'], re.M) and
                  re.findall(r'^\[CPU_TOPOLOGY\]\[CPU\] .*? slot=(\d+) apic=(\d+) ', parts['cpu'], re.M) ==
                  [(str(n), str(n)) for n in range(4)], 'CPU population')
        auto = self.record['automatic']
        check(auto == int(not self.baseline and self.path != 'usb'), 'automatic diagnostic policy')
        rows = diagnostic(boot, 'none', total) if auto else []
        if active and not self.baseline:
            rows.extend(diagnostic(parts['diag'], self.path, total))
        check([s for s in text.splitlines() if '[DIAG]' in s] == rows, 'unsolicited diagnostic output')
        if self.path == 'none':
            check((self.folder / 'readback.bin').read_bytes() == self.text, 'UART TX capture mismatch')
        if self.usb:
            check(text.count('[USB_DRIVER]') == 2 == len(re.findall(
                  r'^\[USB_DRIVER\] owner=131074 reservation=\d+ generation=1 state=ready failure=none '
                  r'step=none error=0 failed_generation=0 .* dma_known=1 buffers=17 bytes=69632 '
                  r'persistent=17 inflight=0 uncertain=0 users=0$', text, re.M)), 'xHCI state')
            packets = KEYS['packets'](self.changes.get('keyboard.pcap', (self.folder / 'keyboard.pcap').read_bytes()))
            check(packets == [(self.rings[0] + i * 16, 1, report) for i, report in enumerate(self.hid[0])],
                  'wrong TRB, slot or HID report')
        else:
            check('[XHCI]' not in text and '[USB_DRIVER]' not in text and
                  not list(self.folder.glob('*.pcap')), 'USB on guest without xHCI')
        return rows


@contextmanager
def uart_input(folder, role):
    # No socket reader competes with the QMP observer. QEMU writes every
    # guest TX byte to both files, while a private pipe carries only host TX.
    if role != 'no-input':
        yield None
        return
    path = folder / 'uart.in'
    os.mkfifo(path, 0o600)
    fd = os.open(path, os.O_RDWR | os.O_NONBLOCK)
    try:
        yield fd
    finally:
        os.close(fd)
        path.unlink()


def launch(folder, role, old, image, firmware):
    folder.mkdir()
    (folder / 'samples').mkdir()
    inputs = BOOT['prepare'](folder, image, role, None)
    (folder / 'disk.img').chmod(0o400)
    check(((inputs['disk.img'], inputs['kernel.elf']) in OLD.values()) == old, 'wrong baseline image')
    data = subprocess.check_output(['nm', '-S', '--defined-only', folder / 'kernel.elf'], timeout=10)
    (folder / 'symbols.txt').write_bytes(data)
    check((b' T cmd_diag\n' not in data) == old, 'wrong diagnostics profile')
    code, variables = [firmware / x for x in ('OVMF_CODE_4M.fd', 'OVMF_VARS_4M.fd')]
    inputs.update({p.name: sha(p) for p in (code, variables)})
    shutil.copyfile(variables, folder / 'vars.fd')
    ident = str(uuid.uuid4())
    argv = command(role, ident, code)
    save(folder / 'launch.json', dict(command=argv, uuid=ident, inputs=inputs, code=str(code)))
    start = time.monotonic_ns()
    with (folder / 'qemu.log').open('xb') as err, (folder / 'qmp.jsonl').open('x') as trace, \
         socket.socket(socket.AF_UNIX) as sock, uart_input(folder, role) as uart:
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
                q.uart = uart
                trial = Trial(folder, role, old, q, proc)
                save(folder / 'observed.json', trial.run())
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
            save(folder / 'process.json', dict(exit=proc.returncode, forced=forced,
                                               elapsed_ns=time.monotonic_ns() - start))
    check(sha(code) == inputs[code.name] and sha(variables) == inputs[variables.name], 'firmware changed')


def replay(folder, role, old, rows, changes=None):
    size = (folder / 'console.log').stat().st_size
    q = KEYS['Replay'](rows, size)
    op = None
    for row in rows:
        msg = json.loads(row['wire'])
        check(row['wire'].endswith('\n') and row['direction'] in ('rx', 'tx'), 'QMP framing')
        if row['direction'] == 'tx':
            op = msg['execute']
        elif msg.get('event') == 'DEVICE_DELETED':
            check(op == 'device_del' and msg['data'] == DELETED, 'uncorrelated unplug')
    t = Trial(folder, role, old, q, changes=changes)
    observed = t.run()
    reports = t.closed()
    return observed, reports


def verify(folder, role, old):
    process = read_json(folder / 'process.json')
    check(not process['forced'] and process['exit'] == 0 and not (folder / 'qemu.log').read_bytes(),
          'unclean exit')
    info = read_json(folder / 'launch.json')
    check(info['command'] == command(role, info['uuid'], info['code']) and
          all(sha(folder / k) == info['inputs'][k] for k in ('disk.img', 'kernel.elf', 'BOOTX64.EFI')),
          'launch mismatch or changed media')
    names = subprocess.check_output(['nm', '-S', '--defined-only', folder / 'kernel.elf'], timeout=10)
    check(names == (folder / 'symbols.txt').read_bytes() and
          (b' T cmd_diag\n' not in names) == old, 'ELF mismatch')
    rows = [json.loads(line) for line in (folder / 'qmp.jsonl').read_text().splitlines()]
    check(rows[-1]['ns'] <= process['elapsed_ns'] <= 145 * NS, 'process timing')
    observed, reports = replay(folder, role, old, rows)
    check(read_json(folder / 'observed.json') == observed, 'closed samples differ')
    refused = controls(folder, role, old, rows, observed)
    hashes = {str(p.relative_to(folder)): sha(p) for p in sorted(folder.rglob('*')) if p.is_file()}
    return dict(role=role, inputs=info['inputs'], observed=observed, reports=reports, refused=refused, hashes=hashes)


def controls(folder, role, old, rows, observed):
    """Change one input at a time. Run the reader without using any saved verdict."""
    rejected = {}
    path, remove = ROLES[role]

    def refuse(label, changes=None, trace=None):
        try:
            replay(folder, role, old, trace or rows, changes)
        except (RuntimeError, ValueError, struct.error) as exc:
            rejected[label] = str(exc)
            return
        raise RuntimeError('accepted negative control ' + label)

    def flip(label, sample, pos=0):
        key = 'samples/' + sample + '.bin'
        changed = bytearray((folder / key).read_bytes())
        changed[pos] ^= 1
        refuse(label, {key: bytes(changed)})

    def wire(label, op, edit, occurrence=1):
        records = rows.copy()
        for i, row in enumerate(records):
            msg = json.loads(row['wire'])
            if msg.get('execute') == op or msg.get('event') == op:
                occurrence -= 1
                if occurrence:
                    continue
                if 'execute' in msg:
                    while True:
                        i += 1
                        reply = json.loads(records[i]['wire'])
                        if reply.get('id') == msg['id']:
                            msg = reply
                            break
                edit(msg)
                records[i] = dict(records[i], wire=json.dumps(msg) + '\n')
                refuse(label, trace=records)
                return
        raise RuntimeError('missing QMP anchor ' + label)

    def disk_stat(msg, key, value):
        next(row for row in msg['return'] if row.get('qdev') == DISK)['stats'][key] = value

    def change(label, needle):
        data = (folder / 'console.log').read_bytes()
        pos = data.rfind(needle)
        check(pos >= 0, 'missing negative anchor ' + label)
        refuse(label, {'console.log': data[:pos] + b'!' + data[pos + 1:]})

    wire('guest shutdown', 'SHUTDOWN', lambda msg: msg['data'].update(guest=True))
    wire('wrong i8042', 'qom-get', lambda msg: msg.update({'return': path != 'ps2'}))
    wire('cold disk already read', 'query-blockstats', lambda m: disk_stat(m, 'rd_bytes', 1))
    wire('disk write', 'query-blockstats', lambda m: disk_stat(m, 'wr_bytes', 1), 2)
    wire('missing disk reads', 'query-blockstats', lambda m: disk_stat(m, 'rd_bytes', 0), 2)
    wire('writable media', 'query-named-block-nodes',
         lambda m: next(r for r in m['return'] if r['node-name'] == 'media').update(ro=False))
    flip('SCSI identity', 'after-scsi')
    flip('wrong ECAM', 'loaded-ecam')
    if remove:
        wire('wrong unplug', 'DEVICE_DELETED', lambda m: m['data'].update(path='/machine/peripheral/bus0'))
        wire('unremoved backing', 'query-named-block-nodes',
             lambda m: m['return'].append(dict(m['return'][0], **{'node-name': 'media'})), 4)
        wire('disk reattached', 'query-block', lambda m: m['return'].append(dict(qdev=DISK)), 5)
    else:
        wire('disk disappeared', 'query-block', lambda m: m.update(
             {'return': [b for b in m['return'] if b.get('qdev') != DISK]}), 4)
    if path == 'none':
        if observed['profile'] == 'production':
            # All initial memory samples use pmemsave. First port read is the
            # empty FIFO, then two full status reads, then data from the FIFO.
            first = next(i for i, row in enumerate(rows) if 'i /b 0x3fd' in row['wire'])
            n = sum('human-monitor-command' in row['wire'] for row in rows[:first])
            wire('UART lost bytes', 'human-monitor-command',
                 lambda m: m.update({'return': 'portb[0x03fd] = 0x60\r\n'}), n + 3)
            wire('wrong UART payload', 'human-monitor-command',
                 lambda m: m.update({'return': 'portb[0x03f8] = 0x00\r\n'}), n + 4)
    else:
        flip('keyboard source', 'keyboard', 2)
        flip('default generation', 'default', 8)
        flip('input drop', 'default-queue', 72)
        change('memory integrity', b'pmm_integrity=1')
        change('missing CPU', b'slot=1 apic=1 acpi=1')
        change('fake PCI census', b'vendor=0x1af4 device=0x1004')
    if path == 'usb':
        refuse('USB capture incomplete', {'keyboard.pcap': (folder / 'keyboard.pcap').read_bytes()[:-1]})
    if not old:
        change('incorrect boot inventory', b'status=absent reason=none tables=')
        for tag in ('CURRENT', 'PREVIOUS', 'LAST', 'MEM', 'CPU', 'PCI', 'DRIVER', 'END'):
            change('wrong ' + tag, f'[DIAG][{tag}]'.encode())
        change('RX exposed', b'rx=off')
        if path != 'usb':
            change('wrong degradation', b'input-unconfirmed')
    return rejected


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--image', type=Path)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--replay', type=Path, help='verify a closed directory without starting QEMU')
    parser.add_argument('--baseline', action='store_true', help='only a pinned prior image')
    parser.add_argument('--firmware', type=Path, default=Path('/usr/share/OVMF'))
    parser.add_argument('--role', choices=ROLES, help='one diagnostic guest only')
    args = parser.parse_args()
    os.umask(0o077)
    scripts = [HERE / name for name in SCRIPTS]
    hashes = {s.name: sha(s) for s in scripts}
    if args.replay:
        if args.image or args.output or args.role or args.baseline:
            parser.error('use --replay DIRECTORY on its own')
        root = args.replay.resolve(strict=True)
        saved = read_json(root / 'receipt.json')
        old = saved['image'] in {pair[0] for pair in OLD.values()}
        roles = [row['role'] for row in saved['roles']]
        status = 'BASELINE_DIAGNOSTIC_PATHS' if old else 'PASS_DIAGNOSTIC_PATHS'
        if len(roles) == 1 and roles[0] in ROLES:
            status += '_SINGLE'
        else:
            check(roles == list(ROLES), 'role set')
        check(saved['scripts'] == hashes and saved['status'] == status and
              not (root / 'refusal.json').exists(), 'replay identity')
        check(read_json(root / 'inputs.json') == dict(image=saved['image'], scripts=hashes), 'inputs')
        for role, row in zip(roles, saved['roles'], strict=True):
            check(verify(root / role, role, old) == row == read_json(root / (role + '.json')) and
                  saved['image'] == row['inputs']['disk.img'], 'changed evidence ' + role)
        print('REPLAY', status, sha(root / 'receipt.json'))
        return 0
    if not args.image or not args.output:
        parser.error('provide --image and a new --output')
    check(args.image.is_file(), 'a regular disk image is required')
    root = args.output.resolve()
    check(not root.is_relative_to(HERE.parent), 'use a new evidence directory outside the project')
    root.mkdir(parents=True)
    digest = sha(args.image)
    save(root / 'inputs.json', dict(image=digest, scripts=hashes))
    results = []
    for role in ([args.role] if args.role else ROLES):
        try:
            folder = root / role
            launch(folder, role, args.baseline, args.image, args.firmware.resolve(strict=True))
            result = verify(folder, role, args.baseline)
            check(result['inputs']['disk.img'] == digest == sha(args.image) and
                  all(sha(s) == hashes[s.name] for s in scripts), 'input changed')
            results.append(result)
            save(root / (role + '.json'), result)
            print(role, 'replayed', flush=True)
        except Exception as exc:
            save(root / 'refusal.json', dict(role=role, status='REFUSED', error=str(exc),
                                           scripts={s.name: sha(s) for s in scripts}))
            print(role, 'REFUSED', exc, file=sys.stderr)
            return 1
    status = 'BASELINE_DIAGNOSTIC_PATHS' if args.baseline else 'PASS_DIAGNOSTIC_PATHS'
    if args.role:
        status += '_SINGLE'
    save(root / 'receipt.json', dict(status=status, scripts=hashes, image=digest, roles=results))
    print(status, sha(root / 'receipt.json'))
    return 0


if __name__ == '__main__':
    sys.exit(main())
