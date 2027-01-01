#!/usr/bin/env python3
"""Prove that the Dell CF9 pulse requires both SMBIOS and FADT opt-in.

Q35/KVM receives a private EFI handoff with RESET_VALUE 6. Compare the
same image under a near-miss model and the matching model on stock OVMF.
All three guests use the same production kernel and a virtual USB keyboard.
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
LOADER = runpy.run_path(str(HERE/'test-reduced-power.py'))
POWER, BUILD, UEFI = LOADER['POWER'], LOADER['BUILD'], LOADER['UEFI']
check, save, sha = POWER['check'], POWER['save'], POWER['sha']
VENDOR, MODEL = 'Dell Inc.', 'Latitude E5420'


def build(args, receipt, inputs):
    # Reuse the Q35-only copy and the independent stock loader compile.
    # Leave the original OVMF tables and the production kernel intact.
    adapter = LOADER['ADAPTER']
    header = args.output/adapter.name
    raw = adapter.read_text()
    start = raw.index('    UINT32 size = 268, flags = ')
    end = raw.index('    seal_bytes(f, size, 9);', start)
    edit = '''    UINT32 size = 244;
    if (!(get_u32(f + 112) & (1u << 10)) || f[116] != 1 ||
        f[117] != 8 || f[118] || f[119] > 1 || get_u32(f + 120) != 0xcf9 ||
        get_u32(f + 124) || f[128] != 15) return FALSE;
    f[128] = 6;
'''
    header.write_text((raw[:start]+edit+raw[end:]).replace('HOBRED01', 'HOBCF901'))
    receipt['adapter'] = sha(header)
    namespace = LOADER['build'].__globals__
    namespace['ADAPTER'] = header
    try:
        image, hashes = LOADER['build'](args, receipt, inputs)
    finally:
        namespace['ADAPTER'] = adapter
    receipt['fixture_image'] = receipt.pop('reduced_image')
    receipt['fixture_payload'] = receipt.pop('reduced_payload')
    check(b'chipset-cf9\0' in (args.output/'production-payload/kernel.elf').read_bytes(),
          'missing CF9 method')
    return image, hashes


def fadt_check(folder, capture, root, regions, stock):
    items = UEFI['BOARD']['acpi']['firmware'](capture, root, regions)
    entries = [(i, pa, n, rev) for i, tag, pa, n, rev in items if tag == 'FACP']
    check(len(entries) == 1 and entries[0][2:] == (244, 3), 'wrong FADT')
    slot, fadt, _, _ = entries[0]
    raw = (folder/f'sdt-{slot}.bin').read_bytes()
    space, width, offset, access, address, value = struct.unpack_from('<4BQB', raw, 116)
    check(raw[113] & 4 and (space,width,offset,address) == (1,8,0,0xcf9) and
          access <= 1 and value == (15 if stock else 6), 'bad reset descriptor')
    if stock:
        return value

    rsdp, = struct.unpack_from('<Q', (folder/'original.bin').read_bytes(), 40)
    xsdt, = struct.unpack_from('<Q', root, 24)
    check(rsdp % 4096 == 0 and xsdt == rsdp+4096 and fadt == xsdt+4096 and
          any(lo <= rsdp and hi >= fadt+4096 and kind == 9 for lo, hi, kind in regions),
          'missing private ACPI pages')
    marker, old = struct.unpack('<8sQ', capture('fixture', rsdp+64, 16))
    check(marker == b'HOBCF901', 'wrong guest fixture')

    def read(name, pa, size):
        check((pa+size <= rsdp or pa >= fadt+4096) and
              any(lo <= pa and hi >= pa+size and kind in (4,6,9,10) for lo, hi, kind in regions),
              'original table not separately reserved')
        body = bytearray(capture('ovmf-'+name, pa, size))
        check(not sum(body) % 256, 'bad original '+name)
        return body

    r = read('rsdp', old, 36)
    old_x, = struct.unpack_from('<Q', r, 24)
    struct.pack_into('<IIQ', r, 16, 0, 36, xsdt)
    r[8] = (r[8] - sum(r[:20])) & 255
    r[32] = (r[32] - sum(r)) & 255
    check(r == root, 'unexpected RSDP changes')
    x = read('xsdt', old_x, 36 + 8*len(items))
    old_f, = struct.unpack_from('<Q', x, 36+8*slot)
    struct.pack_into('<Q', x, 36+8*slot, fadt)
    x[9] = (x[9] - sum(x)) & 255
    check(x == (folder/'xsdt.bin').read_bytes(), 'unexpected XSDT changes')
    original = read('fadt', old_f, 244)
    check(original[128] == 15, 'unexpected stock reset value')
    original[128] = 6
    original[9] = (original[9] - sum(original)) & 255
    check(original == raw, 'FADT changed beyond RESET_VALUE and checksum')
    return value


class Fixture:
    def __init__(self, hashes, source, product, stock):
        self.hashes, self.source, self.product, self.stock = hashes, source, product, stock
        self.tables = []
        self.plan = POWER['PLAN'] if stock else POWER['PLAN'].replace('value=0xf', 'value=0x6')
        self.pulse = product == MODEL and not stock
        self.planned = ('chipset-cf9' if self.pulse else 'acpi-reset')+' port=0xcf9'
        self.executed = self.planned+' polls=1000000'

    def options(self, folder, inputs):
        check(all(inputs[k] == digest for k, digest in self.hashes.items()), 'changed FAT payload')
        check(LOADER['compact'](folder/'disk.img') == inputs['disk.img'], 'changed disk')
        args = ['-smbios', f'type=1,manufacturer={VENDOR},product={self.product}',
                '-trace', 'enable=memory_region_ops_write,file=access.log']
        if not self.stock:
            for label, port, value in [('control',0xa40,0xa5), ('status',0xa41,0x5a)]:
                args += ['-chardev', 'null,id='+label, '-device',
                         f'isa-debugcon,iobase={port:#x},readback={value:#x},chardev={label}']
        return args

    def inspect(self, folder, data, capture, root, regions):
        value = fadt_check(folder, capture, root, regions, self.stock)
        runtime = UEFI['runtime'](folder, capture, log=data,
                                  smbios=(VENDOR.encode(), self.product.encode()))
        self.tables.append(dict(reset=value, runtime=runtime,
                                trace_bytes=(folder.parent/'access.log').stat().st_size))

    def verify(self, data, image):
        policy = 'cf9-if-advertised' if self.product == MODEL else 'default'
        check(image == self.source and data.count('[POWER_FIRMWARE]') == 1 and
              data.splitlines().count('[POWER_FIRMWARE] reset-system=ready policy='+policy) == 1,
              'wrong image or model policy')


def trace(path, fixture):
    before, after = (r['trace_bytes'] for r in fixture.tables)
    serial = re.compile(rb" addr 0x3f8 value 0x([0-9a-f]+) size 1 name 'serial'$")
    control = re.compile(rb"memory_region_ops_write cpu (\d+) mr 0x[0-9a-f]+ addr 0xcf9 "
                         rb"value 0x([0-9a-f]+) size 1 name 'lpc-reset-control'$")
    end = ('[POWER] request=restart stage=execute method='+fixture.executed+'\r\n').encode()
    events, uart = [], bytearray()
    with path.open('rb') as stream:
        for line in stream:
            if b' addr 0xcf9 ' in line:
                pos = stream.tell()-len(line)
                match = control.search(line)
                check(match and before <= pos < after and uart.endswith(end),
                      'out-of-window or invalid CF9 access')
                events.append(dict(position=pos, uart_bytes=len(uart), cpu=int(match[1]),
                                   value=int(match[2],16)))
            elif b' addr 0x3f8 ' in line:
                match = serial.search(line)
                if match:
                    uart.append(int(match[1],16))
    expected = [15] if fixture.stock else [2,6] if fixture.pulse else [6]
    check([row['value'] for row in events] == expected and
          len({(row['cpu'], row['uart_bytes']) for row in events}) == 1,
          'wrong CF9 sequence '+repr(events))
    return dict(events=events, sha256=sha(path))


def run(args, receipt):
    tools = [*BUILD['READERS'], Path(__file__), LOADER['ADAPTER'], HERE/'test-reduced-power.py',
             HERE/'test-platform-power.py', HERE/'test-uefi-power.py', HERE/'memory_evidence.py',
             Path(shutil.which('qemu-system-x86_64'))]
    receipt['tools'] = {p.name:sha(p) for p in tools}
    receipt['production_image'] = sha(args.image)
    inputs = BUILD['inventory'](args.source)
    save(args.output/'inputs.json', inputs)
    image, hashes = build(args, receipt, inputs)
    stock_hashes = {'kernel.elf':hashes['kernel.elf'], 'BOOTX64.EFI':receipt['stock']['loader']}
    for label, product, stock in [('matched',MODEL,False), ('near-miss',MODEL+'X',False),
                                  ('stock',MODEL,True)]:
        dest = args.output/label
        dest.mkdir()
        opts = argparse.Namespace(image=args.image if stock else image, output=dest,
                                  firmware=args.firmware, smp=args.smp, baseline=False)
        fixture = Fixture(stock_hashes if stock else hashes, receipt['source'], product, stock)
        row = POWER['collect'](opts, 'restart', fixture)
        expected = receipt['production_image'] if stock else receipt['fixture_image']
        check(len(fixture.tables) == len(row['boots']) == 2 and
              expected == sha(opts.image) == row['inputs']['disk.img'], 'changed boot payload')
        observed = trace(dest/'restart/access.log', fixture)
        receipt['rows'].append(dict(**row, profile=label, tables=fixture.tables, trace=observed))
    check(len({row['uuid'] for row in receipt['rows']}) == 3 and
          inputs == BUILD['inventory'](args.source) and sha(args.image) == receipt['production_image']
          and receipt['tools'] == {p.name:sha(p) for p in tools}, 'input drift or duplicate VM')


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
    receipt = dict(smp=args.smp, hardware=False, rows=[])
    try:
        run(args, receipt)
    except Exception as exc:
        save(args.output/'refusal.json', dict(**receipt, status='REFUSED', error=str(exc)))
        raise
    receipt['status'] = 'PASS_CHIPSET_RESTART'
    save(args.output/'receipt.json', receipt)
    print(receipt['status'], sha(args.output/'receipt.json'))


if __name__ == '__main__':
    main()
