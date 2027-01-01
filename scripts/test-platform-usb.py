#!/usr/bin/env python3
"""Verify the real USB keyboard, activation rollback, DMA retention and removal on q35."""
import argparse
import json
from pathlib import Path
import re
import runpy
import struct
import time

HERE = Path(__file__).resolve().parent
boot = runpy.run_path(str(HERE / 'test-platform-boot.py'))
require, sha = boot['require'], boot['sha']
TESTS = ('refuse', 'cycle', 'faults', 'quarantine', 'remove')
STEPS = ('map', 'handoff', 'registers', 'reset', 'restore', 'coherence', 'dma',
         'context_array', 'command_ring', 'event_ring', 'run', 'probe', 'ready', 'msi')
BUFFERS = (0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 4, 4, 17, 17)
SUCCESS = '[SUCCESS] XHCI Init Done.'
LATE = '[USB_TEST] late_irq=rejected stale_work=rejected'
DONE = '[USB_TEST] complete'


def read_regs(folder, monitor, label):
    """Read the known q35 xHCI function directly through QEMU, even after guest unmap."""
    def read(name, address, size):
        path = folder / (label + '-' + name + '.bin')
        require(not path.exists(), 'repeated hardware readback')
        monitor.sendall(f'pmemsave {address:#x} {size} {path.name}\n'.encode())
        limit = time.monotonic() + 4
        while time.monotonic() < limit:
            if path.exists() and path.stat().st_size == size:
                return path.read_bytes()
            time.sleep(.02)
        raise TimeoutError(str(path))

    pci = read('ecam', 0xe0010000, 64)
    identity, command = struct.unpack_from('<IH', pci)
    require(identity == 0x000d1b36 and pci[9:12] == bytes((0x30, 3, 12)), 'wrong PCI function')
    bar, = struct.unpack_from('<Q', pci, 16)
    require(bar == 0x7000000004, 'unexpected register aperture')
    regs = read('controller', bar & ~15, 96)
    require(regs[0] == 64, 'invalid register layout')
    cmd, status = struct.unpack_from('<II', regs, regs[0])
    running = label != 'remove'
    require(command & 0x402 == 0x402 and bool(command & 4) == running,
            label + ': INTx disable, memory decoding or bus master')
    require(cmd & 5 == (5 if running else 0) and bool(status & 1) != running,
            label + ': inconsistent run/interrupt/halt bits')
    return dict(label=label, command=command, usbcmd=cmd, usbsts=status)


def exercise(folder, monitor, command, wait, text):
    def expect(pattern, number):
        wait('(?s)' + (pattern + '.*?') * number)

    reads = [read_regs(folder, monitor, 'initial')]
    for i, test in enumerate(TESTS, 1):
        command('usbdiag ' + test)
        expect(r'^\[USB_TEST\] (?:complete|failed)$', i)
        require(text().count(DONE) == i, test + ': driver refused the test')
        reads.append(read_regs(folder, monitor, test))
        if test == 'remove':
            break
        command('pci')
        expect(r'^\[PCI\]\[END\] source=command status=COMPLETE [^\n]*\n\[USB_INSTANCE\] hc=0 owner=131074 vector=64 port=5 slot=1 dci=3 reports=[1-9]\d*\n\[USB_DRIVER\] [^\n]*\n', i)
        if test == 'quarantine':
            command('mem')
            expect(r'^\[MEM\]\[SUMMARY\] PASS [^\n]*pmm_integrity=1 heap_integrity=1$', 2)
            command('cpu')
            expect(r'^\[CPU_TOPOLOGY\]\[CPU\] [^\n]* slot=3 [^\n]*llc_index=\d+$', 2)
    (folder / 'hardware.json').write_text(json.dumps(reads, indent=2) + '\n')


def expected():
    """Independent oracle for this fixture. Every failed start must unwind in place."""
    out = []
    def row(generation, state, step='none', failed=0, count=0, known=1, quarantine=False):
        stopped = int(state in ('stopped', 'removed'))
        quiet = int(stopped or quarantine)
        error = int(step != 'none')
        failure = 'driver' if error else 'quarantine' if failed else 'none'
        out.append(dict(generation=generation, state=state, failure=failure,
                        step=step, error=error, failed_generation=failed,
                        masked=quiet, drained=quiet, halted=stopped, master_off=stopped,
                        released=stopped, quarantined=int(quarantine), dma_known=known,
                        buffers=count, bytes=4096*count, persistent=count,
                        inflight=0, uncertain=0, users=0))
    def ready(g, step, failed, late=False):
        out.append(SUCCESS)
        row(g, 'ready', step, failed, 17)
        if late:
            out.append(LATE)
        out.append(DONE)
        out.append('pci')
        row(g, 'ready', step, failed, 17)

    out.append(SUCCESS)
    row(1, 'ready', count=17)
    row(1, 'stopped')
    row(2, 'failed', 'run', 2, 4)
    row(2, 'stopped', 'run', 2)
    ready(3, 'run', 2, True)
    row(3, 'stopped', 'run', 2)
    ready(4, 'run', 2, True)
    row(4, 'stopped', 'run', 2)
    for g, (step, count) in enumerate(zip(STEPS, BUFFERS, strict=True), 5):
        known = int(g >= 12)
        row(g, 'failed', step, g, count, known)
        row(g, 'stopped', step, g, 0, known)
    ready(19, 'msi', 18)
    row(19, 'failed', failed=19, count=17, quarantine=True)
    row(19, 'stopped', failed=19)
    ready(20, 'none', 19)
    for state in ('stopped', 'stopped', 'removed', 'removed'):
        row(20, state, failed=19)
    out.append(DONE)
    return out


def verify(data):
    require(not re.search(r'PANIC|\[EXCEPTION\]|\bFAIL(?:ED)?\b|ERROR|USB service unavailable', data),
            'unexpected failure during exercise')
    owners = re.findall(r'^\[BOOT\]\[(?:DEVICE|USB_SERVICE)_OWNER\] id=([1-9]\d*) generation=([1-9]\d*)$',
                        data, re.M)
    require(len(owners) == 2 and owners[0] != owners[1] and
            data.count('[IRQ][BOOTSTRAP] SERVICES_ACTIVE') == 1 and
            data.index('[BOOT][DEVICE_OWNER]') < data.index('[IRQ][BOOTSTRAP] SERVICES_ACTIVE') <
            data.index('[BOOT][USB_SERVICE_OWNER]') < data.index(SUCCESS),
            'out-of-order service publication or missing activation worker')
    created = re.findall(r'^\[TASK\]\[CREATE\] id=(\d+) name=usb-activation flags=0x0*A '
                         r'class=NORMAL source=kthread$', data, re.M)
    require(created == [owners[1][0]] and data.index('name=usb-activation') <
            data.index('[BOOT][USB_SERVICE_OWNER]'), 'activation task identity or publication')
    require(data.count('[PCI] IRQ sources disabled. Using timer polling.') == 1 and
            '[USB_DRIVER_RETRY]' not in data, 'unexpected interrupt route or boot retry')
    require(data.rindex('[MEM][SUMMARY] PASS') > data.index('generation=20 state=ready') and
            data.rindex('[CPU][SUMMARY] PASS') > data.rindex('[MEM][SUMMARY] PASS') and
            data.rindex('[CPU][SUMMARY] PASS') < data.index('generation=20 state=stopped'),
            'commands did not execute between recovery and removal')
    require(data.count('[MEM][SUMMARY] PASS') == data.count('[CPU][SUMMARY] PASS') == 2,
            'missing post-recovery command')
    require(re.findall(r'^\[CPU_TOPOLOGY\]\[CPU\] .*? slot=(\d+) ', data, re.M)
            == ['0', '1', '2', '3'] * 2, 'CPU output after recovery')
    instance = re.findall(r'^\[PCI_INSTANCE\] source=boot bdf=0000:00:02\.0 id=(\d+) '
                          r'generation=(\d+) state=ready reason=none owner=\1 .*claimed=1 driver=xhci '
                          r'.*mmio=0x7000000000 bytes=0x4000 vector=64 ', data, re.M)
    require(len(instance) == 1 and all(int(x) for x in instance[0]), 'missing boot reservation')
    entries = []
    for line in data.splitlines():
        if line.startswith('[USB_DRIVER] '):
            pairs = [item.split('=', 1) for item in line.split()[1:]]
            fields = dict(pairs)
            require(len(fields) == len(pairs), 'duplicate key')
            require((fields.pop('owner'), fields.pop('reservation')) == instance[0],
                    'USB owner changed')
            for name in ('irq', 'work'):
                value = int(fields.pop(name))
                require(0 <= value <= 32767 and (fields['state'] == 'ready' or not value),
                        'callback active after shutdown')
            entries.append({k: int(v) if v.isdecimal() else v for k, v in fields.items()})
        elif line.startswith('[USB_TEST]') or SUCCESS in line:
            entries.append(line)
        elif line.startswith('[PCI][END] source=command '):
            entries.append('pci')
    want = expected()
    require(len(entries) == len(want), f'got {len(entries)} events instead of {len(want)}')
    for idx, (actual, required) in enumerate(zip(entries, want, strict=True)):
        require(actual == required, f'event {idx} {actual} != {required}')
    require(not re.search(r'\[USB_DRIVER\][^\n]*\ufffd', data), 'non-ASCII driver record')
    require(data.count('[USB_DRIVER]') == 48 and data.count(SUCCESS) == 5, 'extra or partial record')
    return dict(owner=instance[0][0], reservation=instance[0][1], events=len(entries),
                activations=20, refused_starts=15, quarantined_bytes=69632, removals=2)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, required=True, help='SELFTEST=1, SELFTEST_AUTORUN=0')
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--firmware', type=Path, default=Path('/usr/share/OVMF'))
    parser.add_argument('--accel', default='kvm', choices=['kvm', 'tcg'])
    parser.add_argument('--timeout', type=int, default=135)
    args = parser.parse_args()
    args.output.mkdir(parents=True)
    args.legacy_loader = None
    scripts = [Path(__file__), HERE / 'test-platform-boot.py', HERE / 'boot_protocol.py']
    hashes = {p.name: sha(p) for p in scripts}
    digest = sha(args.image)
    row = boot['run'](args, 'usb-only', exercise=exercise, usb_only=True)
    folder = args.output / 'usb-only'
    raw = (folder / 'console.log').read_text('ascii')
    row['driver'] = verify(raw)
    row['hardware'] = json.loads((folder / 'hardware.json').read_text())
    row['readback'] = {p.name: sha(p) for p in folder.glob('*.bin')}
    require(sha(args.image) == digest == row['inputs']['disk.img'] and
            all(hashes[p.name] == sha(p) for p in scripts), 'inputs changed during test')
    require(re.fullmatch(r'(?:qemu-system-x86_64: terminating on signal 15 from pid \d+ \(python3\)\n)?',
                         (folder / 'qemu.log').read_text()), 'QEMU diagnostics')
    receipt = dict(status='PASS_PLATFORM_USB', scripts=hashes, row=row, image_sha256=digest)
    (args.output / 'receipt.json').write_text(json.dumps(receipt, indent=2) + '\n')
    print(receipt['status'], row['driver'])


if __name__ == '__main__':
    main()
