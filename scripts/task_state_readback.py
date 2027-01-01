"""Copy current-task lock bytes at the already stopped production readback."""
import json
from pathlib import Path
import time
import memory_evidence as E
import lock_word
import per_cpu_evidence as V
import task_state_codegen as G
import registry_accounting_readback as R


def participants(facts,cpu_bytes,count):
    E.require(1<=count<=facts['maximum_cpus'] and len(cpu_bytes)==facts['cpu']['size']*facts['maximum_cpus'],
              'TASK_STATE_READBACK_CPU_EXTENTS')
    result=[]
    for slot in range(count):
        cpu=cpu_bytes[slot*facts['cpu']['size']:(slot+1)*facts['cpu']['size']]
        pointer=R.number(cpu,facts['cpu']['current'])
        E.require(R.number(cpu,facts['cpu']['slot'])==slot and pointer>=0xffff800000000000 and not pointer&7,
                  'TASK_STATE_READBACK_CURRENT_POINTER')
        result.append(dict(slot=slot,address=pointer,cpu=cpu))
    E.require(len({r['address'] for r in result})==count,'TASK_STATE_READBACK_DUPLICATE_CURRENT')
    return result


def decode(facts,cpu_bytes,count,locks,tasks):
    E.require(facts['schema']==6 and facts['snapshot_schema']==6,'TASK_STATE_READBACK_LAYOUT_SCHEMA')
    rows=participants(facts,cpu_bytes,count)
    E.require(len(locks)==facts['lock']['size'] and set(tasks)=={r['slot'] for r in rows},'TASK_STATE_READBACK_EXTENTS')
    scheduler_locked=lock_word.owned(R.number(locks,facts['lock']['word']),'TASK_STATE_READBACK_SCHEDULER_LOCK')
    output=[];identities=set();busy_queues=[];busy_waits=[]
    for row in rows:
        body=tasks[row['slot']];task=facts['task'];cpu=row['cpu']
        E.require(len(body)==task['size'],'TASK_STATE_READBACK_TASK_EXTENT')
        values={key:R.number(body,task[key]) for key in ('id','lifecycle_generation','state','on_cpu',
            'current_cpu_slot','queue_membership','registry_registered','registry_references','reap_claimed',
            'state_lock_lifecycle','state_lock_lease','state_lock_owner','state_lock_ready',
            'runqueue_slot','runqueue_generation','reservation_slot','reservation_sequence',
            'reservation_generation','state_revision',
            'wait_active','wait_generation','wait_kind','wake_reason','deferred_ready','wait_object_key',
            'exit_started','cleanup_done','lifecycle_notify_completed','lifecycle_notify_failed')}
        identity=values['id'],values['lifecycle_generation']
        offset,size=task['wake_intent'];intent_body=body[offset:offset+size]
        intent={key:R.number(intent_body,facts['wake_intent'][key]) for key in
            ('wait_generation','sequence','source_generation','source_slot','destination_slot','cell','cell_generation',
             'producer_slot','reason','stage')}
        owner_offset,owner_size=facts['wake_intent']['owner']
        intent_owner=tuple(R.number(intent_body[owner_offset:owner_offset+owner_size],facts['handle'][key])
                           for key in ('id','lifecycle_generation'))
        E.require(min(identity)>0 and identity not in identities and values['registry_registered']==1 and
                  values['reap_claimed']==0 and values['state_lock_ready']==1 and
                  values['state_lock_lifecycle']==identity[1], 'TASK_STATE_READBACK_LIFETIME')
        identities.add(identity)
        offset,size=task['state_lock'];lock=body[offset:offset+size]
        locked=lock_word.owned(R.number(lock,facts['lock']['word']),'TASK_STATE_READBACK_TASK_LOCK')
        queue_offset,queue_size=facts['cpu']['runqueue']
        queue=cpu[queue_offset:queue_offset+queue_size];q=facts['queue']
        E.require(queue_size==q['size'] and R.number(queue,q['slot'])==row['slot'] and
                  R.number(queue,q['initialized'])==1,'TASK_STATE_READBACK_QUEUE_IDENTITY')
        offset,size=q['lock'];queue_lock=queue[offset:offset+size]
        queue_locked=lock_word.owned(R.number(queue_lock,facts['lock']['word']),'TASK_STATE_READBACK_QUEUE_LOCK')
        queue_values={key:R.number(queue,q[key]) for key in ('generation','enqueued','dequeued',
            'moved_in','moved_out','reservations','reservation_commits','reservation_cancels',
            'reserved_count','interactive_count','normal_count','holder','class_hint')}
        if queue_locked:busy_queues.append(row['slot'])
        else:
            E.require(queue_values['class_hint']==
                (int(queue_values['interactive_count']>0) | (int(queue_values['normal_count']>0)<<1)),
                'TASK_STATE_READBACK_QUEUE_AVAILABILITY')
            E.require(queue_values['generation']>0 and queue_values['holder']==facts['values']['no_cpu'] and
                queue_values['enqueued']-queue_values['dequeued']==
                    queue_values['interactive_count']+queue_values['normal_count'] and
                queue_values['reservations']-queue_values['reservation_commits']-
                    queue_values['reservation_cancels']==queue_values['reserved_count'] and
                queue_values['reserved_count']<=queue_values['interactive_count']+queue_values['normal_count'],
                'TASK_STATE_READBACK_QUEUE_CONSERVATION')
            handoff_offset,handoff_size=facts['cpu']['handoff'];handoff=cpu[handoff_offset:handoff_offset+handoff_size]
            E.require(values['on_cpu']==1 and values['current_cpu_slot']==row['slot'] and
                      values['runqueue_slot']==row['slot'] and values['runqueue_generation']>0 and
                      values['reservation_sequence']==values['reservation_generation']==0 and
                      values['reservation_slot']==facts['values']['no_cpu'] and
                      not R.number(handoff,facts['handoff']['active']),'TASK_STATE_READBACK_STABLE_CURRENT')
            transition=R.number(cpu,facts['cpu']['transition_kind'])
            E.require(transition in (facts['values']['none'],facts['values']['wait'],facts['values']['exit']),
                      'TASK_STATE_READBACK_TRANSITION')
            if transition==facts['values']['none']:
                E.require(values['state']==facts['values']['running'] and
                          values['queue_membership']==facts['values']['queue_none'],
                          'TASK_STATE_READBACK_RUNNING')
            else:
                start,size=facts['cpu']['transition_owner'];handle=cpu[start:start+size]
                E.require(tuple(R.number(handle,facts['handle'][k]) for k in ('id','lifecycle_generation'))==identity,
                          'TASK_STATE_READBACK_TRANSITION_IDENTITY')
                generation=R.number(cpu,facts['cpu']['transition_wait_generation']);v=facts['values']
                if transition==v['wait']:
                    E.require(values['wait_active']==1 and generation>0 and
                        generation==values['wait_generation'] and values['wait_kind']!=v['wait_none'] and
                        values['state'] in (v['blocked'],v['sleeping']) and
                        values['queue_membership'] in (v['queue_none'],v['queue_wait']) and
                        values['deferred_ready'] in (0,1) and
                        (locked or ((values['wake_reason']!=v['wake_none'])==bool(values['deferred_ready']) and
                        (not values['deferred_ready'] or values['queue_membership']==v['queue_none']))),
                        'TASK_STATE_READBACK_WAIT_TRANSITION')
                else:
                    E.require(values['state']==v['zombie'] and values['exit_started']==1 and
                        values['cleanup_done']==1 and values['lifecycle_notify_completed']==1 and
                        not values['lifecycle_notify_failed'] and not values['wait_active'] and
                        values['wait_kind']==v['wait_none'] and not values['wait_object_key'] and
                        not values['deferred_ready'] and values['queue_membership']==v['queue_none'] and
                        generation==0,'TASK_STATE_READBACK_EXIT_TRANSITION')
            if locked and transition==facts['values']['wait']:
                # A remote T holder may be installing the winner without this Q.
                busy_waits.append(row['slot'])
            elif values['deferred_ready']:
                offset,size=task['stack_owner'];stack=body[offset:offset+size]
                E.require(values['registry_references']>0 and intent['cell_generation']>0 and
                    intent['producer_slot']<count and intent['cell']<facts['values']['task_slots'] and
                    R.number(stack,facts['stack_owner']['generation'])>0 and
                    R.number(stack,facts['stack_owner']['slot'])==intent['cell']+facts['values']['cpu_slots'] and
                    intent['stage']==facts['values']['intent_departure'] and intent_owner==identity and
                    intent['wait_generation']==values['wait_generation'] and
                    intent['sequence']==R.number(body,task['wake_count']) and intent['sequence']>0 and
                    intent['source_generation']==values['runqueue_generation'] and
                    intent['source_slot']==row['slot'] and 0<=intent['destination_slot']<count and
                    intent['reason']==values['wake_reason'], 'TASK_STATE_READBACK_WAKE_INTENT')
            else:E.require(intent['stage']==facts['values']['intent_none'],'TASK_STATE_READBACK_WAKE_INTENT')
        output.append(dict(slot=row['slot'],address=row['address'],values=values,locked=locked,
                           queue_locked=queue_locked,queue=queue_values,wake_intent=intent))
    return dict(status='PASS',cpus=count,current_tasks=output,scheduler_locked=scheduler_locked,
        consistency='COMMITTED_QUEUE_STATE_AT_STOP' if not busy_queues else 'QUEUE_MUTATION_IN_PROGRESS',
        busy_queues=busy_queues,busy_waits=busy_waits,ordinary_boot_credit=0,
        authority='Compiled owner-queue layout, independent of coordination-lock state. Each unlocked queue is checked at the common terminal stop; a locked queue is explicitly an unfinished transaction. T-locked wait publication is independently classified as in flight. Immutable current-task lifetime remains checked.')


def collect(root,evidence,runtime,candidate,result,run):
    prior=json.loads((evidence/'registry-accounting-readback.json').read_text())
    E.require(result['production'] and result['native_clock_boot_readback'] and not prior['resumed'],
              'TASK_STATE_READBACK_EXISTING_STOP')
    facts=G.layout(True,root)
    cpu_bytes=(evidence/'registry-accounting-g_scheduler_cpus.bin').read_bytes()
    count=int.from_bytes((evidence/'registry-accounting-g_cpu_count.bin').read_bytes(),'little')
    rows=participants(facts,cpu_bytes,count)
    symbols={p[2]:int(p[0],16) for line in (candidate/'symbols.txt').read_text().splitlines() if len(p:=line.split())==3}
    captures=[dict(name='scheduler',address=symbols['g_scheduler_lock'],bytes=facts['lock']['size'])]+[
        dict(name='task-'+str(r['slot']),address=r['address'],bytes=facts['task']['size']) for r in rows]
    begin=time.monotonic_ns();script=['set pagination off','set confirm off','target remote '+str(runtime/'gdb.sock')]
    for row in captures:
        row['file']='task-state-'+row['name']+'.bin';relative=(evidence/row['file']).relative_to(root).as_posix()
        E.require(not any(c.isspace() for c in relative),'TASK_STATE_READBACK_FILENAME')
        script.append(f'dump binary memory {relative} 0x{row["address"]:x} 0x{row["address"]+row["bytes"]:x}')
    script+=['disconnect','quit'];path=evidence/'task-state-readback.gdb';path.write_text('\n'.join(script)+'\n')
    run('task-state-readback',['gdb','-q','-batch','-x',str(path),str(candidate/'kernel.elf')])
    deadline=time.monotonic()+10
    client=V.module('foundation-qemu').QmpInputClient(runtime/'qmp.sock',evidence/'task-state-stopped.jsonl',deadline)
    try:
        _,identity=client.command('query-uuid',{},deadline);_,state=client.command('query-status',{},deadline)
        E.require(identity['return']['UUID']==result['vm_id'] and not state['return']['running'],'TASK_STATE_READBACK_RESUMED')
    finally:client.close()
    for row in captures:
        E.require((evidence/row['file']).stat().st_size==row['bytes'],'TASK_STATE_READBACK_CAPTURE_SIZE')
        row['sha256']=E.sha(evidence/row['file'])
    E.write(evidence/'task-state-readback.json',dict(schema=2,layout=facts,captures=captures,
        vm_id=result['vm_id'],boot_id=result['boot_id'],candidate_id=result['candidate_id'],
        begin_ns=begin,end_ns=time.monotonic_ns(),resumed=False,
        existing_stop_sha256=E.sha(evidence/'registry-accounting-readback.json'),script_sha256=E.sha(path),
        stopped_sha256=E.sha(evidence/'task-state-stopped.jsonl')))


def verify(directory):
    directory=Path(directory);R.verify(directory)
    record=json.loads((directory/'task-state-readback.json').read_text());facts=G.layout(True)
    previous=json.loads((directory/'registry-accounting-readback.json').read_text())
    result=json.loads((directory/'result.json').read_text())
    E.require(record['schema']==2 and record['layout']==facts and not record['resumed'] and
              all(record[k]==previous[k]==result[k] for k in ('vm_id','boot_id','candidate_id')) and
              previous['end_ns']<=record['begin_ns']<record['end_ns'] and
              E.sha(directory/'registry-accounting-readback.json')==record['existing_stop_sha256'],
              'TASK_STATE_READBACK_BINDING')
    cpu=(directory/'registry-accounting-g_scheduler_cpus.bin').read_bytes()
    count=int.from_bytes((directory/'registry-accounting-g_cpu_count.bin').read_bytes(),'little')
    rows=participants(facts,cpu,count)
    symbols={p[2]:int(p[0],16) for line in (directory/'symbols.txt').read_text().splitlines() if len(p:=line.split())==3}
    expected=[('scheduler',symbols['g_scheduler_lock'],facts['lock']['size'])]+[
        ('task-'+str(r['slot']),r['address'],facts['task']['size']) for r in rows]
    E.require([(r['name'],r['address'],r['bytes']) for r in record['captures']]==expected,'TASK_STATE_READBACK_POPULATION')
    calls=[json.loads(l) for l in (directory/'commands.jsonl').read_text().splitlines()]
    calls=[r for r in calls if r['name']=='task-state-readback']
    E.require(len(calls)==1 and calls[0]['exit_status']==0 and calls[0]['argv'][:4]==['gdb','-q','-batch','-x'],
              'TASK_STATE_READBACK_COMMAND')
    script=['set pagination off','set confirm off','target remote '+str(Path(result['runtime_session'])/'r/gdb.sock')]
    data={}
    for row in record['captures']:
        E.require(row['file']=='task-state-'+row['name']+'.bin' and E.sha(directory/row['file'])==row['sha256'],
                  'TASK_STATE_READBACK_BYTES')
        target=(Path(calls[0]['argv'][4]).parent/row['file']).relative_to(Path(result['runtime_session']).parent.parent)
        script.append(f'dump binary memory {target.as_posix()} 0x{row["address"]:x} 0x{row["address"]+row["bytes"]:x}')
        data[row['name']]=(directory/row['file']).read_bytes()
    script+=['disconnect','quit']
    E.require((directory/'task-state-readback.gdb').read_text()=='\n'.join(script)+'\n' and
              E.sha(directory/'task-state-readback.gdb')==record['script_sha256'],'TASK_STATE_READBACK_READ_ONLY')
    stopped=directory/'task-state-stopped.jsonl';E.require(E.sha(stopped)==record['stopped_sha256'],'TASK_STATE_READBACK_QMP_BYTES')
    qmp=[json.loads(l) for l in stopped.read_text().splitlines()]
    sent=[r['message'] for r in qmp if r['direction']=='send']
    answers={r['message'].get('id'):r['message'].get('return') for r in qmp if r['direction']=='receive' and 'return' in r['message']}
    E.require([r['execute'] for r in sent]==['qmp_capabilities','query-uuid','query-status'] and
              answers[sent[1]['id']]['UUID']==record['vm_id'] and answers[sent[2]['id']]['running'] is False,
              'TASK_STATE_READBACK_QMP_STOPPED')
    return dict(decode(facts,cpu,count,data['scheduler'],{r['slot']:data['task-'+str(r['slot'])] for r in rows}),
                candidate_id=record['candidate_id'])
