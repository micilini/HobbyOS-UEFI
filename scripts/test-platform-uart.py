#!/usr/bin/env python3
"""Check serial provenance at both ends of a real OVMF handoff, including an absent UART."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import struct
import subprocess
import time

boot = runpy.run_path(str(Path(__file__).with_name('test-platform-boot.py')))
require, sha = boot['require'], boot['sha']


def spcr(address):
    # ACPI 2.0 SDT header, 16550, system I/O, byte-wide GAS, 115200 8N1.
    data = bytearray(80)
    struct.pack_into('<4sIBB6s8sI4sI', data, 0, b'SPCR', len(data), 2, 0,
                     b'HOBBY ', b'UARTTEST', 1, b'TEST', 1)
    struct.pack_into('<BBBBQ', data, 40, 1, 8, 0, 1, address)
    data[52:54] = bytes([1, 4])
    data[58:61] = bytes([7, 0, 1])
    data[64:68] = b'\xff' * 4
    data[9] = -sum(data) & 255
    return data


def options(folder, role, inputs, pci_base=None):
    args = ['-serial', 'none']
    if role == 'no-uart':
        return args
    if role in ('pci', 'pci-spcr', 'dual'):
        device = 'pci-serial,id=alt,bus=pcie.0,addr=0x6,chardev=uart'
    else:
        base = {'legacy': 0x3f8, 'config': 0x40c0, 'spcr': 0x4100, 'wide': 0x3f8}[role]
        device = f'isa-serial,id=alt,index=0,iobase={base:#x},irq=4,chardev=uart'
    args.extend(['-chardev', 'file,id=uart,path=console.log', '-device', device])
    if role == 'dual':
        args.extend(['-chardev', 'file,id=second,path=second.log',
                     '-device', 'isa-serial,id=com1,index=0,iobase=0x3f8,irq=4,chardev=second'])
    if role in ('pci-spcr', 'spcr'):
        (folder/'events.txt').write_text('serial_read\nserial_write\n')
        args.extend(['-trace', 'events=events.txt,file=uart.trace'])
    if role in ('spcr', 'wide', 'pci-spcr', 'dual'):
        addr = {'spcr': 0x4100, 'wide': 0x103f8}.get(role, pci_base)
        path = folder / 'spcr.aml'
        path.write_bytes(spcr(addr))
        inputs[path.name] = sha(path)
        args.extend(['-acpitable', 'file=spcr.aml'])
    return args


def absent(folder, monitor, start, timeout):
    # No serial console is available. Read linked globals by physical address
    # through QEMU, using the exact ELF extracted from the booted image.
    symbols = subprocess.check_output(['nm', str(folder/'kernel.elf')], timeout=10, text=True)
    def physical(name):
        matches = re.findall(r'^([0-9a-f]+) [bBdD] '+name+'$', symbols, re.M)
        require(len(matches) == 1, 'ambiguous symbol '+name)
        value = int(matches[0], 16) - 0xffffffff80000000
        require(0x2000000 <= value < 0x40000000, 'unexpected image address')
        return value

    def command(line):
        if line:
            monitor.sendall((line+'\n').encode())
        answer = bytearray()
        while not answer.endswith(b'(qemu) '):
            piece = monitor.recv(4096)
            require(piece and len(answer) < 65536, 'monitor closed or oversized answer')
            answer.extend(piece)

    def read(name, size):
        path = folder / (name+'.bin')
        command(f'pmemsave {physical(name):#x} {size} {path.name}')
        raw = path.read_bytes()
        require(len(raw) == size, 'short memory readback')
        return raw

    command('')
    while time.monotonic()-start < timeout:
        if int.from_bytes(read('g_ready_state', 4), 'little') == 5:
            break
        time.sleep(.2)
    else:
        raise TimeoutError('no runtime readiness without serial')
    command('stop')
    require(read('g_ready_state', 4) == struct.pack('<I', 5) and any(read('g_test_ready_ns', 8))
            and not any(read('g_ready_violations', 8)), 'guest failed readiness')
    view = read('g_view', 656)
    require(view.startswith(boot['boot_protocol'].PREFIX) and not any(view[56:60])
            and not any(read('g_serial_count', 4)), 'unexpected UART or invalid boot view')
    return {p.name: sha(p) for p in sorted(folder.glob('*.bin'))}


def verify_trace(path, stream):
    """QEMU register offsets are relative, so trace only single-UART guests."""
    pattern = re.compile(rb'serial_(read|write) \1 addr 0x0([0-7]) val 0x([0-9a-f]{2})')
    trace = path.read_bytes()
    require(trace.endswith(b'\n'), 'partial UART trace')
    controls = []
    tx = bytearray()
    lcr = reads = 0
    for line in trace.splitlines():
        event = pattern.fullmatch(line)
        require(event, 'invalid UART trace record')
        op, offset, value = event[1], int(event[2]), int(event[3], 16)
        # At offset zero DLAB selects the divisor instead of TX/RX.
        data = offset == 0 and not (lcr & 0x80)
        if op == b'read':
            require(not data, 'unexpected RX access in production')
            reads += 1
        elif data:
            tx.append(value)
        else:
            if offset == 3:
                lcr = value
            controls.append((offset, value, len(tx)))
    require(reads and tx == stream, 'register trace and serial output differ')
    setup = [(1, 0), (3, 0x80), (0, 1), (1, 0), (3, 3), (2, 0xc7), (4, 3)]
    writes = [(reg, value) for reg, value, _ in controls]
    matches = [i for i in range(len(writes)) if writes[i:i+len(setup)] == setup]
    require(matches == [len(writes)-len(setup)], 'missing or repeated setup or subsequent control write')
    start = controls[matches[0]][2]
    require(start == controls[-1][2] and stream[start:].startswith(b'\r\nHobbyOS Started (UEFI Bootloader)\r\n'),
            'unexpected bytes after setup')


def verify_trampoline(folder):
    """All unrelated instructions and published offsets must match the previous image."""
    path = folder/'trampoline.bin'
    subprocess.run(['objcopy', '-O', 'binary', '--only-section=.trampoline', folder/'kernel.elf', path],
                   timeout=10, check=True)
    raw = bytearray(path.read_bytes())
    require(len(raw) == 884, 'unexpected AP bootstrap length')
    # Only six former direct COM1 writes are allowed to differ. Error paths
    # now set CPU_BOOT_BAD_PARAMETERS in the existing status slot at 0x368.
    for offset, tag in zip((13, 91, 653, 733, 742, 751), b'RPLSZK'):
        old = (b'' if offset == 13 else b'\x66') + b'\xba\xf8\x03\xb0' + bytes([tag, 0xee])
        expected = b'\x90'*len(old) if offset < 733 else bytes.fromhex('c6856803000007')
        require(raw[offset:offset+len(old)] == expected, f'wrong AP bootstrap bytes at {offset}')
        raw[offset:offset+len(old)] = old
    require(hashlib.sha256(raw).hexdigest() == '8aa269931cc740378707d786095a98b8fd9961cfaf51c58de37946d31fbb8b2f',
            'unrelated change to AP bootstrap')
    return sha(path)


def verify(folder, role, expected_base=None):
    raw = (folder/'original.bin').read_bytes()
    first = struct.unpack_from('<H', raw, 60)[0]
    expect = {'legacy': (0x3f8, 4), 'config': (0x40c0, 8), 'wide': (0x3f8, 4),
              'spcr': (0x4100, 1), 'pci': (first, 2), 'pci-spcr': (expected_base, 3),
              'dual': (expected_base, 3)}
    wanted = [expect[role]]
    logs = [folder/'console.log']
    if role == 'dual':
        wanted.append((0x3f8, 4))
        logs.append(folder/'second.log')
    require(0x100 <= first <= 0xfff8 and not first % 8, 'UART base out of range')
    require(struct.unpack_from('<I', raw, 56)[0] == len(wanted), f'{role}: wrong port count')
    for index, (base, sources) in enumerate(wanted):
        actual = struct.unpack_from('<HBBI', raw, 60+index*8)
        require(actual == (base, 1, sources, 0), f'{role}: wrong BootInfo UART {actual}')
    for log in logs:
        text = log.read_text(errors='replace')
        boot['verify_log'](role, text)
        markers = ['HobbyOS Started (UEFI Bootloader)', '[UEFI] Starting Bootloader...']
        for i, (base, mask) in enumerate(wanted):
            markers.extend([f'[SERIAL][UEFI] order={i} io=0x{base:04X} sources=0x{mask:02X} tx=ready',
                            f'[SERIAL][KERNEL] order={i} io=0x{base:04x} sources=0x{mask:02x} mode=efi status=active'])
        for marker in markers:
            require(text.count(marker) == 1, f'{role}: missing or repeated {marker}')
        require(text.count('[SERIAL][UEFI] order=') == len(wanted) and
                len(re.findall(r'^\[SERIAL\]\[KERNEL\] .*status=active$', text, re.M)) == len(wanted),
                'duplicate live destination')
        require('[SERIAL] ready io=' not in text, 'laboratory RX in production')
        if role in ('spcr', 'wide', 'pci-spcr', 'dual'):
            require(re.search(r'\bSPCR addr=0x[0-9a-fA-F]+ len=80 rev=2', text), 'SPCR not installed')
            refused = 1 if role == 'wide' else 0
            require(re.search(r'^\[SERIAL\]\[UEFI\] ports=\d+ .* spcr='+str(refused)+' ', text, re.M),
                    'wrong SPCR rejection count')
    if role in ('pci-spcr', 'spcr'):
        verify_trace(folder/'uart.trace', logs[0].read_bytes())
    if role == 'dual':
        banner = b'HobbyOS Started (UEFI Bootloader)'
        primary, secondary = [log.read_bytes().split(banner, 1)[1] for log in logs]
        require(primary == secondary, 'the two serial destinations diverged after the banner')
        require(b'RPL[CPU_LOCAL]' not in primary, 'direct AP output bypassed the UART owner')
    return first


def main():
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--image', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--accel', choices=('kvm', 'tcg'), default='kvm')
    parser.add_argument('--firmware', type=Path, default=Path('/usr/share/OVMF'))
    parser.add_argument('--timeout', type=int, default=90)
    args = parser.parse_args()
    args.legacy_loader = None
    args.firmware = args.firmware.resolve(strict=True)
    args.output.mkdir(parents=True, exist_ok=False)
    source = sha(args.image)
    pci_base = None
    rows = []
    for role in ('no-uart', 'spcr', 'legacy', 'wide', 'config', 'pci', 'pci-spcr', 'dual'):
        def setup(folder, inputs):
            return options(folder, role, inputs, pci_base)
        row = boot['run'](args, role, uart=setup, silent=absent if role == 'no-uart' else None)
        require(row['inputs']['disk.img'] == source, 'guest image changed')
        if role != 'no-uart':
            row['base'] = verify(args.output/role, role, pci_base)
            if role == 'pci':
                pci_base = row['base']
            if role in ('pci-spcr', 'spcr'):
                row['trace_sha256'] = sha(args.output/role/'uart.trace')
            if role == 'dual':
                row['second_sha256'] = sha(args.output/role/'second.log')
        rows.append(row)
        print('PASS UART', role, flush=True)
    require(sha(args.image) == source, 'source image changed')
    receipt = dict(status='PASS_PLATFORM_UART', image_sha256=source, rows=rows,
                   trampoline_sha256=verify_trampoline(args.output/'dual'),
                   scripts={f.name:sha(f) for f in (Path(__file__),Path(boot['__file__']),
                                                     Path(boot['boot_protocol'].__file__))})
    (args.output / 'receipt.json').write_text(json.dumps(receipt, indent=2)+'\n')
    print(receipt['status'])


if __name__ == '__main__':
    main()
