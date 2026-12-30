#!/usr/bin/env python3
"""Independent EFI/MADT/SRAT/SLIT reader for the versioned C13 raw inventory.

Uses sets of interval boundaries and direct table searches, not the C planner.
No compiler, guest, firmware mapping or original project access is needed.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import zlib
from numa_profiles import PROFILES, arguments, geometry, machine

MASK64 = (1 << 64)-1
FNV_INIT = 14695981039346656037


def require(value, reason):
    if not value:
        raise ValueError(reason)


def fields(text):
    pairs = [word.split('=', 1) for word in text.split()]
    require(all(len(p)==2 for p in pairs) and len({p[0] for p in pairs})==len(pairs), 'FIELDS')
    return {k:(int(v, 0) if k!='hex' and re.fullmatch(r'(?:0x[0-9a-fA-F]+|0|[1-9][0-9]*)', v) else v)
            for k, v in pairs}


def inventory(raw):
    lines = raw.splitlines(keepends=True)
    selected = [line for line in lines if line.startswith(b'[NUMA]') and b'[SUMMARY]' not in line]
    require(all(line.endswith(b'\n') for line in selected), 'INCOMPLETE_LINE')
    selected = [line.rstrip(b'\r\n') for line in selected]
    require(selected and selected[0].startswith(b'[NUMA][BEGIN] ') and
            selected[-1].startswith(b'[NUMA][END] '), 'NUMA_ENVELOPE')
    records, digest, size = [], FNV_INIT, 0
    for sequence, line in enumerate(selected):
        m = re.fullmatch(rb'(\[NUMA\]\[([A-Z]+)\] (.*)) crc=([0-9a-f]{8})', line)
        require(m is not None and len(line)<=512, 'RECORD_FORMAT')
        body, name, text, crc = m.groups()
        require(zlib.crc32(body)==int(crc, 16), 'RECORD_CRC')
        row = fields(text.decode('ascii'))
        require(row.get('schema')==1 and row.get('seq')==sequence, 'SEQUENCE')
        name = name.decode()
        if name=='END':
            require(sequence==len(selected)-1 and row.get('generation')==1 and
                    row.get('records')==sequence and row.get('bytes')==size and
                    row.get('fnv64')==digest and row.get('status')=='PASS', 'END')
        else:
            require(name!='BEGIN' or sequence==0, 'DUPLICATE_BEGIN')
            for byte in body+b'\n':
                digest = ((digest^byte)*1099511628211)&MASK64
            size += len(body)+1
        records.append((name, row))
    require(size<=8*1024*1024, 'EXPORT_BUDGET')
    return records


def table(data, signature, minimum):
    require(minimum<=len(data)<=1024*1024 and data[:4]==signature.encode(), 'TABLE_HEADER_'+signature)
    length = struct.unpack_from('<I', data, 4)[0]
    require(minimum<=length<=len(data) and sum(data[:length])%256==0, 'TABLE_LENGTH_CHECKSUM_'+signature)
    return data[:length]


def entries(data, start):
    at = start
    while at<len(data):
        require(at+2<=len(data), 'ENTRY_HEADER')
        n = data[at+1]
        require(n>=2 and at+n<=len(data), 'ENTRY_LENGTH')
        yield data[at:at+n]
        at += n


def affinity(data):
    data = table(data, 'SRAT', 48)
    revision = data[8]
    require(revision in (1, 2, 3) and struct.unpack_from('<IQ', data, 36)==(1, 0), 'SRAT_REVISION')
    cpus, memory = {}, []
    for entry in entries(data, 48):
        kind = entry[0]
        require(len(entry)>={0:16, 1:40, 2:24}.get(kind, 2), 'SRAT_ENTRY')
        if kind==0 and struct.unpack_from('<I', entry, 4)[0]&1:
            apic = entry[3]
            require(entry[8]==0, 'SRAT_EID')
            domain = entry[2]+(int.from_bytes(entry[9:12], 'little')*256 if revision>=2 else 0)
        elif kind==2 and struct.unpack_from('<I', entry, 12)[0]&1:
            domain, apic = struct.unpack_from('<II', entry, 4)
        elif kind==1 and struct.unpack_from('<I', entry, 28)[0]&1:
            domain = struct.unpack_from('<I', entry, 2)[0]
            if revision==1:
                domain &= 255
            first, size = struct.unpack_from('<QQ', entry, 8)
            require(size>0 and first+size<=MASK64, 'SRAT_MEMORY_RANGE')
            memory.append((first, first+size, domain))
            continue
        else:
            continue
        require(apic!=0xffffffff and apic not in cpus, 'SRAT_CPU_DUPLICATE')
        cpus[apic] = domain
    ordered = sorted(memory)
    require(all(a[1]<=b[0] for a,b in zip(ordered, ordered[1:])), 'SRAT_OVERLAP')
    return cpus, memory


def verify(raw, profile):
    spec = PROFILES[profile]
    records = inventory(raw)
    def rows(kind): return [r for name,r in records if name==kind]
    def one(kind):
        values=rows(kind)
        require(len(values)==1, 'SINGLE_'+kind)
        return values[0]
    begin, limits = one('BEGIN'), one('LIMITS')
    require(begin['cpus']==spec['cpus'] and begin['generation']==1 and
            0<=begin['metadata_bytes']<=begin['peak_bytes']<=begin['budget']==2*1024*1024, 'SUMMARY')
    known = {'BEGIN','LIMITS','EFI','TABLE','DATA','CPU','NODE','RANGE','DISTANCES','END'}
    require(all(name in known for name,_ in records), 'UNKNOWN_RECORD')
    payloads, declarations = {}, {}
    for name,row in records:
        if name in ('EFI','TABLE','DISTANCES'):
            tag = row['tag']
            require(tag not in payloads and 0<=row['bytes']<=1024*1024, 'BLOB_DECLARATION')
            payloads[tag] = bytearray()
            declarations[tag] = row
        elif name=='DATA':
            tag = row['tag']
            require(tag in payloads and row['offset']==len(payloads[tag]), 'DATA_OFFSET')
            require(isinstance(row['hex'],str) and re.fullmatch('[0-9a-f]{2,128}',row['hex']) and
                    len(row['hex'])%2==0, 'DATA_HEX')
            payloads[tag] += bytes.fromhex(row['hex'])
            require(len(payloads[tag])<=declarations[tag]['bytes'], 'DATA_OVERFLOW')
    require(set(declarations) in ({'EFI','APIC','SRAT','SLIT'}, {'EFI','APIC','SRAT','SLIT','DIST'}), 'BLOB_SET')
    require(all(len(b)==declarations[tag]['bytes'] for tag,b in payloads.items()), 'DATA_COMPLETE')
    for tag in ('APIC','SRAT','SLIT'):
        decl = declarations[tag]
        require(decl['bytes']==decl['mapped'] and (decl['matches']==0)==(decl['bytes']==0), 'TABLE_MAPPING')

    efi = one('EFI')
    require(40<=efi['stride']<=256 and len(payloads['EFI'])%efi['stride']==0 and
            len(payloads['EFI'])//efi['stride']<=1024, 'EFI_STRIDE')
    regions = []
    for at in range(0,len(payloads['EFI']),efi['stride']):
        kind, _, first, _, count, _ = struct.unpack_from('<IIQQQQ',payloads['EFI'],at)
        require(first%4096==0 and count>0 and first+count*4096<=MASK64, 'EFI_RANGE')
        regions.append((first,first+count*4096,kind))
    regions.sort()
    require(all(a[1]<=b[0] for a,b in zip(regions,regions[1:])), 'EFI_OVERLAP')
    ram = [(a,b) for a,b,k in regions if k in (1,2,3,4,5,6,7,9,10)]
    require(limits['minimum']==1<<20 and limits['ceiling']==max(b for _,b in ram), 'LIMITS')
    total_ram = sum(b-a for a,b in ram)
    require((spec['mib']-16)<<20<=total_ram<=spec['mib']<<20, 'CONFIG_RAM')
    reservations = [(limits[k+'_first'],limits[k+'_end']) for k in ('bitmap','image','framebuffer')]
    require(all(0<=a<b<=MASK64 and a%4096==b%4096==0 for a,b in reservations), 'RESERVATIONS')
    pool = [(max(a,limits['minimum']),min(b,limits['ceiling'])) for a,b,k in regions if k==7]
    expected = []
    for a,b in pool:
        if a>=b:
            continue
        cuts=sorted({a,b}|{max(a,min(b,v)) for r in reservations for v in r})
        expected += [(l,h) for l,h in zip(cuts,cuts[1:]) if l<h and
                     not any(x<=l<h<=y for x,y in reservations)]

    madt = table(payloads['APIC'], 'APIC', 44)
    require(declarations['APIC']['matches']==1, 'MADT_COUNT')
    madt_cpus = {}
    for entry in entries(madt,44):
        if entry[0]==0:
            require(len(entry)>=8,'MADT_LOCAL_LENGTH')
            uid, apic, flags = entry[2],entry[3],struct.unpack_from('<I',entry,4)[0]
        elif entry[0]==9:
            require(len(entry)>=16,'MADT_X2_LENGTH')
            apic, flags, uid = struct.unpack_from('<III',entry,4)
        else:
            continue
        if flags&1:
            require(apic not in madt_cpus and uid not in madt_cpus.values(),'MADT_DUPLICATE')
            madt_cpus[apic]=uid
    cpus=rows('CPU');nodes=rows('NODE');ranges=rows('RANGE')
    require(len(cpus)==begin['cpus'] and [r['slot'] for r in cpus]==list(range(begin['cpus'])) and
            {r['apic'] for r in cpus}==set(madt_cpus) and len(madt_cpus)==begin['cpus'], 'CPU_CENSUS')
    require(len(nodes)==begin['nodes'] and [r['node'] for r in nodes]==list(range(begin['nodes'])), 'NODE_CENSUS')
    require(len(ranges)==begin['ranges'] and [r['index'] for r in ranges]==list(range(begin['ranges'])), 'RANGE_CENSUS')
    require(all(0<=r['node']<len(nodes) for r in cpus+ranges), 'NODE_ID')
    actual = [(r['first'],r['end'],r['node']) for r in ranges]
    require(all(a<b and a%4096==b%4096==0 for a,b,_ in actual) and
            all(a[1]<=b[0] for a,b in zip(actual,actual[1:])), 'PUBLISHED_RANGE')
    # Sweep the union of all endpoints. No page or region can be counted twice.
    cuts = sorted({v for a,b in expected for v in (a,b)}|{v for a,b,_ in actual for v in (a,b)})
    for a,b in zip(cuts,cuts[1:]):
        require(sum(l<=a<b<=h for l,h in expected)==sum(l<=a<b<=h for l,h,_ in actual), 'EFI_POOL_PARTITION')
    managed=sum(b-a for a,b in expected)
    require(managed==begin['managed_bytes']==sum(b-a for a,b,_ in actual) and managed>0, 'MANAGED_TOTAL')
    for node in nodes:
        index=node['node']
        require(node['cpus']==sum(c['node']==index for c in cpus) and
                node['managed_bytes']==sum(b-a for a,b,n in actual if n==index), 'NODE_TOTAL')
    srat_present=declarations['SRAT']['matches']!=0
    require(not spec['memory'] or srat_present or len(spec['memory'])==1, 'REQUIRED_SRAT')
    if not srat_present:
        require(begin['source']==1 and begin['reason']==1 and len(nodes)==1 and
                nodes[0]['domain']==0xffffffff and begin['metadata_bytes']==0 and
                begin['distance_source']==0 and begin['distance_reason']==1, 'ABSENT_FALLBACK')
    else:
        require(declarations['SRAT']['matches']==1 and begin['source']==2 and begin['reason']==0, 'VALID_SRAT_SOURCE')
        firmware_cpus, memory = affinity(payloads['SRAT'])
        domains = sorted(set(firmware_cpus.values())|{d for _,_,d in memory})
        require([n['domain'] for n in nodes]==domains, 'FIRMWARE_DOMAINS')
        require(all(firmware_cpus.get(c['apic'])==nodes[c['node']]['domain'] for c in cpus), 'CPU_AFFINITY')
        for a,b,node in actual:
            bounds=sorted({a,b}|{max(a,min(b,v)) for l,h,_ in memory for v in (l,h)})
            for l,h in zip(bounds,bounds[1:]):
                if l<h:
                    matches=[d for x,y,d in memory if x<=l<h<=y]
                    require(matches==[nodes[node]['domain']], 'MEMORY_AFFINITY')
        require(bool(spec['memory']) and domains==list(range(len(spec['memory']))), 'CONFIG_DOMAINS')
        require(all(firmware_cpus[c['apic']]==spec['cpu_nodes'][madt_cpus[c['apic']]] for c in cpus), 'CONFIG_CPUS')
        start=0
        for domain,mib in enumerate(spec['memory']):
            spans=[(a,b) for a,b,d in memory if d==domain]
            stop=start+(mib<<20)
            # C16 explicitly freezes Q35's low-RAM boundary. Convert physical
            # SRAT addresses to the contiguous RAM offsets used by -numa memdev.
            # No byte in the PCI hole may be claimed by a firmware RAM span.
            logical=spans
            if 'lowmem_mib' in spec:
                low=spec['lowmem_mib']<<20
                require(0<low<1<<32,'CONFIG_LOW_RAM')
                require(all(b<=low or a>=1<<32 for a,b in spans),'CONFIG_PCI_HOLE')
                logical=[(a if a<low else a-(1<<32)+low,
                          b if b<=low else b-(1<<32)+low) for a,b in spans]
            require(logical and all(start<=a<b<=stop for a,b in logical) and max(b for _,b in logical)==stop and
                    sum(b-a for a,b in spans)>=(mib<<20)-(1<<20 if domain==0 else 0), 'CONFIG_MEMORY')
            start=stop
        if declarations['SLIT']['matches']:
            require(declarations['SLIT']['matches']==1, 'SLIT_COUNT')
            slit=table(payloads['SLIT'],'SLIT',44)
            n=struct.unpack_from('<Q',slit,36)[0]
            require(slit[8]==1 and n>0 and 44+n*n==len(slit), 'SLIT_SIZE')
            require(all(slit[44+i*n+j]==10 if i==j else slit[44+i*n+j]>10
                        for i in range(n) for j in range(n)), 'SLIT_VALUES')
            want=bytes(slit[44+i*n+j] for i in domains for j in domains)
            require(begin['distance_source']==1 and begin['distance_reason']==0 and
                    bytes(payloads.get('DIST',b''))==want and one('DISTANCES')['nodes']==len(nodes), 'COMPACT_DISTANCES')
            require(spec['distance'] and want==bytes(d for row in spec['distance'] for d in row), 'CONFIG_DISTANCE')
        else:
            require(not spec['distance'] and begin['distance_source']==0 and begin['distance_reason']==1 and
                    'DIST' not in payloads, 'DISTANCE_DEFAULT')

    online=re.findall(rb'\[SMP\]\[CPU\] ONLINE slot=(\d+) apic=(\d+) role=(?:BSP|AP)\b',raw)
    ready=re.findall(rb'\[IRQ\]\[CPU_READY\] PASS slot=(\d+) apic=(\d+) timer_us=1000 handoff=1 preempt=1 stage=READY',raw)
    expect=sorted((c['slot'],c['apic']) for c in cpus)
    require(sorted(tuple(map(int,r)) for r in online)==expect==sorted(tuple(map(int,r)) for r in ready), 'RUNTIME_CPU_IDENTITY')
    require(b'PANIC' not in raw and b'[NUMA][ERROR]' not in raw and
            b'[BOOT][RUNTIME_READY] PASS cpus=%d/%d '%(len(cpus),len(cpus)) in raw, 'RUNTIME_READY')
    mem=re.findall(rb'\[MEM\]\[SUMMARY\] PASS pmm_total=(\d+) pmm_free=(\d+) pmm_used=(\d+) .*pmm_integrity=1 heap_integrity=1',raw)
    require(len(mem)==1 and int(mem[0][0])==total_ram==int(mem[0][1])+int(mem[0][2]), 'MEM_INTEGRITY')
    pools=re.findall(rb'\[MEM\]\[RESERVES\] global_frames=(\d+) eligible_free=(\d+) cached_frames=(\d+) clients=(\d+) eligible=(\d+)',raw)
    require(len(pools)==1 and int(pools[0][4])*4096==managed and
            int(pools[0][4])==sum(map(int,pools[0][1:4])), 'PMM_CENSUS')
    summaries=[fields(m.decode()) for m in re.findall(rb'^\[NUMA\]\[SUMMARY\] (.+)\r?$',raw,re.M)]
    require(len(summaries)==2 and all(all(r.get(k)==v for k,v in summary.items())
                                    for summary in summaries for r in [begin]), 'SUMMARY_AGREEMENT')
    return dict(status='PASS',profile=profile,cpus=len(cpus),nodes=len(nodes),source=begin['source'],
                srat_present=srat_present,managed_bytes=managed,ranges=len(ranges),distance_source=begin['distance_source'],
                serial_sha256=hashlib.sha256(raw).hexdigest(),records=len(records),
                raw_tables={k:hashlib.sha256(v).hexdigest() for k,v in payloads.items()})


def production_check(directory, raw, meta):
    spec=PROFILES[meta['profile']]
    count=spec['cpus']
    require(b'PANIC' not in raw and b'[NUMA][ERROR]' not in raw and
            b'[BOOT][RUNTIME_READY] PASS cpus=%d/%d '%(count,count) in raw,'PRODUCTION_READY')
    require(re.search(rb'\[BOOT\]\[IMAGE\] schema=2 profile=production source=[0-9a-f]{16} rx=0',raw) and
            b'[NUMA][BEGIN]' not in raw and b'@H2 ' not in raw, 'PRODUCTION_SURFACE')
    summaries=[fields(m.decode()) for m in re.findall(rb'^\[NUMA\]\[SUMMARY\] (.+)\r?$',raw,re.M)]
    require(len(summaries)==2 and summaries[0]==summaries[1], 'PRODUCTION_SUMMARIES')
    summary=summaries[0]
    require(summary['cpus']==count and summary['nodes']==max(1,len(spec['memory'])) and
            summary['source']==(2 if spec['memory'] else 1) and summary['reason']==(0 if spec['memory'] else 1) and
            summary['distance_source']==bool(spec['distance']), 'PRODUCTION_TOPOLOGY')
    online=re.findall(rb'\[SMP\]\[CPU\] ONLINE slot=(\d+) apic=(\d+) role=(?:BSP|AP)\b',raw)
    ready=re.findall(rb'\[IRQ\]\[CPU_READY\] PASS slot=(\d+) apic=(\d+) timer_us=1000 handoff=1 preempt=1 stage=READY',raw)
    cpu_rows=re.findall(rb'\[CPU_TOPOLOGY\]\[CPU\] schema=1 generation=1 slot=(\d+) apic=(\d+) ',raw)
    require(len(online)==len(ready)==len(cpu_rows)==count and sorted(online)==sorted(ready)==sorted(cpu_rows) and
            sorted(int(a) for a,_ in online)==list(range(count)) and len({b for _,b in online})==count,'PRODUCTION_CPUS')
    mem=re.findall(rb'\[MEM\]\[SUMMARY\] PASS pmm_total=(\d+) pmm_free=(\d+) pmm_used=(\d+) .*pmm_integrity=1 heap_integrity=1',raw)
    require(len(mem)==1 and int(mem[0][0])==int(mem[0][1])+int(mem[0][2]) and
            (spec['mib']-16)<<20<=int(mem[0][0])<=spec['mib']<<20,'PRODUCTION_MEMORY')
    pool=re.findall(rb'\[MEM\]\[RESERVES\] global_frames=(\d+) eligible_free=(\d+) cached_frames=(\d+) clients=(\d+) eligible=(\d+)',raw)
    require(len(pool)==1 and int(pool[0][4])*4096==summary['managed_bytes'] and
            int(pool[0][4])==sum(map(int,pool[0][1:4])),'PRODUCTION_CENSUS')
    commands=[json.loads(line) for line in (directory/'commands.jsonl').read_text().splitlines()]
    require(len(commands)==2,'PRODUCTION_COMMANDS')
    for sequence,(command,row) in enumerate(zip(('mem','cpu'),commands),1):
        require(row['sequence']==sequence and row['payload']==row['observed_payload']==command and
                row['handler_status']==0 and row['classification']=='PASS' and row['observer_status']=='COMPLETED' and
                row['gdb_return_code']==0 and row['vm_id']==meta['uuid'] and
                row['candidate_sha256']==meta['kernel'],'PRODUCTION_HANDLER_RETURN')
        for key in ('gdb_log','gdb_command'):
            require(hashlib.sha256((directory/row[key]).read_bytes()).hexdigest()==row[key+'_sha256'], 'PRODUCTION_GDB_LOG')
        require('shell_dispatch_command_line' in row['breakpoint_stop'] and
                f'bkptno="{row["return_breakpoint_number"]}"' in row['return_stop'],'PRODUCTION_GDB_BOUNDARY')
    return dict(status='PASS',production=True,profile=meta['profile'],cpus=count,nodes=summary['nodes'],
                source=summary['source'],distance_source=summary['distance_source'],
                managed_bytes=summary['managed_bytes'],handler_returns=[0,0],rx=0,
                serial_sha256=hashlib.sha256(raw).hexdigest(),timing_authority=False)


def check(directory):
    meta=json.loads((directory/'launch.json').read_text())
    receipt=json.loads((directory/'receipt.json').read_text())
    argv=(directory/'cmdline.bin').read_bytes().rstrip(b'\0').decode().split('\0')
    require(argv==receipt['argv'], 'LIVE_ARGV')
    p=PROFILES[meta['profile']]
    for key,value in [('-smp',geometry(meta['profile'])),('-m',f"{p['mib']}M"),
                      ('-uuid',meta['uuid']),('-accel',meta['accel']),('-machine',machine(meta['profile']))]:
        require(argv.count(key)==1 and argv[argv.index(key)+1]==value, 'LAUNCH_'+key)
    actual=[v for i,a in enumerate(argv[:-1]) if a in ('-numa','-object') for v in (a,argv[i+1])]
    require(actual==arguments(meta['profile'],p['cpus'],f"{p['mib']}M"), 'LAUNCH_NUMA')
    require(receipt['image']['sha256']==meta['image'] and receipt['elf']['sha256']==meta['kernel'], 'LAUNCH_IMAGE')
    require('via=HMP' in (directory/'stop.log').read_text(), 'CLEAN_STOP')
    raw=(directory/'qemu-serial.log').read_bytes()
    if meta.get('production'):
        return production_check(directory,raw,meta)
    return verify(raw,meta['profile'])


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory',type=Path)
    print(json.dumps(check(parser.parse_args().directory),indent=2))
