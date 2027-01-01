#!/usr/bin/env python3
"""Observe an ACPI PCI byte on Q35/KVM, then a real EFI reset.

The target is a pci-testdev function. Its scratch offset cannot reboot
the guest. Capture the ECAM transaction separately from the kernel log.
Only the private loader receives a fixture. The production ELF is unchanged.
"""
import argparse
import os
from pathlib import Path
import re
import resource
import runpy
import shutil
import struct

HERE = Path(__file__).resolve().parent
TEST = runpy.run_path(str(HERE/'test-reduced-power.py'))
POWER, BUILD, UEFI = TEST['POWER'], TEST['BUILD'], TEST['UEFI']
check, save, sha = POWER['check'], POWER['save'], POWER['sha']
SLOT, FUNCTION, OFFSET, VALUE = 17, 3, 0x91, 0xa5
GAS = (SLOT << 32) | (FUNCTION << 16) | OFFSET
BDF = f'00:{SLOT:02x}.{FUNCTION}'
ECAM = (SLOT << 15) | (FUNCTION << 12) | OFFSET


def build(args, receipt, inputs):
    # Reuse the existing Q35 identification, ACPI page reservation and
    # private loader build. Replace only the edits to the private FADT.
    original = TEST['ADAPTER']
    header = args.output/original.name
    raw = original.read_text()
    start = raw.index('    UINT32 size = 268, flags = ')
    end = raw.index('    seal_bytes(f, size, 9);', start)
    replacement = f'''    UINT32 size = 244;
    if (!(get_u32(f + 112) & (1u << 10))) return FALSE;
    UINT64 target = 0x{GAS:x}ULL;
    f[116] = 2;
    f[117] = 8;
    f[118] = 0;
    f[119] = 1;
    CopyMem(f + 120, &target, 8);
    f[128] = 0x{VALUE:x};
'''
    header.write_text((raw[:start]+replacement+raw[end:]).replace('HOBRED01', 'HOBPCI01'))
    receipt['adapter'] = sha(header)
    namespace = TEST['build'].__globals__
    namespace['ADAPTER'] = header
    try:
        image, hashes = TEST['build'](args, receipt, inputs)
    finally:
        namespace['ADAPTER'] = original
    receipt['fixture_image'] = receipt.pop('reduced_image')
    receipt['fixture_payload'] = receipt.pop('reduced_payload')
    check(b'acpi-reset-pci\0' in (args.output/'production-payload/kernel.elf').read_bytes(),
          'missing PCI reset method')
    return image, hashes


def tables(folder, capture, root, regions):
    rsdp, = struct.unpack_from('<Q', (folder/'original.bin').read_bytes(), 40)
    xsdt, fadt = rsdp + 4096, rsdp + 8192
    check(len(root) == 36 and rsdp % 4096 == 0 and
          any(lo <= rsdp and hi >= fadt+4096 and kind == 9 for lo, hi, kind in regions),
          'missing private ACPI pages')
    magic, old = struct.unpack('<8sQ', capture('fixture', rsdp+64, 16))
    check(magic == b'HOBPCI01', 'wrong fixture')
    items = UEFI['BOARD']['acpi']['firmware'](capture, root, regions)
    entries = [(i, pa, n, rev) for i, tag, pa, n, rev in items if tag == 'FACP']
    check(len(entries) == 1 and entries[0][1:] == (fadt, 244, 3), 'wrong PCI FADT')
    slot = entries[0][0]
    mcfg = [(folder/f'sdt-{i}.bin').read_bytes() for i, tag, *rest in items if tag == 'MCFG']
    check(len(mcfg) == 1 and len(mcfg[0]) == 60, 'wrong MCFG size')
    base, segment, first, last, reserved = struct.unpack_from('<QHBBI', mcfg[0], 44)
    check(base and base % (1 << 20) == 0 and not (segment or first or reserved),
          'missing usable segment zero')

    def load(tag, pa, n):
        check((pa+n <= rsdp or pa >= fadt+4096) and
              any(lo <= pa and hi >= pa+n and kind in (4,6,9,10) for lo,hi,kind in regions),
              'original table not separately reserved')
        raw = bytearray(capture('ovmf-'+tag, pa, n))
        check(not sum(raw) % 256, 'invalid original '+tag)
        return raw

    def seal(buf, pos):
        buf[pos] = (buf[pos] - sum(buf)) & 255

    r = load('rsdp', old, 36)
    old_x, = struct.unpack_from('<Q', r, 24)
    struct.pack_into('<IIQ', r, 16, 0, 36, xsdt)
    r[8] = (r[8] - sum(r[:20])) & 255
    seal(r, 32)
    check(r == root, 'unexpected RSDP delta')
    x = load('xsdt', old_x, 36+8*len(items))
    old_f, = struct.unpack_from('<Q', x, 36+8*slot)
    struct.pack_into('<Q', x, 36+8*slot, fadt)
    seal(x, 9)
    check(x == (folder/'xsdt.bin').read_bytes(), 'unexpected XSDT delta')
    f = load('fadt', old_f, 244)
    check(f[109:111] == bytes(2) and f[113] & 4 and f[116] == 1 and
          struct.unpack_from('<Q', f, 120)[0] == 0xcf9, 'wrong original reset')
    struct.pack_into('<4BQB', f, 116, 2, 8, 0, 1, GAS, VALUE)
    seal(f, 9)
    check(f == (folder/f'sdt-{slot}.bin').read_bytes(), 'unexpected FADT delta')
    return dict(original=[old,old_x,old_f], copy=[rsdp,xsdt,fadt], gas=GAS, value=VALUE,
                target=base+ECAM)


class Fixture:
    plan = (f'[POWER_PLAN] reset=ok port=0x0 value={VALUE:#x} control=ok '
            'pm1a=0x604 pm1b=0x0 s5=ok a=0 b=0')
    planned = 'acpi-reset-pci port=0x0'
    executed = planned+' polls=1000000'

    def __init__(self, hashes, source):
        self.hashes, self.source, self.tables = hashes, source, []

    def options(self, folder, inputs):
        check(all(inputs[k] == digest for k,digest in self.hashes.items()), 'changed FAT files')
        check(TEST['compact'](folder/'disk.img') == inputs['disk.img'], 'disk changed')
        (folder/'events').write_text('pci_cfg_write\nmemory_region_ops_write\n')
        args = ['-device', f'pci-testdev,bus=pcie.0,addr={SLOT:#x}.0,multifunction=on',
                '-device', f'pci-testdev,bus=pcie.0,addr={SLOT:#x}.{FUNCTION}',
                '-trace', 'events=events,file=access.log']
        for label, port, value in [('control',0xa40,0xa5), ('status',0xa41,0x5a)]:
            args += ['-chardev', 'null,id='+label, '-device',
                     f'isa-debugcon,iobase={port:#x},readback={value:#x},chardev={label}']
        return args

    def inspect(self, folder, data, capture, root, regions):
        record = tables(folder, capture, root, regions)
        page = record['target'] - OFFSET
        check(len(re.findall(r'^\[PCI\]\[FUNCTION\] source=boot index=\d+ bdf=0000:'+re.escape(BDF)+
                             r' vendor=0x1b36 device=0x0005 .* physical='+hex(page)+
                             r' xhci=none msi=none$', data, re.M)) == 1, 'wrong target function')
        record['runtime'] = UEFI['runtime'](folder, capture, False, data)
        record['trace_bytes'] = (folder.parent/'access.log').stat().st_size
        self.tables.append(record)

    def verify(self, data, image):
        check(image == self.source and data.splitlines().count(
              '[POWER_FIRMWARE] reset-system=ready policy=default') == 1, 'wrong production build')
        check(data.splitlines().count(f'[RESET_REGISTER] space=pci address={GAS:#x}') == 1,
              'reset address differs')
        check(len(re.findall(r'^\[PCI_INSTANCE\] source=boot bdf=0000:'+re.escape(BDF)+
                             r' .* driver=none ecam=196608 ', data, re.M)) == 1,
              'missing driverless target or ECAM reservation')


def proof(boot, tail, role, smp, baseline, fixture):
    extra = ['[POWER] request=restart stage=fallback method=uefi-reset reason=no-effect polls=0',
             '[POWER] request=restart stage=execute method=uefi-reset port=0x0 polls=0']
    suffix = '\n'.join(extra)+'\n'
    check(tail.endswith(suffix), 'missing UEFI fallback')
    result = POWER['power_proof'](boot, tail[:-len(suffix)], role, smp, baseline, fixture)
    result['markers'].extend(extra)
    return result


def trace(path, tables):
    start, end = tables
    address = start['target']
    check(address == end['target'], 'MCFG changed on restart')
    memory = f' addr {address:#x} '.encode()
    config = f'{BDF} @{OFFSET:#x} '.encode()
    serial = re.compile(rb" addr 0x3f8 value 0x([0-9a-f]+) size 1 name 'serial'$")
    found, uart = [], bytearray()
    # The trace records every virtual UART write along with PCI and ECAM
    # writes. Correlate the actual byte with the reports bracketing it.
    with path.open('rb') as stream:
        for line in stream:
            position = stream.tell() - len(line)
            if memory in line or config in line or b' addr 0xcf9 ' in line:
                found.append((position, len(uart), line.decode('ascii').strip()))
            elif b' addr 0x3f8 ' in line:
                match = serial.search(line)
                if match:
                    uart.append(int(match[1], 16))
    check(len(found) == 3 and all(start['trace_bytes'] <= p < end['trace_bytes']
                                  for p,_,_ in found), 'wrong transaction count or window')
    mmio, pci, reset = found
    check('memory_region_ops_write' in mmio[2] and
          mmio[2].endswith(f" addr {address:#x} value {VALUE:#x} size 1 name 'pcie-mmcfg-mmio'"),
          'unexpected ECAM transaction')
    check(pci[1] == mmio[1] and
          pci[2].endswith(f'pci_cfg_write pci-testdev {BDF} @{OFFSET:#x} <- {VALUE:#x}'),
          'unexpected target write')
    check(reset[2].endswith(" addr 0xcf9 value 0x6 size 1 name 'lpc-reset-control'"),
          'missing OVMF reset')
    check(uart[:mmio[1]].endswith(b'[POWER] request=restart stage=execute method=acpi-reset-pci port=0x0 polls=1000000\r\n')
          and uart[pci[1]:reset[1]] ==
          b'[POWER] request=restart stage=fallback method=uefi-reset reason=no-effect polls=0\r\n'
          b'[POWER] request=restart stage=execute method=uefi-reset port=0x0 polls=0\r\n',
          'transaction order differs from serial reports')
    return dict(matches=found, sha256=sha(path))


def run(args, receipt):
    tools = [*BUILD['READERS'], Path(__file__), TEST['ADAPTER'], HERE/'test-reduced-power.py',
             HERE/'test-platform-power.py', HERE/'test-uefi-power.py', HERE/'memory_evidence.py',
             Path(shutil.which('qemu-system-x86_64'))]
    receipt['tools'] = {p.name:sha(p) for p in tools}
    receipt['production_image'] = sha(args.image)
    inputs = BUILD['inventory'](args.source)
    save(args.output/'inputs.json', inputs)
    image, hashes = build(args, receipt, inputs)
    fixture = Fixture(hashes, receipt['source'])
    opts = argparse.Namespace(image=image, output=args.output, firmware=args.firmware,
                              smp=args.smp, baseline=False)
    namespace = POWER['replay'].__globals__
    previous = namespace['power_proof']
    try:
        namespace['power_proof'] = proof
        row = POWER['collect'](opts, 'restart', fixture)
    finally:
        namespace['power_proof'] = previous
    check(len(fixture.tables) == len(row['boots']) == 2 and
          receipt['fixture_image'] == sha(image) == row['inputs']['disk.img'], 'changed boot payload')
    receipt.update(result=row, tables=fixture.tables)
    receipt['trace'] = trace(args.output/'restart/access.log', fixture.tables)
    check(inputs == BUILD['inventory'](args.source) and sha(args.image) == receipt['production_image']
          and receipt['tools'] == {p.name:sha(p) for p in tools}, 'input drift')


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--image', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--firmware', type=Path, default=Path('/usr/share/OVMF'))
    parser.add_argument('--smp', type=int, choices=[1,4], default=4)
    parser.add_argument('--boot-menu', action='store_true')
    args = parser.parse_args()
    args.image = args.image.resolve(strict=True)
    args.source = args.image.parent
    args.firmware = args.firmware.resolve(strict=True)
    args.output = args.output.resolve()
    args.shutdown_only = False
    os.umask(0o077)
    resource.setrlimit(resource.RLIMIT_FSIZE, (128 << 20, 128 << 20))
    args.output.mkdir(parents=True)
    receipt = dict(smp=args.smp, hardware=False, synthetic_pci_reset=True)
    try:
        run(args, receipt)
    except Exception as exc:
        save(args.output/'refusal.json', dict(**receipt, status='REFUSED', error=str(exc)))
        raise
    receipt['status'] = 'PASS_PCI_RESET_GUEST'
    save(args.output/'receipt.json', receipt)
    print(receipt['status'], sha(args.output/'receipt.json'))


if __name__ == '__main__':
    main()
