#!/usr/bin/env python3
"""C14 retained-record checker; joins actual addresses to independently checked C13 firmware."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import re
import zlib
import numa_verify as discovery
from numa_verify import require,fields,inventory,FNV_INIT,MASK64
from numa_profiles import PROFILES

def decode(raw):
    selected=[x for x in raw.splitlines(keepends=True) if x.startswith(b'[NUMA_ALLOC]') and b'[SUMMARY]' not in x]
    require(selected and all(x.endswith(b'\n') for x in selected),'ALLOC_COMPLETE_LINES')
    records=[];digest=FNV_INIT;run=None
    for sequence,line in enumerate(selected):
        m=re.fullmatch(rb'(\[NUMA_ALLOC\]\[([A-Z]+)\] (.*)) crc=([0-9a-f]{8})',line.rstrip(b'\r\n'))
        require(m is not None and len(line)<=512,'ALLOC_RECORD')
        body,tag,text,crc=m.groups();require(zlib.crc32(body)==int(crc,16),'ALLOC_CRC')
        row=fields(text.decode());tag=tag.decode()
        require(all(type(v) is int and 0<=v<=MASK64 for v in row.values()),'ALLOC_FIELDS')
        require(row.get('schema')==1 and row.get('seq')==sequence and row.get('run',0)>0,'ALLOC_SEQUENCE')
        if run is None:run=row['run']
        require(row['run']==run,'ALLOC_RUN')
        if tag=='END':
            require(sequence==len(selected)-1 and row.get('records')==sequence and row.get('hash')==digest,'ALLOC_END_HASH')
        else:
            for byte in body+b'\n':digest=((digest^byte)*1099511628211)&MASK64
        records.append((tag,row))
    require(records[0][0]=='BEGIN' and records[-1][0]=='END','ALLOC_ENVELOPE')
    return records

def allocation(raw,profile):
    rows=decode(raw);topology=inventory(raw);spec=PROFILES[profile]
    def many(tag):return [r for k,r in rows if k==tag]
    def one(tag):
        values=many(tag);require(len(values)==1,'ALLOC_SINGLE_'+tag);return values[0]
    allowed={'BEGIN','CUT','NODE','DMA','OWNED','BOUND','RECOVERY','WORKER','END'}
    require(all(t in allowed for t,_ in rows),'ALLOC_UNKNOWN')
    begin=one('BEGIN');end=one('END');recovery=one('RECOVERY');bound=one('BOUND');dma=one('DMA')
    nodes={r['node']:r for tag,r in topology if tag=='NODE'}
    cpus={r['slot']:r for tag,r in topology if tag=='CPU'}
    ranges=[r for tag,r in topology if tag=='RANGE']
    require(begin['cpus']==spec['cpus'] and begin['nodes']==len(nodes) and begin['deadline_ns']==120000000000,'ALLOC_GEOMETRY')
    local=begin['local'];primary=begin['primary'];peer=begin['peer']
    require(primary in cpus and peer in cpus and primary!=peer and cpus[primary]['node']==local and cpus[peer]['node']!=local,'ALLOC_IDENTITIES')
    require(end['rc']==0 and end['held']==end['released']>1 and end['reaped']==2 and end['remote']!=local,'ALLOC_COMPLETION')
    cuts={r['stage']:r for r in many('CUT')}
    require(len(cuts)==len(many('CUT'))==3 and set(cuts)=={0,1,2},'ALLOC_CUTS')
    cells={(r['stage'],r['node']):r for r in many('NODE')}
    require(len(cells)==len(many('NODE'))==3*len(nodes),'ALLOC_NODE_POPULATION')
    for stage,cut in cuts.items():
        for n,node in nodes.items():
            r=cells[(stage,n)]
            require(r['eligible']*4096==node['managed_bytes'] and r['eligible']==r['global']+r['cached']+r['clients'],'ALLOC_NODE_CENSUS')
        for key in ('eligible','global','cached','clients'):
            require(cut[key]==sum(cells[stage,n][key] for n in nodes),'ALLOC_GLOBAL_CENSUS')
    require(cells[1,local]['global']==cells[1,local]['cached']==0,'ALLOC_EXHAUSTED_LOCAL')
    claimed=set();index=0;first=None;last=None;local_count=0
    for r in many('OWNED'):
        require(r['index']==index and r['pages']>0 and r['first']%4096==0 and r['node'] in nodes,'ALLOC_OWNED_INDEX')
        require(r['pages']<=end['held']-index,'ALLOC_OWNED_BOUND')
        for address in range(r['first'],r['first']+r['pages']*4096,4096):
            matches=[span for span in ranges if span['first']<=address and address+4096<=span['end']]
            require(len(matches)==1 and matches[0]['node']==r['node'],'ALLOC_ADDRESS_PROVENANCE')
            require(address not in claimed,'ALLOC_DUPLICATE_PAGE');claimed.add(address)
            if first is None:first=address
            last=address
            require(r['node']==(end['remote'] if index==end['held']-1 else local),'ALLOC_LOCAL_THEN_REMOTE')
            local_count+=r['node']==local;index+=1
    require(index==end['held'] and local_count==index-1,'ALLOC_OWNED_COUNT')
    distances=spec['distance'][local] if spec['distance'] else [10 if n==local else 20 for n in nodes]
    available=[n for n in nodes if distances[n]<255 and cells[1,n]['global']+cells[1,n]['cached']+(n==end['remote'])]
    require(available and min(available,key=lambda n:(distances[n],n))==end['remote'],'ALLOC_ORDERED_FALLBACK')
    require(recovery['original']==recovery['recovered']==first and recovery['local']==local and
            recovery['freed_slot']==peer and recovery['freed_apic']==cpus[peer]['apic'] and
            recovery['checked_words']==end['held']*512,'ALLOC_RECOVERY')
    require(bound['first']==first and bound['pages']==1 and bound['returned']==0 and bound['unchanged']==17,'ALLOC_BOUND_OOM')
    require(dma['pages']==2 and dma['alignment']==4 and dma['physical']%16384==0 and
            dma['physical']+8192<=dma['limit']<=min(spec['mib']<<20,1<<32),'ALLOC_DMA_LIMIT')
    workers=many('WORKER');require(len(workers)==2 and {w['role'] for w in workers}=={0,1},'ALLOC_WORKERS')
    require(len({(w['task'],w['life']) for w in workers})==2,'ALLOC_LIFETIMES')
    for w in workers:
        require(w['slot']==(primary if w['role']==0 else peer) and w['apic']==cpus[w['slot']]['apic'] and
                w['task']>0 and w['life']>0 and w['error']==0,'ALLOC_EXECUTION')
    # In the swapped-distance profiles the two alternatives have the same
    # admitted eligible supply; both must still have pages at the fallback cut.
    if profile in ('c14-four','c14-inverted'):
        require(nodes[1]['managed_bytes']==nodes[2]['managed_bytes'] and
                all(cells[1,n]['global']>0 for n in (1,2)),'ALLOC_EQUIVALENT_SUPPLY')
    return dict(status='PASS',held=end['held'],local_pages=local_count,remote=end['remote'],remote_physical=last,
                recovered=first,checked_words=recovery['checked_words'],workers=workers,cuts=list(cuts.values()),records=len(rows))

def command_returns(directory,meta,raw):
    commands=[json.loads(x) for x in (directory/'commands.jsonl').read_text().splitlines()]
    expected=['mem','cpu'] if meta['production'] else ['mem','cpu topology']
    if not meta['production'] and meta['profile'].startswith('c14-'):
        expected+=['alloctest numa','alloctest cache','alloctest hardening','irq check']
    require(len(commands)==len(expected),'ALLOC_COMMAND_POPULATION')
    for seq,(row,payload) in enumerate(zip(commands,expected),1):
        require(row['sequence']==seq and row['payload']==row['observed_payload']==payload and row['handler_status']==0 and
                row['classification']=='PASS' and row['observer_status']=='COMPLETED' and row['gdb_return_code']==0 and
                row['vm_id']==meta['uuid'] and row['candidate_sha256']==meta['kernel'] and row['deadline_seconds']==180,'ALLOC_HANDLER_RETURN')
        for key in ('gdb_log','gdb_command'):
            require(hashlib.sha256((directory/row[key]).read_bytes()).hexdigest()==row[key+'_sha256'],'ALLOC_OBSERVER_HASH')
        require('shell_dispatch_command_line' in row['breakpoint_stop'] and
                f'bkptno="{row["return_breakpoint_number"]}"' in row['return_stop'],'ALLOC_OBSERVER_BOUNDARIES')
        require(0<=row['start_byte_count']<row['end_byte_count']<=len(raw),'ALLOC_BYTE_BOUNDARIES')
    return commands

def check(directory):
    admissions=list((directory/'resource-attempts').glob('*/storage.json'))
    require(len(admissions)==1,'ALLOC_STORAGE_ADMISSION')
    admission=json.loads(admissions[0].read_text())
    require(admission['status']=='AVAILABLE' and admission['purpose']=='before-native' and
            admission['admission_floor_bytes']==4*1024**3 and admission['temporary_peak_bytes']==128*1024**2 and
            admission['emergency_receipt_bytes']==64*1024**2 and not admission['failed_filesystems'] and
            all(r['filesystem']['free_bytes']>=r['required_bytes'] and
                r['filesystem']['free_inodes']>=r['required_inodes'] and not r['filesystem']['read_only']
                for r in admission['filesystems'].values()),'ALLOC_STORAGE_CAPACITY')
    base=discovery.check(directory)
    meta=json.loads((directory/'launch.json').read_text());raw=(directory/'qemu-serial.log').read_bytes()
    commands=command_returns(directory,meta,raw)
    summaries=[fields(x.decode()) for x in re.findall(rb'^\[NUMA_ALLOC\]\[SUMMARY\] (.+)\r?$',raw,re.M)]
    require(len(summaries)==1,'ALLOC_POLICY_SUMMARY')
    s=summaries[0]
    require(s['schema']==1 and s['active']==1 and s['reason']==0 and s['cpus']==base['cpus'] and
            s['nodes']==base['nodes'] and 0<s['metadata_bytes']<=2*1024*1024,'ALLOC_ACTIVE_INDEX')
    result=dict(status='PASS',discovery=base,policy=s,handler_returns=[r['handler_status'] for r in commands],timing_authority=False)
    if not meta['production'] and meta['profile'].startswith('c14-'):
        result['allocation']=allocation(raw,meta['profile'])
        spec=importlib.util.spec_from_file_location('allocator_guest',Path(__file__).with_name('per-cpu-allocator-guests.py'))
        module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
        row=commands[3];segment=raw[row['start_byte_count']:row['end_byte_count']].decode().splitlines()
        records=module.decode(segment)
        topology={r['slot']:(r['apic'],) for tag,r in inventory(raw) if tag=='CPU'}
        module.validate(records,base['cpus'],topology)
        result['cache_regression']=dict(status='PASS',workers=base['cpus'],rounds_per_cpu=1024,records=len(records))
        row=commands[2];segment=raw[row['start_byte_count']:row['end_byte_count']]
        require(decode(segment)==decode(raw),'ALLOC_COMMAND_CORRELATION')
    return result

if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('directory',type=Path)
    print(json.dumps(check(parser.parse_args().directory),indent=2))
