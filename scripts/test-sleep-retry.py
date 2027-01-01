#!/usr/bin/env python3
"""Observe a delayed ACPI PM1 sleep retry followed by guest UEFI shutdown.

Only the private loader redirects the two PM1a control declarations. A
readable byte pair keeps SCI_EN set but never powers off the VM. The host
measures a lower bound between enabled writes with its own monotonic clock.
The stock guest and the retry guest must use the same production kernel.
"""
import argparse
from copy import deepcopy
import json
import os
from pathlib import Path
import re
import resource
import runpy
import shutil
import struct
import time

HERE = Path(__file__).resolve().parent
LOADER = runpy.run_path(str(HERE/'test-reduced-power.py'))
POWER, BUILD, UEFI = LOADER['POWER'], LOADER['BUILD'], LOADER['UEFI']
check, sha, save = POWER['check'], POWER['sha'], POWER['save']
PREFIX = '[POWER] request=shutdown stage='
EXECUTE = PREFIX+'execute method=acpi-s5 port=0xa40 polls=1000000'
FIRMWARE = PREFIX+'execute method=uefi-shutdown port=0x0 polls=0'
EXTRA = [PREFIX+'fallback method=acpi-s5 reason=no-effect polls=1000000',
         EXECUTE, PREFIX+'fallback method=uefi-shutdown reason=no-effect polls=0', FIRMWARE]
MINIMUM = 10_000_000_000
# The debug ports read as 0x5aa5, with SCI_EN and several unrelated bits set.
# Q35's S5 is type 0. Clear only SLP_TYP, then assert SLP_EN twice in total.
FIRST = bytes.fromhex('a5 42 a5 62')
FINAL = FIRST + bytes.fromhex('a5 62')


def build(args, receipt, inputs):
    adapter = LOADER['ADAPTER']
    header = args.output/adapter.name
    raw = adapter.read_text()
    start = raw.index('    UINT32 size = 268, flags = ')
    end = raw.index('    seal_bytes(f, size, 9);', start)
    update = '''    UINT32 size = 244;
    if (get_u32(f + 64) != 0x604 || get_u32(f + 68) || f[89] != 2 ||
        get_u32(f + 172) != 0x1001 || get_u32(f + 176) != 0x604 ||
        get_u32(f + 180) || get_u32(f + 56) != 0x600 || f[88] != 4)
        return FALSE;
    f[64] = f[176] = 0x40;
    f[65] = f[177] = 0x0a;
'''
    header.write_text((raw[:start]+update+raw[end:]).replace('HOBRED01', 'HOBS5R01'))
    receipt['adapter'] = sha(header)
    namespace = LOADER['build'].__globals__
    try:
        namespace['ADAPTER'] = header
        image, hashes = LOADER['build'](args, receipt, inputs)
    finally:
        namespace['ADAPTER'] = adapter
    receipt['retry'] = receipt.pop('reduced')
    receipt['retry_image'] = receipt.pop('reduced_image')
    receipt['retry_payload'] = receipt.pop('reduced_payload')
    return image, hashes


def check_copy(folder, capture, root, regions):
    rows = UEFI['BOARD']['acpi']['firmware'](capture, root, regions)
    entry, = [r for r in rows if r[1] == 'FACP']
    rsdp, = struct.unpack_from('<Q', (folder/'original.bin').read_bytes(), 40)
    xsdt, fadt = rsdp+4096, rsdp+8192
    check(tuple(entry[2:]) == (fadt, 244, 3) and not rsdp % 4096 and
          any(lo <= rsdp and hi >= fadt+4096 and kind == 9 for lo,hi,kind in regions),
          'missing private ACPI pages or wrong FADT')
    marker, old = struct.unpack('<8sQ', capture('fixture',rsdp+64,16))
    check(marker == b'HOBS5R01', 'wrong isolated loader')

    def original(name, addr, size):
        check((addr+size <= rsdp or addr >= fadt+4096) and
              any(lo <= addr and hi >= addr+size and kind in (4,6,9,10) for lo,hi,kind in regions),
              'original table not separately reserved')
        raw = bytearray(capture('ovmf-'+name,addr,size))
        check(not sum(raw) % 256, 'bad original checksum '+name)
        return raw

    r = original('rsdp',old,36)
    old_x, = struct.unpack_from('<Q',r,24)
    struct.pack_into('<IIQ',r,16,0,36,xsdt)
    r[8] = (r[8]-sum(r[:20])) & 255
    r[32] = (r[32]-sum(r)) & 255
    check(r == root, 'unexpected RSDP difference')
    x = original('xsdt',old_x,36+8*len(rows))
    old_f, = struct.unpack_from('<Q',x,36+8*entry[0])
    struct.pack_into('<Q',x,36+8*entry[0],fadt)
    x[9] = (x[9]-sum(x)) & 255
    check(x == (folder/'xsdt.bin').read_bytes(), 'unexpected XSDT difference')
    f = original('fadt',old_f,244)
    check(struct.unpack_from('<4sIB',f) == (b'FACP',244,3) and
          struct.unpack_from('<4I',f,56) == (0x600,0,0x604,0) and f[88:90] == b'\x04\x02' and
          struct.unpack_from('<4BQ',f,172) == (1,16,0,0,0x604) and not f[114] & 16,
          'unexpected OVMF sleep controls')
    struct.pack_into('<I',f,64,0xa40)
    struct.pack_into('<Q',f,176,0xa40)
    f[9] = (f[9]-sum(f)) & 255
    check(f == (folder/f'sdt-{entry[0]}.bin').read_bytes(), 'unexpected FADT difference')


class RetryFixture(LOADER['Fixture']):
    def __init__(self, hashes, source):
        super().__init__('shutdown', hashes, source, False)
        self.plan = POWER['PLAN'].replace('pm1a=0x604','pm1a=0xa40')
        self.planned = 'acpi-s5 port=0xa40'
        self.executed = self.planned+' polls=1000000'

    def options(self, folder, inputs):
        self.trace = folder/'access.log'
        opts = super().options(folder, inputs)
        return opts + ['-trace','enable=memory_region_ops_write,file=access.log']

    def inspect(self, folder, data, capture, root, regions):
        self.ports(False)
        self.offset = self.trace.stat().st_size
        self.tables.append(UEFI['runtime'](folder,capture,log=data))
        check_copy(folder,capture,root,regions)


class DelayMonitor(POWER['Monitor']):
    def guest_event(self, role, deadline):
        # The first time is taken AFTER the enabled value became visible.
        # The second time is taken BEFORE proving it was still the only one.
        # Scheduling latency can reduce the measured bound, never inflate it.
        check(role == 'shutdown', 'wrong delay observer')
        path = self.folder/'order.bin'
        first = held = None
        samples = []
        while True:
            POWER['remaining'](deadline)
            prior = time.monotonic_ns() - self.start
            raw = path.read_bytes()
            now = time.monotonic_ns() - self.start
            check(FINAL.startswith(raw), 'unexpected control stream '+raw.hex())
            if raw == FIRST:
                if first is None:
                    first = now
                held = prior
                if (not samples or prior - samples[-1]['before_ns'] >= 1_000_000_000 or
                    (prior - first >= MINIMUM and samples[-1]['before_ns'] - first < MINIMUM)):
                    wire = self.log.read_bytes()
                    check(wire.endswith(EXECUTE.encode()+b'\r\n') and
                          wire.count(EXECUTE.encode()+b'\r\n') == 1, 'early retry marker')
                    samples.append(dict(before_ns=prior, after_ns=now, stream=raw.hex(),
                                        serial=len(wire)))
            elif len(raw) > len(FIRST):
                check(first is not None and held - first >= MINIMUM, 'premature second enable')
                if raw == FINAL:
                    last = samples[-1]['before_ns']
                    save(self.folder/'delay.json', dict(first_visible_ns=first, still_single_ns=last,
                         both_visible_ns=now, lower_bound_ns=last-first, samples=samples))
                    break
            time.sleep(.001)
        return super().guest_event(role, deadline)


def power_proof(boot, tail, role, smp, baseline, fixture):
    check(not baseline and role == 'shutdown', 'wrong retry role')
    suffix = '\n'.join(EXTRA)+'\n'
    check(tail.endswith(suffix), 'wrong retry or firmware sequence '+repr(tail[-440:]))
    primary = tail[:-len(suffix)]
    proof = POWER['power_proof'](boot,primary,role,smp,baseline,fixture)
    check(primary.endswith(EXECUTE+'\n'), 'unexpected data after first attempt')
    proof['markers'].extend(EXTRA)
    return proof


def check_delay(row, delay, raw):
    samples = delay['samples']
    check(MINIMUM <= delay['lower_bound_ns'] == delay['still_single_ns'] - delay['first_visible_ns']
          and delay['first_visible_ns'] == samples[0]['after_ns']
          and delay['still_single_ns'] == samples[-1]['before_ns']
          and row['boots'][0]['complete_ns'] < delay['first_visible_ns'] <
          delay['still_single_ns'] < delay['both_visible_ns'] < row['closed_ns'] and
          row['proof']['action_ns'] >= delay['lower_bound_ns'], 'unproven retry delay')
    last = row['boots'][0]['complete_ns']
    marker = EXECUTE.encode()+b'\r\n'
    end = raw.index(marker)+len(marker)
    for sample in samples:
        check(last < sample['before_ns'] <= sample['after_ns'] < delay['both_visible_ns'] and
              sample['stream'] == FIRST.hex() and sample['serial'] == end, 'invalid retry sample')
        last = sample['after_ns']


def trace(fixture, row):
    folder = fixture.folder
    delay = json.loads((folder/'delay.json').read_text())
    check_delay(row, delay, (folder/'console.log').read_bytes())
    check((folder/'control.bin').read_bytes() == FINAL[::2] and
          (folder/'status.bin').read_bytes() == FINAL[1::2] and
          (folder/'order.bin').read_bytes() == FINAL, 'wrong control bytes')
    serial = re.compile(rb" addr 0x3f8 value 0x([0-9a-f]+) size 1 name 'serial'$")
    write = re.compile(rb"memory_region_ops_write cpu (\d+) mr 0x[0-9a-f]+ addr "
                       rb"0x(a40|a41|600|604) value 0x([0-9a-f]+) size (\d+) name '([^']+)'$")
    uart, stores = bytearray(), []
    with fixture.trace.open('rb') as stream:
        for line in stream:
            if b' addr 0x3f8 ' in line:
                match = serial.search(line)
                if match:
                    uart.append(int(match[1],16))
            elif stream.tell()-len(line) >= fixture.offset and re.search(rb' addr 0x(a4[01]|60[04]) ',line):
                match = write.search(line)
                check(match, 'unexpected access '+repr(line))
                port = int(match[2],16)
                expected = FIRMWARE if port == 0x604 else EXECUTE
                check(uart.endswith(expected.encode()+b'\r\n'), 'write before execution marker')
                stores.append(dict(cpu=int(match[1]), port=port, value=int(match[3],16),
                                   width=int(match[4]), device=match[5].decode(),
                                   records=uart.count(EXECUTE.encode()+b'\r\n')))
    # The original Q35 PM1 is untouched until OVMF receives the request.
    # This OVMF preserves SCI_EN in both its type and enable writes.
    check([(s['port'],s['value'],s['width'],s['records'],s['device']) for s in stores] ==
          [(0x600,0x8000,2,1,'acpi-evt')] +
          [(0xa40+i%2,value,1,1+int(i>=4),'isa-debugcon') for i,value in enumerate(FINAL)] +
          [(0x604,1,2,2,'acpi-cnt'), (0x604,0x2001,2,2,'acpi-cnt')] and
          len({s['cpu'] for s in stores}) == 1,
          'unexpected PM1 writes '+repr(stores))
    return dict(stores=stores, delay=delay, trace=sha(fixture.trace), offset=fixture.offset,
                channels={n:sha(folder/n) for n in ('control.bin','status.bin','order.bin','delay.json')})


def negative_replays(folder, row, fixture):
    """Keep the wire boundaries consistent while testing the second request."""
    records = [json.loads(s) for s in (folder/'qmp.jsonl').read_text().splitlines()]
    raw = (folder/'console.log').read_bytes()
    marker = (EXECUTE+'\r\n').encode()
    previous = (EXTRA[0]+'\r\n').encode()
    check(raw.count(marker) == 2 and previous+marker in raw, 'invalid reference')
    results = {}
    for label, record, replacement in [('omitted',marker,b''),('duplicate',marker,marker*2),
                                       ('reordered',previous+marker,marker+previous),
                                       ('bare-lf',marker,marker[:-2]+b'\n')]:
        begin = raw.rindex(record)
        end = begin+len(record)
        changed = raw[:begin]+replacement+raw[end:]
        shifted = deepcopy(records)
        for item in shifted:
            if item['serial'] >= end:
                item['serial'] += len(replacement)-len(record)
        try:
            POWER['replay'](row,shifted,changed,4,False,fixture)
        except RuntimeError as exc:
            expected = ('missing, incomplete or duplicate wire record' if label == 'bare-lf'
                        else 'wrong retry or firmware sequence')
            check(str(exc).startswith(expected), 'unrelated refusal '+str(exc))
            results[label] = expected
        else:
            raise RuntimeError('accepted '+label)
    changed = json.loads((folder/'delay.json').read_text())
    changed['lower_bound_ns'] = MINIMUM-1
    changed['still_single_ns'] = changed['first_visible_ns']+MINIMUM-1
    changed['samples'][-1]['before_ns'] = changed['still_single_ns']
    try:
        check_delay(row, changed, raw)
    except RuntimeError as exc:
        check(str(exc) == 'unproven retry delay', 'unrelated delay refusal')
        results['one-ns-short'] = str(exc)
    else:
        raise RuntimeError('accepted early retry')
    return results


def run(args, receipt):
    tools = [*BUILD['READERS'], Path(__file__), LOADER['ADAPTER'], HERE/'test-reduced-power.py',
             HERE/'test-platform-power.py', HERE/'test-uefi-power.py', HERE/'memory_evidence.py',
             Path(shutil.which('qemu-system-x86_64'))]
    receipt['tools'] = {p.name:sha(p) for p in tools}
    receipt['production_image'] = sha(args.image)
    inputs = BUILD['inventory'](args.source)
    save(args.output/'inputs.json', inputs)
    image, hashes = build(args, receipt, inputs)
    for label,disk,fixture in [('stock',args.image,None),
                               ('retry',image,RetryFixture(hashes,receipt['source']))]:
        dest = args.output/label
        dest.mkdir()
        opts = argparse.Namespace(image=disk, output=dest, firmware=args.firmware,
                                  smp=4, baseline=False)
        namespace = POWER['collect'].__globals__
        previous = namespace['power_proof'], namespace['Monitor']
        try:
            if fixture:
                namespace['power_proof'] = power_proof
                namespace['Monitor'] = DelayMonitor
            row = POWER['collect'](opts,'shutdown',fixture)
            if fixture:
                row['negative_replays'] = negative_replays(dest/'shutdown',row,fixture)
        finally:
            namespace['power_proof'],namespace['Monitor'] = previous
        expected = receipt['retry_image'] if fixture else receipt['production_image']
        check(row['image_source'] == receipt['source'] and row['inputs']['kernel.elf'] == hashes['kernel.elf']
              and row['inputs']['disk.img'] == sha(disk) == expected, 'guest payload changed')
        if fixture:
            row.update(trace=trace(fixture,row), attributes=fixture.tables)
        LOADER['compact'](dest/'shutdown/disk.img')
        receipt['rows'].append(dict(**row,profile=label))
    check(receipt['rows'][0]['uuid'] != receipt['rows'][1]['uuid'] and
          BUILD['inventory'](args.source) == inputs and sha(args.image) == receipt['production_image']
          and receipt['tools'] == {p.name:sha(p) for p in tools}, 'input drift or duplicate guest')


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--image', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--firmware', type=Path, default=Path('/usr/share/OVMF'))
    parser.add_argument('--boot-menu', action='store_true')
    args = parser.parse_args()
    args.image = args.image.resolve(strict=True)
    check(args.image.is_file() and args.image.stat().st_size == 64*1024*1024, 'expected 64 MiB FAT image')
    args.source = args.image.parent
    args.firmware = args.firmware.resolve(strict=True)
    args.output = args.output.resolve()
    args.shutdown_only = True
    os.umask(0o077)
    args.output.mkdir(parents=True)
    receipt = dict(smp=4, hardware=False, rows=[])
    limit = resource.getrlimit(resource.RLIMIT_FSIZE)
    cap = 128 << 20
    if limit[0] != resource.RLIM_INFINITY:
        cap = min(cap, limit[0])
    try:
        resource.setrlimit(resource.RLIMIT_FSIZE, (cap, limit[1]))
        run(args, receipt)
    except Exception as exc:
        save(args.output/'refusal.json', dict(**receipt,status='REFUSED',error=str(exc)))
        raise
    finally:
        resource.setrlimit(resource.RLIMIT_FSIZE, limit)
    receipt['status'] = 'PASS_SLEEP_RETRY'
    save(args.output/'receipt.json', receipt)
    print(receipt['status'], sha(args.output/'receipt.json'))


if __name__ == '__main__':
    main()
