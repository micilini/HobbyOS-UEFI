#!/usr/bin/env python3
"""Observe two ineffective ACPI port writes and the final EFI restart.

The guest loader hands off a private FADT that redirects the advertised
reset port to a QEMU byte sink. OVMF retains its real reset service.
Compare the same production kernel with the original loader and tables.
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

HERE = Path(__file__).resolve().parent
LOADER = runpy.run_path(str(HERE/'test-reduced-power.py'))
POWER, BUILD, UEFI = LOADER['POWER'], LOADER['BUILD'], LOADER['UEFI']
check, sha, save = POWER['check'], POWER['sha'], POWER['save']
PREFIX = '[POWER] request=restart stage='
EXECUTE = PREFIX+'execute method=acpi-reset port=0xa43 polls=1000000'
FIRMWARE = PREFIX+'execute method=uefi-reset port=0x0 polls=0'
EXTRA = [PREFIX+'fallback method=acpi-reset reason=no-effect polls=1000000',
         EXECUTE, PREFIX+'fallback method=uefi-reset reason=no-effect polls=0', FIRMWARE]


def build(args, receipt, inputs):
    # Reuse the isolated ACPI page copy, guarding its new port with a
    # third QEMU signature. Keep the original FADT's reset value and width.
    adapter = LOADER['ADAPTER']
    header = args.output/adapter.name
    raw = adapter.read_text()
    start = raw.index('    UINT32 size = 268, flags = ')
    end = raw.index('    seal_bytes(f, size, 9);', start)
    update = '''    UINT32 size = 244;
    if (probe_byte(0xa43) != 0xc3 || !(get_u32(f + 112) & (1u << 10)) ||
        f[116] != 1 || f[117] != 8 || f[118] || f[119] > 1 ||
        get_u32(f + 120) != 0xcf9 || get_u32(f + 124) || f[128] != 15)
        return FALSE;
    f[120] = 0x43;
    f[121] = 0x0a;
'''
    header.write_text((raw[:start]+update+raw[end:]).replace('HOBRED01', 'HOBTRY01'))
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
    slots = [(i,pa,size,rev) for i,tag,pa,size,rev in rows if tag == 'FACP']
    check(len(slots) == 1 and slots[0][2:] == (244,3), 'wrong copied FADT')
    index, fadt, _, _ = slots[0]
    rsdp, = struct.unpack_from('<Q', (folder/'original.bin').read_bytes(), 40)
    xsdt, = struct.unpack_from('<Q', root, 24)
    check(rsdp % 4096 == 0 and xsdt == rsdp+4096 and fadt == xsdt+4096 and
          any(lo <= rsdp and hi >= fadt+4096 and kind == 9 for lo,hi,kind in regions),
          'missing private ACPI reclaim pages')
    marker, old = struct.unpack('<8sQ', capture('fixture',rsdp+64,16))
    check(marker == b'HOBTRY01', 'wrong isolated loader')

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
    old_f, = struct.unpack_from('<Q',x,36+8*index)
    struct.pack_into('<Q',x,36+8*index,fadt)
    x[9] = (x[9]-sum(x)) & 255
    check(x == (folder/'xsdt.bin').read_bytes(), 'unexpected XSDT difference')
    f = original('fadt',old_f,244)
    space,width,offset,access,addr,value = struct.unpack_from('<4BQB',f,116)
    check((space,width,offset,addr,value) == (1,8,0,0xcf9,15) and access <= 1 and
          f[113] & 4 and not f[109] & 2 and not f[114] & 16, 'unexpected reset or 8042')
    struct.pack_into('<Q',f,120,0xa43)
    f[9] = (f[9]-sum(f)) & 255
    check(f == (folder/f'sdt-{index}.bin').read_bytes(), 'FADT changed beyond port and checksum')


class RetryFixture(UEFI['Fixture']):
    def __init__(self, hashes, source):
        super().__init__('restart', dict(hashes=hashes, source=source))
        self.plan = POWER['PLAN'].replace('port=0xcf9','port=0xa43')
        self.planned = 'acpi-reset port=0xa43'
        self.executed = self.planned+' polls=1000000'
        self.offsets = []

    def options(self, folder, inputs):
        self.sink = folder/'writes.bin'
        self.trace = folder/'access.log'
        args = super().options(folder,inputs)
        for name,port,value in [('control',0xa40,0xa5),('status',0xa41,0x5a),('sink',0xa43,0xc3)]:
            backend = 'file,id=sink,path=writes.bin' if name == 'sink' else 'null,id='+name
            args += ['-chardev', backend, '-device',
                     f'isa-debugcon,iobase={port:#x},readback={value:#x},chardev={name}']
        return args + ['-trace','enable=memory_region_ops_write,file=access.log']

    def inspect(self, folder, data, capture, root, regions):
        check(self.sink.read_bytes() == (b'\x0f\x0f' if self.offsets else b''), 'wrong reset bytes')
        self.offsets.append(self.trace.stat().st_size)
        self.attributes.append(UEFI['runtime'](folder,capture,log=data))
        check_copy(folder,capture,root,regions)


def trace(fixture):
    before,after = fixture.offsets
    check(0 < before < after <= fixture.trace.stat().st_size, 'invalid trace interval')
    uart, stores = bytearray(), []
    serial = re.compile(rb" addr 0x3f8 value 0x([0-9a-f]+) size 1 name 'serial'$")
    write = re.compile(rb"memory_region_ops_write cpu (\d+) mr 0x[0-9a-f]+ addr 0x(a43|cf9) "
                       rb"value 0x([0-9a-f]+) size 1 name '([^']+)'$")
    with fixture.trace.open('rb') as stream:
        for line in stream:
            if b' addr 0x3f8 ' in line:
                match = serial.search(line)
                if match:
                    uart.append(int(match[1],16))
            elif b' addr 0xa43 ' in line or b' addr 0xcf9 ' in line:
                event = write.search(line)
                pos = stream.tell()-len(line)
                check(event and before <= pos < after, 'unexpected reset write')
                expected = EXECUTE if event[2] == b'a43' else FIRMWARE
                check(uart.endswith(expected.encode()+b'\r\n'), 'write preceded its execution record')
                stores.append(dict(position=pos, cpu=int(event[1]), port=int(event[2],16),
                                   value=int(event[3],16), device=event[4].decode(),
                                   records=uart.count(EXECUTE.encode()+b'\r\n')))
    check([(r['port'],r['value'],r['records'],r['device']) for r in stores] ==
          [(0xa43,15,1,'isa-debugcon'),(0xa43,15,2,'isa-debugcon'),
           (0xcf9,6,2,'lpc-reset-control')] and
          len({r['cpu'] for r in stores}) == 1 and fixture.sink.read_bytes() == b'\x0f\x0f',
          'expected two separate ACPI requests then OVMF reset '+repr(stores))
    return dict(stores=stores, offsets=fixture.offsets, log=sha(fixture.trace), sink=sha(fixture.sink))


def power_proof(boot, tail, role, smp, baseline, fixture):
    check(not baseline and role == 'restart', 'wrong retry role')
    suffix = '\n'.join(EXTRA)+'\n'
    check(tail.endswith(suffix), 'wrong retry or firmware sequence '+repr(tail[-440:]))
    primary = tail[:-len(suffix)]
    proof = POWER['power_proof'](boot,primary,role,smp,baseline,fixture)
    check(primary.endswith(EXECUTE+'\n'), 'unexpected data after first attempt')
    proof['markers'].extend(EXTRA)
    return proof


def negative_replays(folder, row, fixture):
    """Keep all serial cursors coherent so the marker verifier must reject."""
    records = [json.loads(s) for s in (folder/'qmp.jsonl').read_text().splitlines()]
    raw = (folder/'console.log').read_bytes()
    marker = ((EXECUTE if fixture else EXECUTE.replace('0xa43','0xcf9'))+'\r\n').encode()
    check(raw.count(marker) == (2 if fixture else 1), 'invalid reference multiplicity')
    results = {}
    # On the stock guest execute is the last line. Test CRLF on the plan
    # there to leave the QMP record boundary intact. On the retry guest
    # corrupt only the second occurrence of the repeated execute record.
    plan = (row['proof']['power']['markers'][0]+'\r\n').encode()
    framed = marker if fixture else plan
    previous = (row['proof']['power']['markers'][5 if fixture else 3]+'\r\n').encode()
    changes = [('omission',marker,b''), ('duplication',marker,marker*2),
               ('reordered',previous+marker,marker+previous),
               ('bare-lf',framed,framed[:-2]+b'\n')]
    for label,record,replacement in changes:
        begin = raw.rindex(record)
        end = begin+len(record)
        altered = raw[:begin]+replacement+raw[end:]
        delta = len(replacement)-len(record)
        test = deepcopy(row)
        test['boots'][1]['first_byte'] += delta
        shifted = deepcopy(records)
        for entry in shifted:
            if entry['serial'] >= end:
                entry['serial'] += delta
        try:
            POWER['replay'](test,shifted,altered,4,False,fixture)
        except RuntimeError as exc:
            error = str(exc)
            expected = 'missing, incomplete or duplicate wire record' if label == 'bare-lf' else (
                'wrong retry or firmware sequence' if fixture else 'wrong power sequence')
            check(error.startswith(expected), 'unrelated refusal '+error)
            results[label] = expected
        else:
            raise RuntimeError('accepted '+label)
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
        namespace = POWER['replay'].__globals__
        previous = namespace['power_proof']
        try:
            if fixture:
                namespace['power_proof'] = power_proof
            row = POWER['collect'](opts,'restart',fixture)
            row['negative_replays'] = negative_replays(dest/'restart',row,fixture)
        finally:
            namespace['power_proof'] = previous
        expected = receipt['retry_image'] if fixture else receipt['production_image']
        check(row['image_source'] == receipt['source'] and row['inputs']['kernel.elf'] == hashes['kernel.elf']
              and row['inputs']['disk.img'] == sha(disk) == expected,
              'guest payload changed')
        if fixture:
            row.update(trace=trace(fixture), attributes=fixture.attributes)
        LOADER['compact'](dest/'restart/disk.img')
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
    args.source = args.image.parent
    args.firmware = args.firmware.resolve(strict=True)
    args.output = args.output.resolve()
    args.shutdown_only = False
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
    receipt['status'] = 'PASS_RESTART_RETRY'
    save(args.output/'receipt.json', receipt)
    print(receipt['status'], sha(args.output/'receipt.json'))


if __name__ == '__main__':
    main()
