#!/usr/bin/env python3
"""C15 independent task/backing/CPU oracle, joined to firmware and CPUID proofs."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import re
import zlib
import cpu_topology_evidence as topology
import load_balance_records as balance
import numa_verify as discovery
from numa_verify import require,fields,inventory,FNV_INIT,MASK64
from numa_profiles import PROFILES

def command_list(meta):
    if meta['production']:return ['mem','cpu']
    commands=['mem','cpu topology']
    if len(PROFILES[meta['profile']]['memory'])>1:commands+=['schedtest numa']
    commands+=['alloctest cache']
    if len(PROFILES[meta['profile']]['memory'])<=1:commands+=['taskdiag load-balance']
    return commands+['taskdiag check','irq check']

def decode(raw):
    lines=[x for x in raw.splitlines(keepends=True) if x.startswith(b'[NUMA_SCHED]')]
    require(lines and all(x.endswith(b'\n') for x in lines),'SCHED_COMPLETE_LINES')
    rows=[];digest=FNV_INIT;run=None
    for seq,line in enumerate(lines):
        m=re.fullmatch(rb'(\[NUMA_SCHED\]\[([A-Z]+)\] (.*)) crc=([0-9a-f]{8})',line.rstrip(b'\r\n'))
        require(m is not None and len(line)<=768,'SCHED_RECORD')
        body,tag,text,crc=m.groups();require(zlib.crc32(body)==int(crc,16),'SCHED_CRC')
        r=fields(text.decode());tag=tag.decode()
        require(all(type(v) is int and 0<=v<=MASK64 for v in r.values()),'SCHED_FIELDS')
        require(r.get('schema')==1 and r.get('seq')==seq and r.get('run',0)>0,'SCHED_SEQUENCE')
        if run is None:run=r['run']
        require(r['run']==run,'SCHED_RUN')
        if tag=='END':require(seq==len(lines)-1 and r.get('records')==seq and r.get('hash')==digest,'SCHED_END_HASH')
        else:
            for byte in body+b'\n':digest=((digest^byte)*1099511628211)&MASK64
        rows.append((tag,r))
    require(rows[0][0]=='BEGIN' and rows[-1][0]=='END','SCHED_ENVELOPE')
    return rows

def domains(raw,n,*,capacity=32,geometry=None):
    # Independent CPUID decoder validates all emitted sets before using them.
    text='\n'.join(x.decode() for x in raw.splitlines() if x.startswith(b'[CPU_TOPOLOGY]'))
    proof=topology.verify(text,n,geometry=geometry,capacity=capacity);summary=proof['summary'];order={}
    if summary['source']:
        for r in topology.records(text)['DOMAIN']:
            if r['domain'] in (1,2) and summary['cache_status']:continue
            for cpu in range(n):
                if r['word']==cpu//64 and r['bits']&(1<<(cpu%64)):
                    key=r['slot'],cpu;order[key]=min(order.get(key,4),r['domain'])
    return proof,order

def scheduling(raw,profile):
    rows=decode(raw);spec=PROFILES[profile];n=spec['cpus']
    topo=inventory(raw);cpus={r['slot']:r for tag,r in topo if tag=='CPU'}
    spans=[r for tag,r in topo if tag=='RANGE']
    proof,levels=domains(raw,n)
    require([tag for tag,_ in rows]==['BEGIN']+['TRIAL','REAP']*11+['END'],'SCHED_POPULATION')
    begin=rows[0][1];end=rows[-1][1]
    require(begin['cpus']==n and begin['nodes']==len(spec['memory']) and begin['anchor']==0 and
            begin['trials']==11 and begin['deadline_ns']==120000000000,'SCHED_GEOMETRY')
    a,b=begin['a'],begin['b'];require(0<a<b<n and cpus[a]['node']!=cpus[b]['node'],'SCHED_PEERS')
    require(begin['node_a']==cpus[a]['node'] and begin['node_b']==cpus[b]['node'] and
            levels.get((0,a),4)==levels.get((0,b),4)==begin['tier']<4,'SCHED_EQUIVALENT_TOPOLOGY')
    require(end['rc']==end['error']==0 and end['trials']==11 and end['reaped']==34,'SCHED_COMPLETION')
    owners=set();trials=[]
    for trial in range(11):
        r=rows[1+2*trial][1];reaped=rows[2+2*trial][1]
        phase=int(trial>=5);disabled=int(trial in (2,7));missing=int(trial in (3,8));busy=int(trial==9)
        node=cpus[a if trial in (0,5) else b]['node'];mask=(1<<a)|(1<<b)
        if trial in (4,10):mask=1<<a
        if phase:mask|=1
        alternatives=[a] if trial in (4,9,10) else [a,b]
        if disabled or missing:expected=alternatives[0]
        else:
            distance=spec['distance']
            expected=min(alternatives,key=lambda slot:(distance[cpus[slot]['node']][node] if distance else
                         10 if cpus[slot]['node']==node else 20,slot))
        require(r['trial']==trial and r['phase']==phase and r['disabled']==disabled and
                r['missing']==missing and r['busy']==busy and r['mask']==mask and r['requested']==node,'SCHED_TRIAL_PROFILE')
        require(r['rc']==0 and r['task']>0 and r['life']>0 and (r['task'],r['life']) not in owners,'SCHED_LIFETIME')
        owners.add((r['task'],r['life']))
        require(r['bytes']==16384 and r['physical']%4096==0,'SCHED_STACK_RANGE')
        for address in range(r['physical'],r['physical']+r['bytes'],4096):
            found=[s for s in spans if s['first']<=address and address+4096<=s['end']]
            require(len(found)==1 and found[0]['node']==node,'SCHED_PHYSICAL_ORIGIN')
        require((r['node']==0xffffffff and r['hint_life']==0) if missing else
                (r['node']==node and r['hint_life']==r['life']),'SCHED_HINT_GENERATION')
        require(r['target']==r['expected']==r['slot']==expected and mask&(1<<r['slot']),'SCHED_DESTINATION')
        require(r['apic']==cpus[expected]['apic'] and r['first']==(0 if phase else expected) and
                r['first_apic']==cpus[r['first']]['apic'] and r['sequence']>0,'SCHED_PHYSICAL_EXECUTION')
        require(r['initial']==(0 if phase else expected),'SCHED_INITIAL_PUBLICATION')
        require((r['published']==expected and r['delivered']==r['offered']==1 and r['last']==r['waker']==0 and
                 r['wait']>0 and r['cell']==r['consumed']>0) if phase else
                all(r[k]==0 for k in ('published','delivered','offered','wait','cell','consumed','last','waker')),'SCHED_EXACT_DELIVERY')
        require(reaped['trial']==trial and reaped['tasks']==3 and reaped['complete']==1,'SCHED_RETIREMENT')
        trials.append(r)
    retired=balance.retirement(raw.decode().splitlines(),owners,n)
    retired_by_owner={(int(r['task']),int(r['lifecycle'])):r for r in retired}
    for r in trials:
        old=retired_by_owner[r['task'],r['life']]
        require(int(old['physical'],16)==r['physical'] and int(old['bytes'])==r['bytes'],'SCHED_BACKING_RETIREMENT')
    require(trials[0]['target']!=trials[1]['target'] and trials[5]['target']!=trials[6]['target'],'SCHED_NODE_SWAP')
    return dict(status='PASS',trials=trials,retired_subjects=len(retired),topology=proof,records=len(rows))

def command_returns(directory,meta,raw):
    commands=[json.loads(x) for x in (directory/'commands.jsonl').read_text().splitlines()]
    expected=command_list(meta);require(len(commands)==len(expected),'SCHED_COMMAND_POPULATION')
    for seq,(row,payload) in enumerate(zip(commands,expected),1):
        require(row['sequence']==seq and row['payload']==row['observed_payload']==payload and row['handler_status']==0 and
                row['classification']=='PASS' and row['observer_status']=='COMPLETED' and row['gdb_return_code']==0 and
                row['vm_id']==meta['uuid'] and row['candidate_sha256']==meta['kernel'] and row['deadline_seconds']==180,'SCHED_HANDLER_RETURN')
        for key in ('gdb_log','gdb_command'):
            require(hashlib.sha256((directory/row[key]).read_bytes()).hexdigest()==row[key+'_sha256'],'SCHED_OBSERVER_HASH')
        require('shell_dispatch_command_line' in row['breakpoint_stop'] and
                f'bkptno="{row["return_breakpoint_number"]}"' in row['return_stop'],'SCHED_OBSERVER_BOUNDARIES')
        require(0<=row['start_byte_count']<row['end_byte_count']<=len(raw),'SCHED_BYTE_BOUNDARIES')
    return commands

def check(directory):
    admissions=list((directory/'resource-attempts').glob('*/storage.json'));require(len(admissions)==1,'SCHED_STORAGE_ADMISSION')
    s=json.loads(admissions[0].read_text())
    require(s['status']=='AVAILABLE' and s['purpose']=='before-native' and s['admission_floor_bytes']==4*1024**3 and
            s['temporary_peak_bytes']==128*1024**2 and s['emergency_receipt_bytes']==64*1024**2 and not s['failed_filesystems'] and
            all(r['filesystem']['free_bytes']>=r['required_bytes'] and r['filesystem']['free_inodes']>=r['required_inodes']
                and not r['filesystem']['read_only'] for r in s['filesystems'].values()),'SCHED_STORAGE_CAPACITY')
    base=discovery.check(directory);meta=json.loads((directory/'launch.json').read_text());raw=(directory/'qemu-serial.log').read_bytes()
    commands=command_returns(directory,meta,raw)
    result=dict(status='PASS',discovery=base,handler_returns=[r['handler_status'] for r in commands],timing_authority=False)
    if meta['production']:
        require(b'[NUMA_SCHED]' not in raw,'SCHED_PRODUCTION_SURFACE');return result
    def segment(payload):
        row=next(r for r in commands if r['payload']==payload);return raw[row['start_byte_count']:row['end_byte_count']]
    # Boot emits a summary too; the topology command is the complete CPUID envelope.
    cpu_bytes=segment('cpu topology');proof,levels=domains(cpu_bytes,base['cpus'])
    spec=importlib.util.spec_from_file_location('c15_allocator_guest',Path(__file__).with_name('per-cpu-allocator-guests.py'))
    cache=importlib.util.module_from_spec(spec);spec.loader.exec_module(cache)
    cache_rows=cache.decode(segment('alloctest cache').decode().splitlines())
    ids={r['slot']:(r['apic'],) for tag,r in inventory(raw) if tag=='CPU'}
    cache.validate(cache_rows,base['cpus'],ids);result['cache_regression']=dict(status='PASS',workers=base['cpus'],rounds_per_cpu=1024)
    if len(PROFILES[meta['profile']]['memory'])>1:
        # Remove the duplicate boot CPUID summary; retain the command inventory.
        selected=b'\n'.join(x for x in raw.splitlines() if not x.startswith(b'[CPU_TOPOLOGY]'))+b'\n'+b'\n'.join(
            x for x in cpu_bytes.splitlines() if x.startswith(b'[CPU_TOPOLOGY]'))+b'\n'
        result['scheduling']=scheduling(selected,meta['profile'])
        require(decode(segment('schedtest numa'))==decode(raw),'SCHED_COMMAND_CORRELATION')
    else:
        body=segment('taskdiag load-balance').decode().splitlines()
        data=balance.decode(body,ids,dict(cpus=base['cpus'],profile='normal'),levels)
        result['placement_regression']=dict(status='PASS',records={k:len(v) for k,v in data['records'].items()},retired=len(data['retirement']))
    result['cpu_topology']=proof
    return result

if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('directory',type=Path)
    print(json.dumps(check(p.parse_args().directory),indent=2))
