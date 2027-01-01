#!/usr/bin/env python3
"""Install static AML complements and compare immutable tables, owners and dependencies."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import struct

here = Path(__file__).resolve().parent
acpi = runpy.run_path(str(here/'test-platform-acpi.py'))
boot, sha, require = acpi['boot'], acpi['sha'], acpi['require']


def pkg(op, payload):
    n = len(payload)
    require(n < 4094, 'test package too long')
    size = bytes([n+1]) if n < 63 else bytes([0x40 | ((n+2) & 15), (n+2) >> 4])
    return op + size + payload


def name(tag, val):
    return b'\x08' + tag + val


def device(tag, body):
    return pkg(b'\x5b\x82', tag + name(b'_HID', b'\x0dHOB0001\0') + body)


def dep(tag):
    return name(b'_DEP', pkg(b'\x12', b'\x01\\' + tag))


def resources(data):
    data += b'\x79\0'
    return name(b'_CRS', pkg(b'\x11', bytes([0x0a, len(data)]) + data))


def ports(base, width=4):
    return struct.pack('<BHB', 0x4b, base, width)


def ssdt(index, data):
    header = bytearray(struct.pack('<4sIBB6s8sI4sI', b'SSDT', 36+len(data), 2, 0,
                                   b'HOBBY ', f'BOARD{index:03d}'.encode(), 1, b'TEST', 1))
    header[9] = -(sum(header)+sum(data)) & 255
    return bytes(header) + data


def fixtures(role):
    if role == 'conflicting-sleep':
        return [ssdt(1, name(b'_S5_', pkg(b'\x12', b'\x02\x01\x01')))]
    if role == 'partial-table':
        return [ssdt(1, device(b'WOK0', resources(ports(0x2d0)))),
                ssdt(2, device(b'WTMP', resources(ports(0x2d8))) + b'\x10\x3f\\BAD_')]
    require(role == 'reservations', 'unknown role')
    first = (device(b'WDEV', dep(b'WSUP')) +
             device(b'WONE', resources(ports(0x2d0))) +
             device(b'WTWO', resources(ports(0x2d8) + ports(0x2d2))) +
             device(b'WBAD', resources(ports(0x2dc)) +
                    pkg(b'\x14', b'_STA\0\xa4\x01')) +
             device(b'WOK0', resources(ports(0x2d8) + ports(0x2dc))) +
             device(b'WA00', dep(b'WB00')) + device(b'WB00', dep(b'WA00')) +
             device(b'WABS', name(b'_DEP',pkg(b'\x12',b'\x02\\WNO0\\WNO1'))) +
             device(b'WISA', resources(b'\x22\x01\x00')) +
             device(b'WGSI', resources(struct.pack('<BHBBI', 0x89, 6, 1, 1, 0))))
    mmio = struct.pack('<BH BII', 0x86, 9, 1, 0xfec80000, 256)
    irq = struct.pack('<BHBBI', 0x89, 6, 1, 1, 20)
    second = (pkg(b'\x10', b'\\WDEV' + name(b'_UID', b'\x0dBoard test\0') +
                  resources(ports(0x2e0) + mmio + irq)) + device(b'WSUP', b''))
    return [ssdt(1, first), ssdt(2, second)]


def fields(line):
    pairs = [pair.split('=', 1) for pair in line.split()]
    require(all(len(p) == 2 and p[1] for p in pairs) and len(dict(pairs)) == len(pairs),
            'bad diagnostic field')
    return dict(pairs)


def report(data, role, tables, dsdt):
    records = re.findall(r'^\[(BOARD|AML|RESERVATION|RESOURCE|DEPENDENCY|POWER_PLAN|MEMORY_SOURCE)\] (.*)$',
                         data, re.M)
    require(len(records) and len(records) % 3 == 0, 'record count')
    n = len(records)//3
    for i in range(3):
        row = records[n*i:n*(i+1)]
        require(row[0][0] == 'BOARD' and row[-1][0] == 'POWER_PLAN' and
                fields(row[0][1])['source'] == ('command' if i else 'boot'), 'missing live report')
        require(row[1:] == records[1:n] and row[0][1].split()[1:] == records[0][1].split()[1:],
                'changed reservations')
    groups = {tag: [fields(line) for k,line in records[:n] if k==tag]
              for tag,_ in records[:n]}
    board, = groups['BOARD']
    power, = groups['POWER_PLAN']
    table_list = groups['AML']
    partial = role == 'partial-table'
    require(int(board['incomplete']) == partial and int(board['repeated']) == 0 and
            int(board['tables']) == len(table_list) == len(tables)+1, 'table decisions')
    for i, (row, pa) in enumerate(zip(table_list, [dsdt, *tables])):
        require(int(row['physical'],0) == pa and row['kind'] == ('SSDT' if i else 'DSDT') and
                row['status'] == ('invalid' if partial and i == 2 else 'ok'), 'wrong AML source')
    require(groups['MEMORY_SOURCE'] == [dict(map='UEFI', smbios_inventory='not_imported',
                                              spd='not_probed')], 'memory provenance')
    sleep = {'reservations':'ok','partial-table':'incomplete','conflicting-sleep':'conflict'}[role]
    require(power == dict(reset='ok', port='0xcf9', value='0xf', control='ok',
                          pm1a='0x604', pm1b='0x0', s5=sleep, a='0', b='0'), 'wrong power plan')
    rows = groups['RESERVATION']
    by_path = {r['path']: r for r in rows}
    ids = {r['id'] for r in rows}
    require(len(ids) == len(rows) == len(by_path) == int(board['reservations']), 'duplicate reservation')
    require(all(row['id'] in ids for tag in ('RESOURCE','DEPENDENCY') for row in groups.get(tag,[])),
            'orphan declaration')
    def held(row):
        return [(r['kind'],int(r['first'],0),int(r['bytes'],0))
                for r in groups['RESOURCE'] if r['id'] == row['id']]
    owners = {}
    for row in rows:
        require(int(row['generation']) > 0 and int(row['resources']) == len(held(row)), 'invalid resources')
        if row['claimed'] == '1':
            require(row['state'] == 'ready' and row['owner'] == row['id'] and held(row), 'wrong owner')
            for kind, first, size in held(row):
                require(size and all(first+size <= lo or first >= hi for lo,hi in owners.get(kind, [])),
                        'overlapping owners')
                owners.setdefault(kind,[]).append((first,first+size))
        else:
            require(row['claimed']=='0' and (not held(row) or row['state']!='ready'), 'partial claim')
    kbd, = [r for r in rows if r['hid']=='PNP0303']
    require(set(held(kbd))=={('io',0x60,1),('io',0x64,1),('gsi',1,1)} and kbd['claimed']=='1',
            'missing keyboard provider')
    tests = {k[1:]:r for k,r in by_path.items() if k.startswith('\\W')}
    if role == 'reservations':
        require(set(tests)=={'WDEV','WSUP','WONE','WTWO','WBAD','WOK0','WA00','WB00','WABS','WISA','WGSI'},
                'unexpected complement inventory')
        require(tests['WABS']['dependencies']=='2','missing dependency collapsed')
        require(held(tests['WISA'])==[('gsi',2,1)] and held(tests['WGSI'])==[('gsi',0,1)] and
                tests['WISA']['claimed']==tests['WGSI']['claimed']=='1', 'incorrect ISA/GSI translation')
        target = tests['WDEV']
        require(target['uid']=='Board%20test' and [int(target[k],0) for k in ('first','last')]==tables
                and target['claimed']=='1' and target['dependencies']=='1'
                and tests['WSUP']['state']=='ready' and int(tests['WSUP']['generation'])>int(target['generation'])
                and held(target)==[('io',0x2e0,4),('mmio',0xfec80000,256),('gsi',20,1)],
                'late provider or complementary resources')
        deps = [(r['id'],r['path']) for r in groups['DEPENDENCY']]
        require(deps==[(tests[k]['id'],'\\'+v) for k,v in
                       [('WDEV','WSUP'),('WA00','WB00'),('WB00','WA00'),('WABS','WNO0'),('WABS','WNO1')]], 'dependency paths')
        for key,reason in [('WTWO','resource_busy'),('WA00','dependency_cycle'),
                           ('WB00','dependency_cycle'),('WBAD','unsupported'),('WABS','missing_supplier')]:
            row = tests[key]
            require(row['reason']==reason and row['claimed']=='0' and
                    row['state']==('waiting' if key=='WABS' else 'refused'), 'wrong decision '+key)
        require(tests['WONE']['id']==tests['WTWO']['owner'] and tests['WONE']['claimed']=='1'
                and tests['WBAD']['aml']=='unsupported' and not held(tests['WBAD']) and
                tests['WOK0']['claimed']=='1' and held(tests['WOK0'])==[('io',0x2d8,4),('io',0x2dc,4)],
                'partial ownership after conflict or method')
    elif partial:
        require(set(tests)=={'WOK0'} and tests['WOK0']['claimed']=='1','partial table leaked resources')
    else:
        require(not tests, 'unexpected AML device')
    return dict(power=power, reservations=len(rows), fixtures=tests)


def pci_owners(data, gens):
    events = re.findall(r'^\[(PCI_INSTANCE|PCI_ECAM)\] (.*)$',data,re.M)
    require(len(events)%3 == 0 and events, 'missing PCI owners')
    n=len(events)//3
    first=[]
    for i in range(3):
        batch=[]
        for tag, line in events[i*n:i*n+n]:
            item=fields(line)
            require(item.pop('source') == ('command' if i else 'boot'),'wrong owner report')
            batch.append((tag,item))
        if not i:
            first=batch
        require(batch==first,'PCI ownership changed')
    window, = [r for k,r in first if k=='PCI_ECAM']
    devices = [r for k,r in first if k=='PCI_INSTANCE']
    controller, = [r for r in devices if r['driver']=='xhci']
    require(controller['ecam']==window['id'] and int(controller['irq'])==0x40000 and
            int(controller['vector'])==64 and int(controller['bytes'],0)==0x4000 and
            controller['mmio'] in controller['bars'],'missing xHCI resource')
    require(len(devices)==len(re.findall(r'^\[PCI\]\[FUNCTION\] source=boot ',data,re.M))
            and len({r['bdf'] for r in devices})==len(devices),'missing instance')
    for tag, row in first:
        if row in [window,controller]:
            require(row['state']=='ready' and row['owner']==row['id'] and row['claimed']=='1',
                    'resource missing')
        else:
            require(row['claimed']=='0' and row['reason']=='no_driver', 'unmatched driver')
        gens.append(int(row['generation']))
    require(len(gens)==len(set(gens)) and min(gens)>0, 'generation reused')
    require(data.count('component=xhci action=begin')==data.count('component=xhci action=complete')==1,
            'controller restarted')
    return controller


def registry_reader(folder, capture):
    names = {'devices', 'id_slots', 'board', 'plan', 'g_functions', 'g_windows', 'aml_catalogs'}
    symbols={}
    for line in (folder/'symbols.txt').read_text().splitlines():
        row=line.split()
        if len(row)==8 and row[3:5]==['OBJECT','LOCAL'] and row[-1] in names:
            pa, size = int(row[1],16)-0xffffffff80000000, int(row[2],0)
            require(0x2000000 <= pa < pa+size <= 0x40000000 and size<=2**20, 'bad kernel extent')
            require(row[-1] not in symbols, 'ambiguous symbol')
            symbols[row[-1]]=(pa,size)
    require(set(symbols)==names,'missing ownership symbol')

    def snapshot(label):
        results={}
        for k,(pa,size) in symbols.items():
            block=2**18
            raw=b''.join(capture(f'{label}-{k}-{i}', pa+i, min(block,size-i))
                         for i in range(0,size,block))
            require(len(raw)==size and any(raw), 'empty snapshot '+k)
            results[k]=hashlib.sha256(raw).hexdigest()
        return results
    return snapshot


def guest(args,role):
    result={}
    extra = fixtures(role)

    def launch(folder,inputs):
        options=['-serial','file:console.log']
        for i,raw in enumerate(extra):
            file=folder/f'extra-{i}.aml'
            file.write_bytes(raw)
            inputs[file.name]=sha(file)
            options+=['-acpitable','file='+file.name]
        return options

    def inspect(folder,capture,root,regions,command,wait,text):
        rows=acpi['firmware'](capture,root,regions)
        sources=[(p,(folder/f'sdt-{i}.bin').read_bytes()) for i,t,p,*_ in rows if t=='SSDT']
        require([b for _,b in sources]==extra,'unexpected firmware bytes')
        madt, = [(folder/f'sdt-{i}.bin').read_bytes() for i,t,*_ in rows if t=='APIC']
        offset = 44
        overrides = {}
        while offset < len(madt):
            kind, size = struct.unpack_from('<BB', madt, offset)
            require(2 <= size <= len(madt)-offset, 'invalid MADT record')
            if kind==2:
                bus,src,gsi = struct.unpack_from('<BBI',madt,offset+2)
                require(size==10 and bus==0 and src not in overrides,'bad override')
                overrides[src]=gsi
            offset+=size
        require(overrides.get(0)==2, 'fixture requires IRQ0 override')
        fadt, = [(folder/f'sdt-{i}.bin').read_bytes() for i,t,*_ in rows if t=='FACP']
        require(len(fadt)>=148 and int.from_bytes(fadt[112:116],'little')&1024 and
                int.from_bytes(fadt[120:128],'little')==0xcf9 and fadt[128]==15 and
                int.from_bytes(fadt[64:68],'little')==0x604, 'unexpected Q35 FADT')
        result.update(dsdt=int.from_bytes(fadt[140:148],'little'),tables=[p for p,_ in sources])
        other=acpi['snapshot_reader'](folder,capture)
        snapshot=registry_reader(folder,capture)
        before=other('before') | snapshot('before')
        for i in (1,2):
            command('acpi')
            wait('(?s)'+(r'\[ACPI\]\[LIST\] complete\n.*?' * i))
            command('pci')
            wait('(?s)'+(r'\[PCI\]\[END\] source=command [^\n]*\n.*?' * i))
            label='after'+str(i)
            require(other(label) | snapshot(label) == before, 'mutation on query')
        acpi['check_lists'](text(),rows,3)
        result['stable']=before
    row=boot['run'](args,role,uart=launch,inspect=inspect)
    folder=args.output/role
    data=(folder/'console.log').read_text(errors='replace')
    notice=f'qemu-system-x86_64: terminating on signal 15 from pid {os.getpid()} (python3)\n'
    require((folder/'qemu.log').read_text() in ('',notice),'unexpected QEMU diagnostic')
    result.update(report(data,role,result['tables'],result['dsdt']))
    n=result['reservations']
    gens=[int(s) for s in re.findall(r'^\[RESERVATION\] id=\d+ generation=(\d+) ',data,re.M)]
    require(len(gens)==3*n,'missing generation')
    result['controller']=pci_owners(data,gens[:n])
    row.update(result)
    (folder/'result.json').write_text(json.dumps(row,indent=2)+'\n')
    print('PASS',role,n,'reservations',result['power']['s5'],flush=True)
    return row


def main():
    os.umask(0o077)
    parser=argparse.ArgumentParser(description=__doc__,allow_abbrev=False)
    parser.add_argument('--image',type=Path,required=True)
    parser.add_argument('--output',type=Path,required=True)
    parser.add_argument('--accel',choices=('kvm','tcg'),default='kvm')
    parser.add_argument('--firmware',type=Path,default=Path('/usr/share/OVMF'))
    parser.add_argument('--timeout',type=int,default=90)
    args=parser.parse_args()
    args.firmware=args.firmware.resolve(strict=True)
    args.legacy_loader=None
    args.output.mkdir(parents=True,exist_ok=False)
    before=sha(args.image)
    rows=[guest(args,role) for role in ('reservations','partial-table','conflicting-sleep')]
    require(sha(args.image)==before and all(r['inputs']['disk.img']==before for r in rows),'disk changed')
    receipt=dict(status='PASS_PLATFORM_BOARD',rows=rows,image_sha256=before,
                 scripts={p.name:sha(p) for p in (Path(__file__),here/'test-platform-acpi.py',
                                                  here/'test-platform-boot.py',here/'boot_protocol.py')})
    (args.output/'receipt.json').write_text(json.dumps(receipt,indent=2)+'\n')
    print(receipt['status'])


if __name__=='__main__':
    main()
