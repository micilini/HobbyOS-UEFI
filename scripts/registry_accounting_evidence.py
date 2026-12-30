"""Reconcile raw guest intervals and lifetime records without the C decoder."""
import re
from pathlib import Path
import memory_evidence as E
import per_cpu_evidence as V
import lock_validator_evidence as L

FIELDS={
    'LOCAL':'schema holder_cpu cpu task life received_before received_after accounted_before accounted_after pending_before pending_after charged_before charged_after events_before events_after runtime_before runtime_after cpu_before cpu_after last_before last_after misses_before misses_after identities acquired released',
    'LIFETIME':'schema round task life mask held retained removed cpu_before cpu_after yields migrations snapshots acquired released observed_acquires observed_releases observed_references',
    'SUMMARY':'schema status rounds migrations acquired released inflight publications removals members generation first_failure'}


def records(lines,prefix='SCHED_REGISTRY'):
    result={k:[] for k in FIELDS}
    for line in lines:
        if '['+prefix+']' not in line and not line.startswith('[SCHED_REGISTRY][LIFETIME] '): continue
        match=re.fullmatch(r'\['+re.escape(prefix)+r'\]\[([A-Z]+)\] (.*)',line)
        if line.startswith('[SCHED_REGISTRY][LIFETIME] '):
            match=re.fullmatch(r'\[SCHED_REGISTRY\]\[([A-Z]+)\] (.*)',line)
        E.require(match and match[1] in FIELDS,'REGISTRY_RECORD_KIND')
        row={}
        for item in match[2].split():
            key,separator,value=item.partition('=')
            E.require(separator and key not in row,'REGISTRY_RECORD_DUPLICATE')
            if key=='status':
                E.require(value in ('PASS','FAIL'),'REGISTRY_RECORD_STATUS');row[key]=value
            else:
                E.require(re.fullmatch(r'0|[1-9][0-9]*',value) and int(value)<1<<64,'REGISTRY_RECORD_NUMBER')
                row[key]=int(value)
        E.require(list(row)==FIELDS[match[1]].split() and row['schema']==1,'REGISTRY_RECORD_SCHEMA')
        result[match[1]].append(row)
    return result


def reconcile(lines,cpus,clockevent_slot,*,prefix='SCHED_REGISTRY',busy_domain='queue'):
    E.require((prefix,busy_domain) in (('SCHED_REGISTRY','queue'),('TASK_STATE','task')),
              'REGISTRY_ACCOUNTING_OBSERVER_ROLE')
    raw=records(lines,prefix)
    E.require(len(raw['LOCAL'])==len(raw['SUMMARY'])==1 and len(raw['LIFETIME'])==8,'REGISTRY_RECORD_POPULATION')
    local=raw['LOCAL'][0];summary=raw['SUMMARY'][0]
    E.require(0<=clockevent_slot<cpus and local['cpu']!=clockevent_slot,
              'REGISTRY_PROBE_CLOCKEVENT_DEPENDENCY')
    E.require(0<=local['cpu']<cpus and 0<=local['holder_cpu']<cpus and local['cpu']!=local['holder_cpu'] and
              local['task']>0 and local['life']>0,'REGISTRY_REMOTE_HOLDER_IDENTITY')
    delta={name:local[name+'_after']-local[name+'_before'] for name in
           ('received','accounted','pending','charged','events','runtime','cpu','last','misses')}
    E.require(delta['received']>=8 and delta['accounted']==delta['pending']==delta['received'] and
              delta['charged']==0 and delta['events']>=delta['received'] and
              all(delta[name]>0 for name in ('runtime','cpu','last','misses')), 'REGISTRY_ACCOUNTING_WITH_BUSY_'+busy_domain.upper())
    E.require(local['identities']==local['acquired']==local['released']>0,'REGISTRY_LOOKUP_WITH_BUSY_'+busy_domain.upper())
    identities=set();migrations=0
    for index,row in enumerate(raw['LIFETIME']):
        handle=row['task'],row['life']
        E.require(row['round']==index and min(handle)>0 and handle not in identities and
                  handle!=(local['task'],local['life']),'REGISTRY_LIFECYCLE_IDENTITY')
        identities.add(handle)
        E.require(row['held']==row['retained']==row['removed']==row['acquired']==row['released']==1 and
                  row['mask']==1<<26,'REGISTRY_REFERENCE_PREVENTS_REAP')
        E.require(row['observed_acquires']>=row['observed_releases'] and
                  row['observed_acquires']-row['observed_releases']==row['observed_references']>0,
                  'REGISTRY_REFERENCE_CONSERVATION')
        E.require(0<=row['cpu_before']<cpus and 0<=row['cpu_after']<cpus and
                  32<=row['yields']==row['snapshots']<=128 and row['migrations']<=row['yields'] and
                  (row['cpu_before']==row['cpu_after'] or row['migrations']>0),'REGISTRY_REFERENCE_SWITCH_RETURN')
        migrations+=row['migrations']
    E.require(summary['status']=='PASS' and summary['first_failure']==0 and summary['rounds']==8 and
              summary['migrations']==migrations>0,'REGISTRY_LIFETIME_COMPLETION')
    E.require(summary['acquired']>=summary['released'] and
              summary['acquired']-summary['released']==summary['inflight'] and
              summary['publications']>=summary['removals'] and
              summary['publications']-summary['removals']==summary['members'] and
              summary['generation']==summary['publications']+summary['removals'],
              'REGISTRY_GLOBAL_CONSERVATION')
    return dict(status='PASS',raw=raw,clockevent_slot=clockevent_slot,local_deltas=delta,lifecycles=len(identities),migrations=migrations,
                authority='Real guest CPUs and returns across physical switches; local ticks and registry access progress while another CPU owns '+
                (('the probe CPU queue lock.' if __import__('runqueue_current').enabled() else 'the global queue lock.')
                 if busy_domain=='queue' else 'the probe task state lock.'))


def ps_snapshot(lines,cpus):
    """Reconcile the unchanged default-page receipts, without live pointers."""
    fields={'WINDOW':'baseline sample_ns delta_ns',
            'SNAPSHOT':'generation page pages page_size offset written total has_previous has_next',
            'ROW':'page id'}
    rows={kind:[] for kind in fields}
    for line in lines:
        if '[PS]' not in line:continue
        match=re.fullmatch(r'\[PS\]\[(WINDOW|SNAPSHOT|ROW)\] (.*)',line)
        E.require(match,'REGISTRY_PS_RECORD')
        values={}
        for token in match[2].split():
            key,separator,value=token.partition('=')
            E.require(separator and key not in values and re.fullmatch(r'0|[1-9][0-9]*',value)
                      and int(value)<1<<64,'REGISTRY_PS_FIELD')
            values[key]=int(value)
        E.require(list(values)==fields[match[1]].split(),'REGISTRY_PS_SCHEMA')
        rows[match[1]].append(values)
    E.require(len(rows['WINDOW'])==len(rows['SNAPSHOT'])==1,'REGISTRY_PS_HEADERS')
    window=rows['WINDOW'][0];snapshot=rows['SNAPSHOT'][0]
    E.require(window['baseline']==0 and window['sample_ns']>0 and window['delta_ns']==0,
              'REGISTRY_PS_INITIAL_WINDOW')
    E.require(snapshot['generation']>=snapshot['total']>=cpus and snapshot['page']==1 and
              snapshot['page_size']==32 and snapshot['offset']==snapshot['has_previous']==0 and
              snapshot['pages']==max(1,(snapshot['total']+31)//32) and
              snapshot['has_next']==int(snapshot['pages']>1) and
              snapshot['written']==min(32,snapshot['total'])==len(rows['ROW']),
              'REGISTRY_PS_PAGE')
    ids=[row['id'] for row in rows['ROW']]
    E.require(all(row['page']==1 and row['id']>0 for row in rows['ROW']) and
              ids==sorted(set(ids)),'REGISTRY_PS_IDENTITIES')
    return dict(status='PASS',window=window,page=snapshot,ids=ids)


def positive(directory,role):
    envelope=V.module('verify-device-mapping-cache').envelope(directory,role['commands'],role['cpus'],accel=role['accel'])
    foundation=V.module('verify-memory-observation').FOUNDATION
    lines=envelope['serial'].splitlines();proofs=[]
    _,bases=V.boot_binding(envelope['serial'],envelope['topology'],envelope['root'])
    primaries=[slot for slot,(_,kind) in envelope['topology'].items() if kind=='BSP']
    E.require(len(primaries)==1,'REGISTRY_CLOCKEVENT_OWNER_IDENTITY')
    for command in envelope['commands']:
        segment=foundation.transaction_segment(lines,command);payload=command['payload']
        if payload=='taskdiag registry-accounting': proofs.append(reconcile(segment,role['cpus'],primaries[0]))
        elif payload.startswith(('cpulocal ','lockdiag ')):
            V.segment_proof(segment,payload,envelope['topology'],bases)
        elif payload=='cpu topology':
            import cpu_topology_evidence as topology
            topology.verify('\n'.join(segment),role['cpus'])
        elif payload=='clockdiag check':
            import tsc_evidence,clocksource_evidence
            tsc_evidence.runtime(segment,clocksource_evidence.boot(envelope['serial'],role['cpus']))
        elif payload=='ps':ps_snapshot(segment,role['cpus'])
        else:E.require(not foundation.evidence_errors(command,segment,role['cpus']),'REGISTRY_NATIVE_COMMAND')
    E.require(len(proofs)==1,'REGISTRY_FOCAL_COMMAND_POPULATION')
    return dict(status='PASS',identity=envelope['identity'],proof=proofs[0])


def destructive_records(directory,lines,topology,commands,result):
    E.require(len(commands)==1 and commands[0]['payload']=='taskdiag registry-order-fault','REGISTRY_FAULT_ROLE')
    row=commands[0];text='\n'.join(lines[row['begin_line']:]);raw=text.splitlines()
    E.require(row['elapsed_seconds']<=180 and
              text.count('[PANIC][DUMP_END] status=complete channel=serial')==1 and
              text.count('[PANIC][REASON] text=LOCK: dependency validation failed')==1 and
              text.count('[SCHED_REGISTRY][FAULT] schema=1 kind=REGISTRY_TO_SCHEDULER')==1,
              'REGISTRY_FAULT_TERMINAL_REASON')
    E.require(not any('[PANIC]' in line or '[KERNEL][PANIC]' in line for line in lines[:row['begin_line']]),
              'REGISTRY_UNEXPECTED_PANIC_BEFORE_COMMAND')
    failures=L.records(raw,'[LOCK_VALIDATOR][FAILURE]');held=L.records(raw,'[LOCK_VALIDATOR][HELD]')
    E.require(len(failures)==1,'REGISTRY_FAULT_FIRST_CAUSE');failure=failures[0]
    names=L.class_names()
    E.require(failure['error']==9 and failure['from']==names.index('task-registry') and
              failure['to']==names.index('scheduler') and failure['held']==len(held)==1 and
              held[0]['class']==failure['from'],'REGISTRY_FAULT_INVERSE_ORDER')
    E.require(failure['cpu'] in topology and failure['apic']==topology[failure['cpu']][0] and
              failure['task']>0 and failure['lifecycle']>0 and failure['address']>0 and
              failure['generation']>0 and failure['sequence']>0 and failure['irq']==failure['depth']==0,
              'REGISTRY_FAULT_CONTEXT')
    E.require(held[0]['cpu']==failure['cpu'] and held[0]['apic']==failure['apic'] and
              held[0]['task']==failure['task'] and held[0]['lifecycle']==failure['lifecycle'] and
              held[0]['index']==0 and held[0]['address']>0 and held[0]['generation']>0,
              'REGISTRY_FAULT_HELD_IDENTITY')
    return dict(status='EXPECTED_TERMINAL_REJECTION',failure=failure,held=held,
                serial_sha256=E.sha(Path(directory)/'qemu-serial.log'))
