"""Copy-only terminal topology readback, sharing the existing production stop."""
import json
from pathlib import Path
import subprocess
import tempfile
import time
import memory_evidence as E
import cpu_topology_evidence as O


def layout(root=E.ROOT):
    frozen=__import__('retained_layouts').lookup('topology',root)
    if frozen is not None:return frozen
    with tempfile.TemporaryDirectory(prefix='topology-layout-') as temporary:
        binary=Path(temporary)/'layout'
        subprocess.run(['gcc','-std=gnu11','-O2','-Wall','-Wextra','-Werror',
            'scripts/cpu-topology-readback-layout.c','-o',str(binary)],cwd=root,check=True,capture_output=True)
        return json.loads(subprocess.check_output([str(binary)],text=True))


def sizes(facts):
    return {'g_cpu_topology':facts['store']['size'],
            'g_cpus':facts['madt']['size']*facts['maximum_cpus'],'g_cpu_count':4}


def decode(facts,data):
    E.require(facts['schema']==1 and facts['maximum_cpus']==32 and facts['queries']==37 and
              facts['mask_words']==1 and facts['domains']==4,'TOPOLOGY_READBACK_SCHEMA')
    E.require(set(data)==set(sizes(facts)) and all(len(data[k])==v for k,v in sizes(facts).items()),
              'TOPOLOGY_READBACK_EXTENTS')
    store=data['g_cpu_topology']; count=int.from_bytes(data['g_cpu_count'],'little')
    def scalar(blob,kind,name):
        offset,size=facts[kind][name]
        E.require(offset+size<=len(blob) and size in (1,4,8), 'TOPOLOGY_READBACK_FIELD')
        return int.from_bytes(blob[offset:offset+size],'little')
    def part(blob,kind,field,index,target):
        offset,size=facts[kind][field];stride=facts[target]['size']
        E.require(0<=index and (index+1)*stride<=size and offset+size<=len(blob),'TOPOLOGY_READBACK_ARRAY')
        return blob[offset+index*stride:offset+(index+1)*stride]
    E.require(1<=count<=facts['maximum_cpus'] and scalar(store,'store','count')==count and
              all(scalar(store,'store',k)==1 for k in ('prepared','published','generation')),
              'TOPOLOGY_READBACK_PUBLICATION')
    state_offset,state_bytes=facts['store']['local_state']
    E.require(state_bytes==4*facts['maximum_cpus'] and
              [int.from_bytes(store[state_offset+i*4:state_offset+i*4+4],'little') for i in range(32)]==
              [2]*count+[0]*(32-count),'TOPOLOGY_READBACK_PARTICIPANTS')
    groups=[]
    def emit(kind,row):
        E.require(set(row)==set(O.FIELDS[kind].split()),'TOPOLOGY_READBACK_RECORD_FIELDS')
        groups.append('[CPU_TOPOLOGY]['+kind+'] '+' '.join(k+'='+str(row[k]) for k in O.FIELDS[kind].split()))
    summary=part(store,'store','summary',0,'summary')
    E.require(scalar(summary,'summary','online')==(1<<count)-1,'TOPOLOGY_READBACK_ONLINE_MASK')
    emit('SUMMARY',{k:scalar(summary,'summary',k) for k in O.FIELDS['SUMMARY'].split()})
    names={'apic':'apic_id','acpi':'acpi_id','bsp':'is_bsp','parser':'parser_leaf',
           'levels':'level_count','caches':'cache_count','core_type':'core_type_raw','native_model':'native_model_id'}
    identities=[]
    for slot in range(count):
        madt=data['g_cpus'][slot*facts['madt']['size']:(slot+1)*facts['madt']['size']]
        E.require(scalar(madt,'madt','state')==facts['online_state'],'TOPOLOGY_READBACK_ONLINE_STATE')
        identity={k:scalar(madt,'madt',names.get(k,k)) for k in ('slot','apic','acpi','bsp')}
        E.require(identity['slot']==slot,'TOPOLOGY_READBACK_DENSE_SLOT');identities.append(identity)
        seed=part(store,'store','identities',slot,'identity')
        raw=part(store,'store','raw',slot,'raw')
        raw_id=part(raw,'raw','identity',0,'identity')
        E.require(all(scalar(seed,'identity',names.get(k,k))==scalar(raw_id,'identity',names.get(k,k))==v
                      for k,v in identity.items()),'TOPOLOGY_READBACK_RAW_IDENTITY')
        E.require(scalar(raw,'raw','generation')==1 and scalar(raw,'raw','count')==37,'TOPOLOGY_READBACK_RAW_GENERATION')
        decoded=part(store,'store','decoded',slot,'decoded');cpu=part(decoded,'decoded','cpu',0,'cpu')
        cpu_row={k:1 if k=='schema' else scalar(cpu,'cpu',names.get(k,k)) for k in O.FIELDS['CPU'].split()}
        E.require(cpu_row['levels']<=facts['levels'] and cpu_row['caches']<=facts['caches'], 'TOPOLOGY_READBACK_COUNTS')
        emit('CPU',cpu_row)
        for domain in range(4):
            mask=part(cpu,'cpu','domains',domain,'mask')
            emit('DOMAIN',dict(schema=1,slot=slot,domain=domain,word=0,bits=scalar(mask,'mask','words')))
        for index in range(37):
            query=part(raw,'raw','queries',index,'query');registers=part(query,'query','regs',0,'registers')
            emit('RAW',dict(schema=1,slot=slot,index=index,
                **{k:scalar(query,'query',k) for k in ('leaf','subleaf','queried')},
                **{k:scalar(registers,'registers',k) for k in ('eax','ebx','ecx','edx')}))
        for index in range(cpu_row['levels']):
            level=part(decoded,'decoded','levels',index,'level')
            emit('LEVEL',dict(schema=1,slot=slot,index=index,
                **{k:scalar(level,'level',k) for k in ('type','shift','advertised','local_id')}))
        for index in range(cpu_row['caches']):
            cache=part(decoded,'decoded','caches',index,'cache')
            emit('CACHE',{k:1 if k=='schema' else slot if k=='slot' else index if k=='index'
                else scalar(cache,'cache','line_bytes' if k=='line' else k) for k in O.FIELDS['CACHE'].split()})
            mask=part(cache,'cache','members',0,'mask')
            emit('CACHE_MEMBERS',dict(schema=1,slot=slot,index=index,word=0,bits=scalar(mask,'mask','words')))
    proof=O.verify('\n'.join(groups),count,identities)
    return dict(status='PASS_INDEPENDENT_TOPOLOGY_BYTES',topology=proof,ordinary_boot_credit=0,
                source='Compiled layout and ELF-bound immutable memory, reconciled with separate MADT records.')


def collect(root,evidence,runtime,candidate,result,run):
    E.require(result['production'] and result['native_clock_boot_readback'], 'TOPOLOGY_READBACK_PRODUCTION_ROLE')
    before=json.loads((evidence/'native-clock-readback.json').read_text())
    E.require(not before['resumed'] and before['end']=='disconnect','TOPOLOGY_READBACK_EXISTING_STOP')
    facts=layout(root);symbols={p[2]:int(p[0],16) for line in (candidate/'symbols.txt').read_text().splitlines()
                               if len(p:=line.split())==3}
    script=['set pagination off','set confirm off','target remote '+str(runtime/'gdb.sock')]
    captures=[];started=time.monotonic_ns()
    for name,size in sizes(facts).items():
        address=symbols[name];path=evidence/('topology-'+name+'.bin');relative=path.relative_to(root).as_posix()
        E.require(not any(c.isspace() for c in relative),'TOPOLOGY_READBACK_FILENAME')
        script.append(f'dump binary memory {relative} 0x{address:x} 0x{address+size:x}')
        captures.append(dict(symbol=name,address=address,bytes=size,file=path.name))
    script+=['disconnect','quit'];path=evidence/'cpu-topology-readback.gdb';path.write_text('\n'.join(script)+'\n')
    run('cpu-topology-readback',['gdb','-q','-batch','-x',str(path),str(candidate/'kernel.elf')])
    import per_cpu_evidence as V
    deadline=time.monotonic()+10
    client=V.module('foundation-qemu').QmpInputClient(runtime/'qmp.sock',evidence/'cpu-topology-stopped.jsonl',deadline)
    try:
        _,identity=client.command('query-uuid',{},deadline);_,state=client.command('query-status',{},deadline)
        E.require(identity['return']['UUID']==result['vm_id'] and not state['return']['running'],'TOPOLOGY_READBACK_RESUMED')
    finally:client.close()
    for row in captures:
        E.require((evidence/row['file']).stat().st_size==row['bytes'],'TOPOLOGY_READBACK_CAPTURE_SIZE')
        row['sha256']=E.sha(evidence/row['file'])
    E.write(evidence/'cpu-topology-readback.json',dict(schema=1,vm_id=result['vm_id'],boot_id=result['boot_id'],
        candidate_id=result['candidate_id'],layout=facts,captures=captures,begin_ns=started,end_ns=time.monotonic_ns(),
        existing_stop_sha256=E.sha(evidence/'native-clock-readback.json'),script_sha256=E.sha(path),
        stopped_sha256=E.sha(evidence/'cpu-topology-stopped.jsonl'),resumed=False,ordinary_boot_credit=0))


def verify(directory):
    directory=Path(directory);receipt=json.loads((directory/'cpu-topology-readback.json').read_text())
    result=json.loads((directory/'result.json').read_text());facts=layout()
    E.require(receipt['layout']==facts and receipt['schema']==1 and not receipt['resumed'] and
              result['production'] and result['native_clock_boot_readback'] and
              all(receipt[k]==result[k] for k in ('vm_id','boot_id','candidate_id')),'TOPOLOGY_READBACK_BINDING')
    E.require(E.sha(directory/'native-clock-readback.json')==receipt['existing_stop_sha256'], 'TOPOLOGY_READBACK_STOP_BINDING')
    previous=json.loads((directory/'native-clock-readback.json').read_text())
    E.require(previous['end']=='disconnect' and not previous['resumed'] and
              previous['end_ns']<=receipt['begin_ns']<receipt['end_ns'],'TOPOLOGY_READBACK_STOP_CHRONOLOGY')
    captures=receipt['captures'];E.require({r['symbol']:r['bytes'] for r in captures}==sizes(facts) and
        len(captures)==3,'TOPOLOGY_READBACK_CAPTURE_POPULATION')
    symbols={p[2]:int(p[0],16) for line in (directory/'symbols.txt').read_text().splitlines() if len(p:=line.split())==3}
    E.require(E.sha(directory/'symbols.txt')==json.loads((directory/'elf-facts.json').read_text())['symbols_sha256'],
              'TOPOLOGY_READBACK_ELF_SYMBOLS')
    calls=[json.loads(line) for line in (directory/'commands.jsonl').read_text().splitlines()]
    calls=[c for c in calls if c['name']=='cpu-topology-readback']
    E.require(len(calls)==1 and calls[0]['exit_status']==0 and calls[0]['argv'][:4]==['gdb','-q','-batch','-x'],
              'TOPOLOGY_READBACK_COMMAND')
    script=['set pagination off','set confirm off','target remote '+str(Path(result['runtime_session'])/'r/gdb.sock')]
    data={}
    for row in captures:
        E.require(row['file']=='topology-'+row['symbol']+'.bin' and row['address']==symbols[row['symbol']] and
                  E.sha(directory/row['file'])==row['sha256'],'TOPOLOGY_READBACK_INPUT')
        target=(Path(calls[0]['argv'][4]).parent/row['file']).relative_to(Path(result['runtime_session']).parent.parent)
        script.append(f'dump binary memory {target.as_posix()} 0x{row["address"]:x} 0x{row["address"]+row["bytes"]:x}')
        data[row['symbol']]=(directory/row['file']).read_bytes()
    script+=['disconnect','quit']
    E.require((directory/'cpu-topology-readback.gdb').read_text()=='\n'.join(script)+'\n' and
              E.sha(directory/'cpu-topology-readback.gdb')==receipt['script_sha256'],'TOPOLOGY_READBACK_READ_ONLY_SCRIPT')
    stopped=directory/'cpu-topology-stopped.jsonl'
    E.require(E.sha(stopped)==receipt['stopped_sha256'],'TOPOLOGY_READBACK_QMP_HASH')
    rows=[json.loads(line) for line in stopped.read_text().splitlines()]
    sent=[r['message'] for r in rows if r['direction']=='send']
    answers={r['message'].get('id'):r['message'].get('return') for r in rows if r['direction']=='receive' and 'return' in r['message']}
    E.require([r['execute'] for r in sent]==['qmp_capabilities','query-uuid','query-status'] and
              answers[sent[1]['id']]['UUID']==receipt['vm_id'] and answers[sent[2]['id']]['running'] is False,
              'TOPOLOGY_READBACK_QMP_STOPPED')
    return dict(decode(facts,data),candidate_id=receipt['candidate_id'],layout=facts)
