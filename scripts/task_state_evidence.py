"""Reconcile task-state contention and terminal handoff receipts from raw bytes."""
import re
from pathlib import Path
import memory_evidence as E
import per_cpu_evidence as V
import registry_accounting_evidence as R
import lock_validator_evidence as L

FAULTS=('order','missing-lock','wrong-lifecycle','wrong-task','missing-reference','extra-reference','double-finish')
FIELDS={
    'CONTENTION':'schema task life holder_cpu contender_cpu probe_cpu ready attempted observed_waiter acquired released done',
    'LOCKS':'schema sequence attempts acquired released failed contended pending owned'}


def finish_faults(lines):
    keys=('slot','seq','failed','current','prev','next')
    pattern=r'\[SCHED\]\[FINISH_FAULT\] '+r' '.join(key+r'=([0-9A-F]{16})' for key in keys)
    result=[]
    for line in lines:
        if not line.startswith('[SCHED][FINISH_FAULT]'):continue
        match=re.fullmatch(pattern,line)
        E.require(match,'TASK_STATE_FINISH_RECORD_FORMAT')
        result.append({key:int(value,16) for key,value in zip(keys,match.groups())})
    return result


def reconcile(lines,cpus,clockevent_slot):
    common=[];extra={kind:[] for kind in FIELDS}
    for line in lines:
        if line.startswith(('[TASK_STATE][LOCAL] ','[TASK_STATE][SUMMARY] ','[SCHED_REGISTRY][LIFETIME] ')):
            common.append(line);continue
        if '[TASK_STATE]' not in line:continue
        match=re.fullmatch(r'\[TASK_STATE\]\[([A-Z]+)\] (.*)',line)
        E.require(match and match[1] in FIELDS,'TASK_STATE_RECORD_KIND')
        values={}
        for token in match[2].split():
            key,separator,value=token.partition('=')
            E.require(separator and key not in values and re.fullmatch(r'0|[1-9][0-9]*',value)
                      and int(value)<1<<64,'TASK_STATE_RECORD_FIELD')
            values[key]=int(value)
        E.require(list(values)==FIELDS[match[1]].split() and
                  values['schema']==(2 if match[1]=='CONTENTION' else 1),'TASK_STATE_RECORD_SCHEMA')
        extra[match[1]].append(values)
    base=R.reconcile(common,cpus,clockevent_slot,prefix='TASK_STATE',busy_domain='task')
    E.require(all(len(rows)==1 for rows in extra.values()),'TASK_STATE_RECORD_POPULATION')
    local=base['raw']['LOCAL'][0];contention=extra['CONTENTION'][0];locks=extra['LOCKS'][0]
    E.require((contention['task'],contention['life'],contention['holder_cpu'],contention['probe_cpu'])==
              (local['task'],local['life'],local['holder_cpu'],local['cpu']), 'TASK_STATE_CONTENTION_IDENTITY')
    slots=[contention[key] for key in ('holder_cpu','contender_cpu','probe_cpu')]
    E.require(len(set(slots))==3 and all(0<=slot<cpus for slot in slots),'TASK_STATE_CONTENTION_CPUS')
    E.require(all(contention[key]==1 for key in ('ready','attempted','observed_waiter','acquired','released','done')),
              'TASK_STATE_REAL_TICKET_WAITER')
    E.require(locks['sequence']>0 and locks['contended']>0 and
              locks['attempts']==locks['acquired']+locks['failed']+locks['pending'] and
              locks['acquired']==locks['released']+locks['owned'], 'TASK_STATE_LOCK_CONSERVATION')
    return dict(status='PASS',lifetime_and_local=base,contention=contention,locks=locks,
                authority='The probe observes an actual queued ticket on its state lock while owner-CPU accounting and registry lookup progress. Class-wide totals are a separate coherent population.')


def positive(directory,role):
    envelope=V.module('verify-device-mapping-cache').envelope(directory,role['commands'],role['cpus'],accel=role['accel'])
    foundation=V.module('verify-memory-observation').FOUNDATION
    lines=envelope['serial'].splitlines();proofs=[]
    _,bases=V.boot_binding(envelope['serial'],envelope['topology'],envelope['root'])
    owners=[slot for slot,(_,kind) in envelope['topology'].items() if kind=='BSP']
    E.require(len(owners)==1,'TASK_STATE_CLOCKEVENT_OWNER')
    for command in envelope['commands']:
        segment=foundation.transaction_segment(lines,command);payload=command['payload']
        if payload=='taskdiag task-state':proofs.append(reconcile(segment,role['cpus'],owners[0]))
        elif payload.startswith(('cpulocal ','lockdiag ')):V.segment_proof(segment,payload,envelope['topology'],bases)
        elif payload=='cpu topology':__import__('cpu_topology_evidence').verify('\n'.join(segment),role['cpus'])
        elif payload=='clockdiag check':
            __import__('tsc_evidence').runtime(segment,__import__('clocksource_evidence').boot(envelope['serial'],role['cpus']))
        elif payload=='ps':R.ps_snapshot(segment,role['cpus'])
        else:E.require(not foundation.evidence_errors(command,segment,role['cpus']),'TASK_STATE_NATIVE_COMMAND')
    E.require(len(proofs)==1,'TASK_STATE_FOCAL_POPULATION')
    return dict(status='PASS',identity=envelope['identity'],proof=proofs[0])


def destructive_records(directory,lines,topology,commands,result,experiment):
    kind=experiment.removeprefix('task-state-')
    E.require(kind in FAULTS and len(commands)==1 and
              commands[0]['payload']=='taskdiag task-state-fault '+kind,'TASK_STATE_FAULT_ROLE')
    command=commands[0];raw=lines[command['begin_line']:];text='\n'.join(raw)
    E.require(command['elapsed_seconds']<=180 and
              text.count('[PANIC][DUMP_END] status=complete channel=serial')==1 and
              text.count('[TASK_STATE][FAULT] schema=1 kind='+kind+'\n')==1 and
              not any('[PANIC]' in line or '[KERNEL][PANIC]' in line for line in lines[:command['begin_line']]),
              'TASK_STATE_FAULT_TERMINAL_BOUNDARY')
    if kind=='order':
        E.require(text.count('[PANIC][REASON] text=LOCK: dependency validation failed')==1,'TASK_STATE_FAULT_ORDER_PANIC')
        failures=L.records(raw,'[LOCK_VALIDATOR][FAILURE]');held=L.records(raw,'[LOCK_VALIDATOR][HELD]')
        E.require(len(failures)==len(held)==1,'TASK_STATE_FAULT_ORDER_POPULATION')
        failure=failures[0];names=L.class_names()
        E.require(failure['error']==9 and failure['from']==names.index('scheduler') and
                  failure['to']==names.index('task-state') and failure['held']==1 and
                  held[0]['class']==failure['from'] and held[0]['cpu']==failure['cpu'] and
                  failure['cpu'] in topology and failure['apic']==topology[failure['cpu']][0] and
                  failure['task']>0 and failure['lifecycle']>0 and failure['sequence']>0,
                  'TASK_STATE_FAULT_ORDER_CAUSE')
        proof=dict(failure=failure,held=held)
    else:
        E.require(text.count('[PANIC][REASON] text=SCHED: invalid switch finish state')==1,
                  'TASK_STATE_FAULT_TRANSFER_PANIC')
        faults=finish_faults(raw)
        E.require(len(faults)==1,'TASK_STATE_FAULT_TRANSFER_POPULATION');fault=faults[0]
        E.require(fault['failed']&(1<<17) and fault['slot'] in topology and fault['seq']>0,
                  'TASK_STATE_FAULT_TRANSFER_CAUSE')
        if kind=='double-finish':E.require(fault['failed']&1 and fault['failed']&(1<<16),'TASK_STATE_DOUBLE_FINISH_CAUSE')
        else:E.require(fault['failed']==1<<17 and fault['current']==fault['prev'] and fault['prev']!=fault['next'],
                       'TASK_STATE_FAULT_EXACT_TRANSFER_CAUSE')
        proof=dict(transfer=fault)
    return dict(status='EXPECTED_TERMINAL_REJECTION',kind=kind,proof=proof,
                serial_sha256=E.sha(Path(directory)/'qemu-serial.log'))
