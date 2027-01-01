#!/usr/bin/env python3
"""Compare the PCI inventory to physical MCFG bytes and independent QEMU replies."""
import argparse
from collections import Counter
import json
import os
from pathlib import Path
import re
import runpy
import socket
import struct

here = Path(__file__).resolve().parent
acpi = runpy.run_path(str(here/'test-platform-acpi.py'))
boot = acpi['boot']
require, sha = boot['require'], boot['sha']
LAST_BUS_ROLES = ('last-bus', 'contained')


def contained_table(original):
    """Preserve the Q35 ECAM translation, shortening only its inclusive upper bus."""
    require(len(original)==60 and original[:4]==b'MCFG' and not sum(original)%256 and
            struct.unpack_from('<HBBI', original,52)==(0,0,255,0), 'unexpected Q35 MCFG')
    data=bytearray(original)
    # Two firmware producers can describe nested ranges in the same PCI segment.
    struct.pack_into('<4sI',data,28,b'HOBB',0x01000013)
    data[55]=224
    data[9]=0
    data[9]=-sum(data)&255
    return bytes(data)


def qmp_inventory(folder, sock, stream, label):
    request = {'execute':'query-pci', 'id':label}
    sock.sendall((json.dumps(request)+'\n').encode())
    raw = stream.readline(1024*1024)
    (folder/(label+'.json')).write_bytes(raw)
    reply = json.loads(raw)
    buses = sorted(bus['bus'] for bus in reply['return'])
    require(reply['id'] == label and buses == ([0,254] if folder.name in LAST_BUS_ROLES else [0]),
            'QMP inventory response')
    inventory, apertures = {}, {}

    def collect(devices, bus):
        for d in devices:
            require(d['bus'] == bus and 0<=bus<=255 and 0<=d['slot']<=31 and 0<=d['function']<=7,
                    'invalid QMP function')
            bdf = f"0000:{bus:02x}:{d['slot']:02x}.{d['function']}"
            require(bdf not in inventory, 'duplicate QMP function')
            inventory[bdf] = (d['id']['vendor'], d['id']['device'], d['class_info']['class'])
            if inventory[bdf] == (0x1b36, 0x000d, 0x0c03):
                region, = [r for r in d['regions'] if r.get('bar') == 0 and r['type'] == 'memory']
                require(region['size'] == 16384 and region['address'] > 0, 'unexpected xHCI aperture')
                apertures[bdf] = region['address'], region['size']
            if 'pci_bridge' in d:
                bridge = d['pci_bridge']
                collect(bridge['devices'], bridge['bus']['secondary'])
    for group in reply['return']:
        collect(group['devices'], group['bus'])
    if folder.name in LAST_BUS_ROLES:
        require('0000:fe:00.0' in inventory and '0000:ff:00.0' in inventory,
                'missing bridge or peripheral on final bus')
    require('0000:01:00.0' in inventory and '0000:00:1f.3' in inventory,
            'missing downstream or multifunction device')
    return inventory, apertures


def decode(line):
    fields = {}
    for pair in line.split():
        key, value = pair.split('=',1)
        require(key not in fields and value, 'repeated or empty value')
        fields[key] = value
    return fields


def messages(text, inventory, records, role):
    expected, apertures = inventory
    events = re.findall(r'^\[PCI\]\[(BEGIN|MCFG|FUNCTION|END)\] ([^\n]+)$', text, re.M)
    count = len(records) + len(expected) + 2
    require(len(events) == 3*count, 'incorrect number of boot and shell PCI records')
    reference = None
    for run in range(3):
        batch = []
        for event, line in events[run*count:(run+1)*count]:
            fields = decode(line)
            require(fields.pop('source') == ('boot' if not run else 'command'), 'wrong PCI producer')
            batch.append((event,fields))
        if not run:
            reference=batch
        require(batch==reference, 'PCI inventory changed between boot and shell')
    require([k for k,_ in reference]==['BEGIN']+['MCFG']*len(records)+['FUNCTION']*len(expected)+['END'],
            'PCI record order')
    start, finish = reference[0][1], reference[-1][1]
    for stats in (start,finish):
        require(int(stats['records']) == len(records) and int(stats['functions']) == len(expected),
                'PCI counts disagree')
    require(int(finish['omitted'])==0 and int(finish['windows'])==1, 'missing functions or extra window')
    invalid = role=='invalid'
    second = role=='second-controller'
    require(finish['status']==('PARTIAL' if invalid else 'COMPLETE') and
            int(finish['errors'])==int(invalid) and int(finish['xhci_deferred'])==0,
            'inventory status does not reflect hardware')
    table_data = [fields for event,fields in reference if event=='MCFG']
    for i,(row,(index,physical,data)) in enumerate(zip(table_data,records)):
        addr,segment,first,last,_ = struct.unpack_from('<QHBBI',data,44)
        values = dict(index=i,table_index=index,table=physical,length=len(data),
                      entry_index=0,entry=physical+44,base=addr,start=first,end=last,segment=segment)
        for name,value in values.items():
            require(int(row[name],0)==value, 'PCI table source mismatch '+name)
        require(row['acpi']=='ok', 'unexpected ACPI status')
    ready = [r for r in table_data if r['decision']=='ready']
    require(len(ready)==1 and ready[0]['scan']=='complete', 'expected one complete ECAM scan')
    good = ready[0]
    base = int(good['base'],0)
    require(int(good['first'],0)==base and int(good['start'])==0 and int(good['end'])==255 and
            int(good['bytes'],0)==256<<20, 'unexpected primary MCFG geometry')
    if role=='duplicate':
        require(records[0][2]==records[1][2] and records[0][1]!=records[1][1], 'duplicate fixture changed')
        canonical=min(pa for _,pa,_ in records)+44
        require(int(good['entry'],0)==canonical and all(int(row['canonical'],0)==canonical and
                int(row['table_copies'])==int(row['copies'])==2 for row in table_data),
                'duplicate count or source')
        require(Counter(r['decision'] for r in table_data)=={'ready':1,'duplicate':1},'duplicate handling')
    if role=='contained':
        require(Counter(r['decision'] for r in table_data)=={'ready':1,'contained':1},
                'nested ECAM window not retained as contained')
        short, = [r for r in table_data if r['decision']=='contained']
        tables={pa:data for _,pa,data in records}
        full=tables[int(good['table'],0)]
        subset=tables[int(short['table'],0)]
        require(len(tables)==2 and full[28:36]!=subset[28:36] and subset==contained_table(full),
                'wrong nested MCFG pair in firmware')
        require(int(short['first'],0)==base and int(short['bytes'],0)==225<<20 and
                all(int(r['table_copies'])==int(r['copies'])==1 and
                    int(r['canonical'],0)==int(good['entry'],0) for r in table_data),
                'contained window geometry, source or copy counts')
        require(expected.get('0000:ff:00.0')==(0x1b36,0x0005,0x00ff),
                'missing test device beyond contained bus range')
    if role=='invalid':
        require(Counter(r['decision'] for r in table_data)=={'ready':1,'bus_range':1}, 'invalid window accepted')
    require(all(r['scan']=='skipped' for r in table_data if r['decision']!='ready'),
            'attempt to use a rejected or redundant window')
    found = {}
    controllers = []
    for event,row in reference:
        if event!='FUNCTION':
            continue
        bdf = row['bdf']
        require(bdf in expected and bdf not in found and int(row['index'])==len(found), 'unexpected BDF '+bdf)
        found[bdf]=(int(row['vendor'],0), int(row['device'],0), (int(row['class'],0)<<8)|int(row['subclass'],0))
        _, bus, slotfn = bdf.split(':')
        slot,fn = slotfn.split('.')
        if found[bdf][2]==0x0c03 and int(row['progif'],0)==0x30:
            require(row['xhci']=='started' and row['msi'] in ('prepared','unavailable'),
                    'unexpected xHCI state '+bdf)
            controllers.append(bdf)
        address=base+(int(bus,16)<<20)+(int(slot,16)<<15)+(int(fn)<<12)
        require(int(row['physical'],0)==address, 'ECAM address mismatch '+bdf)
    require(len(controllers)==1+int(second) and controllers==sorted(apertures),
            'missing xHCI or wrong BDF order')
    owner_rows = [decode(line) for line in re.findall(r'^\[PCI_INSTANCE\] (.+)$',text,re.M)]
    rows = [r for r in owner_rows if r['driver']=='xhci']
    require(len(rows)==3*len(controllers), 'unexpected number of xHCI reservations')
    owners, generations, allocated = set(), set(), []
    for i,bdf in enumerate(controllers):
        boot, first, repeat = rows[i::len(controllers)]
        require([x.pop('source') for x in (boot,first,repeat)]==['boot','command','command']
                and boot==first==repeat and boot['bdf']==bdf, 'PCI ownership changed '+bdf)
        base, size = apertures[bdf]
        require(boot['state']=='ready' and boot['claimed']=='1' and boot['owner']==boot['id']
                and boot['reason']=='none' and int(boot['vector'])==64+i
                and int(boot['mmio'],0)==base and int(boot['bytes'],0)==size,
                'binding differs from hardware '+bdf)
        require(boot['id'] not in owners and int(boot['generation'])>0 and
                boot['generation'] not in generations and
                all(base+size <= low or high <= base for low,high in allocated),
                'shared identity or MMIO '+bdf)
        owners.add(boot['id'])
        generations.add(boot['generation'])
        allocated.append((base,base+size))
    require(found==expected, 'functions do not match QMP')
    require(text.count('component=xhci action=begin')==text.count('component=xhci action=complete')
            ==text.count('[PCI][DMA] policy=coherent-snooped ')==len(controllers),
            'xHCI activation count changed')
    return finish


def run(args, role, extra):
    result={}
    def options(folder, inputs):
        flags = ['-serial','file:console.log','-qmp','unix:qmp,server=on,wait=off',
                 '-device','pcie-root-port,id=rp1,chassis=1,slot=3,bus=pcie.0,addr=0x3',
                 '-device','pci-testdev,id=downstream,bus=rp1,addr=0x0']
        if role in LAST_BUS_ROLES:
            flags.extend(['-device','pxb-pcie,id=expander,bus=pcie.0,bus_nr=254,addr=0x7',
                          '-device','pcie-root-port,id=farport,bus=expander,chassis=2,slot=4,addr=0x0',
                          '-device','pci-testdev,id=far,bus=farport,addr=0x0'])
        if role=='second-controller':
            flags.extend(['-device','qemu-xhci,id=additional,bus=pcie.0,addr=0x5'])
        if extra:
            data=bytearray(extra)
            if role=='invalid':
                data[54:56]=bytes([7,4])
                data[9]=0
                data[9]=-sum(data)&255
            dest=folder/'extra.aml'
            dest.write_bytes(data)
            inputs[dest.name]=sha(dest)
            flags.extend(['-acpitable','file='+dest.name])
        return flags

    def inspect(folder,capture,root,regions,command,wait,text):
        rows=acpi['firmware'](capture,root,regions)
        records=[(i,pa,(folder/f'sdt-{i}.bin').read_bytes()) for i,sig,pa,_,_ in rows if sig=='MCFG']
        require(len(records)==1+bool(extra), 'expected MCFG installation count')
        snapshot=acpi['snapshot_reader'](folder,capture)
        stable=snapshot('before')
        with socket.socket(socket.AF_UNIX) as sock:
            sock.settimeout(5)
            fd=os.open(folder,os.O_RDONLY|os.O_DIRECTORY)
            try:
                sock.connect(f'/proc/self/fd/{fd}/qmp')
            finally:
                os.close(fd)
            with sock.makefile('rb') as stream:
                require('QMP' in json.loads(stream.readline(65536)), 'QMP handshake')
                sock.sendall(b'{"execute":"qmp_capabilities","id":"start"}\n')
                require(json.loads(stream.readline(65536))=={'return':{},'id':'start'}, 'QMP ready')
                expected=qmp_inventory(folder,sock,stream,'first')
                for i in (1,2):
                    command('pci')
                    wait(r'(?s)'+(r'\[PCI\]\[END\] source=command [^\n]+\n.*?'*i))
                    require(stable==snapshot('after'+str(i)), 'mapping state changed after pci')
                require(expected==qmp_inventory(folder,sock,stream,'last'), 'QMP changed')
        result.update(qmp=expected[0],apertures=expected[1],stable=stable,tables=rows)
        result['summary']=messages(text(),expected,records,role)

    row=boot['run'](args,role,uart=options,inspect=inspect)
    folder=args.output/role
    check=(folder/'console.log').read_text(errors='replace')
    records=[(i,pa,(folder/f'sdt-{i}.bin').read_bytes()) for i,sig,pa,_,_ in result['tables'] if sig=='MCFG']
    require(messages(check,(result['qmp'],result['apertures']),records,role)==result['summary'],
            'late output changed PCI result')
    notice = f'qemu-system-x86_64: terminating on signal 15 from pid {os.getpid()} (python3)\n'
    require((folder/'qemu.log').read_text() in ('',notice),'unexpected QEMU diagnostic')
    row.update(result, replies={k:sha(folder/(k+'.json')) for k in ('first','last')})
    (folder/'result.json').write_text(json.dumps(row,indent=2)+'\n')
    print('PASS PCI',role,len(row['qmp']),'functions',flush=True)
    return row


def main():
    os.umask(0o077)
    p=argparse.ArgumentParser(description=__doc__,allow_abbrev=False)
    p.add_argument('--image',type=Path,required=True)
    p.add_argument('--output',type=Path,required=True)
    p.add_argument('--firmware',type=Path,default=Path('/usr/share/OVMF'))
    p.add_argument('--timeout',type=int,default=90)
    p.add_argument('--accel',choices=('kvm','tcg'),default='kvm')
    args=p.parse_args()
    args.legacy_loader=None
    args.output.mkdir(parents=True,exist_ok=False)
    args.firmware=args.firmware.resolve(strict=True)
    before=sha(args.image)
    rows=[run(args,'bridge',None)]
    index=next(i for i,sig,*_ in rows[0]['tables'] if sig=='MCFG')
    raw=(args.output/'bridge'/f'sdt-{index}.bin').read_bytes()
    rows.extend([run(args,'last-bus',None),run(args,'duplicate',raw),
                 run(args,'invalid',raw),run(args,'second-controller',None),
                 run(args,'contained',contained_table(raw))])
    require(sha(args.image)==before and all(row['inputs']['disk.img']==before for row in rows),'disk changed')
    data=dict(status='PASS_PLATFORM_PCI',rows=rows,image_sha256=before,
              scripts={p.name:sha(p) for p in (Path(__file__),here/'test-platform-acpi.py',
                                               here/'test-platform-boot.py',here/'boot_protocol.py')})
    (args.output/'receipt.json').write_text(json.dumps(data,indent=2)+'\n')
    print(data['status'])

if __name__=='__main__':
    main()
