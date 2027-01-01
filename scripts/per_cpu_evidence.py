"""Replay CPU-local guest observations through the existing native transport."""
import copy
import importlib.util
import json
from pathlib import Path
import re
import memory_evidence as E

COMMANDS=['cpulocal check','cpulocal preemption','cpulocal restore',
          'cpulocal scheduler-busy','cpulocal locks','cpulocal contention',
          'cpulocal migration','cpulocal check']
if __import__('lock_validator_current').enabled():
    COMMANDS += __import__('lock_validator_evidence').COMMANDS


def focal_commands(evidence):
    declaration=Path(evidence)/'local-boot-dispatch-plan.json'
    if not declaration.exists():return COMMANDS
    plan=json.loads(declaration.read_text())
    E.require(plan['commands']==['cpulocal migration',*COMMANDS] and
              plan['build_input_sha256']==E.identity(E.manifest()),'LOCAL_FOCAL_PREPARATION_COMMANDS')
    return plan['commands']


def module(name):
    spec=importlib.util.spec_from_file_location('local_'+name.replace('-','_'),E.ROOT/'scripts'/(name+'.py'))
    value=importlib.util.module_from_spec(spec);spec.loader.exec_module(value);return value


def rows(lines,kind):
    prefix='[CPU_LOCAL]['+kind+'] '
    result=[]
    for line in lines:
        if not line.startswith(prefix):continue
        fields=line[len(prefix):].split();row={}
        for field in fields:
            key,sep,value=field.partition('=')
            E.require(sep and key not in row,'LOCAL_RECORD_FIELD')
            row[key]=value if key=='status' else int(value,0)
        result.append(row)
    return result


def preemption(lines,mode):
    samples=rows(lines,'PREEMPT');events=rows(lines,'DEFERRED')
    E.require(len(samples)==5 and len(events)==1,'LOCAL_PREEMPT_POPULATION')
    a=samples[0];event=events[0];restore=int(mode=='restore')
    E.require([r['index'] for r in samples]==list(range(5)) and
              all(r['restore']==restore for r in samples) and event['restore']==restore,
              'LOCAL_PREEMPT_ROLE')
    E.require(a['task']>0 and a['lifecycle']>0 and a['count']==1 and a['if']==1,
              'LOCAL_PREEMPT_ENTRY')
    for index,s in enumerate(samples[1:4],1):
        E.require(all(s[k]==a[k] for k in ('task','lifecycle','slot','apic','sequence')),
                  'LOCAL_PROTECTED_IDENTITY')
        E.require(s['count']==4-index and s['if']==1 and s['request']==1,
                  'LOCAL_PROTECTED_COUNT_IF_REQUEST')
        E.require(s['received']>=a['received']+8*index and
                  s['received']==s['charged']+s['pending'] and s['charged']==a['charged'] and
                  s['deferred']>=a['deferred']+8*index,'LOCAL_DEFERRED_TICK_ACCOUNTING')
    if restore:
        s=samples[4]
        E.require(all(s[k]==a[k] for k in ('task','lifecycle','slot','apic','sequence')) and
                  s['count']==s['if']==0 and s['request']==1 and s['charged']==a['charged'],
                  'LOCAL_IF_CLEAR_MUST_DEFER')
    else:
        E.require(all(value==0 for key,value in samples[4].items() if key not in ('index','restore')),
                  'LOCAL_UNUSED_SAMPLE')
    E.require(event['status']=='PASS' and event['ready']==event['competitor']==1 and
              event['levels']==event['if_samples']==3,'LOCAL_READY_COMPETITOR_OR_IF')
    if event.get('schema',1)==2:
        E.require(event.get('state_locks')==2 and event.get('lock_set_verified')==1 and
                  event['count']==1+event['state_locks'],'LOCAL_TRANSFERRED_TASK_LOCK_SET')
    else:
        E.require(event.get('schema',1)==1 and event['count']==1 and
                  'state_locks' not in event and 'lock_set_verified' not in event,
                  'LOCAL_HISTORICAL_TRANSFERRED_LOCK_SET')
    E.require(event['from']==a['task'] and event['lifecycle']==a['lifecycle'] and
              event['slot']==a['slot'] and event['apic']==a['apic'] and
              event['sequence']==a['sequence']+1 and
              event['next']>0 and event['next']!=a['task'] and event['next_lifecycle']>0,
              'LOCAL_PHYSICAL_HANDOFF')
    E.require(event['checks']>a['checks'] and (event['reason']==3 or
              event['reason']==2 and event['misses']>a['misses']), 'LOCAL_DEFERRED_CAUSE')
    E.require(event['received']>=samples[3]['received'] and event['received']==event['charged'] and
              event['pending']==0,'LOCAL_HANDOFF_TICK_ACCOUNTING')
    busy=rows(lines,'SCHED_BUSY')
    if mode=='scheduler-busy':
        E.require(len(busy)==1,'LOCAL_BUSY_POPULATION');b=busy[0]
        E.require(b['task']==a['task'] and b['slot']==a['slot'] and b['sequence']==a['sequence'] and
                  b['count']==0 and b['request']==b['holder']==1 and b['misses']>a['misses'] and
                  b['checks']>a['checks'] and b['charged']==a['charged'] and
                  b['received']==b['charged']+b['pending'],'LOCAL_BUSY_REQUEST_RETAINED')
    else:E.require(not busy,'LOCAL_FOREIGN_BUSY_ROLE')
    return {'samples':samples,'handoff':event,'busy':busy}


def boot_binding(serial,topology,root):
    raw=serial.splitlines();lines=[]
    # Older captures carried three unframed AP bytes on COM1. Only their
    # documented record may have that prefix. The versioned serial inventory
    # identifies boots where no CPU is allowed to bypass the serial driver.
    for line in raw:
        if line.startswith('RPL[CPU_LOCAL][BIND] '):
            row=rows([line[3:]],'BIND')[0]
            E.require(row['slot'] in topology and topology[row['slot']][1]=='AP',
                      'LOCAL_TRAMPOLINE_PREFIX_ROLE')
            E.require('[SERIAL][KERNEL] handoff=' not in serial,'LOCAL_UNROUTED_UART')
            line=line[3:]
        lines.append(line)
    bindings=rows(lines,'BIND')
    E.require(len(bindings)==len(topology) and {r['slot'] for r in bindings}==set(topology),
              'LOCAL_BIND_CPU_COVERAGE')
    bases={}
    for row in bindings:
        slot=row['slot']
        E.require(row['apic']==topology[slot][0] and row['root']==root and
                  row['selector']==16 and row['stride']==128 and row['line']>0 and
                  row['line']<=128 and not row['line']&(row['line']-1) and
                  row['count']==row['if']==0 and row['base']%128==0 and row['gdt']>0,
                  'LOCAL_BIND_IDENTITY_GEOMETRY')
        bind=next(i for i,line in enumerate(lines) if line.startswith('[CPU_LOCAL][BIND] slot='+str(slot)+' '))
        online=next(i for i,line in enumerate(lines) if line.startswith('[SMP][CPU] ONLINE slot='+str(slot)+' '))
        E.require(bind<online,'LOCAL_BIND_AFTER_ONLINE');bases[slot]=row['base']
    E.require(len(set(bases.values()))==len(topology) and
              all(bases[i]==bases[0]+i*128 for i in topology),'LOCAL_BIND_SHARED_AREA')
    return bindings,bases


def identity_atomic_lines(lines,kinds=('[SAMPLE] ','[CHECK] ')):
    """Recognize complete atomic samples after known fragmented reaper output.

    The admitted producers emit each whole record with serial_write_all. The existing
    reaper emits its line in separate calls, so a complete record can follow a
    reaper fragment on the same physical line. Never join split records or
    accept arbitrary prefixes; native transaction framing remains unchanged.
    """
    fragment=r'(?:\[REAPER\] FREE id=|[0-9]+| generation=| reason=| stack_bytes=|NORMAL|KILLED|INIT_FAILURE|INTERNAL_ERROR|NONE)+'
    result=[]
    for line in lines:
        marker='[CPU_LOCAL]'
        if marker in line:
            prefix,record=line.split(marker,1)
            if prefix:
                E.require(re.fullmatch(fragment,prefix) is not None,'LOCAL_ATOMIC_PREFIX')
                E.require(record.startswith(kinds), 'LOCAL_ATOMIC_RECORD_KIND')
                line=marker+record
        result.append(line)
    return result


def segment_proof(lines,command,topology,bases):
    if command.startswith('lockdiag ') and __import__('lock_validator_current').enabled():
        return __import__('lock_validator_evidence').segment(lines,command,topology)
    if command=='cpulocal check':
        lines=identity_atomic_lines(lines)
        samples=rows(lines,'SAMPLE')
        E.require(len(samples)==len(topology) and {r['slot'] for r in samples}==set(topology),
                  'LOCAL_SAMPLE_CPU_COVERAGE')
        E.require(len({r['generation'] for r in samples})==1 and samples[0]['generation']>0,
                  'LOCAL_SAMPLE_GENERATION')
        for r in samples:
            s=r['slot']
            E.require(r['apic']==r['raw_apic']==topology[s][0] and r['raw_slot']==s and
                      r['base']==r['self']==bases[s] and r['active']==r['valid']==1 and
                      r['first_switch']>0 and 0<=r['count']<=0xffffffff,'LOCAL_SAMPLE_IDENTITY')
        E.require(lines.count('[CPU_LOCAL][CHECK] PASS')==1,'LOCAL_CHECK_END')
        return {'samples':samples}
    mode=command.partition(' ')[2]
    if mode in ('preemption','restore','scheduler-busy'):return preemption(lines,mode)
    if mode=='locks':
        E.require(lines.count('[CPU_LOCAL][LOCKS] PASS')==1,'LOCAL_LOCK_BALANCE')
        return {'balance':'PASS'}
    if mode=='contention':
        observations=rows(lines,'CONTENTION');E.require(len(observations)==1,'LOCAL_CONTENTION_POPULATION')
        r=observations[0]
        E.require(r['owner'] in topology and r['waiter'] in topology and r['owner']!=r['waiter'] and
                  r['observations']==r['unmasked']==2 and r['contended']==1 and
                  r['preempt_violations']==0 and r['ticks']>=8 and r['status']=='PASS',
                  'LOCAL_CONTENTION_CAUSALITY')
        return r
    if mode=='migration':
        lines=identity_atomic_lines(lines,('[MIGRATION] ','[MIGRATION_CHECK] ','[MIGRATION_PRESSURE] '))
        workers=rows(lines,'MIGRATION');cpus=len(topology);mask=(1<<cpus)-1
        E.require(len(workers)==cpus*2 and [r['index'] for r in workers]==list(range(cpus*2)),
                  'LOCAL_MIGRATION_POPULATION')
        E.require(len({(r['task'],r['lifecycle']) for r in workers})==cpus*2,
                  'LOCAL_MIGRATION_TASK_IDENTITY')
        union=0;changed=0
        for r in workers:
            E.require(r['task']>0 and r['lifecycle']>0 and 0<r['slots']<=mask and
                      r['samples']==128 and r['errors']==0,'LOCAL_MIGRATION_SAMPLE')
            union|=r['slots'];changed+=bool(r['slots']&(r['slots']-1))
        E.require(union==mask and (cpus==1 or changed>0) and
                  lines.count('[CPU_LOCAL][MIGRATION_CHECK] PASS')==1,'LOCAL_MIGRATION_COVERAGE')
        pressure=rows(lines,'MIGRATION_PRESSURE')
        current=__import__('runqueue_current').enabled()
        if cpus>1 and (current or pressure):
            E.require(len(pressure)==1,'LOCAL_MIGRATION_PRESSURE_POPULATION')
            p=pressure[0];subject=workers[0]
            E.require(set(p)=={'schema','task','lifecycle','holder','holder_lifecycle',
                'origin','holder_cpu','resumed','sample','entered','released','done','error',
                'begin_ns','witness_ns','end_ns','valid'},'LOCAL_MIGRATION_PRESSURE_FIELDS')
            E.require(p['schema']==1 and p['task']==subject['task'] and
                p['lifecycle']==subject['lifecycle'] and p['holder']>0 and p['holder_lifecycle']>0 and
                p['holder'] not in {w['task'] for w in workers},'LOCAL_MIGRATION_PRESSURE_IDENTITY')
            E.require(p['origin'] in topology and p['holder_cpu']==p['origin'] and
                p['resumed'] in topology and p['resumed']!=p['origin'] and p['sample']==64 and
                subject['slots'] & (1<<p['origin']) and subject['slots'] & (1<<p['resumed']),
                'LOCAL_MIGRATION_PRESSURE_MOVEMENT')
            E.require(p['entered']==p['released']==p['done']==p['valid']==1 and p['error']==0 and
                0<p['begin_ns']<=p['witness_ns']<=p['end_ns'],
                'LOCAL_MIGRATION_PRESSURE_COMPLETION')
        else:E.require(not pressure,'LOCAL_MIGRATION_PRESSURE_FOREIGN_ROLE')
        result={'workers':workers,'migrated_tasks':changed,'slots':union}
        if pressure:result['pressure']=pressure[0]
        return result
    raise ValueError('LOCAL_UNKNOWN_COMMAND')


def verify(directory,commands=COMMANDS):
    directory=Path(directory);result=json.loads((directory/'result.json').read_text())
    profile=result['profile'].split('-');accel=profile[1];cpus=int(profile[2][3:])
    cache=module('verify-device-mapping-cache')
    envelope=cache.envelope(directory,commands,cpus,'normal',accel)
    bindings,bases=boot_binding(envelope['serial'],envelope['topology'],envelope['root'])
    foundation=module('verify-memory-observation').FOUNDATION
    transcript=envelope['serial'].splitlines();observations=[]
    for row in envelope['commands']:
        segment=foundation.transaction_segment(transcript,row)
        observations.append({'sequence':row['sequence'],'command':row['payload'],
            'proof':segment_proof(segment,row['payload'],envelope['topology'],bases)})
    return {'schema':1,'status':'PASS_FUNCTIONAL','identity':envelope['identity'],
        'profile':result['profile'],'bindings':bindings,'observations':observations,
        'serial_sha256':E.sha(directory/'qemu-serial.log'),'temporal_authority':'NOT_CLAIMED'}


def truncated_identity_serial(directory, commands):
    """Classify a lost post-command suffix; this boot receives no pass credit."""
    directory=Path(directory);raw=(directory/'qemu-serial.log').read_bytes()
    result=json.loads((directory/'result.json').read_text())
    E.require(result['status']=='COLLECTED' and result['cleanup'] and
              result['profile']=='q35-kvm-smp24' and not raw.endswith(b'\n'),
              'LOCAL_SERIAL_TRUNCATION_ROLE')
    tail=raw.rsplit(b'\n',1)[-1];start=len(raw)-len(tail)
    E.require(tail.startswith(b'[STACK_GUARD][RETIRE] slot=') and len(tail)<256,
              'LOCAL_SERIAL_TRUNCATION_PRODUCER')
    cache=module('verify-device-mapping-cache')
    try:cache.envelope(directory,commands,24,'normal','kvm')
    except ValueError as error:E.require(str(error)=='cache truncated serial','LOCAL_SERIAL_OTHER_FAILURE')
    else:raise ValueError('LOCAL_SERIAL_ORIGINAL_MUST_REJECT')
    transactions=[json.loads(line) for line in (directory/'framed.jsonl').read_text().splitlines()]
    E.require([r['payload'] for r in transactions]==commands and
              transactions[-1]['end_byte_count']<=start,'LOCAL_SERIAL_TRUNCATION_INSIDE_COMMAND')
    lines=[];ends=[];offset=0
    for line in raw.splitlines(keepends=True):
        offset+=len(line);lines.append(line.rstrip(b'\r\n').decode('ascii'));ends.append(offset)
    foundation=module('verify-memory-observation').FOUNDATION
    profile=dict(name=result['profile'],smp='24',vm_id=result['vm_id'],input_profile='framed',
        command_input_observation='qmp-stable-physical-atomic-stroke-confirmed-bounded-stopped-detach-observer-gdb')
    for row in transactions:
        E.require(not foundation.validate_transaction(row,lines,ends,profile,result['candidate_elf'],directory),
                  'LOCAL_SERIAL_COMMAND_NOT_COMPLETE')
    return {'status':'REJECTED_TRUNCATED_POST_COMMAND_SERIAL','boot_id':result['boot_id'],
        'vm_id':result['vm_id'],'candidate_id':result['candidate_id'],
        'serial_sha256':E.sha(directory/'qemu-serial.log'),'framed_sha256':E.sha(directory/'framed.jsonl'),
        'last_command_end':transactions[-1]['end_byte_count'],'partial_record_offset':start,
        'partial_record_hex':tail.hex(),'commands':len(transactions),'boot_credit':0,
        'reason':'The collector stopped the VM during a later asynchronous retirement record; the unchanged serial oracle rejects the incomplete suffix.'}


def pending_first_dispatch(directory):
    """Diagnose a rejected check, without crediting it as a successful boot."""
    directory=Path(directory)
    read=lambda name:json.loads((directory/name).read_text())
    result=read('result.json');launch=read('launch.json')
    candidate=read('candidate.json');receipt=read('build-receipt.json')
    identity=E.verify_candidate(candidate,receipt)
    cpus={'q35-kvm-smp8':8,'q35-kvm-smp24':24}.get(result['profile'])
    E.require(result['status']=='FAIL' and result['cleanup'] and
              cpus is not None and result['error']=='command-1: exit 1',
              'LOCAL_DISPATCH_REJECTED_ROLE')
    E.require(identity==result['candidate_id']==launch['candidate_id'] and
              all(result[k]==launch[k] for k in ('vm_id','boot_id','launch_id')) and
              launch['source_sha256']==candidate['source_sha256'],
              'LOCAL_DISPATCH_REJECTED_IDENTITY')
    raw=(directory/'qemu-serial.log').read_bytes();lines=[];ends=[];offset=0
    for line in raw.splitlines(keepends=True):
        offset+=len(line);lines.append(line.rstrip(b'\r\n').decode('ascii'));ends.append(offset)
    commands=[json.loads(line) for line in (directory/'framed.jsonl').read_text().splitlines()]
    E.require(len(commands)==1,'LOCAL_DISPATCH_REJECTED_POPULATION');row=commands[0]
    E.require(row['payload']=='cpulocal check' and row['sequence']==1 and
              row['handler_status']==1 and row['classification']=='HANDLER_STATUS_REJECTED',
              'LOCAL_DISPATCH_REJECTED_HANDLER')
    foundation=module('verify-memory-observation').FOUNDATION
    profile=dict(name=result['profile'],smp=str(cpus),vm_id=result['vm_id'],input_profile='framed')
    errors=foundation.validate_transaction(row,lines,ends,profile,result['candidate_elf'],directory)
    E.require(errors==['command collector classification is not PASS'],
              'LOCAL_DISPATCH_REJECTED_TRANSPORT: '+'; '.join(errors))
    serial='\n'.join(lines)
    E.require(not foundation.boot_errors({'smp':str(cpus)},lines),'LOCAL_DISPATCH_REJECTED_BOOT')
    topology={int(s):(int(a),r) for s,a,r in re.findall(
        r'^\[SMP\]\[CPU\] ONLINE slot=(\d+) apic=(\d+) role=(BSP|AP)$',serial,re.M)}
    E.require(set(topology)==set(range(cpus)),'LOCAL_DISPATCH_REJECTED_TOPOLOGY')
    roots=re.findall(r'^\[LOW_ROOT\] ACTIVE root=([0-9a-f]+) ',serial,re.M)
    E.require(len(roots)==1,'LOCAL_DISPATCH_REJECTED_ROOT')
    _,bases=boot_binding(serial,topology,int(roots[0],16))
    segment=foundation.transaction_segment(lines,row);samples=rows(segment,'SAMPLE')
    E.require(len(samples)==cpus and {r['slot'] for r in samples}==set(topology) and
              len({r['generation'] for r in samples})==1 and samples[0]['generation']>0,
              'LOCAL_DISPATCH_REJECTED_SAMPLES')
    pending=[]
    for r in samples:
        slot=r['slot']
        E.require(r['apic']==r['raw_apic']==topology[slot][0] and r['raw_slot']==slot and
                  r['base']==r['self']==bases[slot] and r['count']==0 and r['active']==1 and
                  r['valid']==int(r['first_switch']>0),'LOCAL_DISPATCH_REJECTED_CAUSE')
        if not r['first_switch']:pending.append(slot)
    E.require(pending and len(pending)<cpus and segment.count('[CPU_LOCAL][CHECK] FAIL')==1,
              'LOCAL_DISPATCH_REJECTED_FIRST_SWITCH')
    return {'status':'REJECTED_FIRST_DISPATCH_NOT_PREPARED','valid_boot_credit':0,
        'vm_id':result['vm_id'],'boot_id':result['boot_id'],'candidate_id':identity,
        'pending_slots':sorted(pending),'serial_sha256':E.sha(directory/'qemu-serial.log'),
        'framed_sha256':E.sha(directory/'framed.jsonl')}
