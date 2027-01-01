#!/usr/bin/env python3
"""Cross-check ACPI with physical RAM, two live listings and the NUMA decisions."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import struct
import subprocess

here = Path(__file__).resolve().parent
boot = runpy.run_path(str(here/'test-platform-boot.py'))
sha, require = boot['sha'], boot['require']


def firmware(capture, rsdp, regions):
    """This Q35 machine supplies a valid XSDT with low physical addresses."""
    def read(name, address, size):
        require(4096 <= address < (1 << 32) and 0 < size <= 256*1024, 'unexpected ACPI extent')
        cursor = address
        for start, end, kind in regions:
            if end <= cursor:
                continue
            require(start <= cursor and kind in (0, 2, 4, 6, 9, 10), 'unreserved table byte')
            cursor = end
            if cursor >= address + size:
                break
        require(cursor >= address + size, 'table extends beyond EFI data')
        return capture(name, address, size)

    def table(name, physical):
        header = read(name+'-header', physical, 36)
        length = struct.unpack_from('<I', header, 4)[0]
        require(length >= 36, 'truncated table')
        data = read(name, physical, length)
        require(data.startswith(header) and not sum(data) % 256, 'inconsistent or corrupt table')
        return data

    root = table('xsdt', struct.unpack_from('<Q', rsdp, 24)[0])
    require(root[:4] == b'XSDT' and not (len(root)-36) % 8 and 36 < len(root) <= 36 + 256*8,
            'unexpected root')
    items = []
    for index, (physical,) in enumerate(struct.iter_unpack('<Q', root[36:])):
        data = table('sdt-'+str(index), physical)
        items.append((index, data[:4].decode('ascii'), physical, len(data), data[8]))
        if data[:4] == b'FACP':
            dsdt = (int.from_bytes(data[140:148], 'little') if len(data) >= 148 else 0)
            dsdt = dsdt or int.from_bytes(data[40:44], 'little')
            require(table('dsdt', dsdt)[:4] == b'DSDT', 'indirect DSDT missing')
    return items


def snapshot_reader(folder, capture):
    elf = subprocess.check_output(['readelf', '-Ws', folder/'kernel.elf'], text=True, timeout=10,
                                  env=dict(os.environ, LC_ALL='C'))
    (folder/'symbols.txt').write_text(elf)
    wanted = {'g_views':'owned_mapping.c', 'g_generation':'owned_mapping.c',
              'g_numa':'numa_topology.c', 'g_acpi':'acpi.c'}
    symbols = {}
    unit = None
    for line in elf.splitlines():
        cols = line.split()
        if len(cols) != 8 or cols[4] != 'LOCAL':
            continue
        if cols[3] == 'FILE':
            unit = cols[7]
        elif cols[3] == 'OBJECT' and cols[7] in wanted and wanted[cols[7]] == unit:
            require(cols[7] not in symbols, 'non-unique local variable in '+unit)
            symbols[cols[7]] = (int(cols[1],16), int(cols[2],0))
    require(symbols.keys() == wanted.keys(), 'missing mapping or inventory object')

    def snapshot(label):
        fields = {}
        for name, (va, size) in symbols.items():
            pa = va - 0xffffffff80000000
            require(0x2000000 <= pa and pa+size <= 0x40000000, 'unexpected image placement')
            raw = capture(label+'-'+name, pa, size)
            require(any(raw), 'empty '+name)
            fields[name] = hashlib.sha256(raw).hexdigest()
        return fields
    return snapshot


def check_lists(text, items, times):
    pattern = r'^  \[(\d+)\] (.{4}) addr=0x([0-9a-fA-F]+) len=(\d+) rev=(\d+)$'
    actual = [(int(i), sig, int(addr,16), int(size), int(rev))
              for i,sig,addr,size,rev in re.findall(pattern, text, re.M)]
    require(actual == items*times, f'ACPI diagnostic differs from physical tables {actual} vs {items} x {times}')


def options(folder, inputs, nodes, second):
    args = ['-serial', 'file:console.log']
    if nodes > 1:
        for i in range(nodes):
            first, last = i*4//nodes, (i+1)*4//nodes-1
            cpus = str(first) if first == last else f'{first}-{last}'
            args.extend(['-object', f'memory-backend-ram,id=m{i},size={1024//nodes}M',
                         '-numa', f'node,nodeid={i},memdev=m{i},cpus={cpus}'])
        for i in range(nodes):
            for j in range(nodes):
                if i != j:
                    args.extend(['-numa', f'dist,src={i},dst={j},val={20+i*nodes+j}'])
    if second:
        dest = folder/'extra-mcfg.aml'
        dest.write_bytes(second)
        inputs[dest.name] = sha(dest)
        args.extend(['-acpitable', 'file='+dest.name])
    return args


def guest(args, role, nodes, second=None, lab=False):
    state = {}
    def inspect(folder, capture, root, regions, command, wait, text):
        wait(r'^\[NUMA\]\[SUMMARY\] .*distance_source=\d+ .*peak_bytes=\d+$')
        rows = firmware(capture, root, regions)
        tags = [r[1] for r in rows]
        require(all(tags.count(tag)==1 for tag in ('FACP','APIC','HPET')), 'required tables')
        require(tags.count('MCFG') == (2 if second else 1), 'unexpected MCFG count')
        if second:
            copies = [(folder/f'sdt-{i}.bin').read_bytes() for i,name,*_ in rows if name=='MCFG']
            require(second == copies[0] == copies[1] and len({r[2] for r in rows if r[1]=='MCFG'}) == 2,
                    'distinct physical MCFG copies not retained')
        if nodes > 1:
            require(tags.count('SRAT') == tags.count('SLIT') == 1, 'NUMA firmware not installed')
        check_lists(text(), rows, 1)
        snapshot = snapshot_reader(folder, capture)
        before = snapshot('before')
        for i in (1, 2):
            command('acpi')
            wait(r'(?s)'+(r'\[ACPI\]\[LIST\] complete\n.*?' * i))
            check_lists(text(), rows, i+1)
            require(before == snapshot('after'+str(i)), 'mapping owner or NUMA plan changed during list')
        if lab:
            command('memmap')
            wait(r'^\[MEMORY_MAP\]\[RESULT\] .* complete=1 effective_type=NOT_COMPUTED$')
        state.update(tables=rows, stable=before)

    row = boot['run'](args, role, uart=lambda folder, inputs: options(folder, inputs, nodes, second),
                      inspect=inspect)
    folder = args.output/role
    data = (folder/'console.log').read_text(errors='replace')
    check_lists(data, state['tables'], 3)
    require(data.count('[ACPI][LIST] complete')==2, 'missing or repeated shell listing')
    notice = f'qemu-system-x86_64: terminating on signal 15 from pid {os.getpid()} (python3)\n'
    require((folder/'qemu.log').read_text() in ('', notice), 'unexpected QEMU diagnostic')
    summaries = re.findall(r'^\[NUMA\]\[SUMMARY\] (.*)$', data, re.M)
    require(len(summaries)==2 and summaries[0]==summaries[1], 'mem/cpu disagree on NUMA')
    fields = dict(s.split('=') for s in summaries[0].split())
    remote = nodes > 1
    require(int(fields['cpus'])==4 and int(fields['nodes'])==nodes and int(fields['ranges']) >= nodes
            and int(fields['managed_bytes']) > 0 and int(fields['source'])==(2 if remote else 1)
            and int(fields['distance_source'])==int(remote), 'unexpected topology '+summaries[0])
    if lab:
        verifier = runpy.run_path(str(here/'verify-memory-observation.py'))
        verifier['verify_memmap'](data.splitlines())
        lines = re.findall(r'^\[MEMORY_MAP\]\[ACPI\] .*$', data, re.M)
        require(len(lines) == len(state['tables']), 'incomplete laboratory inventory')
        for i, line in enumerate(lines):
            mapping = dict(kv.split('=') for kv in line.split()[1:])
            require(int(mapping['index'])==i and int(mapping['physical'],0)==state['tables'][i][2],
                    'observation and physical XSDT disagree')
    row.update(state, numa=fields, listing_count=3)
    (folder/'result.json').write_text(json.dumps(row,indent=2)+'\n')
    print('PASS ACPI', role, len(state['tables']), 'links,', nodes, 'nodes',flush=True)
    return row


def main():
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__,allow_abbrev=False)
    parser.add_argument('--image',type=Path,required=True)
    parser.add_argument('--lab-image',type=Path)
    parser.add_argument('--output',type=Path,required=True)
    parser.add_argument('--accel',choices=('kvm','tcg'),default='kvm')
    parser.add_argument('--firmware',type=Path,default=Path('/usr/share/OVMF'))
    parser.add_argument('--timeout',type=int,default=90)
    args=parser.parse_args()
    args.legacy_loader=None
    args.output.mkdir(parents=True, exist_ok=False)
    args.firmware=args.firmware.resolve(strict=True)
    prod=sha(args.image)
    rows=[guest(args,'single',1)]
    index=next(i for i,tag,*_ in rows[0]['tables'] if tag=='MCFG')
    second=(args.output/'single'/f'sdt-{index}.bin').read_bytes()
    rows.extend([guest(args,'numa2',2), guest(args,'numa4',4), guest(args,'duplicate',2,second)])
    require(sha(args.image)==prod and all(r['inputs']['disk.img']==prod for r in rows),'image mismatch')
    if args.lab_image:
        args.image=args.lab_image
        lab=sha(args.image)
        require(lab!=prod, 'expected separate SELFTEST build')
        rows.append(guest(args,'observation',2,second,True))
        require(sha(args.image)==lab==rows[-1]['inputs']['disk.img'], 'laboratory image mismatch')
    receipt=dict(status='PASS_PLATFORM_ACPI',rows=rows,lab=bool(args.lab_image),
                 scripts={p.name:sha(p) for p in (Path(__file__),Path(boot['__file__']),
                                    here/'verify-memory-observation.py',here/'boot_protocol.py')})
    (args.output/'receipt.json').write_text(json.dumps(receipt,indent=2)+'\n')
    print(receipt['status'])

if __name__=='__main__':
    main()
