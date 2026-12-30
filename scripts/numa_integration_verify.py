"""C16 composition of independent firmware, placement, allocator and CPU proofs."""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import zlib
import numa_verify as discovery
import numa_allocation_verify as allocation
import numa_scheduler_verify as scheduling
import tlb_capacity_verify as tlb_capacity
import rcu_guests
import reader_preparation_evidence as reader_preparation
import load_balance_records as balance
import numa_export_watch as export_watch
import allocator_budget_evidence as allocator_budget
import serial_defer_evidence as deferred
from numa_profiles import PROFILES
from numa_verify import require, fields, inventory

def allocator_profile(meta):
    path='kernel/src/shell/commands/allocator_test.h'
    legacy='223025131bfaa5a118ca3c16aeafabc7c6b678e03da04c37da3a00c7175dbbc3'
    source=meta['source_files'].get(path)
    selected=meta.get('allocator_budget_profile')
    if source==legacy:
        require(selected is None,'INTEGRATION_ALLOCATOR_PROFILE_SOURCE')
    else:
        current=json.loads(Path(__file__).with_name('numa-integration-runtime.json').read_text())['files'][path]
        require(source==current and selected==allocator_budget.PROFILE,'INTEGRATION_ALLOCATOR_PROFILE_SOURCE')
    return selected

def module(name):
    spec=importlib.util.spec_from_file_location(name.replace('-','_'),Path(__file__).with_name(name+'.py'))
    m=importlib.util.module_from_spec(spec);spec.loader.exec_module(m);return m

def capacity_schema(meta):
    path='kernel/src/memory/tlb_fixture.c'
    source=meta['source_files'].get(path)
    if source=='f874be4b003a255d704a3c250b66cba971e46033c6e1ee5dc5b7a628cae60aac':
        require('tlb_capacity_schema' not in meta,'INTEGRATION_TLB_SCHEMA_SOURCE')
        return 1
    current=json.loads(Path(__file__).with_name('numa-integration-runtime.json').read_text())['files'][path]
    require(source==current and meta.get('tlb_capacity_schema')==2,'INTEGRATION_TLB_SCHEMA_SOURCE')
    return 2

def command_list(meta):
    if meta['production']:return ['mem','cpu']
    p=PROFILES[meta['profile']]
    result=['mem','cpu topology']
    if meta['high']:result+=['rammap high']
    result+=['alloctest cache','alloctest hardening']
    if len(p['memory'])>1:result+=['alloctest numa','schedtest numa']
    if p['cpus']==1 or 4<=p['cpus']<=32:result+=['taskdiag load-balance','taskdiag timer-bases']
    if meta['profile']=='c16-single-4':result+=['taskdiag registry-contention']
    result+=['taskdiag rcu-readers','taskdiag rcu']
    if meta['profile']=='c16-pair-slit':result+=['tlbtest','tlbtest run']
    return result+['tlbtest capacity','clockdiag check','irq check','irq controllers','irq routes','irq boot','taskdiag check']

def commands(directory,meta,raw):
    rows=[json.loads(x) for x in (directory/'commands.jsonl').read_text().splitlines()]
    want=command_list(meta);require(len(rows)==len(want),'INTEGRATION_COMMANDS')
    for seq,(row,payload) in enumerate(zip(rows,want),1):
        require(row['sequence']==seq and row['payload']==row['observed_payload']==payload and
                row['handler_status']==0 and row['classification']=='PASS' and row['observer_status']=='COMPLETED' and
                row['gdb_return_code']==0 and row['deadline_seconds']==export_watch.command_seconds(meta,payload) and row['vm_id']==meta['uuid'] and
                row['candidate_sha256']==meta['kernel'],'INTEGRATION_HANDLER')
        for key in ('gdb_log','gdb_command'):
            require(hashlib.sha256((directory/row[key]).read_bytes()).hexdigest()==row[key+'_sha256'],'INTEGRATION_GDB_HASH')
        require('shell_dispatch_command_line' in row['breakpoint_stop'] and
                f'bkptno="{row["return_breakpoint_number"]}"' in row['return_stop'],'INTEGRATION_GDB_BOUNDARY')
        require(0<=row['start_byte_count']<row['end_byte_count']<=len(raw),'INTEGRATION_COMMAND_BYTES')
        if seq>1:require(rows[seq-2]['end_byte_count']<=row['start_byte_count'],'INTEGRATION_COMMAND_OVERLAP')
    return rows

def rcu_report(raw,topology):
    n=len(topology);rows=[];masks=[]
    schemas={
        '[RCU][STATE]':'schema seq run context coherence participants pending announced completed requested age_ns warnings reserved queued running claimed retired freeing inflight reaped refused',
        '[RCU][MASK]':'run cpus word pending',
        '[RCU][CPU]':'seq run slot apic depth ack sections irq reserved queued running submitted completed refused',
    }
    tags=[]
    for line in raw.decode().splitlines():
        if not line.startswith('[RCU]'):continue
        body,sep,crc=line.rpartition(' crc=')
        require(sep and re.fullmatch('[0-9a-f]{8}',crc) and zlib.crc32(body.encode())==int(crc,16),'RCU_CAP_CRC')
        tag,text=body.split(' ',1);r=fields(text)
        require(tag in schemas and set(r)==set(schemas[tag].split()),'RCU_CAP_FIELDS')
        require(all(isinstance(v,str) if k in ('context','coherence') else isinstance(v,int) and v>=0
                    for k,v in r.items()),'RCU_CAP_UNSIGNED')
        tags.append(tag)
        (masks if tag=='[RCU][MASK]' else rows).append((tag,r))
    require(tags==['[RCU][STATE]']+['[RCU][MASK]']*((n+63)//64 if n>32 else 0)+['[RCU][CPU]']*n,
            'RCU_CAP_RECORD_ORDER')
    require([tag for tag,_ in rows]==['[RCU][STATE]']+['[RCU][CPU]']*n,'RCU_CAP_POPULATION')
    state=rows[0][1];run=state['run']
    require(run>0 and state['schema']==1 and state['seq']==1 and state['context']=='task' and
            state['coherence']=='sampled' and state['participants']==(1<<min(n,32))-1 and
            state['completed']<=state['announced']<=state['requested'] and
            state['claimed']==state['reaped']+state['inflight'] and
            state['inflight']==state['retired']+state['freeing'],'RCU_CAP_STATE')
    require(len(masks)==((n+63)//64 if n>32 else 0),'RCU_CAP_MASK_POPULATION')
    for word,(_,r) in enumerate(masks):
        require(r['run']==run and r['cpus']==n and r['word']==word and
                0<=r['pending']<1<<min(64,n-word*64),'RCU_CAP_MASK_BITS')
    if masks:require(masks[0][1]['pending']&0xffffffff==state['pending'],'RCU_CAP_LOW_WORD')
    else:require(state['pending']&~state['participants']==0,'RCU_CAP_PENDING')
    for slot,(_,r) in enumerate(rows[1:]):
        require(r['run']==run and r['seq']==slot+2 and r['slot']==slot and r['apic']==topology[slot][0] and
                r['submitted']==r['completed']+r['queued']+r['running'] and r['sections']>=r['irq'],'RCU_CAP_CPU')
    return dict(status='PASS',cpus=n,mask_words=len(masks),sampled=True)

def check(directory):
    directory=Path(directory);meta=json.loads((directory/'launch.json').read_text())
    require(meta['campaign']=='c16-integration-v1','INTEGRATION_CAMPAIGN')
    s=list((directory/'resource-attempts').glob('*/storage.json'));require(len(s)==1,'INTEGRATION_STORAGE_RECEIPT')
    admission=json.loads(s[0].read_text())
    require(admission['status']=='AVAILABLE' and admission['purpose']=='before-native' and
            admission['admission_floor_bytes']==4*1024**3 and admission['temporary_peak_bytes']==128*1024**2 and
            admission['emergency_receipt_bytes']==64*1024**2 and not admission['failed_filesystems'] and
            all(r['filesystem']['free_bytes']>=r['required_bytes'] and r['filesystem']['free_inodes']>=r['required_inodes']
                and not r['filesystem']['read_only'] for r in admission['filesystems'].values()),'INTEGRATION_STORAGE')
    raw=(directory/'qemu-serial.log').read_bytes();debug=(directory/'qemu-debugcon.log').read_bytes()
    base=discovery.check(directory);capacity=module('test-capacity-qemu').check_capacity(directory)
    rows=commands(directory,meta,raw)
    result=dict(status='PASS',discovery=base,capacity=capacity,handler_returns=[r['handler_status'] for r in rows],
                timing_authority=False)
    if meta.get('topology_export_profile'):
        result['topology_export']=export_watch.verify(directory/'topology-export',len(raw),
            next(r for r in rows if r['payload']=='cpu topology'))
    if meta['production']:return result
    def segment(payload):
        row=next(r for r in rows if r['payload']==payload)
        return raw[row['start_byte_count']:row['end_byte_count']]
    n=base['cpus'];ids={int(slot):(int(apic),role.decode()) for slot,apic,role in
        re.findall(rb'\[SMP\]\[CPU\] ONLINE slot=(\d+) apic=(\d+) role=(BSP|AP)',raw)}
    p=PROFILES[meta['profile']]
    cpuid=segment('cpu topology')
    topology,levels=scheduling.domains(cpuid,n,capacity=2048,
        geometry=(p.get('sockets',1),p.get('cores',p['cpus']),p.get('threads',1)))
    require(topology['apic_ids']==[ids[i][0] for i in range(n)],'INTEGRATION_CPUID_APIC_BINDING')
    require(all(r['bsp']==int(ids[r['slot']][1]=='BSP') for r in
        scheduling.topology.records(cpuid.decode())['CPU']),'INTEGRATION_CPUID_BSP_BINDING')
    if meta['profile'].startswith('c16-wide-'):
        require(max(v[0] for v in ids.values())>=n and len({v[0] for v in ids.values()})==n,'INTEGRATION_SPARSE_APIC')
    cache=module('per-cpu-allocator-guests')
    cache_raw=segment('alloctest cache')
    cache_rows=cache.decode(cache_raw.decode().splitlines())
    cache.validate(cache_rows,n,ids,capacity=n,budget_profile=allocator_profile(meta))
    result['cache']=dict(status='PASS',workers=n,rounds=1024)
    if meta.get('allocator_budget_profile'):
        result['cache']['budget']=allocator_budget.validate(cache_rows,n)
        result['cache']['export']=deferred.validate_scope(cache_raw,session=1)
    if len(p['memory'])>1:
        result['allocation']=allocation.allocation(raw,meta['profile'])
        require(allocation.decode(segment('alloctest numa'))==allocation.decode(raw),'INTEGRATION_ALLOC_BINDING')
        selected=b'\n'.join(x for x in raw.splitlines() if not x.startswith(b'[CPU_TOPOLOGY]'))+b'\n'+b'\n'.join(
            x for x in cpuid.splitlines() if x.startswith(b'[CPU_TOPOLOGY]'))+b'\n'
        result['scheduling']=scheduling.scheduling(selected,meta['profile'])
        require(scheduling.decode(segment('schedtest numa'))==scheduling.decode(raw),'INTEGRATION_SCHED_BINDING')
    if n==1 or 4<=n<=32:
        b=balance.decode(segment('taskdiag load-balance').decode().splitlines(),ids,dict(cpus=n,profile='normal'),levels)
        result['placement']=dict(status='PASS',retired=len(b['retirement']))
        import timer_base_records
        result['timers']=timer_base_records.decode(segment('taskdiag timer-bases').decode().splitlines(),ids,
            dict(cpus=n,profile='normal'),capacity=2048,owner_bits=16)
    reader_raw=segment('taskdiag rcu-readers')
    if reader_preparation.selected(meta):
        result['readers']=reader_preparation.verify(reader_raw,ids)
    else:
        rcu_guests.validate('taskdiag rcu-readers',rcu_guests.decode(reader_raw.decode().splitlines()),ids)
    if meta['profile']=='c16-single-4':
        lines=segment('taskdiag registry-contention').decode().splitlines()
        records=rcu_guests.decode(lines)
        rcu_guests.validate('taskdiag registry-contention',records,ids)
        retired=rcu_guests.contention_retirement(lines,records,ids)
        result['registry_contention']=dict(status='PASS',cpus=n,records=len(records),retired=len(retired))
    result['rcu']=rcu_report(segment('taskdiag rcu'),ids)
    result['tlb_capacity']=tlb_capacity.verify(debug,segment('tlbtest capacity'),ids,schema=capacity_schema(meta))
    if meta['profile']=='c16-pair-slit':
        module('test-numa-stack-regressions') # Select current inherited runtime contracts.
        tlb=module('verify-tlb-shootdown');result['tlb_full']=[];previous=0
        import request_local_cycles
        for invocation,payload in enumerate(('tlbtest','tlbtest run'),1):
            marker=f'[TLB][BEGIN] schema=7 invocation={invocation} '.encode();require(debug.count(marker)==1,'INTEGRATION_TLB_BEGIN')
            at=debug.index(marker);finish=re.search(rb'\[TLB\]\[END\][^\n]+\n',debug[at:]);require(finish,'INTEGRATION_TLB_END')
            trace=debug[at:at+finish.end()]
            lines=tlb.bind_trace(segment(payload).decode().splitlines(),trace)
            proof=tlb.verify_tlb(lines,ids,result['tlb_capacity']['root'],bool(result['tlb_capacity']['x2apic']),previous,
                                 timing_contract=request_local_cycles.CONTRACT)
            previous=proof['generation_last'];result['tlb_full'].append(proof)
    result['cpu_topology']=topology
    return result
