#!/usr/bin/env python3
"""Verify ACPI link provenance with hosted C and portable synthetic firmware dumps."""
import argparse
import copy
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import resource
import struct
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def module(name):
    spec = importlib.util.spec_from_file_location(name, ROOT / 'scripts' / (name+'.py'))
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


V = module('verify-memory-observation')
Q = module('memory-qemu')
import low_current


def fix(data, field=9):
    data[field] = 0
    data[field] = (-sum(data)) & 255
    return data


def table(signature, payload=b''):
    return fix(bytearray(struct.pack('<4sIB',signature,36+len(payload),1)+bytes(27)+payload))


def fixture(case):
    data = bytearray(0x10000)

    def put(pa, content):
        data[pa:pa+len(content)] = content

    put(0x1000, struct.pack('<IIQQQQ',2,0,0x1000,0,15,0))
    put(0x1028, struct.pack('<IIQQQQ',7,0,0x204000,0,1,0))
    links = [0x6000,0x7000,0x8000,0xa000,0xb000]
    if case == 'absent': links = links[:2]
    elif case in ('limit','capacity'): links += [0x8000] * (256-len(links))
    elif case != 'single':
        links[3:3] = [0x8000 if case == 'alias' else 0x9000,0xc000,0xd000,0xe000,0]
    if case in ('reverse','prefix-reverse'): links[2],links[3] = links[3],links[2]
    put(0x3000,table(b'XSDT',b''.join(struct.pack('<Q',p) for p in links)))
    put(0x4000,table(b'RSDT',b''.join(struct.pack('<I',p) for p in links)))
    if case == 'fallback': data[0x3009] ^= 1
    root = fix(bytearray(b'RSD PTR '+bytes(7)+bytes([0 if case == 'rsdt' else 2])+
                         struct.pack('<I',0x4000)),8)
    if case != 'rsdt':
        root = fix(root+struct.pack('<IQI',36,0x3000,0),32)
    put(0x2000,root)
    put(0x5000,table(b'DSDT'))
    put(0x6000,table(b'APIC',struct.pack('<II',0xfee00000,1)))
    fadt = bytearray(148-36)
    struct.pack_into('<I',fadt,4,0x5000)
    struct.pack_into('<Q',fadt,104,0x5000)
    put(0x7000,table(b'FACP',fadt))
    def mcfg(entries, revision=1, reserved=0):
        b = table(b'MCFG', struct.pack('<Q',reserved) +
                  b''.join(struct.pack('<QHBBI',*e) for e in entries))
        b[8] = revision
        return fix(b)

    a = (0xe0000000,0,0,3,0)
    b = (0xe8000000,0,4,7,0)
    first, second = mcfg([a]), mcfg([b])
    if case in ('duplicate','reverse'): second = first
    elif case in ('prefix','prefix-reverse'):
        first = mcfg([(0xc0000000,0,0,255,0)])
        second = mcfg([(0xc0000000,0,0,224,0)])
    elif case == 'same-range':
        second = first.copy()
        second[10] = 1
        fix(second)
    elif case == 'capacity': first = mcfg([a] * 3)
    elif case == 'edges':
        first = mcfg([(0xe0000000,0,0,0,0),(0xe0000000,0,4,4,0)])
        second = mcfg([(0xe0000000,0,255,255,0)])
    elif case == 'nonzero':
        first = mcfg([(0xe0000000,0,4,7,0)])
        second = mcfg([(0xe8000000,0,8,8,0)])
    elif case == 'ram': first = mcfg([(0x200000,0,0,0,0)])
    elif case == 'logical': first = mcfg([(0xe0000000,0,3,4,0)])
    elif case == 'physical': second = mcfg([(0xdfc00000,0,4,7,0)])
    elif case == 'both': second = mcfg([(0xe0000000,0,3,7,0)])
    elif case == 'segment': second = mcfg([(0xe8000000,1,4,7,0)])
    elif case == 'foreign-overlap': second = mcfg([(0xe0000000,1,0,3,0)])
    elif case == 'revision': first = mcfg([a],revision=2)
    elif case == 'reserved': first = mcfg([a],reserved=1)
    elif case == 'empty': first = mcfg([])
    elif case == 'bad-records':
        first = mcfg([(0xe0000000,0,0,3,1),(0xe0000000,0,1,0,0),
                      (0xe0000001,0,0,3,0),((1<<48)-(1<<20),0,2,3,0)])
    elif case == 'checksum': first[9] ^= 1
    put(0x8000, first)
    put(0x9000, second)
    put(0xa000,table(b'HPET',bytes(8)+struct.pack('<Q',0xfed00000)+bytes(4)))
    put(0xb000,table(b'WAET',bytes(4)))
    put(0xc000,table(b'SSDT',b'abc'))
    put(0xd000,table(b'SSDT',b'def'))
    put(0xe000,table(b'MCFG',bytes(8)))
    data[0xe009] ^= 1
    return bytes(data), links


def controls():
    ram = 'active_root_ram_view' if low_current.enabled() else 'active_root_pmm_frame'
    return [
        '[UEFI][GOP] FINAL mode=0x1 FB=0xd0000000 Size=0x100000',
        '[PAGE_TABLE][CONTROL] schema=1 sample=framebuffer origin=owned_BootInfo_framebuffer va=0xffffd00000001000',
        '[PAGE_TABLE][RESULT] schema=1 sample=framebuffer physical=0xd0000000',
        '[PAGE_TABLE][CONTROL] schema=1 sample=mmio origin=owned_madt_lapic_base va=0xffffd00000002000',
        '[PAGE_TABLE][RESULT] schema=1 sample=mmio physical=0xfee00000',
        '[PAGE_TABLE][CONTROL] schema=1 sample=kernel origin=linker_kernel_start',
        '[PAGE_TABLE][CONTROL] schema=1 sample=ram origin='+ram,
        '[PAGE_TABLE][CONTROL] schema=1 sample=unmapped origin=bounded_walker_search']


def snapshot(raw, lines):
    targets = Q.acpi_capture_targets(V.records(lines,'MEMORY_MAP','RANGE'))
    dumps = []
    for t in targets:
        if not t['bytes']: continue
        address = t['base']
        assert 0x2000 <= address < len(raw) and address+t['bytes'] <= len(raw)
        dumps.append(dict(name=t['name'], base=address, hex=raw[address:address+t['bytes']].hex()))
    return dict(boot_metadata_hex=struct.pack('<7Q',0x1000,80,40,2,0xd0000000,0x100000,0x2000).hex(),
                memory_map_hex=raw[0x1000:0x1050].hex(), acpi=dumps)


def check(out, lines, meta):
    out.mkdir()
    (out/'memmap.log').write_text('\n'.join(lines)+'\n')
    (out/'table-snapshot.json').write_text(json.dumps(meta,indent=2)+'\n')
    V.verify_memmap(lines)
    V.verify_representatives(controls()+lines)
    V.verify_firmware_snapshot(out,lines)


def negative(out, groups):
    results = {}

    def reject(label, case, reason, edit):
        lines, meta = copy.deepcopy(groups[case])
        edit(lines, meta)
        try:
            check(out/label, lines, meta)
        except ValueError as error:
            if reason not in str(error): raise
            results[label] = str(error)
        else:
            raise ValueError('accepted '+label)

    def replace(marker, old, new):
        def edit(lines, meta):
            indices = [i for i,s in enumerate(lines) if marker in s and old in s]
            assert len(indices) == 1, (marker,old,indices)
            i = indices[0]
            lines[i] = lines[i].replace(old,new,1)
        return edit

    def raw_edit(name, transform, checksum=True):
        def edit(lines, meta):
            row, = [r for r in meta['acpi'] if r['name'] == name]
            data = bytearray.fromhex(row['hex'])
            transform(data)
            row['hex'] = (fix(data) if checksum else data).hex()
        return edit

    def drop(lines, meta):
        meta['acpi'] = [r for r in meta['acpi'] if r['name'] != 'MCFG_3']

    def reorder(data):
        data[52:60],data[60:68] = data[60:68],data[52:60]

    reject('missing-raw','distinct','missing ACPI raw',drop)
    reject('swapped-root','distinct','ordered inventory',raw_edit('XSDT',reorder))
    reject('changed-sig','distinct','header/checksum',raw_edit('MCFG_3',lambda b:b.__setitem__(0,65)))
    reject('changed-rev','distinct','raw table revision',raw_edit('MCFG_3',lambda b:b.__setitem__(8,3)))
    reject('checksum','distinct','header/checksum',raw_edit('MCFG_3',lambda b:b.__setitem__(9,3),False))
    reject('alias-diverged','alias','alias bytes',raw_edit('MCFG_3',lambda b:b.__setitem__(38,17)))
    reject('link-count','distinct','link count',replace('[HEADER]','acpi_links=10','acpi_links=9'))
    reject('wrong-index','distinct','inventory index',replace('index=3 name=MCFG_3','index=3','index=4'))
    reject('wrong-link','distinct','inventory range',replace('index=3 name=MCFG_3','9000','8000'))
    reject('wrong-view','distinct','inventory view',
           replace('name=MCFG_3 cpu=', 'physical=0x9000', 'physical=0x8000'))
    reject('wrong-listing','distinct','printed ACPI link',replace('  [3] MCFG','9000','8000'))
    reject('mixed-id','distinct','inventory index',replace('index=3 name=MCFG_3','id=1','id=2'))
    reject('wrong-root','fallback','selected root',replace('[HEADER]','xsdt_status=checksum','xsdt_status=ok'))
    reject('missing-range','distinct','matching range',lambda lines,m:lines.remove(
        next(s for s in lines if '[MEMORY_MAP][RANGE]' in s and 'name=MCFG_3 ' in s)))
    reject('wrong-intersection','distinct','descriptor intersections',replace(
        'name=MCFG_3 descriptor=', 'descriptor=0', 'descriptor=1'))
    reject('duplicate-dump','legacy','duplicate ACPI dump',lambda lines,m:m['acpi'].append(m['acpi'][0]))
    reject('legacy-wrong-listing','legacy','retained ACPI header',replace('MCFG addr=','8000','9000'))
    def ecam(index, old, new):
        return replace('[ECAM] schema=1 id=1 index='+str(index)+' ',old,new)

    reject('ecam-count','distinct','ECAM record count',replace('[HEADER]','ecam_records=3','ecam_records=2'))
    reject('ecam-mixed','edges','ECAM index or identity',ecam(0,'id=1','id=2'))
    reject('ecam-wrong-link','edges','ECAM source table order',ecam(1,'table_index=2','table_index=0'))
    reject('ecam-offset','edges','ECAM allocation source',ecam(1,'entry_index=1','entry_index=0'))
    reject('ecam-bus-zero','edges','ECAM effective range',ecam(1,'first=0x00000000e0400000',
                                                            'first=0x00000000e0000000'))
    reject('ecam-end-255','edges','ECAM effective range',ecam(2,'bytes=1048576','bytes=0'))
    reject('ecam-window-offset','nonzero','ECAM admitted range',
           replace('name=ecam0 origin=pci_ecam.ready','e0400000','e0000000'))
    reject('ecam-bad-bytes','distinct','MCFG allocation bytes',raw_edit('MCFG_3',lambda b:b.__setitem__(54,5)))
    reject('ecam-alias-raw','duplicate','MCFG byte copies',raw_edit('MCFG_3',lambda b:b.__setitem__(10,1)))
    reject('ecam-copies','same-range','ECAM canonical owner',ecam(1,' copies=2',' copies=1'))
    reject('ecam-alias-owner','reverse','ECAM canonical owner',ecam(0,'canonical_source=0x000000000000802c',
                                                                 'canonical_source=0x000000000000902c'))
    reject('ecam-alias-live','alias','ECAM refusal',ecam(1,'name=-','name=ecam1'))
    reject('ecam-prefix-owner','prefix-reverse','ECAM canonical owner',
           ecam(0,'canonical_source=0x000000000000802c','canonical_source=0x000000000000902c'))
    reject('ecam-prefix-live','prefix','ECAM refusal',ecam(1,'name=-','name=ecam1'))
    reject('ecam-prefix-copy','prefix','ECAM ownership',ecam(1,'status=contained','status=duplicate'))
    reject('ecam-ram','ram','ECAM overlaps RAM',ecam(0,'status=protected','status=ready'))
    reject('ecam-overlap','logical','ECAM ownership',ecam(0,'logical_conflict','ready'))
    reject('ecam-physical','physical','ECAM ownership',ecam(1,'physical_conflict','duplicate'))
    reject('ecam-segment','segment','ECAM ownership',ecam(1,'unsupported_segment','ready'))
    reject('ecam-capacity','capacity','ECAM table refusal',ecam(1,'no_space','invalid_table'))
    reject('ecam-reserved','bad-records','ECAM invalid allocation',
           raw_edit('MCFG',lambda b:b.__setitem__(56,0)))
    reject('ecam-table-state','checksum','ECAM ACPI status',ecam(0,'acpi_status=checksum','acpi_status=ok'))
    reject('ecam-declaration','absent','ECAM record count',replace('[HEADER]','ecam_records=0','ecam_records=1'))
    reject('ecam-legacy','legacy','without a catalog',replace('name=ecam0 origin=', 'MCFG.bus_span', 'pci_ecam.ready'))
    return results


def run(out):
    out = out.resolve()
    out.mkdir(parents=True)
    resource.setrlimit(resource.RLIMIT_CORE,(0,0))
    env = dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1',
               LC_ALL='C', TMPDIR=str(out))
    command = 'kernel/src/shell/commands/cmd_memory_observation.c'
    host = 'scripts/acpi-observation-host.c'
    ecam_source = 'kernel/src/drivers/pci_ecam.c'
    sources = [ROOT/p for p in (command,host,ecam_source,'kernel/src/acpi/acpi.c','kernel/src/libc/string.c',
               'kernel/src/memory/memory_observe_decode.c','scripts/memory-qemu.py',
               'scripts/verify-memory-observation.py','scripts/test-acpi-observation.py')]
    sources += sorted((ROOT/'kernel').rglob('*.h'))+sorted((ROOT/'shared').rglob('*.h'))
    def hashes():
        return {str(p.relative_to(ROOT)):hashlib.sha256(p.read_bytes()).hexdigest() for p in sources}
    start = hashes()
    (out/'sources.json').write_text(json.dumps(start,indent=2)+'\n')

    def execute(label, args):
        argv = list(map(str,args))
        r = subprocess.run(argv, cwd=ROOT, env=env, capture_output=True, timeout=25)
        (out/(label+'.out')).write_bytes(r.stdout)
        (out/(label+'.err')).write_bytes(r.stderr)
        (out/(label+'.json')).write_text(json.dumps(dict(argv=argv,exit=r.returncode))+'\n')
        if r.returncode or r.stderr: raise ValueError((label,r.returncode,r.stderr[-1000:]))
        return r.stdout.decode('ascii')

    flags = ['gcc','-std=gnu11','-O2','-Wall','-Wextra','-Werror','-fno-builtin','-g','-fno-pie','-no-pie',
             '-ffunction-sections','-fdata-sections','-DHOBBYOS_SELFTEST=1','-DHOBBYOS_IRQ_LATENCY=0']
    cases = ('single','distinct','alias','rsdt','fallback','absent','limit','capacity','duplicate','reverse',
             'same-range','edges','nonzero','ram','logical','physical','both','segment','foreign-overlap',
             'revision','reserved','empty','bad-records','checksum','prefix','prefix-reverse')
    faults = ('bad-index','bad-length','bad-revision','bad-signature','bad-state','bad-physical','missing','excess','missing-ecam')
    groups = {}
    for mode, opts in [('normal',[]),('ubsan',['-fsanitize=undefined','-fno-sanitize-recover=all']),
                       ('asan',['-fsanitize=address','-fno-omit-frame-pointer'])]:
        rename = ['-D'+s+'=kernel_'+s for s in ('strlen','strcmp','strncmp','strchr','strcpy','strcat')]
        obj = out/(mode+'-string.o')
        execute(mode+'-formatter', [*flags,*opts,*rename,'-c','kernel/src/libc/string.c','-o',obj])
        binary = out/mode
        execute(mode+'-build', [*flags,*opts,'-Wl,--gc-sections',host,command,ecam_source,
                                'kernel/src/memory/memory_observe_decode.c',obj,'-o',binary])
        for case in cases+faults:
            raw, links = fixture(case if case in cases else 'distinct')
            image = out/(case+'.bin')
            image.write_bytes(raw)
            wire = execute(mode+'-'+case,[binary,image,'ok' if case in cases else case])
            before, rest = wire.split('===listing===\n')
            listing, after = rest.split('===repeat===\n')
            assert before == after.replace(' id=2 ', ' id=1 ')
            lines = before.splitlines()
            if case in faults:
                assert V.one(lines,'MEMORY_MAP','RESULT')['complete'] == '0'
                continue
            assert [V.number(r,'physical') for r in V.records(lines,'MEMORY_MAP','ACPI')] == links
            ranges = V.records(lines,'MEMORY_MAP','RANGE')
            ecam = [(V.number(r,'base'),V.number(r,'bytes')) for r in ranges if r['name'].startswith('ecam')]
            x, y = (0xe0000000,4<<20), (0xe8400000,4<<20)
            if case == 'edges':
                expected = [(0xe0000000,1<<20),(0xe0400000,1<<20),(0xeff00000,1<<20)]
            elif case == 'nonzero': expected = [(0xe0400000,4<<20),(0xe8800000,1<<20)]
            elif case in ('prefix','prefix-reverse'): expected = [(0xc0000000,256<<20)]
            elif case in ('absent','capacity','logical','physical','both','foreign-overlap'): expected=[]
            elif case in ('ram','revision','reserved','empty','bad-records','checksum'): expected=[y]
            elif case in ('distinct','rsdt','fallback'): expected=[x,y]
            else: expected=[x]
            assert ecam == expected, (case,ecam,expected)
            V.verify_memmap(lines)
            V.verify_representatives(controls()+lines)
            lines = listing.splitlines()+lines
            meta = snapshot(raw,lines)
            check(out/(mode+'-'+case),lines,meta)
            if mode == 'normal': groups[case] = (lines,meta)
        print(mode,len(cases),'valid and',len(faults),'C refusals',flush=True)
    lines,meta = groups['single']
    old = [s.split(' ecam_records=')[0].replace('pci_ecam.ready','MCFG.bus_span')
           for s in lines if '[MEMORY_MAP][ECAM]' not in s]
    check(out/'indexed-legacy',old,meta)
    legacy = [s.split(' acpi_links=')[0] for s in old if '[MEMORY_MAP][ACPI]' not in s]
    check(out/'legacy',legacy,meta)
    groups['legacy'] = (legacy,meta)
    rejected = negative(out,groups)
    if start != hashes(): raise ValueError('source changed')
    receipt = dict(status='PASS',hosted=3*(len(cases)+len(faults)),negative=rejected,
                   compatibility='legacy and indexed ACPI before ECAM catalog',authority='hosted ACPI and memmap with synthetic firmware bytes')
    (out/'receipt.json').write_text(json.dumps(receipt,indent=2)+'\n')
    print('PASS legacy and',len(rejected),'reader refusals')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output',type=Path,required=True)
    run(parser.parse_args().output)
