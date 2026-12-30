"""Semantic lock records inside the original checked command/VM envelopes."""
import json
import re
from pathlib import Path
import memory_evidence as E

FAULTS={'cycle':9,'recursive':7,'instance-order':8,'live-reinit':6,
        'double-unlock':12,'irq-use':10,'irq-enable':10}
COMMANDS=['lockdiag check','lockdiag stats']

def class_names():
    names=re.findall(r' X\([A-Z0-9_]+, "([a-z-]+)"\)',
                     (E.ROOT/'kernel/src/core/lock_classes.h').read_text())
    current=__import__('registry_accounting_current').enabled()
    task_state=__import__('task_state_current').enabled()
    queues=__import__('runqueue_current').enabled()
    E.require(len(names)==(43 if queues else 41 if task_state else 40 if current else 39) and
              (not current or names[39]=='task-registry') and
              (not task_state or current and names[40]=='task-state') and
              (not queues or task_state and names[41:]==['cpu-runqueue','rcu']), 'LOCK_CLASS_SOURCE_CONTRACT')
    return names


def records(lines, prefix):
    rows=[]
    for line in lines:
        if not line.startswith(prefix+' '):continue
        row={}
        for token in line[len(prefix)+1:].split():
            key,sep,value=token.partition('=')
            E.require(sep and key not in row,'LOCK_RECORD_FIELD')
            row[key]=int(value,0) if re.fullmatch(r'(?:0x[0-9a-f]+|[0-9]+)',value) else value
        rows.append(row)
    return rows


def atomic_lines(lines, family, kinds):
    """Read complete diagnostic writes after known fragmented reaper output.

    Each admitted record includes its newline in one serial_write_all call.
    The reaper uses separate calls, so its fragment can precede that write.
    Never join lines, discard a suffix, or change transaction boundaries.
    """
    fragment=r'(?:\[REAPER\] FREE id=|[0-9]+| generation=| reason=| stack_bytes=|NORMAL|KILLED|INIT_FAILURE|INTERNAL_ERROR|NONE)+'
    result=[]
    for line in lines:
        if family not in line:
            result.append(line);continue
        E.require(line.count(family)==1,'LOCK_ATOMIC_CARDINALITY')
        prefix,record=line.split(family,1)
        E.require(not prefix or re.fullmatch(fragment,prefix) is not None,
                  'LOCK_ATOMIC_PREFIX')
        E.require(record.startswith(tuple(kind+' ' for kind in kinds)),
                  'LOCK_ATOMIC_KIND')
        result.append(family+record)
    return result


def local(lines, topology):
    lines=atomic_lines(lines,'[LOCK_VALIDATOR]',('[LOCAL]','[CHECK]'))
    rows=records(lines,'[LOCK_VALIDATOR][LOCAL]')
    E.require(len(rows)==6,'LOCK_LOCAL_POPULATION')
    E.require(all(set(row)==set('index slot apic task lifecycle irq depth count if held pending sequence first first_generation first_owned second second_generation second_owned'.split()) for row in rows),
              'LOCK_LOCAL_FIELDS')
    E.require([r['index'] for r in rows]==list(range(6)),'LOCK_LOCAL_POPULATION')
    counts=[1,2,1,1,2,0];owners=[(1,0),(1,1),(0,1),(0,1),(1,1),(0,0)]
    first=rows[0]
    for i,row in enumerate(rows):
        E.require(row['count']==row['held']==counts[i] and row['pending']==0 and row['if']==1 and
                  row['irq']==row['depth']==0,'LOCK_LOCAL_COUNT_CONTEXT')
        E.require(row['slot'] in topology and row['apic']==topology[row['slot']][0] and
                  row['task']==first['task']>0 and row['lifecycle']==first['lifecycle']>0,
                  'LOCK_LOCAL_IDENTITY')
        E.require((row['first_owned'],row['second_owned'])==owners[i] and
                  row['first']==first['first']!=row['second']==first['second'] and
                  row['first_generation']==first['first_generation']>0 and
                  (i==0 or row['second_generation']==rows[1]['second_generation']>0),
                  'LOCK_LOCAL_INSTANCE')
        if i<5:E.require(row['slot']==first['slot'],'LOCK_LOCAL_MIGRATION_WHILE_HELD')
        if i:E.require(row['sequence']>=rows[i-1]['sequence'],'LOCK_LOCAL_SEQUENCE')
    E.require(lines.count('[LOCK_VALIDATOR][CHECK] PASS non_lifo=1 failed_try=1 nonblocking_reverse=1 ordered_instances=1 count=0 if=1')==1,
              'LOCK_LOCAL_HANDLER_ORACLE')
    return {'status':'PASS','observations':rows,'authority':'Raw local context and model ownership reconciled with actual ticket ownership; native handler status checked outside this predicate.'}


def statistics(lines, *, expected_names=None):
    lines=atomic_lines(lines,'[LOCK_STAT]',('[SNAPSHOT]','[CLASS]','[END]'))
    headers=records(lines,'[LOCK_STAT][SNAPSHOT]');rows=records(lines,'[LOCK_STAT][CLASS]')
    E.require(len(headers)==1,'LOCK_STAT_HEADER');header=headers[0]
    E.require(set(header)==set('sequence epoch pending owned classes unit authority reset timing collection'.split()),
              'LOCK_STAT_FIELDS')
    E.require(header['sequence']>0 and header['epoch']=='boot' and header['unit']=='ns' and
              header['authority']=='diagnostic' and header['reset']=='none','LOCK_STAT_DOMAIN')
    E.require(header.get('timing') in ('enabled','disabled') and
              type(header.get('collection')) is int and header['collection']>0,'LOCK_STAT_COLLECTION')
    names=class_names() if expected_names is None else expected_names
    E.require(len(names)>1 and len(set(names))==len(names), 'LOCK_STAT_SOURCE_CLASS_INVENTORY')
    E.require(all(set(row)==set('id name attempts acquired released contended try_failed pending owned wait_total wait_max hold_max wait_valid wait_invalid wait_unavailable hold_valid hold_invalid hold_unavailable wait_state hold_state'.split()) for row in rows),
              'LOCK_STAT_FIELDS')
    E.require(len(rows)==header['classes']==len(names)-1 and {r['id'] for r in rows}==set(range(1,len(names))) and
              len({r['name'] for r in rows})==len(names)-1,'LOCK_STAT_CLASS_COVERAGE')
    E.require(all(row['name']==names[row['id']] for row in rows),
              'LOCK_STAT_CLASS_IDENTITY')
    E.require(rows==sorted(rows,key=lambda r:(-r['wait_total'],r['id'])),'LOCK_STAT_SORT_ORDER')
    for row in rows:
        E.require(row['attempts']==row['acquired']+row['try_failed']+row['pending'] and
                  row['acquired']==row['released']+row['owned'] and
                  row['contended']<=row['acquired'],'LOCK_STAT_CONSERVATION')
        for kind,total in [('wait','acquired'),('hold','released')]:
            E.require(sum(row[kind+'_'+suffix] for suffix in ('valid','invalid','unavailable'))==row[total],
                      'LOCK_STAT_SAMPLE_POPULATION')
            E.require(row[kind+'_state']==('measured' if row[kind+'_valid'] else 'unavailable'),
                      'LOCK_STAT_MISSING_IS_NOT_ZERO')
            if not row[kind+'_valid']:E.require(row[kind+'_max']==0,'LOCK_STAT_INVALID_MAXIMUM')
        E.require(row['wait_max']<=row['wait_total'],'LOCK_STAT_MAXIMUM_SUM')
    E.require(sum(r['pending'] for r in rows)==header['pending'] and
              sum(r['owned'] for r in rows)==header['owned'],'LOCK_STAT_INFLIGHT_SNAPSHOT')
    E.require(lines.count('[LOCK_STAT][END] status=PASS snapshot=copy-only comparison=NOT_AUTHORITATIVE')==1,
              'LOCK_STAT_COMPLETION')
    return {'status':'PASS','snapshot':header,'classes':rows,'comparison':'NOT_AUTHORITATIVE'}


def timing_control(lines, enabled):
    lines=atomic_lines(lines,'[LOCK_STAT]',('[TIMING]',))
    rows=records(lines,'[LOCK_STAT][TIMING]')
    E.require(len(rows)==1,'LOCK_TIMING_CONTROL_POPULATION');row=rows[0]
    E.require(set(row)==set('enabled collection validation counts reset'.split()),
              'LOCK_TIMING_FIELDS')
    E.require(row.get('enabled')==int(enabled) and type(row.get('collection')) is int and
              row['collection']>1 and row.get('validation')=='enabled' and
              row.get('counts')=='continuous' and row.get('reset')=='none','LOCK_TIMING_CONTROL_STATE')
    return row


def segment(lines, command, topology):
    if command=='lockdiag check':return local(lines,topology)
    E.require(command=='lockdiag stats','LOCK_UNKNOWN_COMMAND')
    return statistics(lines)


def destructive_records(directory,lines,topology,commands,result,kind):
    name=kind.removeprefix('lock-validator-')
    E.require(name in FAULTS and len(commands)==1 and commands[0]['payload']=='lockdiag '+name,'LOCK_FAULT_ROLE')
    row=commands[0];text='\n'.join(lines[row['begin_line']:]);raw=text.splitlines()
    E.require(row['elapsed_seconds']<=180 and text.count('[PANIC][DUMP_END] status=complete channel=serial')==1 and
              text.count('[PANIC][REASON] text=LOCK: dependency validation failed')==1,
              'LOCK_FAULT_TERMINAL_REASON')
    failures=records(raw,'[LOCK_VALIDATOR][FAILURE]')
    E.require(len(failures)==1 and failures[0]['error']==FAULTS[name],'LOCK_FAULT_ERROR')
    failure=failures[0]
    E.require(failure['address']>0 and failure['sequence']>0,'LOCK_FAULT_IDENTITY')
    E.require(failure['cpu'] in topology and failure['apic']==topology[failure['cpu']][0] and
              failure['task']>0 and failure['lifecycle']>0,'LOCK_FAULT_CPU_CONTEXT')
    held=records(raw,'[LOCK_VALIDATOR][HELD]')
    E.require(len(held)==failure['held'] and [r['index'] for r in held]==list(range(len(held))),
              'LOCK_FAULT_HELD_CHAIN')
    for item in held:
        E.require(1<=item['class']<len(class_names()) and item['address']>0 and item['generation']>0 and
                  item['sequence']>0 and item['cpu']==failure['cpu'] and
                  item['apic']==failure['apic'] and 0<=item['state']<=3,
                  'LOCK_FAULT_HELD_IDENTITY')
    if name!='double-unlock':E.require(failure['generation']>0,'LOCK_FAULT_GENERATION')
    if name=='irq-use':
        E.require(failure['irq']==failure['depth']==1 and failure['vector']==34 and
                  failure['held']>0,'LOCK_FAULT_ACTUAL_IRQ')
    if name=='irq-enable':
        E.require(failure['irq']==failure['depth']==0 and failure['held']>0,'LOCK_FAULT_IF_TRANSITION')
    E.require('fixture did not reach its required rejection' not in text,'LOCK_FAULT_UNREACHED')
    return {'status':'EXPECTED_TERMINAL_REJECTION','kind':name,'failure':failure,'held':held,
            'serial_sha256':E.sha(Path(directory)/'qemu-serial.log'),
            'authority':'Native terminal transport and raw first-error record; pre-ticket ordering additionally checked in the actual C/ELF.'}
