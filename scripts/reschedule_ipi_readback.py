"""Decode the production IDT and permanent notification state at the existing all-stop."""
import json
from pathlib import Path
import subprocess
import tempfile

import memory_evidence as E
import lock_word


def layout(root):
    frozen=__import__('retained_layouts').lookup('ipi',root)
    if frozen is not None:return frozen
    with tempfile.TemporaryDirectory(prefix='reschedule-ipi-layout-') as temp:
        binary = Path(temp)/'layout'
        subprocess.run(['gcc','-std=gnu11','-O2','-ffunction-sections','-fdata-sections',
                        '-DHOBBYOS_LOCK_VALIDATOR=0','scripts/reschedule-ipi-readback-layout.c',
                        '-Wl,--gc-sections','-o',str(binary)],cwd=root,check=True,capture_output=True)
        return json.loads(subprocess.check_output([str(binary)],text=True))


def sizes(facts):
    return {'g_idt':facts['gate']['size']*facts['entries'], 'g_idtr':facts['idtr']['size'],
            'g_wake_cells':facts['cell']['size']*facts['capacity'],
            'g_scheduler_lock':facts['coordination']['size'], 'g_wake_stats':facts['stats']['size']}


def decode(facts, data, symbols, count):
    from registry_accounting_readback import number
    gate, idtr = facts['gate'], facts['idtr']
    table = data['g_idt']
    E.require(facts['vector']==209 and facts['entries']==256 and len(table)==gate['size']*facts['entries'] and
              len(data['g_idtr'])==idtr['size'] and number(data['g_idtr'],idtr['base'])==symbols['g_idt'] and
              number(data['g_idtr'],idtr['limit'])==len(table)-1, 'RESCHEDULE_READBACK_IDTR')
    for vector in range(32,facts['entries']):
        entry = table[vector*gate['size']:(vector+1)*gate['size']]
        target = (number(entry,gate['offset_high'])<<32 | number(entry,gate['offset_mid'])<<16 |
                  number(entry,gate['offset_low']))
        E.require(target==symbols['irq_vector_'+str(vector)] and number(entry,gate['selector'])==8 and
                  number(entry,gate['type_attributes'])==0x8e and number(entry,gate['ist'])==0 and
                  number(entry,gate['reserved'])==0, 'RESCHEDULE_READBACK_GATE_'+str(vector))
    cpu, notification = facts['cpu'], facts['notification']
    offset, size = cpu['notification']
    E.require(size==notification['size'] and offset+size<=cpu['size'] and
              0<count<=len(data['g_scheduler_cpus'])//cpu['size'],'RESCHEDULE_READBACK_OWNER_EXTENT')
    inbox,cell=facts['inbox'],facts['cell']
    capacity=facts['capacity']
    E.require(capacity==1536 and inbox['bits'][1]*8==capacity and cpu['inbox'][1]==inbox['size']
              and cell['value'][1]==facts['intent']['size'] and
              all(len(data[name])==extent for name,extent in sizes(facts).items()),'REMOTE_READBACK_EXTENTS')
    def fields(group,body,omit=()):
        return {key:number(body,pos) for key,pos in facts[group].items() if key!='size' and key not in omit}
    stats=fields('stats',data['g_wake_stats'])
    locked=lock_word.owned(number(data['g_scheduler_lock'],facts['coordination']['word']),'REMOTE_READBACK_LOCK')
    cells=data['g_wake_cells']
    def descriptor(index):
        start=index*cell['size']
        return cells[start:start+cell['size']]
    reserved={i:g for i in range(capacity) if (g:=number(descriptor(i),cell['generation']))}
    E.require(len(set(reserved.values()))==len(reserved),'REMOTE_READBACK_RESERVATION_ALIAS')
    owners=[];visible={};identities=set()
    for slot in range(count):
        start=slot*cpu['size']
        body=data['g_scheduler_cpus'][start:start+cpu['size']]
        state=body[offset:offset+size]
        row={key:number(state,field) for key,field in notification.items() if key!='size'}
        E.require(number(body,cpu['slot'])==slot and all(row[k]<=row['published'] for k in
                  ('outstanding','due','decided','submitted')) and row['redundant']<=row['received'] and
                  row['outstanding']<=1 and row['local_requests']+row['coalesced']+row['submitted']<=row['published'] and
                  (not row['due'] or row['decided']<=row['due']) and
                  row['send_failed']==row['indeterminate']==0, 'RESCHEDULE_READBACK_MAILBOX')
        begin,width=cpu['inbox']
        buf=body[begin:begin+width]
        box=fields('inbox',buf,('bits',))
        box['resident_interactive']=number(body,cpu['resident_interactive'])
        for name in ('interactive_assignment','interactive_arrivals','class_requested','class_settled'):
            box[name]=number(body,cpu[name])
        E.require(box['interactive_assignment']<=1 and box['interactive_arrivals']<=capacity and
                  0<=box['class_requested']-box['class_settled']<=1, 'CLASS_READBACK_OWNER')
        E.require(box['cursor']<capacity and max(box[k] for k in ('draining','due','resident_interactive'))<=1,
                  'REMOTE_READBACK_INBOX')
        begin,width=inbox['bits']
        bits=int.from_bytes(buf[begin:begin+width],'little')
        box['pending']=bits.bit_count()
        while bits:
            index=(bits & -bits).bit_length()-1
            bits &= bits-1
            E.require(index not in visible and index in reserved,'REMOTE_READBACK_BIT_OWNER')
            start,length=cell['value']
            value=fields('intent',descriptor(index)[start:start+length])
            owner=(value['owner.id'],value['owner.lifecycle_generation'])
            E.require(value['cell']==index and value['cell_generation']==reserved[index] and
                      value['stage']==facts['remote'] and value['destination_slot']==slot and
                      value['producer_slot']!=slot and max(value['source_slot'],value['producer_slot'])<count and
                      min(*owner,value['sequence'],value['wait_generation'],value['source_generation'])>0 and
                      0<value['reason']<=facts['reason_max'] and owner not in identities,'REMOTE_READBACK_DESCRIPTOR')
            identities.add(owner)
            visible[index]=value
        owners.append(dict(slot=slot,apic=number(body,cpu['apic_id']),inbox=box,**row))
    E.require(len({owner['apic'] for owner in owners})==count,'REMOTE_READBACK_APIC_ALIAS')
    published=sum(owner['inbox']['published'] for owner in owners)
    consumed=sum(owner['inbox']['consumed'] for owner in owners)
    # A producer can be stopped after setting its bit and before incrementing
    # published. A drain can be stopped after claiming its bit, still holding S.
    if not locked:
        E.require(sum(owner['inbox']['interactive_arrivals'] for owner in owners)==
                  stats['interactive_pending'], 'CLASS_READBACK_ARRIVALS')
        E.require(stats['requested']==stats['winners']+stats['obsolete']+stats['refused'] and
                  stats['winners']==stats['ready']+stats['delivery_pins'] and
                  stats['delivery_pins']==len(reserved) and max(reserved.values(),default=0)<=stats['winners'] and
                  stats['interactive_pending']<=len(reserved) and
                  stats['completion_references']<=stats['deferred']-stats['completed']<=len(reserved) and
                  stats['remote_ready']==consumed<=stats['ready'] and
                  max(published,consumed+len(visible))<=stats['remote_admitted']<=consumed+len(reserved),
                  'REMOTE_READBACK_CONSERVATION')
    remote=dict(stats=stats,coordination_locked=locked,visible=list(visible.values()),reserved=len(reserved),
                consumed=consumed,published=published,stable_conservation_checked=not locked)
    return dict(status='PASS',idt_entries_checked=224,vector=facts['vector'],
                stub=symbols['irq_vector_209'],owners=owners,remote=remote,ordinary_boot_credit=0,timing_acceptance=False,
                scope='Shared production IDT image and per-CPU state at the existing terminal all-stop. Instruction boundaries may be inside a publication. Real receipt and no-tick execution are established by separate focal roles.')


def controls(facts, data, symbols, count):
    positive=decode(facts,data,symbols,count)
    trials=[]
    def reject(name,symbol,field,value,reason):
        altered=dict(data)
        altered[symbol]=bytearray(data[symbol])
        offset,width=field
        altered[symbol][offset:offset+width]=value.to_bytes(width,'little')
        try: decode(facts,altered,symbols,count)
        except ValueError as exc:
            E.require(str(exc)==reason,'RESCHEDULE_READBACK_CONTROL_CAUSE')
        else:
            raise ValueError('RESCHEDULE_READBACK_ACCEPTED_MUTATION: '+name)
        trials.append(dict(case=name,reason=reason))
    reject('wrong-table-limit','g_idtr',facts['idtr']['limit'],0,'RESCHEDULE_READBACK_IDTR')
    for vector,name,value in [(209,'type_attributes',0x0e),(209,'selector',0),(225,'reserved',1)]:
        offset,width=facts['gate'][name]
        reject(str(vector)+'-'+name,'g_idt',(facts['gate']['size']*vector+offset,width),value,
               'RESCHEDULE_READBACK_GATE_'+str(vector))
    at=facts['cpu']['notification'][0]
    for key,value in [('send_failed',1),('outstanding',2)]:
        offset,width=facts['notification'][key]
        reject(key,'g_scheduler_cpus',(at+offset,width),value,'RESCHEDULE_READBACK_MAILBOX')
    for key,value in [('interactive_assignment',2),('interactive_arrivals',facts['capacity']+1),
                      ('class_requested',positive['owners'][0]['inbox']['class_settled']+2)]:
        reject(key,'g_scheduler_cpus',facts['cpu'][key],value,'CLASS_READBACK_OWNER')
    offset,width=facts['cpu']['inbox']
    for key,value in [('cursor',facts['capacity']),('draining',2),('due',2)]:
        begin,length=facts['inbox'][key]
        reject('inbox-'+key,'g_scheduler_cpus',(offset+begin,length),value,'REMOTE_READBACK_INBOX')
    if count>1:
        start,width=facts['cpu']['apic_id']
        reject('duplicate-destination','g_scheduler_cpus',(start+facts['cpu']['size'],width),
               positive['owners'][0]['apic'],'REMOTE_READBACK_APIC_ALIAS')
    # Add a real bit at an unused cell without creating a reservation.
    from registry_accounting_readback import number
    cells=data['g_wake_cells'];stride=facts['cell']['size']
    for index in range(facts['capacity']):
        if number(cells[index*stride:(index+1)*stride],facts['cell']['generation']):continue
        start=offset+facts['inbox']['bits'][0]+index//8
        reject('unreserved-bit','g_scheduler_cpus',(start,1),data['g_scheduler_cpus'][start]|1<<(index%8),
               'REMOTE_READBACK_BIT_OWNER')
        break
    if positive['remote']['stable_conservation_checked']:
        field=facts['stats']['delivery_pins']
        reject('orphan-pin','g_wake_stats',field,positive['remote']['reserved']+1,'REMOTE_READBACK_CONSERVATION')
    return dict(status='PASS',positive=1,negative=trials,guest_boots=0)
