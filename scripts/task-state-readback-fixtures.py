#!/usr/bin/env python3
"""Synthetic byte mutations decoded with the actual compiled production layout."""
import copy
import memory_evidence as E
import lock_word
import task_state_codegen as G
import task_state_readback as R


def run():
    facts=G.layout(True);v=facts['values']
    def put(body,field,value):
        offset,size=field;body[offset:offset+size]=value.to_bytes(size,'little')
    cpu=bytearray(facts['cpu']['size']*facts['maximum_cpus'])
    locks=bytearray(facts['lock']['size']);tasks={}
    def cpu_put(data,slot,key,value):
        offset,size=facts['cpu'][key]
        put(data,(slot*facts['cpu']['size']+offset,size),value)
    for slot in range(2):
        cpu_put(cpu,slot,'slot',slot)
        cpu_put(cpu,slot,'current',0xffff800000010000+slot*4096)
        queue_base=slot*facts['cpu']['size']+facts['cpu']['runqueue'][0]
        for key,value in dict(slot=slot,initialized=1,generation=1,holder=v['no_cpu']).items():
            offset,size=facts['queue'][key];put(cpu,(queue_base+offset,size),value)
        body=bytearray(facts['task']['size']);tasks[slot]=body
        for name,value in dict(id=slot+1,lifecycle_generation=slot+11,state=v['running'],
            on_cpu=1,current_cpu_slot=slot,registry_registered=1,state_lock_ready=1,
            state_lock_lifecycle=slot+11,state_lock_owner=v['no_cpu'],runqueue_slot=slot,
            runqueue_generation=1,reservation_slot=v['no_cpu']).items():
            put(body,facts['task'][name],value)
    base=(cpu,locks,tasks)
    def decode(data):return R.decode(facts,data[0],2,data[1],data[2])
    def task_change(key,value,seed=base):
        data=copy.deepcopy(seed);put(data[2][0],facts['task'][key],value);return data
    def cpu_change(key,value,seed=base):
        data=copy.deepcopy(seed);cpu_put(data[0],0,key,value);return data
    def lock_change(key,value,task=False):
        data=copy.deepcopy(base)
        body=data[2][0] if task else data[1]
        offset,size=facts['lock'][key]
        if task:offset+=facts['task']['state_lock'][0]
        put(body,(offset,size),value);return data
    def queue_change(key,value,seed=base,lock=False):
        data=copy.deepcopy(seed);start=facts['cpu']['runqueue'][0]
        offset,size=facts['lock'][key] if lock else facts['queue'][key]
        if lock:offset+=facts['queue']['lock'][0]
        put(data[0],(start+offset,size),value);return data
    def transition(kind):
        data=cpu_change('transition_kind',v[kind]);offset,_=facts['cpu']['transition_owner']
        for name,value in (('id',1),('lifecycle_generation',11)):
            inner,size=facts['handle'][name];put(data[0],(offset+inner,size),value)
        if kind=='wait':
            cpu_put(data[0],0,'transition_wait_generation',7)
            fields=dict(state=v['blocked'],wait_active=1,wait_generation=7,wait_kind=v['wait_none']+1)
        else:
            fields=dict(state=v['zombie'],exit_started=1,cleanup_done=1,lifecycle_notify_completed=1)
        for key,value in fields.items():put(data[2][0],facts['task'][key],value)
        return data
    wait=transition('wait');exiting=transition('exit')
    deferred=task_change('deferred_ready',1,task_change('wake_reason',v['wake_none']+1,wait))
    put(deferred[2][0],facts['task']['wake_count'],1)
    put(deferred[2][0],facts['task']['registry_references'],1)
    for key,value in dict(slot=v['cpu_slots']+3,generation=7).items():
        offset,size=facts['stack_owner'][key]
        put(deferred[2][0],(facts['task']['stack_owner'][0]+offset,size),value)
    intent_base=facts['task']['wake_intent'][0]
    def intent_put(data,key,value):
        offset,size=facts['wake_intent'][key];put(data[2][0],(intent_base+offset,size),value)
    for key,value in dict(wait_generation=7,sequence=1,source_generation=1,source_slot=0,
                          destination_slot=1,producer_slot=1,cell=3,cell_generation=19,reason=v['wake_none']+1,stage=v['intent_departure']).items():
        intent_put(deferred,key,value)
    owner_base=intent_base+facts['wake_intent']['owner'][0]
    for key,value in dict(id=1,lifecycle_generation=11).items():
        offset,size=facts['handle'][key];put(deferred[2][0],(owner_base+offset,size),value)
    busy=queue_change('word',lock_word.HELD,lock=True)
    put(busy[2][0],facts['task']['state'],255)
    partial=task_change('deferred_ready',0,deferred)
    offset,size=facts['lock']['word']
    put(partial[2][0],(facts['task']['state_lock'][0]+offset,size),lock_word.HELD)
    positives={name:decode(data) for name,data in (
        ('partial-remote-winner',partial),('committed',base),('wait',wait),('deferred-wake',deferred),('exit',exiting),('writer-stopped',busy),
        ('coordination-held-queue-stable',lock_change('word',lock_word.HELD)))}
    E.require(positives['partial-remote-winner']['busy_waits']==[0],'TASK_STATE_READBACK_WAIT_WRITER')
    E.require(positives['writer-stopped']['consistency']=='QUEUE_MUTATION_IN_PROGRESS',
              'TASK_STATE_READBACK_STOPPED_WRITER_CLASSIFICATION')
    trials=[
        ('zero-identity',task_change('id',0),'LIFETIME'),
        ('foreign-lock-lifecycle',task_change('state_lock_lifecycle',12),'LIFETIME'),
        ('uninitialized-lock',task_change('state_lock_ready',0),'LIFETIME'),
        ('terminal-claim',task_change('reap_claimed',1),'LIFETIME'),
        ('unpublished-current',task_change('registry_registered',0),'LIFETIME'),
        ('wrong-cpu',task_change('current_cpu_slot',1),'STABLE_CURRENT'),
        ('off-cpu-current',task_change('on_cpu',0),'STABLE_CURRENT'),
        ('unknown-transition',cpu_change('transition_kind',v['invalid']),'TRANSITION'),
        ('uncertified-state',task_change('state',v['zombie']),'RUNNING'),
        ('queued-running',task_change('queue_membership',v['queue_wait']),'RUNNING'),
        ('invalid-scheduler-lock',lock_change('word',2),'SCHEDULER_LOCK'),
        ('invalid-task-lock',lock_change('word',2,True),'TASK_LOCK'),
        ('invalid-pointer',cpu_change('current',4096),'CURRENT_POINTER'),
        ('duplicate-current',cpu_change('current',0xffff800000011000),'DUPLICATE_CURRENT'),
        ('wrong-slot',cpu_change('slot',1),'CURRENT_POINTER'),
        ('stale-wait-generation',task_change('wait_generation',8,wait),'WAIT_TRANSITION'),
        ('wake-without-deferred',task_change('wake_reason',v['wake_none']+1,wait),'WAIT_TRANSITION'),
        ('incomplete-exit',task_change('cleanup_done',0,exiting),'EXIT_TRANSITION')]
    trials += [
        ('queue-phantom-interactive',queue_change('class_hint',1),'QUEUE_AVAILABILITY'),
        ('queue-phantom-normal',queue_change('class_hint',2),'QUEUE_AVAILABILITY'),
        ('queue-invalid-class-bits',queue_change('class_hint',4),'QUEUE_AVAILABILITY'),
        ('queue-wrong-slot',queue_change('slot',1),'QUEUE_IDENTITY'),
        ('queue-uninitialized',queue_change('initialized',0),'QUEUE_IDENTITY'),
        ('queue-invalid-lock',queue_change('word',2,lock=True),'QUEUE_LOCK'),
        ('queue-lost-member',queue_change('enqueued',1),'QUEUE_CONSERVATION'),
        ('queue-lost-reservation',queue_change('reservations',1),'QUEUE_CONSERVATION'),
        ('queue-zero-generation',queue_change('generation',0),'QUEUE_CONSERVATION'),
        ('queue-stale-holder',queue_change('holder',0),'QUEUE_CONSERVATION'),
        ('current-wrong-domain',task_change('runqueue_slot',1),'STABLE_CURRENT'),
        ('current-no-domain-generation',task_change('runqueue_generation',0),'STABLE_CURRENT'),
        ('current-still-reserved',task_change('reservation_sequence',1),'STABLE_CURRENT'),
        ('coordination-cannot-mask-invalid-state',
         task_change('state',255,lock_change('word',lock_word.HELD)),'RUNNING')]
    for key,value in dict(wait_generation=8,sequence=2,source_generation=2,source_slot=1,
                          destination_slot=512,producer_slot=2,cell=2,cell_generation=0,reason=v['wake_none']+2,stage=v['intent_completion']).items():
        changed=copy.deepcopy(deferred);intent_put(changed,key,value)
        trials.append(('wake-intent-'+key,changed,'WAKE_INTENT'))
    trials.append(('missing-delivery-pin',task_change('registry_references',0,deferred),'WAKE_INTENT'))
    foreign=copy.deepcopy(deferred)
    offset,size=facts['handle']['lifecycle_generation'];put(foreign[2][0],(owner_base+offset,size),12)
    trials.append(('wake-intent-foreign-lifetime',foreign,'WAKE_INTENT'))
    stale=copy.deepcopy(wait);offset,_=facts['cpu']['transition_owner']
    inner,size=facts['handle']['lifecycle_generation'];put(stale[0],(offset+inner,size),12)
    trials.append(('stale-transition-identity',stale,'TRANSITION_IDENTITY'))
    active=copy.deepcopy(base);offset,_=facts['cpu']['handoff'];inner,size=facts['handoff']['active']
    put(active[0],(offset+inner,size),1);trials.append(('partial-handoff',active,'STABLE_CURRENT'))
    small=copy.deepcopy(base);small[2][0].pop();trials.append(('truncated-task',small,'TASK_EXTENT'))
    absent=copy.deepcopy(base);del absent[2][1];trials.append(('missing-cpu',absent,'EXTENTS'))
    rejected=[]
    for name,data,expected in trials:
        original=copy.deepcopy(data)
        try:decode(data)
        except ValueError as error:
            E.require(str(error)=='TASK_STATE_READBACK_'+expected,'TASK_STATE_READBACK_CONTROL_REASON: '+name+': '+str(error))
            rejected.append(dict(name=name,reason=str(error),bytes_sha256=E.identity(
                dict(cpus=data[0].hex(),locks=data[1].hex(),tasks={str(k):b.hex() for k,b in data[2].items()}))))
        else:raise ValueError('TASK_STATE_READBACK_CONTROL_ACCEPTED: '+name)
        E.require(data==original,'TASK_STATE_READBACK_MUTATED_INPUT')
    return dict(status='PASS',layout=facts,positive=positives,negative_controls=rejected,
                source_sha256=E.sha(E.ROOT/'scripts/task_state_readback.py'),guest_boots=0,
                authority='Synthetic bytes and actual compiled layout; separate from candidate-bound stopped guest capture.')


if __name__=='__main__':print(E.canonical(run()).decode(),end='')
