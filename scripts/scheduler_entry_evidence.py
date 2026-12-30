"""Closed causal evidence for the inherited stale-entry negative."""
import copy
import re
import memory_evidence as E

FIELDS=('schema task lifecycle holder holder_lifecycle source destination source_apic '
        'destination_apic entered released done error entered_ns arrived_ns done_ns status').split()


def decode(lines,topology):
    rows=[line for line in lines if line.startswith('[SCHED][ENTRY_PRESSURE]')]
    E.require(len(rows)==1,'ENTRY_PRESSURE_POPULATION')
    pairs=[part.split('=',1) for part in rows[0].split()[1:]]
    E.require(all(len(pair)==2 for pair in pairs) and [key for key,_ in pairs]==FIELDS,
              'ENTRY_PRESSURE_SCHEMA')
    row={key:value if key=='status' else int(value) for key,value in pairs}
    E.require(row['schema']==1 and row['status']=='PASS','ENTRY_PRESSURE_STATUS')
    E.require(all(row[key]>0 for key in ('task','lifecycle','holder','holder_lifecycle')) and
              row['task']!=row['holder'],'ENTRY_PRESSURE_IDENTITY')
    E.require(row['source'] in topology and row['destination'] in topology and
              row['source']!=row['destination'] and
              row['source_apic']==topology[row['source']][0] and
              row['destination_apic']==topology[row['destination']][0],
              'ENTRY_PRESSURE_PHYSICAL_MIGRATION')
    E.require(row['entered']==row['released']==row['done']==1 and row['error']==0,
              'ENTRY_PRESSURE_COMPLETION')
    E.require(0<row['entered_ns']<=row['arrived_ns']<=row['done_ns'] and
              row['arrived_ns']-row['entered_ns']<3000000000 and
              row['done_ns']-row['entered_ns']<5000000000,'ENTRY_PRESSURE_CHRONOLOGY')
    return row


def proof(transactions,lines,topology):
    E.require(len(transactions)==1 and transactions[0]['payload']=='schedtest entry-window 200000' and
              transactions[0]['handler_status']==0 and transactions[0]['native_timeout_seconds']==900,
              'ENTRY_PRESSURE_NATIVE_COMMAND')
    start='[SCHED][ENTRY_WINDOW] START run=1 workers=16 iterations=200000'
    marker='[SCHED][NEGATIVE] STALE_SLOT_DETECTED'
    E.require(len(topology)==4 and lines.count(start)==lines.count(marker)==1,
              'ENTRY_PRESSURE_NATIVE_POPULATION')
    row=decode(lines,topology)
    receipt=next(i for i,line in enumerate(lines) if line.startswith('[SCHED][ENTRY_PRESSURE]'))
    E.require(transactions[0]['begin_line']-1<lines.index(start)<receipt<lines.index(marker),
              'ENTRY_PRESSURE_NATIVE_ORDER')
    detected=f'[SCHED][NEGATIVE] STALE_CPU_SLOT_CAPTURE_DETECTED before={row["source"]} after={row["destination"]}'
    E.require(lines.count(detected)==1 and receipt<lines.index(detected)<lines.index(marker),
              'ENTRY_PRESSURE_DETECTOR_BINDING')
    def created(name,task_class):
        pattern=r'\[TASK\]\[CREATE\] id=([1-9][0-9]*) name='+name+r' flags=0x0000000000000002 class='+task_class+r' source=kthread'
        return [int(match[1]) for line in lines[lines.index(start):receipt]
                if (match:=re.fullmatch(pattern,line))]
    workers=created('schedtest-entry','NORMAL')
    E.require(len(workers)==len(set(workers))==16 and
              created('stale-entry-subject','INTERACTIVE')==[row['task']] and
              created('stale-entry-holder','NORMAL')==[row['holder']] and
              not set(workers)&{row['task'],row['holder']},'ENTRY_PRESSURE_CREATED_POPULATION')
    return dict(status='PASS',native_workers=16,native_iterations=200000,
                native_deadline_seconds=900,causal=row,ordinary_boot_credit=0)


def controls():
    topology={0:(2,'BSP'),1:(11,'AP'),2:(31,'AP'),3:(47,'AP')}
    row=dict(zip(FIELDS,[1,17,37,23,41,3,1,47,11,1,1,1,0,100,200,300,'PASS']))
    def line(value):return '[SCHED][ENTRY_PRESSURE] '+' '.join(k+'='+str(v) for k,v in value.items())
    decode([line(row)],topology)
    cases=[]
    edits=[('schema',2),('task',0),('lifecycle',0),('holder',17),('holder_lifecycle',0),
           ('source',4),('destination',3),('source_apic',3),('destination_apic',1),
           ('entered',0),('released',0),('done',0),('error',1),('entered_ns',0),
           ('arrived_ns',99),('done_ns',199),('done_ns',5000000100),('status','FAIL'),('unknown',1)]
    for field,value in edits:
        changed=dict(row);changed[field]=value
        try:decode([line(changed)],topology)
        except ValueError as error:cases.append(dict(field=field,value=value,reason=str(error)))
        else:raise ValueError('ENTRY_PRESSURE_BAD_RECORD_ACCEPTED: '+field)
    frames=[dict(payload='schedtest entry-window 200000',handler_status=0,native_timeout_seconds=900,begin_line=1)]
    serial=['[HARNESS][BEGIN] seq=2','[SCHED][ENTRY_WINDOW] START run=1 workers=16 iterations=200000']
    serial += [f'[TASK][CREATE] id={i} name=schedtest-entry flags=0x0000000000000002 class=NORMAL source=kthread' for i in range(40,56)]
    serial += ['[TASK][CREATE] id=17 name=stale-entry-subject flags=0x0000000000000002 class=INTERACTIVE source=kthread',
               '[TASK][CREATE] id=23 name=stale-entry-holder flags=0x0000000000000002 class=NORMAL source=kthread',
               line(row),'[SCHED][NEGATIVE] STALE_CPU_SLOT_CAPTURE_DETECTED before=3 after=1',
               '[SCHED][NEGATIVE] STALE_SLOT_DETECTED']
    proof(frames,serial,topology)
    mutations=[('command',lambda f,s:f[0].update(payload='schedtest entry-window 20000')),
               ('deadline',lambda f,s:f[0].update(native_timeout_seconds=901)),
               ('handler',lambda f,s:f[0].update(handler_status=1)),
               ('worker',lambda f,s:s.pop(2)),
               ('duplicate-receipt',lambda f,s:s.append(line(row))),
               ('marker-early',lambda f,s:s.insert(0,s.pop())),
               ('detector-mismatch',lambda f,s:s.__setitem__(-2,'[SCHED][NEGATIVE] STALE_CPU_SLOT_CAPTURE_DETECTED before=3 after=2'))]
    for name,mutate in mutations:
        f=copy.deepcopy(frames);s=list(serial);mutate(f,s)
        try:proof(f,s,topology)
        except ValueError as error:cases.append(dict(case=name,reason=str(error)))
        else:raise ValueError('ENTRY_PRESSURE_BAD_PROOF_ACCEPTED: '+name)
    return dict(status='PASS',positive=2,negative=cases,new_guest_boots=0)
