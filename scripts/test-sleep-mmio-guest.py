#!/usr/bin/env python3
"""Prove both reduced S5 bytes on a private Q35/KVM ivshmem aperture.

Production prefers UEFI. If either required page is missing, neither
register may be written. A separate kernel removes only the reduced
preference. Exercise one page, two pages and both mixed I/O layouts,
then UEFI because the simulated registers cannot turn off the VM.
QMP must confirm a guest shutdown in every case.
"""
import argparse
import os
from pathlib import Path
import re
import runpy
import shutil
import struct

HERE = Path(__file__).resolve().parent
RESET = runpy.run_path(str(HERE/'test-reset-mmio-guest.py'))
TEST, UEFI, BUILD = RESET['TEST'], RESET['UEFI'], RESET['BUILD']
check, sha, save = RESET['check'], RESET['sha'], RESET['save']
BEFORE = RESET['BEFORE']
CONTROL = 0x1fff
LAYOUTS = {'shared': (0x44, CONTROL - 1, 256),
           'separate': (0x55, CONTROL + 1, 256),
           'control-only': (0x33, CONTROL + 1, 2),
           'io-control': (0x66, CONTROL + 1, 256),
           'io-status': (0x77, CONTROL + 1, 256),
           'io-control-missing': (0x88, CONTROL + 1, 2),
           'io-status-missing': (0x99, CONTROL + 1, 1)}


def replace_once(text, old, new):
    check(text.count(old) == 1, 'changed adapter '+old)
    return text.replace(old, new)


def make_loader(args, receipt, inputs):
    """Limit the guest-only handoff change to the two GAS and one UC region."""
    code = TEST['ADAPTER'].read_text()
    stem = 'static BOOLEAN reduced_handoff('
    code = replace_once(code, stem, RESET['PROBE'] + stem)
    code = replace_once(code, 'HOBRED01', 'HOBSLP01')
    code = replace_once(code, '    UINT32 size = 268,', '''    if (!find_witness()) return FALSE;
    UINT8 mode = probe_byte(0xa42);
    UINT32 size = 268,''')
    code = replace_once(code, 'UINT64 port = 0xa40 + i;', '''UINT64 offset = i ? (mode == 0x44 ? 0x1ffe : 0x2000) : 0x1fff;
        BOOLEAN port = i ? (mode == 0x77 || mode == 0x99) : (mode == 0x66 || mode == 0x88);
        UINT64 target = port ? 0xa40 + i : witness + offset;''')
    code = replace_once(code, 'gas[0] = 1;', 'gas[0] = port ? 1 : 0;')
    code = replace_once(code, 'CopyMem(gas + 4, &port, 8);', 'CopyMem(gas + 4, &target, 8);')
    append = replace_once(RESET['APPEND'], 'mode != 0x44',
                          'mode != 0x99 && mode != 0x88 && mode != 0x77 && mode != 0x66 && '
                          'mode != 0x55 && mode != 0x44')
    append = replace_once(append, '    if (mode == 0x33) return EFI_SUCCESS;\n', '')
    append = replace_once(append, 'extra->NumberOfPages = 256;',
                          'extra->NumberOfPages = mode == 0x99 ? 1 : '
                          '(mode == 0x33 || mode == 0x88) ? 2 : 256;')
    adapter = args.output/TEST['ADAPTER'].name
    adapter.write_text(code + append)
    receipt['adapter'] = sha(adapter)
    namespace = TEST['build'].__globals__
    namespace['ADAPTER'] = adapter
    try:
        return TEST['build'](args, receipt, inputs)
    finally:
        namespace['ADAPTER'] = TEST['ADAPTER']


def readback(folder, capture, root, regions, targets):
    """Compare every changed ACPI byte with a fresh copy derived from OVMF."""
    rsdp, = struct.unpack_from('<Q', (folder/'original.bin').read_bytes(), 40)
    xsdt, fadt = rsdp + 4096, rsdp + 8192
    check(not rsdp % 4096 and any(lo <= rsdp and hi >= fadt+4096 and kind == 9
          for lo, hi, kind in regions), 'missing private ACPI pages')
    magic, original = struct.unpack('<8sQ', capture('fixture', rsdp+64, 16))
    check(magic == b'HOBSLP01', 'wrong ACPI adapter')

    def load(label, addr, size):
        check((addr+size <= rsdp or addr >= fadt+4096) and
              any(lo <= addr and hi >= addr+size and kind in (4, 6, 9, 10)
                  for lo, hi, kind in regions), 'unsafe source table')
        raw = bytearray(capture('ovmf-'+label, addr, size))
        check(sum(raw) % 256 == 0, 'original checksum')
        return raw

    rows = UEFI['BOARD']['acpi']['firmware'](capture, root, regions)
    item, = [row for row in rows if row[1] == 'FACP']
    check(tuple(item[2:]) == (fadt, 268, 5), 'unexpected reduced FADT')
    slot = item[0]
    r = load('rsdp', original, 36)
    check(r[:8] == b'RSD PTR ' and r[9:16] == b'BOCHS \x02' and not sum(r[:20]) % 256,
          'invalid original RSDP')
    orig_x, = struct.unpack_from('<Q', r, 24)
    struct.pack_into('<IIQ', r, 16, 0, 36, xsdt)
    r[8] = (r[8] - sum(r[:20])) & 255
    r[32] = (r[32] - sum(r)) & 255
    check(r == root, 'unexpected RSDP delta')
    x = load('xsdt', orig_x, 36 + 8*len(rows))
    orig_f, = struct.unpack_from('<Q', x, 36 + 8*slot)
    struct.pack_into('<Q', x, 36 + 8*slot, fadt)
    x[9] = (x[9] - sum(x)) & 255
    check(x[:4] == b'XSDT' and x == (folder/'xsdt.bin').read_bytes(), 'unexpected XSDT delta')
    f = load('fadt', orig_f, 244)
    check(struct.unpack_from('<4sIB', f) == (b'FACP', 244, 3) and
          f[64:68] == struct.pack('<I', 0x604) and f[109:111] == bytes(2) and
          not f[114] & 0x10 and f[10:24] == b'BOCHS BXPC    ', 'unexpected OVMF FADT')
    struct.pack_into('<IB', f, 4, 268, 5)
    f[48:96] = bytes(48)
    f[114] |= 0x10
    f[148:244] = bytes(96)
    f.extend(b''.join(struct.pack('<4BQ', space, 8, 0, 1, addr) for space,addr in targets))
    f[9] = (f[9] - sum(f)) & 255
    check(f == (folder/f'sdt-{slot}.bin').read_bytes(), 'unexpected FADT delta')
    dsdt, = struct.unpack_from('<Q', f, 140)
    return dict(original=[original, orig_x, orig_f], copy=[rsdp, xsdt, fadt],
                gas=f[244:].hex(), dsdt=dsdt, dsdt_sha256=sha(folder/'dsdt.bin'))


class Fixture(TEST['Fixture']):
    def __init__(self, hashes, source, layout, derivative):
        super().__init__('shutdown', hashes, source, False)
        self.mode, self.status, self.pages = LAYOUTS[layout]
        self.io_control = layout.startswith('io-control')
        self.io_status = layout.startswith('io-status')
        self.register_first = derivative
        if derivative:
            check(self.pages == 256, 'invalid derivative')
            self.planned = f'acpi-sleep-mmio port={0xa40 if self.io_control else 0:#x}'
            self.executed = self.planned + ' polls=1000000'
        elif self.pages < 256:
            self.planned = 'uefi-shutdown port=0x0 reason=target-unavailable'

    def options(self, folder, inputs):
        opts = super().options(folder, inputs)
        self.path = folder/'witness.bin'
        self.path.write_bytes(BEFORE)
        return opts + ['-chardev', 'null,id=mode',
                       '-device', f'isa-debugcon,iobase=0xa42,readback={self.mode:#x},chardev=mode',
                       '-object', 'memory-backend-file,id=probe,share=on,mem-path=witness.bin,size=1M',
                       '-device', 'ivshmem-plain,id=witness,addr=0x7,memdev=probe']

    def inspect(self, folder, data, capture, root, regions):
        self.ports(False)
        check(self.path.read_bytes() == BEFORE, 'early MMIO write')
        cfg = capture('witness-pci', 0xe0038000, 32)
        ident, command = struct.unpack_from('<IH', cfg)
        bar, = struct.unpack_from('<Q', cfg, 24)
        base = bar & ~15
        check(ident == 0x11101af4 and command & 2 and bar & 0xfffff == 12 and base >> 32,
              'unexpected test BAR')
        covering = [(lo, hi, t) for lo, hi, t in regions if lo < base+len(BEFORE) and base < hi]
        check(covering == [(base, base + self.pages*4096, 11)], 'unexpected MMIO descriptor')
        stride, = struct.unpack_from('<Q', (folder/'original-map.bin').read_bytes(), 16)
        entry = (folder/'efi-descriptors.bin').read_bytes()[-stride:]
        check(entry == struct.pack('<IIQQQQ', 11, 0, base, 0, self.pages, 1).ljust(stride, b'\0'),
              'unexpected MMIO attributes')
        check(len(re.findall(r'^\[PCI_INSTANCE\] source=boot bdf=0000:00:07\.0 .*'
                             rf' driver=none .*2:mmio64@{base:#x}$', data, re.M)) == 1,
              'missing unclaimed witness')
        targets = ((1, 0xa40) if self.io_control else (0, base + CONTROL),
                   (1, 0xa41) if self.io_status else (0, base + self.status))
        result = readback(folder, capture, root, regions, targets)
        check(data.splitlines().count(f"[AML] kind=DSDT physical={result['dsdt']:#x} status=ok") == 1,
              'AML address differs from original DSDT')
        self.tables.append(dict(**result, control=targets[0][1], status=targets[1][1], pages=self.pages,
                                runtime=UEFI['runtime'](folder, capture, False, data)))

    def finish(self):
        # The hosted bus separately proves order and cardinality. Check
        # every aperture byte and both I/O destinations independently.
        expected = bytearray(BEFORE)
        ports = dict(control='', status='', order='')
        if self.register_first:
            if self.io_status:
                ports['status'] = ports['order'] = '80'
            else:
                expected[self.status] = 0x80
            if self.io_control:
                ports['control'] = ports['order'] = '20'
            else:
                expected[CONTROL] = 0x20
        check(self.path.read_bytes() == expected, 'unexpected final MMIO bytes')
        check({k:(self.folder/(k+'.bin')).read_bytes().hex() for k in ports} == ports,
              'unexpected port write in mixed or memory-only layout')
        return dict(ports=ports, witness=sha(self.path), tables=self.tables)


def run(args, receipt):
    tools = [*BUILD['READERS'], Path(__file__), TEST['ADAPTER'], HERE/'test-reset-mmio-guest.py',
             HERE/'test-reduced-power.py', HERE/'test-platform-power.py', HERE/'test-uefi-power.py',
             HERE/'memory_evidence.py', Path(shutil.which('qemu-system-x86_64'))]
    receipt['tools'] = {p.name:sha(p) for p in tools}
    inputs = BUILD['inventory'](args.source)
    save(args.output/'inputs.json', inputs)
    image, hashes = make_loader(args, receipt, inputs)
    candidate, modified = TEST['register_image'](args, receipt, inputs, image, hashes)
    collector = runpy.run_path(str(HERE/'test-platform-power.py'))
    collector['replay'].__globals__['power_proof'] = TEST['power_proof']
    profiles = [(False, 'separate'), (False, 'control-only'), (True, 'shared'), (True, 'separate')]
    for mixed in ('io-control', 'io-status'):
        profiles += [(False, mixed), (False, mixed+'-missing'), (True, mixed)]
    for derivative, layout in profiles:
        dest = args.output/('register-first' if derivative else 'production')/layout
        dest.mkdir(parents=True)
        disk, payload = (candidate, modified) if derivative else (image, hashes)
        source = receipt['derivative']['source'] if derivative else receipt['source']
        expected = receipt['derivative']['image'] if derivative else receipt['reduced_image']
        opts = argparse.Namespace(output=dest, image=disk, firmware=args.firmware,
                                  smp=args.smp, baseline=False)
        fixture = Fixture(payload, source, layout, derivative)
        row = collector['collect'](opts, 'shutdown', fixture)
        check(len(fixture.tables) == len(row['boots']) == 1 and
              expected == sha(disk) == row['inputs']['disk.img'],
              'changed disk or missing table observation')
        receipt['rows'].append(dict(**row, **fixture.finish(), layout=layout, derivative=derivative))
    rows = receipt['rows']
    gas = [row['tables'][0]['gas'] for row in rows]
    check(len({row['uuid'] for row in rows}) == len(profiles) and
          gas[0] == gas[1] == gas[3] and gas[4] == gas[5] == gas[6] and
          gas[7] == gas[8] == gas[9] and len(set(gas)) == 4 and
          sha(args.image) == receipt['image'] and BUILD['inventory'](args.source) == inputs and
          receipt['tools'] == {p.name:sha(p) for p in tools}, 'input drift or unexpected targets')


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--image', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--source', type=Path)
    parser.add_argument('--firmware', type=Path, default=Path('/usr/share/OVMF'))
    parser.add_argument('--smp', type=int, choices=[1, 4], default=4)
    parser.add_argument('--boot-menu', action='store_true')
    args = parser.parse_args()
    args.image = args.image.resolve(strict=True)
    check(args.image.is_file() and args.image.stat().st_size == 64*1024*1024, 'expected 64 MiB FAT image')
    args.source = (args.source or args.image.parent).resolve(strict=True)
    args.firmware = args.firmware.resolve(strict=True)
    args.output = args.output.resolve()
    args.shutdown_only = True
    os.umask(0o077)
    args.output.mkdir(parents=True)
    receipt = dict(hardware=False, smp=args.smp, image=sha(args.image), synthetic_sleep_mmio=True, rows=[])
    try:
        run(args, receipt)
    except Exception as exc:
        save(args.output/'refusal.json', dict(**receipt, status='REFUSED', error=str(exc)))
        raise
    receipt['status'] = 'PASS_SLEEP_MMIO_GUEST'
    save(args.output/'receipt.json', receipt)
    print(receipt['status'], sha(args.output/'receipt.json'))


if __name__ == '__main__':
    main()
