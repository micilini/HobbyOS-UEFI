#!/usr/bin/env python3
"""Observe classic ACPI PM1 MMIO requests, delayed retry and UEFI shutdown.

Only an isolated EFI loader redirects the two PM1a blocks into a private
Q35 ivshmem aperture. The host models consumption of the first SLP_EN and
WAK_STS writes. The kernel must independently request S5 again after 10 s.
With the status page missing the same kernel must leave the control alone.
Both guests must shut down through the real OVMF service.
"""
import argparse
import json
import mmap
import os
from pathlib import Path
import re
import resource
import runpy
import shutil
import struct
import time

HERE = Path(__file__).resolve().parent
RESET = runpy.run_path(str(HERE/'test-reset-mmio-guest.py'))
TEST, POWER, BUILD, UEFI = (RESET[n] for n in ('TEST','POWER','BUILD','UEFI'))
check, sha, save = RESET['check'], RESET['sha'], RESET['save']
CONTROL, STATUS = 0x1ffe, 0x2000
MINIMUM = 10_000_000_000
PREFIX = '[POWER] request=shutdown stage='
EXECUTE = PREFIX+'execute method=acpi-s5 port=0x0 polls=1000000'
FIRMWARE = PREFIX+'execute method=uefi-shutdown port=0x0 polls=0'
EXTRA = [PREFIX+'fallback method=acpi-s5 reason=no-effect polls=1000000', EXECUTE,
         PREFIX+'fallback method=uefi-shutdown reason=no-effect polls=0', FIRMWARE]


def aperture(control, status):
    raw = bytearray(RESET['BEFORE'])
    struct.pack_into('<H',raw,CONTROL,control)
    struct.pack_into('<H',raw,STATUS,status)
    return bytes(raw)


# Initial SCI_EN=1, SLP_EN=0, nonzero SLP_TYP. Q35's AML selects S5 type 0.
# Unrelated bits, including both bytes of the event enable word, must survive.
BEFORE = aperture(0x5aa5, 0xc3c3)
FIRST = aperture(0x62a5, 0x8000)
CONSUMED = aperture(0x42a5, 0x43c3)
SECOND = aperture(0x62a5, 0x43c3)


def make_loader(args, receipt, inputs):
    base = TEST['ADAPTER'].read_text()
    stem = 'static BOOLEAN reduced_handoff('
    check(base.count(stem) == 1, 'unexpected EFI adapter')
    lo = base.index('    UINT32 size = 268, flags = ')
    hi = base.index('    seal_bytes(f, size, 9);',lo)
    patch = '''    UINT32 size = 244;
    if (get_u32(f + 56) != 0x600 || get_u32(f + 64) != 0x604 ||
        get_u32(f + 60) || get_u32(f + 68) || f[88] != 4 || f[89] != 2 ||
        get_u32(f + 148) != 0x2001 || get_u32(f + 152) != 0x600 || get_u32(f + 156) ||
        get_u32(f + 172) != 0x1001 || get_u32(f + 176) != 0x604 || get_u32(f + 180) ||
        !find_witness()) return FALSE;
    SetMem(f + 56, 4, 0);
    SetMem(f + 64, 4, 0);
    UINT64 control = witness + 0x1ffe, event = witness + 0x2000;
    f[148] = f[172] = 0;
    f[151] = f[175] = 2;
    CopyMem(f + 152, &event, 8);
    CopyMem(f + 176, &control, 8);
'''
    code = (base[:lo] + patch + base[hi:]).replace(stem, RESET['PROBE'] + stem)
    append = RESET['APPEND'].replace('    if (mode == 0x33) return EFI_SUCCESS;\n', '')
    append = append.replace('extra->NumberOfPages = 256;', 'extra->NumberOfPages = mode == 0x33 ? 2 : 256;')
    adapter = args.output/TEST['ADAPTER'].name
    adapter.write_text(code.replace('HOBRED01','HOBPM101')+append)
    receipt['adapter'] = sha(adapter)
    namespace = TEST['build'].__globals__
    namespace['ADAPTER'] = adapter
    try:
        image, hashes = TEST['build'](args, receipt, inputs)
    finally:
        namespace['ADAPTER'] = TEST['ADAPTER']
    for key in ('reduced', 'reduced_image', 'reduced_payload'):
        receipt[key.replace('reduced','fixture')] = receipt.pop(key)
    return image, hashes


def readback(folder, capture, root, regions, targets):
    """Compare every changed ACPI byte with a fresh copy derived from OVMF."""
    rsdp, = struct.unpack_from('<Q', (folder/'original.bin').read_bytes(), 40)
    xsdt, fadt = rsdp + 4096, rsdp + 8192
    check(not rsdp % 4096 and any(lo <= rsdp and hi >= fadt+4096 and kind == 9
          for lo, hi, kind in regions), 'missing private ACPI pages')
    magic, original = struct.unpack('<8sQ', capture('fixture', rsdp+64, 16))
    check(magic == b'HOBPM101', 'wrong ACPI adapter')

    def load(label, addr, size):
        check((addr+size <= rsdp or addr >= fadt+4096) and
              any(lo <= addr and hi >= addr+size and kind in (4, 6, 9, 10)
                  for lo, hi, kind in regions), 'unsafe source table')
        raw = bytearray(capture('ovmf-'+label, addr, size))
        check(sum(raw) % 256 == 0, 'original checksum')
        return raw

    rows = UEFI['BOARD']['acpi']['firmware'](capture, root, regions)
    item, = [row for row in rows if row[1] == 'FACP']
    check(tuple(item[2:]) == (fadt, 244, 3), 'unexpected PM1 FADT')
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
    check(struct.unpack_from('<4I', f, 56) == (0x600,0,0x604,0) and
          struct.unpack_from('<4BQ', f, 148) == (1,32,0,0,0x600) and
          struct.unpack_from('<4BQ', f, 172) == (1,16,0,0,0x604) and
          f[88:90] == bytes([4,2]), 'unexpected Q35 PM1 declarations')
    struct.pack_into('<I', f, 56, 0)
    struct.pack_into('<I', f, 64, 0)
    struct.pack_into('<4BQ', f, 148, 0,32,0,2,targets[1])
    struct.pack_into('<4BQ', f, 172, 0,16,0,2,targets[0])
    f[9] = (f[9] - sum(f)) & 255
    check(f == (folder/f'sdt-{slot}.bin').read_bytes(), 'unexpected FADT delta')
    dsdt, = struct.unpack_from('<Q', f, 140)
    return dict(original=[original, orig_x, orig_f], copy=[rsdp, xsdt, fadt],
                gas=(f[172:184]+f[148:160]).hex(), dsdt=dsdt, dsdt_sha256=sha(folder/'dsdt.bin'))


class Fixture(TEST['Fixture']):
    def __init__(self, hashes, source, mapped):
        super().__init__('shutdown', hashes, source, False)
        self.mapped = mapped
        self.mode, self.pages = (0x44, 256) if mapped else (0x33, 2)
        if mapped:
            self.planned = 'acpi-s5 port=0x0'
            self.executed = self.planned+' polls=1000000'
        else:
            self.planned = 'uefi-shutdown port=0x0 reason=target-unavailable'
            self.executed = 'uefi-shutdown port=0x0 polls=0'

    def options(self, folder, inputs):
        opts = super().options(folder, inputs)
        self.path = folder/'witness.bin'
        self.path.write_bytes(BEFORE)
        self.trace = folder/'access.log'
        return opts + ['-trace','enable=memory_region_ops_write,file=access.log',
                       '-chardev', 'null,id=mode',
                       '-device', f'isa-debugcon,iobase=0xa42,readback={self.mode:#x},chardev=mode',
                       '-object', 'memory-backend-file,id=probe,share=on,mem-path=witness.bin,size=1M',
                       '-device', 'ivshmem-plain,id=witness,addr=0x7,memdev=probe']

    def inspect(self, folder, data, capture, root, regions):
        self.ports(False)
        self.offset = self.trace.stat().st_size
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
        targets = (base + CONTROL, base + STATUS)
        result = readback(folder, capture, root, regions, targets)
        check(data.splitlines().count(f"[AML] kind=DSDT physical={result['dsdt']:#x} status=ok") == 1,
              'AML address differs from original DSDT')
        self.tables.append(dict(**result, control=targets[0], status=targets[1], pages=self.pages,
                                runtime=UEFI['runtime'](folder, capture, False, data)))


class PM1Monitor(POWER['Monitor']):
    def guest_event(self, role, deadline):
        check(role == 'shutdown', 'wrong observer')
        # The only host writes after launch are to the two simulated words
        # in this guest's private BAR. Require the entire first result before
        # modeling hardware consumption. Never write a requested SLP_EN bit.
        with (self.folder/'witness.bin').open('r+b') as backend, \
             mmap.mmap(backend.fileno(), 0, access=mmap.ACCESS_WRITE) as bar:
            while True:
                POWER['remaining'](deadline)
                if struct.unpack_from('<H', bar, CONTROL)[0] == 0x62a5:
                    break
                time.sleep(.001)
            raw = bar[:]
            first = time.monotonic_ns() - self.start
            check(raw == FIRST, 'unexpected initial request')
            (self.folder/'first.bin').write_bytes(raw)
            marker = EXECUTE.encode()+b'\r\n'
            wire = self.log.read_bytes()
            check(wire.count(marker) == 1 and wire.endswith(marker), 'first request marker')
            # WAK_STS is write-one-to-clear. Keep a different sentinel in
            # PM1_STS to detect any second acknowledgement by the guest.
            struct.pack_into('<H', bar, STATUS, 0xc3c3 & ~0x8000)
            struct.pack_into('<H', bar, CONTROL, 0x62a5 & ~0x2000)
            check(bar[:] == CONSUMED, 'device response not visible')
            samples = []
            while True:
                POWER['remaining'](deadline)
                prior = time.monotonic_ns() - self.start
                value, status = struct.unpack_from('<HH',bar,CONTROL)
                after = time.monotonic_ns() - self.start
                check(status == 0x43c3, 'repeated wake acknowledgement')
                if value == 0x62a5:
                    check(samples and samples[-1]['before_ns'] - first >= MINIMUM,
                          'premature second SLP_EN')
                    check(bar[:] == SECOND, 'unexpected second request')
                    check(self.log.read_bytes().count(marker) == 2, 'second request marker missing')
                    break
                check(value == 0x42a5, 'unrelated control bits changed')
                if (not samples or prior - samples[-1]['before_ns'] >= 1_000_000_000 or
                    (prior - first >= MINIMUM and samples[-1]['before_ns'] - first < MINIMUM)):
                    check(self.log.read_bytes() == wire, 'early retry marker')
                    samples.append(dict(before_ns=prior, after_ns=after, control=value, status=status))
                time.sleep(.001)
        save(self.folder/'delay.json', dict(first_visible_ns=first, both_visible_ns=after,
             lower_bound_ns=samples[-1]['before_ns']-first, serial=len(wire), samples=samples))
        return super().guest_event(role,deadline)


def power_proof(boot, tail, role, smp, baseline, fixture):
    check(not baseline and role == 'shutdown', 'wrong PM1 role')
    if not fixture.mapped:
        return POWER['power_proof'](boot,tail,role,smp,baseline,fixture)
    suffix = '\n'.join(EXTRA)+'\n'
    check(tail.endswith(suffix), 'wrong retry or firmware sequence '+repr(tail[-440:]))
    primary = tail[:-len(suffix)]
    proof = POWER['power_proof'](boot,primary,role,smp,baseline,fixture)
    check(primary.endswith(EXECUTE+'\n'), 'unexpected data after first attempt')
    proof['markers'].extend(EXTRA)
    return proof


def check_delay(folder, row, delay):
    first, both = delay['first_visible_ns'], delay['both_visible_ns']
    last = first
    for sample in delay['samples']:
        check(last < sample['before_ns'] <= sample['after_ns'] < both and
              sample['control'] == 0x42a5 and sample['status'] == 0x43c3, 'wrong delay sample')
        last = sample['after_ns']
    check(row['boots'][0]['complete_ns'] < first < both < row['closed_ns'] and
          MINIMUM <= delay['lower_bound_ns'] == delay['samples'][-1]['before_ns'] - first and
          row['proof']['action_ns'] >= delay['lower_bound_ns'], 'unproven retry interval')
    wire = (folder/'console.log').read_bytes()
    marker = EXECUTE.encode()+b'\r\n'
    check(wire.index(marker)+len(marker) == delay['serial'], 'delayed marker mismatch')


def finish(fixture, row):
    folder = fixture.folder
    check(fixture.path.read_bytes() == (SECOND if fixture.mapped else BEFORE),
          'wrong aperture state on exit')
    result = dict(witness=sha(fixture.path), ports=fixture.ports(False), trace=sha(fixture.trace))
    if fixture.mapped:
        check((folder/'first.bin').read_bytes() == FIRST, 'missing first request')
        delay = json.loads((folder/'delay.json').read_text())
        check_delay(folder, row, delay)
        result.update(delay=delay, first=sha(folder/'first.bin'))
    # Neither the classic event port nor the real Q35 control port may
    # be touched by the MMIO path. Only the final EFI call uses 0x604.
    serial = re.compile(rb" addr 0x3f8 value 0x([0-9a-f]+) size 1 name 'serial'$")
    write = re.compile(rb"memory_region_ops_write cpu (\d+) mr 0x[0-9a-f]+ addr "
                       rb"0x604 value 0x([0-9a-f]+) size 2 name 'acpi-cnt'$")
    uart, stores = bytearray(), []
    with fixture.trace.open('rb') as stream:
        for line in stream:
            if b' addr 0x3f8 ' in line:
                match = serial.search(line)
                if match:
                    uart.append(int(match[1],16))
            elif stream.tell()-len(line) >= fixture.offset and re.search(rb' addr 0x60[04] ',line):
                match = write.search(line)
                check(match and uart.endswith(FIRMWARE.encode()+b'\r\n'), 'unexpected legacy PM1 write')
                stores.append(dict(cpu=int(match[1]), value=int(match[2],16)))
    check([s['value'] for s in stores] == [1,0x2001] and stores[0]['cpu'] == stores[1]['cpu'],
          'missing OVMF power-off sequence')
    return dict(**result, firmware=stores, offset=fixture.offset)


def run(args, receipt):
    tools = [*BUILD['READERS'], Path(__file__), TEST['ADAPTER'], HERE/'test-reset-mmio-guest.py',
             HERE/'test-reduced-power.py', HERE/'test-platform-power.py', HERE/'test-uefi-power.py',
             HERE/'memory_evidence.py', Path(shutil.which('qemu-system-x86_64'))]
    receipt['tools'] = {p.name:sha(p) for p in tools}
    inputs = BUILD['inventory'](args.source)
    save(args.output/'inputs.json', inputs)
    image, hashes = make_loader(args, receipt, inputs)
    for mapped in (True, False):
        dest = args.output/('mapped' if mapped else 'missing-status')
        dest.mkdir()
        opts = argparse.Namespace(output=dest, image=image, firmware=args.firmware,
                                  smp=args.smp, baseline=False)
        fixture = Fixture(hashes, receipt['source'], mapped)
        namespace = POWER['collect'].__globals__
        previous = namespace['power_proof'], namespace['Monitor']
        try:
            namespace['power_proof'] = power_proof
            if mapped:
                namespace['Monitor'] = PM1Monitor
            row = POWER['collect'](opts, 'shutdown', fixture)
        finally:
            namespace['power_proof'],namespace['Monitor'] = previous
        check(len(fixture.tables) == len(row['boots']) == 1 and
              receipt['fixture_image'] == sha(image) == row['inputs']['disk.img'],
              'changed disk or missing table observation')
        receipt['rows'].append(dict(**row, mapped=mapped, tables=fixture.tables, evidence=finish(fixture,row)))
    a,b = receipt['rows']
    check(a['uuid'] != b['uuid'] and a['tables'][0]['gas'] == b['tables'][0]['gas'] and
          sha(args.image) == receipt['image'] and BUILD['inventory'](args.source) == inputs and
          receipt['tools'] == {p.name:sha(p) for p in tools}, 'input drift or mismatched controls')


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
    receipt = dict(hardware=False, smp=args.smp, image=sha(args.image), synthetic_pm1_mmio=True, rows=[])
    limit = resource.getrlimit(resource.RLIMIT_FSIZE)
    cap = 128 << 20 if limit[0] == resource.RLIM_INFINITY else min(128 << 20, limit[0])
    try:
        resource.setrlimit(resource.RLIMIT_FSIZE, (cap, limit[1]))
        run(args, receipt)
    except Exception as exc:
        save(args.output/'refusal.json', dict(**receipt, status='REFUSED', error=str(exc)))
        raise
    finally:
        resource.setrlimit(resource.RLIMIT_FSIZE, limit)
    receipt['status'] = 'PASS_PM1_MMIO_GUEST'
    save(args.output/'receipt.json', receipt)
    print(receipt['status'], sha(args.output/'receipt.json'))


if __name__ == '__main__':
    main()
