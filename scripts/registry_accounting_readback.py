"""Read completed accounting buffers during the existing terminal production stop."""
import json
from pathlib import Path
import time
import memory_evidence as E
import lock_word
import per_cpu_evidence as V
import registry_accounting_codegen as G


def sizes(facts):
    result={'g_scheduler_cpus':facts['maximum_cpus']*facts['cpu']['size'],
            'g_cpu_count':4,'g_task_registry_lock':facts['lock']['size'],
            'g_all_tasks_count':4,'g_task_registry_generation':8}
    if 'notification' in facts:
        import reschedule_ipi_readback
        result.update(reschedule_ipi_readback.sizes(facts['notification']))
    return result


def capture_layout(root=E.ROOT):
    import reschedule_current
    facts=G.layout(True,root)
    if reschedule_current.enabled():
        import reschedule_ipi_readback
        facts['notification']=reschedule_ipi_readback.layout(root)
    return facts


def number(data,field):
    offset,size=field
    E.require(size in (1,2,4,8) and offset+size<=len(data),'REGISTRY_READBACK_SCALAR')
    return int.from_bytes(data[offset:offset+size],'little')


def decode(facts,data):
    E.require({n:len(b) for n,b in data.items()}==sizes(facts),'REGISTRY_READBACK_EXTENTS')
    count=int.from_bytes(data['g_cpu_count'],'little')
    E.require(1<=count<=facts['maximum_cpus'],'REGISTRY_READBACK_CPU_COUNT')
    rows=[];cpu=facts['cpu'];account=facts['accounting'];sample=facts['sample']
    for slot in range(count):
        body=data['g_scheduler_cpus'][slot*cpu['size']:(slot+1)*cpu['size']]
        E.require(number(body,cpu['slot'])==slot,'REGISTRY_READBACK_CPU_SLOT')
        offset,size=cpu['accounting'];state=body[offset:offset+size]
        front=number(state,account['front'])
        E.require(number(state,account['ready'])==1 and number(state,account['first_error'])==0 and
                  front&~7==0 and front&3<3,'REGISTRY_READBACK_PUBLISHED_STATE')
        # The atomic front always owns a complete buffer, even if a consumer
        # exchanged an older completed buffer into it. No newest-state claim.
        offset=account['buffers'][0]+(front&3)*sample['size']
        payload=state[offset:offset+sample['size']]
        value={name:number(payload,field) for name,field in sample.items() if name!='size'}
        E.require(value['slot']==slot and value['generation']>0 and value['task_id']>0 and
                  value['lifecycle']>0 and value['active'] in (0,1) and value['start_ns']>0 and
                  value['last_ns']>=value['start_ns'] and value['first_error']==value['clock_regressions']==value['overflows']==0,
                  'REGISTRY_READBACK_COMPLETED_SAMPLE')
        E.require((value['active'] and value['end_ns']==0) or
                  (not value['active'] and value['start_ns']<=value['end_ns']<=value['last_ns']),
                  'REGISTRY_READBACK_CLOSED_ENDPOINT')
        end=value['last_ns'] if value['active'] else value['end_ns']
        E.require(value['task_total_ns']-value['task_base_ns']==
                  value['cpu_total_ns']-value['cpu_base_ns']==end-value['start_ns'],
                  'REGISTRY_READBACK_INTERVAL_CONSERVATION')
        rows.append(dict(slot=slot,apic=number(body,cpu['apic_id']),front=front,sample=value))
    E.require(len({row['apic'] for row in rows})==count,'REGISTRY_READBACK_APIC_IDENTITY')
    locked=lock_word.owned(number(data['g_task_registry_lock'],facts['lock']['word']),'REGISTRY_READBACK_LOCK_STATE')
    members=int.from_bytes(data['g_all_tasks_count'],'little')
    generation=int.from_bytes(data['g_task_registry_generation'],'little')
    if not locked:E.require(generation>=members>=count,'REGISTRY_READBACK_STABLE_MEMBERSHIP')
    return dict(status='PASS',cpus=count,publications=rows,registry=dict(locked=locked,members=members,generation=generation,
        consistency='LOCK_FREE_AT_STOP' if not locked else 'MUTATION_IN_PROGRESS_NOT_A_REGISTRY_SNAPSHOT'),
        ordinary_boot_credit=0,authority='ELF-bound compiled layout, completed atomic-front buffers only; no reader invocation, freshness or cross-CPU simultaneity claim.')


def collect(root,evidence,runtime,candidate,result,run):
    previous=json.loads((evidence/'native-clock-readback.json').read_text())
    E.require(result['production'] and result['native_clock_boot_readback'] and
              previous['end']=='disconnect' and not previous['resumed'],'REGISTRY_READBACK_EXISTING_STOP')
    facts=capture_layout(root);symbols={p[2]:int(p[0],16) for line in (candidate/'symbols.txt').read_text().splitlines() if len(p:=line.split())==3}
    script=['set pagination off','set confirm off','target remote '+str(runtime/'gdb.sock')]
    captures=[];begin=time.monotonic_ns()
    for name,size in sizes(facts).items():
        address=symbols[name];path=evidence/('registry-accounting-'+name+'.bin')
        relative=path.relative_to(root).as_posix()
        E.require(not any(c.isspace() for c in relative),'REGISTRY_READBACK_FILENAME')
        script.append(f'dump binary memory {relative} 0x{address:x} 0x{address+size:x}')
        captures.append(dict(symbol=name,address=address,bytes=size,file=path.name))
    script+=['disconnect','quit'];path=evidence/'registry-accounting-readback.gdb';path.write_text('\n'.join(script)+'\n')
    run('registry-accounting-readback',['gdb','-q','-batch','-x',str(path),str(candidate/'kernel.elf')])
    deadline=time.monotonic()+10
    client=V.module('foundation-qemu').QmpInputClient(runtime/'qmp.sock',evidence/'registry-accounting-stopped.jsonl',deadline)
    try:
        _,identity=client.command('query-uuid',{},deadline);_,state=client.command('query-status',{},deadline)
        E.require(identity['return']['UUID']==result['vm_id'] and not state['return']['running'],'REGISTRY_READBACK_RESUMED')
    finally:client.close()
    for row in captures:
        E.require((evidence/row['file']).stat().st_size==row['bytes'],'REGISTRY_READBACK_CAPTURE_SIZE')
        row['sha256']=E.sha(evidence/row['file'])
    E.write(evidence/'registry-accounting-readback.json',dict(schema=1,vm_id=result['vm_id'],boot_id=result['boot_id'],
        candidate_id=result['candidate_id'],layout=facts,captures=captures,begin_ns=begin,end_ns=time.monotonic_ns(),
        existing_stop_sha256=E.sha(evidence/'native-clock-readback.json'),script_sha256=E.sha(path),
        stopped_sha256=E.sha(evidence/'registry-accounting-stopped.jsonl'),resumed=False))


def verify(directory):
    directory=Path(directory);receipt=json.loads((directory/'registry-accounting-readback.json').read_text())
    result=json.loads((directory/'result.json').read_text());facts=capture_layout()
    E.require(receipt['layout']==facts and receipt['schema']==1 and not receipt['resumed'] and
              result['production'] and result['native_clock_boot_readback'] and
              all(receipt[k]==result[k] for k in ('vm_id','boot_id','candidate_id')),'REGISTRY_READBACK_BINDING')
    previous=json.loads((directory/'native-clock-readback.json').read_text())
    E.require(E.sha(directory/'native-clock-readback.json')==receipt['existing_stop_sha256'] and
              previous['end']=='disconnect' and not previous['resumed'] and
              previous['end_ns']<=receipt['begin_ns']<receipt['end_ns'],'REGISTRY_READBACK_STOP_CHRONOLOGY')
    E.require(len(receipt['captures'])==len(sizes(facts)) and {r['symbol']:r['bytes'] for r in receipt['captures']}==sizes(facts),
              'REGISTRY_READBACK_CAPTURE_POPULATION')
    symbols={p[2]:int(p[0],16) for line in (directory/'symbols.txt').read_text().splitlines() if len(p:=line.split())==3}
    E.require(E.sha(directory/'symbols.txt')==json.loads((directory/'elf-facts.json').read_text())['symbols_sha256'],
              'REGISTRY_READBACK_ELF_SYMBOLS')
    calls=[json.loads(line) for line in (directory/'commands.jsonl').read_text().splitlines()]
    calls=[c for c in calls if c['name']=='registry-accounting-readback']
    E.require(len(calls)==1 and calls[0]['exit_status']==0 and calls[0]['argv'][:4]==['gdb','-q','-batch','-x'],
              'REGISTRY_READBACK_COMMAND')
    script=['set pagination off','set confirm off','target remote '+str(Path(result['runtime_session'])/'r/gdb.sock')]
    data={}
    for row in receipt['captures']:
        E.require(row['file']=='registry-accounting-'+row['symbol']+'.bin' and row['address']==symbols[row['symbol']] and
                  E.sha(directory/row['file'])==row['sha256'],'REGISTRY_READBACK_INPUT')
        target=(Path(calls[0]['argv'][4]).parent/row['file']).relative_to(Path(result['runtime_session']).parent.parent)
        script.append(f'dump binary memory {target.as_posix()} 0x{row["address"]:x} 0x{row["address"]+row["bytes"]:x}')
        data[row['symbol']]=(directory/row['file']).read_bytes()
    script+=['disconnect','quit']
    E.require((directory/'registry-accounting-readback.gdb').read_text()=='\n'.join(script)+'\n' and
              E.sha(directory/'registry-accounting-readback.gdb')==receipt['script_sha256'],'REGISTRY_READBACK_READ_ONLY')
    stopped=directory/'registry-accounting-stopped.jsonl'
    E.require(E.sha(stopped)==receipt['stopped_sha256'],'REGISTRY_READBACK_QMP_HASH')
    rows=[json.loads(line) for line in stopped.read_text().splitlines()]
    sent=[r['message'] for r in rows if r['direction']=='send']
    answers={r['message'].get('id'):r['message'].get('return') for r in rows if r['direction']=='receive' and 'return' in r['message']}
    E.require([r['execute'] for r in sent]==['qmp_capabilities','query-uuid','query-status'] and
              answers[sent[1]['id']]['UUID']==receipt['vm_id'] and answers[sent[2]['id']]['running'] is False,
              'REGISTRY_READBACK_QMP_STOPPED')
    proof=decode(facts,data)
    topology=__import__('cpu_topology_readback').verify(directory)['topology']
    E.require([row['apic'] for row in proof['publications']]==topology['apic_ids'],
              'REGISTRY_READBACK_TOPOLOGY_BINDING')
    if 'notification' in facts:
        import reschedule_ipi_readback as ipi
        result=ipi.decode(facts['notification'],data,symbols,proof['cpus'])
        E.require([r['apic'] for r in result['owners']]==topology['apic_ids'],
                  'RESCHEDULE_READBACK_TOPOLOGY')
        proof['notification']=result
        proof['notification_controls']=ipi.controls(facts['notification'],data,symbols,proof['cpus'])
    return dict(proof,candidate_id=receipt['candidate_id'])


def controls(directory):
    """Reject altered copies of actual production bytes at explicit boundaries."""
    directory=Path(directory);positive=verify(directory)
    receipt=json.loads((directory/'registry-accounting-readback.json').read_text())
    facts=receipt['layout'];data={r['symbol']:(directory/r['file']).read_bytes() for r in receipt['captures']}
    cpu=facts['cpu'];account=facts['accounting'];sample=facts['sample']
    base=cpu['accounting'][0]
    front=positive['publications'][0]['front']&3
    payload=base+account['buffers'][0]+front*sample['size']
    def changed(symbol,offset,width,value):
        copy={name:bytearray(blob) for name,blob in data.items()}
        copy[symbol][offset:offset+width]=value.to_bytes(width,'little')
        return copy
    def cpu_field(field,value):return changed('g_scheduler_cpus',*cpu[field],value)
    def account_field(field,value):
        offset,width=account[field];return changed('g_scheduler_cpus',base+offset,width,value)
    def sample_field(field,value):
        offset,width=sample[field];return changed('g_scheduler_cpus',payload+offset,width,value)
    sample_value=positive['publications'][0]['sample']
    trials={
        'missing-buffer':({**data,'g_scheduler_cpus':data['g_scheduler_cpus'][:-1]},'REGISTRY_READBACK_EXTENTS'),
        'missing-cpu':(changed('g_cpu_count',0,4,0),'REGISTRY_READBACK_CPU_COUNT'),
        'wrong-slot':(cpu_field('slot',1),'REGISTRY_READBACK_CPU_SLOT'),
        'unpublished-owner':(account_field('ready',0),'REGISTRY_READBACK_PUBLISHED_STATE'),
        'invalid-front':(account_field('front',3),'REGISTRY_READBACK_PUBLISHED_STATE'),
        'hidden-owner-error':(account_field('first_error',1),'REGISTRY_READBACK_PUBLISHED_STATE'),
        'missing-generation':(sample_field('generation',0),'REGISTRY_READBACK_COMPLETED_SAMPLE'),
        'missing-task':(sample_field('task_id',0),'REGISTRY_READBACK_COMPLETED_SAMPLE'),
        'missing-lifecycle':(sample_field('lifecycle',0),'REGISTRY_READBACK_COMPLETED_SAMPLE'),
        'invalid-active':(sample_field('active',2),'REGISTRY_READBACK_COMPLETED_SAMPLE'),
        'backward-interval':(sample_field('start_ns',sample_value['last_ns']+1),'REGISTRY_READBACK_COMPLETED_SAMPLE'),
        'hidden-sample-error':(sample_field('first_error',1),'REGISTRY_READBACK_COMPLETED_SAMPLE'),
        'duplicate-task-time':(sample_field('task_total_ns',sample_value['task_total_ns']+1),'REGISTRY_READBACK_INTERVAL_CONSERVATION'),
        'duplicate-cpu-time':(sample_field('cpu_total_ns',sample_value['cpu_total_ns']+1),'REGISTRY_READBACK_INTERVAL_CONSERVATION')}
    if positive['cpus']>1:
        trials['duplicate-apic']=(cpu_field('apic_id',positive['publications'][1]['apic']),
                                  'REGISTRY_READBACK_APIC_IDENTITY')
    missing_members=changed('g_all_tasks_count',0,4,0)
    offset,width=facts['lock']['word'];missing_members['g_task_registry_lock'][offset:offset+width]=bytes(width)
    trials['missing-stable-membership']=(missing_members,'REGISTRY_READBACK_STABLE_MEMBERSHIP')
    rejected=[]
    for name,(altered,expected) in trials.items():
        try:decode(facts,altered)
        except ValueError as error:
            E.require(str(error)==expected,'REGISTRY_READBACK_CONTROL_BOUNDARY: '+name)
            rejected.append(dict(name=name,reason=str(error)))
        else:raise ValueError('REGISTRY_READBACK_CONTROL_ACCEPTED: '+name)
    held=changed('g_task_registry_lock',offset,width,lock_word.HELD)
    held_proof=decode(facts,held)
    E.require(held_proof['registry']['consistency']=='MUTATION_IN_PROGRESS_NOT_A_REGISTRY_SNAPSHOT',
              'REGISTRY_READBACK_HELD_AUTHORITY')
    return dict(status='PASS',seed_sha256=E.sha(directory/'registry-accounting-readback.json'),
                positive_controls=2,negative_controls=rejected,new_guest_boots=0)
