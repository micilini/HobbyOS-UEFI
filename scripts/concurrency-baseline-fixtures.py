#!/usr/bin/env python3
"""Mutate copies of real guest records and call the exact current reducer."""
import argparse
import copy
import importlib.util
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile
from unittest import mock
import memory_evidence as E


def load(name):
    spec=importlib.util.spec_from_file_location(name,Path(__file__).with_name(name+'.py'))
    module=importlib.util.module_from_spec(spec);sys.modules[name]=module;spec.loader.exec_module(module)
    return module


def reference_fixtures(rows):
    """Mutate retained actual-C reference records, without editing their input."""
    C=load('verify-concurrency-baseline')
    session=rows['SESSION'][0];cpus=session['cpus']
    positive=C.reference_observations(rows,session,cpus)
    E.require(positive['status']=='VERIFIED' and positive['samples']>0,
              'reference fixtures need actual producer reference records')
    cases={
        'missing-reference-header':lambda r:r['REFERENCE'].pop(),
        'duplicate-reference-header':lambda r:r['REFERENCE'].append(copy.deepcopy(r['REFERENCE'][0])),
        'missing-reference-point':lambda r:r['REFERENCEPOINT'].pop(),
        'duplicate-reference-point':lambda r:r['REFERENCEPOINT'].append(copy.deepcopy(r['REFERENCEPOINT'][0])),
        'wrong-reference-side':lambda r:r['REFERENCEPOINT'][0].update(side=1),
        'wrong-reference-cpu':lambda r:r['REFERENCE'][0].update(cpu=cpus),
        'missing-first-acquisition':lambda r:r['REFERENCE'][0].update(attempt=2),
        'failed-reference-hidden':lambda r:r['REFERENCE'][0].update(outcome=4),
        'wrong-reference-scale':lambda r:r['REFERENCEPOINT'][1].update(mul0=1,mul1=1),
        'backward-reference':lambda r:r['REFERENCEPOINT'][1].update(tsc0=1),
        'wrong-reference-conversion':lambda r:r['REFERENCEPOINT'][1].update(ticks=1),
        'unqualified-reference-endpoint':lambda r:r['REFERENCEPOINT'][1].update(flags1=0),
        'reference-capacity-drift':lambda r:r['SESSION'][0].update(reference_capacity=513),
        'reference-overflow-hidden':lambda r:r['SESSION'][0].update(references=513),
        'reference-wrong-domain':lambda r:r['SESSION'][0].update(source=1),
    }
    uncertain=next((i for i,r in enumerate(rows['REFERENCE']) if r['outcome']==2),None)
    if uncertain is not None:
        cases['uncertain-reference-relabeled-accepted']=lambda r:r['REFERENCE'][uncertain].update(outcome=1)
        following=next(i for i in range(uncertain+1,len(rows['REFERENCE']))
                       if rows['REFERENCE'][i]['cpu']==rows['REFERENCE'][uncertain]['cpu'])
        cases['reference-retry-reset']=lambda r:r['REFERENCE'][following].update(attempt=1)
        cases['reference-retry-replaced-predecessor']=lambda r:r['REFERENCEPOINT'][2*following].update(
            ver0=rows['REFERENCEPOINT'][2*following]['ver0']+2)
        def truncate_group(r):
            r['REFERENCE']=r['REFERENCE'][:uncertain+1]
            r['REFERENCEPOINT']=r['REFERENCEPOINT'][:2*(uncertain+1)]
            r['SESSION'][0]['references']=uncertain+1
        cases['reference-writer-not-drained']=truncate_group
    def missing_cpu(r):
        removed=r['REFERENCE'][0]['cpu'];headers=[];points=[]
        for original in r['REFERENCE']:
            if original['cpu']==removed:continue
            sequence=len(headers);headers.append(dict(original,sequence=sequence))
            for point in r['REFERENCEPOINT'][2*original['sequence']:2*original['sequence']+2]:
                points.append(dict(point,sequence=sequence))
        r['REFERENCE']=headers;r['REFERENCEPOINT']=points
        r['SESSION'][0]['references']=len(headers)
        r['SESSION'][0]['end_ns']=max(r['SESSION'][0]['end_ns'],r['SESSION'][0]['begin_ns']+2000000000)
    cases['reference-missing-cpu-coverage']=missing_cpu
    result=[]
    for name,mutate in cases.items():
        altered=copy.deepcopy(rows);mutate(altered);reason=None
        try:C.reference_observations(altered,altered['SESSION'][0],cpus)
        except (ValueError,KeyError,TypeError,IndexError) as error:reason=str(error)
        E.require(reason,'reference negative accepted: '+name)
        result.append({'name':name,'status':'REJECTED','reason':reason})
    # This isolates boot-scale binding; a coherent but unqualified local scale
    # must not pass just because both runtime points use that same scale.
    boot_points={}
    for r in rows['REFERENCE']:
        boot_points.setdefault(r['cpu'],rows['REFERENCEPOINT'][2*r['sequence']])
    selection={'source':2,'epoch':session['epoch'],'cpus':[
        {'cpu':cpu,'points':[{k:str(v) for k,v in point.items()}]} for cpu,point in boot_points.items()]}
    workload={'recorder':True,'session':session,'clock_references':positive}
    C.reference_boot_binding(workload,selection)
    for key,value in (('mul0','1'),('shift0','-2'),('period','1'),('mode','2'),('ns0',str(1<<62))):
        altered=copy.deepcopy(selection);altered['cpus'][0]['points'][0][key]=value;reason=None
        try:C.reference_boot_binding(workload,altered)
        except (ValueError,KeyError,IndexError) as error:reason=str(error)
        E.require(reason,'reference boot binding negative accepted: '+key)
        result.append({'name':'reference-boot-'+key,'status':'REJECTED','reason':reason})
    return {'status':'PASS','synthetic_negative_copies':True,'positive':positive,'cases':result}


def modal_fixtures(output):
    """Exercise identity and retirement decoding using offsets from actual C."""
    import concurrency_current as current
    import lock_word
    output.mkdir(parents=True,exist_ok=False)
    layout=current.production_modal_layout(output)
    addresses=dict(g_ui=0x1000,g_scheduler_lock=0x2000,g_all_tasks=0x3000,
                   g_all_tasks_count=0x4000,g_reaper_stats=0x5000)
    if layout.get('schema',1)==2:addresses['g_task_registry_lock']=0x7000
    objects={addresses[name]:bytearray(size) for name,size in current.modal_object_sizes(layout).items()}
    task_address=0x6000;objects[task_address]=bytearray(layout['task_size'])
    def put(raw,offset,value,size=8):raw[offset:offset+size]=value.to_bytes(size,'little')
    ui=objects[addresses['g_ui']];last=layout['ui_last']
    put(ui,last,1)
    for key in ('ui_created','ui_completed','ui_closed','ui_signaled'):put(ui,layout[key],1)
    put(ui,last+layout['last_caller'],10);put(ui,last+layout['last_caller']+8,20)
    put(ui,last+layout['last_worker'],30);put(ui,last+layout['last_worker']+8,40)
    put(ui,last+layout['last_cleanup'],1,1)
    task=objects[task_address];put(task,layout['task_id'],10);put(task,layout['task_lifecycle'],20)
    put(task,layout['task_registry'],addresses['g_all_tasks'])
    put(task,layout['task_registry']+8,addresses['g_all_tasks'])
    head=objects[addresses['g_all_tasks']]
    put(head,0,task_address+layout['task_registry']);put(head,8,task_address+layout['task_registry'])
    put(objects[addresses['g_all_tasks_count']],0,1,4)
    def sample(values):return {'memory':[{'address':address,'size':len(raw),'hex':raw.hex()}
                                       for address,raw in values.items()]}
    positive=current.modal_retirement_sample(sample(objects),layout,addresses)
    E.require(positive['status']=='RETIRED' and positive['worker']==[30,40], 'modal fixture positive failed')
    # One admission at position zero. After the prior owner releases, a
    # reservation can still prevent a stable census while the owner bit is clear.
    unpublished=(1<<27)|(1<<21)
    pending=unpublished|(1<<16)|2
    cases=[('free-still-inflight','g_reaper_stats','reaper_free',1,8,'PENDING_RETIREMENT'),
           ('scheduler-lock-active','g_scheduler_lock','lock_owned',lock_word.HELD,4,'LOCK_ACTIVE'),
           ('scheduler-lock-pending','g_scheduler_lock','lock_owned',pending,4,'LOCK_ACTIVE'),
           ('scheduler-lock-unpublished','g_scheduler_lock','lock_owned',unpublished,4,'LOCK_ACTIVE'),
           ('scheduler-lock-zero-depth','g_scheduler_lock','lock_owned',1,4,None),
           ('scheduler-lock-reserved-bit','g_scheduler_lock','lock_owned',lock_word.HELD|4,4,None),
           ('duplicate-completion','g_ui','ui_duplicates',1,8,None),
           ('live-modal-context','g_ui','ui_live',1,8,None),
           ('quarantined-modal-context','g_ui','ui_quarantined',1,8,None),
           ('missing-completion','g_ui','ui_signaled',0,8,None),
           ('cleanup-twice','g_ui','ui_closed',2,8,None)]
    if layout.get('schema',1)==2:
        cases += [('registry-lock-active','g_task_registry_lock','lock_owned',lock_word.HELD,4,'REGISTRY_ACTIVE'),
                  ('registry-lock-pending','g_task_registry_lock','lock_owned',pending,4,'REGISTRY_ACTIVE'),
                  ('registry-lock-unpublished','g_task_registry_lock','lock_owned',unpublished,4,'REGISTRY_ACTIVE'),
                  ('registry-lock-zero-depth','g_task_registry_lock','lock_owned',1,4,None),
                  ('registry-lock-reserved-bit','g_task_registry_lock','lock_owned',lock_word.HELD|4,4,None),
                  ('registry-lock-invalid','g_task_registry_lock','lock_owned',2,4,None)]
    results=[]
    for name,obj,key,value,size,expected in cases:
        changed=copy.deepcopy(objects);put(changed[addresses[obj]],layout[key],value,size)
        try:proof=current.modal_retirement_sample(sample(changed),layout,addresses)
        except (ValueError,KeyError) as error:
            if key=='lock_owned':
                E.require(expected is None and str(error)=='modal invalid lock state',
                          'unexpected modal lock rejection: '+name)
            proof=None
        E.require((proof is None if expected is None else proof is not None and proof['status']==expected),
                  'modal negative accepted: '+name)
        results.append(name)
    for name,mutate in [
        ('wrong-worker-lifecycle',lambda x:put(x[addresses['g_ui']],last+layout['last_worker']+8,0)),
        ('wrong-shell-lifecycle',lambda x:put(x[addresses['g_ui']],last+layout['last_caller']+8,999)),
        ('registry-count-drift',lambda x:put(x[addresses['g_all_tasks_count']],0,2,4)),
        ('registry-cycle',lambda x:put(x[task_address],layout['task_registry'],task_address+layout['task_registry'])),
        ('registry-reciprocity',lambda x:put(x[task_address],layout['task_registry']+8,0))]:
        changed=copy.deepcopy(objects);mutate(changed);rejected=False
        try:current.modal_retirement_sample(sample(changed),layout,addresses)
        except (ValueError,KeyError):rejected=True
        E.require(rejected,'modal identity negative accepted: '+name);results.append(name)
    command_file=output/'synthetic-modal.cmd'
    command_file.write_text('10000-gdb-set mi-async on\n3-target-select remote /synthetic-gdb.sock\n')
    value={'async_response':'10000^done'};row={'gdb_command':command_file.name}
    log=['10000^done','3^connected']
    current.verify_modal_async(value,row,output,log)
    for name,bad,bad_log in [('missing-async-setup',{},log),
        ('async-response-duplicated',value,['10000^done',*log]),
        ('async-setup-after-attach',value,list(reversed(log)))]:
        rejected=False
        try:current.verify_modal_async(bad,row,output,bad_log)
        except ValueError:rejected=True
        E.require(rejected,'modal transport negative accepted: '+name);results.append(name)
    E.write(output/'results.json',{'status':'PASS','positive':positive,'negative_cases':results})
    return results


def terminal_fixtures(directory, output):
    """Replay native fatal-context checks against copies of a real terminal run."""
    V=load('verify-memory-observation')
    positive=V.verify_run(directory/'qemu-serial.log',failure_experiment='context-failure')
    origin={'kind':'SYNTHETIC_NEGATIVE_COPIES_OF_AUTHENTIC_TERMINAL_EVIDENCE',
        'serial_sha256':E.sha(directory/'qemu-serial.log'),
        'framed_sha256':E.sha(directory/'framed.jsonl'),
        'native_verifier_sha256':E.sha(Path(__file__).with_name('verify-tlb-shootdown.py'))}
    original=[json.loads(line) for line in (directory/'framed.jsonl').read_text().splitlines()]
    serial=(directory/'qemu-serial.log').read_text()
    current_local=__import__('per_cpu_current').enabled()
    fault_line=int(positive['proof']['assertion']['line']) if current_local else 255
    def delayed(row):
        row['terminal_dump_observed_monotonic']=row['completed_monotonic']=row['terminal_trigger_monotonic']+6
    changes={
        'wrong-terminal-command':lambda row:row.update(payload='version'),
        'unverified-terminal-checksum':lambda row:row.update(checksum_verified=False),
        'fabricated-terminal-handler-status':lambda row:row.update(handler_status=0),
        'fabricated-terminal-end':lambda row:row.update(end_count=1),
        'terminal-schema-confusion':lambda row:row.update(schema=27),
        'late-terminal-dump':delayed,
        'terminal-host-timeout':lambda row:row.update(classification='HOST_TIMEOUT'),
        'terminal-anchor-after-enter':lambda row:row.update(terminal_trigger_monotonic=row['terminal_trigger_monotonic']+.01),
    }
    results=[]
    with tempfile.TemporaryDirectory(prefix='concurrency-terminal-fixtures-') as temporary:
        target=Path(temporary)/'run';shutil.copytree(directory,target)
        for name,change in changes.items():
            rows=copy.deepcopy(original);change(rows[0])
            (target/'framed.jsonl').write_text(''.join(json.dumps(row)+'\n' for row in rows))
            reason=None
            try:V.verify_run(target/'qemu-serial.log',failure_experiment='context-failure')
            except (ValueError,KeyError,OSError,AssertionError) as error:reason=str(error)
            E.require(reason,'terminal mutation was accepted: '+name)
            results.append({'name':name,'status':'REJECTED','reason':reason})
        shutil.copy2(directory/'framed.jsonl',target/'framed.jsonl')
        for name,modified in [
            ('terminal-missing-dump',serial.replace('[PANIC][DUMP_END] status=complete channel=serial','[REMOVED][DUMP_END]')),
            ('terminal-wrong-fault-site',serial.replace('line='+str(fault_line)+' expression_hex=',
                                                       'line='+str(fault_line-1)+' expression_hex='))]:
            E.require(modified!=serial,'terminal fixture target absent')
            (target/'qemu-serial.log').write_text(modified)
            reason=None
            try:V.verify_run(target/'qemu-serial.log',failure_experiment='context-failure')
            except (ValueError,KeyError,OSError,AssertionError) as error:reason=str(error)
            E.require(reason,'native terminal mutation was accepted: '+name)
            if current_local and name=='terminal-wrong-fault-site':
                E.require(reason=='context assertion source line','terminal callsite mutation rejected for the wrong reason')
            results.append({'name':name,'status':'REJECTED','reason':reason})
    value={'schema':1,'status':'PASS','count':len(results),'origin':origin,
           'positive':positive,'cases':results}
    if output.exists():
        E.require(json.loads(output.read_text())==value,'terminal fixture replay differs')
    else:E.write(output,value)
    return value


def run(directory,output,candidate=None):
    V=load('verify-memory-observation');C=load('verify-concurrency-baseline')
    wake_batches=json.loads(Path(__file__).with_name('concurrency-workload-spec.json').read_text())['wake_batches']
    lines,ends=V.FOUNDATION.complete_serial(directory/'qemu-serial.log')
    commands=[json.loads(x) for x in (directory/'framed.jsonl').read_text().splitlines()]
    row=next(r for r in commands if r['payload']=='concurrency wake-churn')
    cpus=int(row['profile_id'].split('-smp')[1]);segment=V.FOUNDATION.transaction_segment(lines,row)
    positive=C.reduce_workload(segment,'wake-churn',cpus,True,wake_batches)
    E.require(positive['coverage_status']=='PASS','fixtures require complete authentic coverage')
    output.mkdir(parents=True,exist_ok=False)
    E.write(output/'origin.json',{'kind':'SYNTHETIC_NEGATIVE_COPIES_OF_AUTHENTIC_EVIDENCE',
        'serial_sha256':E.sha(directory/'qemu-serial.log'),'framed_sha256':E.sha(directory/'framed.jsonl'),
        'verifier_sha256':E.sha(Path(__file__).with_name('verify-concurrency-baseline.py'))})
    def substitute(text,kind,key,value,where=None):
        prefix='[CONCURRENCY]['+kind+'] '
        for i,line in enumerate(text):
            if line.startswith(prefix) and (where is None or where in line):
                fields=line[len(prefix):].split()
                fields=[key+'='+str(value) if f.startswith(key+'=') else f for f in fields]
                text[i]=prefix+' '.join(fields);return
        raise AssertionError('fixture target absent')
    cases={
        'missing-worker':lambda x:x.pop(next(i for i,l in enumerate(x) if l.startswith('[CONCURRENCY][WORKER]'))),
        'fewer-workers':lambda x:substitute(x,'RESULT','created_workers',1),
        'wrong-arithmetic-checksum':lambda x:substitute(x,'WORKER','checksum',0),
        'wrong-lifecycle':lambda x:substitute(x,'EVENT','lifecycle',0),
        'wrong-task':lambda x:substitute(x,'EVENT','task_id',0),
        'wrong-wait-generation':lambda x:substitute(x,'EVENT','wait_generation',999999,'kind=1 '),
        'wrong-wake-sequence':lambda x:substitute(x,'EVENT','wake_sequence',999999,'kind=3 '),
        'cancelled-wake-hidden':lambda x:substitute(x,'EVENT','aux',3,'kind=1 '),
        'wrong-first-run':lambda x:substitute(x,'EVENT','task_id',999999,'kind=2 '),
        'duplicate-event':lambda x:x.append(next(l for l in x if l.startswith('[CONCURRENCY][EVENT]'))),
        'duplicate-retirement':lambda x:substitute(x,'WORKER','cleanup',2),
        'lost-accounting-cpu':lambda x:x.pop(next(i for i,l in enumerate(x) if l.startswith('[CONCURRENCY][CPU]'))),
        'missing-accounting-record':lambda x:x.pop(next(i for i,l in enumerate(x) if l.startswith('[CONCURRENCY][ACCOUNT]'))),
        'duplicate-migration-record':lambda x:x.append(next(l for l in x if l.startswith('[CONCURRENCY][EVENT]') and 'kind=2 ' in l)),
        'wrong-clock-domain':lambda x:substitute(x,'SESSION','epoch',999),
        'backward-endpoint':lambda x:substitute(x,'ACCOUNT','after_ns',0),
        'unqualified-conversion':lambda x:substitute(x,'SESSION','begin_valid',0),
        'observer-overflow':lambda x:substitute(x,'SESSION','dropped',1),
        'inflight-recorder':lambda x:substitute(x,'CPU','blocking_completions',0),
        'guest-failure-hidden':lambda x:substitute(x,'RESULT','status','FAIL'),
        'interleaved-record':lambda x:x.append('[CONCURRENCY][EVENT] sequence=[PANIC]'),
        'truncated-record':lambda x:x.append('[CONCURRENCY][EVENT] task_id='),
        'unknown-record-field':lambda x:x.__setitem__(next(i for i,l in enumerate(x) if l.startswith('[CONCURRENCY][WORKER]')),
            next(l for l in x if l.startswith('[CONCURRENCY][WORKER]'))+' unexpected=1'),
        'wrong-role':lambda x:substitute(x,'RESULT','recorder',0),
    }
    result=[]
    raw=C.records(segment)
    local_accounting=raw['SESSION'][0]['schema']==5
    if raw['SESSION'][0]['schema'] in (3,5) and raw['SESSION'][0]['source']==2 and raw['REFERENCE']:
        references=reference_fixtures(raw)
        E.write(output/'reference-fixtures.json',references)
        result += [row['name'] for row in references['cases']]
    launch=json.loads((directory/'host-before.json').read_text());C.launch_profile(launch)
    for option,bad in [('-machine','pc'),('-accel','tcg'),('-cpu','max'),('-m','8G'),
                       ('-smp',f'{cpus},sockets=1,cores={cpus//2},threads=2'),('-uuid','wrong-vm')]:
        altered=copy.deepcopy(launch);argv=next(r['argv'] for r in altered['qemu_processes'] if r['pid']==altered['vm_pid'])
        argv[argv.index(option)+1]=bad;reason=None
        try:C.launch_profile(altered)
        except ValueError as error:reason=str(error)
        name='actual-launch-'+option.lstrip('-');E.require(reason,'launch mutation accepted: '+name)
        E.write(output/(name+'.json'),{'mutation':name,'status':'REJECTED','reason':reason});result.append(name)
    for name,change in [('duplicate-accelerator',lambda a:a.extend(['-accel','kvm'])),
                        ('extra-direct-keyboard',lambda a:a.extend(['-device','usb-kbd,bus=xhci.0']))]:
        altered=copy.deepcopy(launch);argv=next(r['argv'] for r in altered['qemu_processes'] if r['pid']==altered['vm_pid']);change(argv);reason=None
        try:C.launch_profile(altered)
        except ValueError as error:reason=str(error)
        E.require(reason,'launch mutation accepted: '+name)
        E.write(output/(name+'.json'),{'mutation':name,'status':'REJECTED','reason':reason});result.append(name)
    if C.records(segment)['PACKED']:
        packed_cases={
            'packed-zero-count':lambda x:substitute(x,'PACKED','count',0),
            'packed-count-overflow':lambda x:substitute(x,'PACKED','count',17),
            'packed-wrong-index':lambda x:substitute(x,'PACKED','first',1),
            'packed-truncated':lambda x:substitute(x,'PACKED','samples','0,1,1,1'),
            'packed-noncanonical-hex':lambda x:substitute(x,'PACKED','samples','00,1,1,1'),
            'packed-invalid-validity':lambda x:substitute(x,'PACKED','samples','0,1,1,2'),
            'packed-invalid-origin':lambda x:substitute(x,'PACKED','samples','1,1,1,1'),
            'packed-mixed-encodings':lambda x:x.append('[CONCURRENCY][ACCOUNT] cpu=0 index=0 before_ns=0 after_ns=1 empty_after_ns=2 valid=1'),
            'packed-duplicate-group':lambda x:x.append(next(l for l in x if l.startswith('[CONCURRENCY][PACKED]'))),
            'packed-missing-group':lambda x:x.pop(next(i for i,l in enumerate(x) if l.startswith('[CONCURRENCY][PACKED]'))),
        }
        for name,mutate in packed_cases.items():
            text=segment.copy();mutate(text);reason=None
            try:C.reduce_workload(text,'wake-churn',cpus,True,wake_batches)
            except (ValueError,KeyError,TypeError,IndexError) as error:reason=str(error)
            E.require(reason,'packed negative fixture accepted: '+name)
            E.write(output/(name+'.json'),{'mutation':name,'status':'REJECTED','reason':reason});result.append(name)
        if local_accounting:
            # Schema 5 has a different accounting boundary and denominator.
            # Mutate its actual packed bytes; never recast it as a legacy
            # observation after discarding decision_ticks or references.
            def backward_packed(text):
                group=C.records(text)['PACKED'][0]
                samples=group['samples'].split(';');first=samples[0].split(',')
                first[1]=format((-group['base_ns'])&((1<<64)-1),'x')
                samples[0]=','.join(first)
                substitute(text,'PACKED','samples',';'.join(samples),
                           'cpu='+str(group['cpu'])+' first='+str(group['first'])+' ')
            cases['missing-accounting-record']=lambda x:x.pop(next(i for i,l in enumerate(x)
                if l.startswith('[CONCURRENCY][PACKED]')))
            cases['backward-endpoint']=backward_packed
            first_cpu=raw['CPU'][0]
            cases['wrong-decision-population']=lambda x:substitute(x,'CPU','decision_ticks',
                first_cpu['decision_ticks']+1,'slot='+str(first_cpu['slot'])+' ')
            cases['lost-local-accounting']=lambda x:substitute(x,'CPU','accounting_calls',
                first_cpu['accounting_calls']+1,'slot='+str(first_cpu['slot'])+' ')
        else:
            # Historical schemas retain their lossless plain-record control.
            accounts=C.records(segment)['ACCOUNT'];expanded=[]
            for line in segment:
                if line.startswith(('[CONCURRENCY][PACKED]','[CONCURRENCY][REFERENCE]','[CONCURRENCY][REFERENCEPOINT]')):continue
                if line.startswith('[CONCURRENCY][SESSION]'):
                    legacy_session=dict(C.records(segment)['SESSION'][0],schema=1)
                    line='[CONCURRENCY][SESSION] '+' '.join(key+'='+str(legacy_session[key]) for key in C.FIELDS['SESSION'].split())
                expanded.append(line)
            expanded += ['[CONCURRENCY][ACCOUNT] '+' '.join(key+'='+str(row[key]) for key in C.FIELDS['ACCOUNT'].split()) for row in accounts]
            E.require(C.records(expanded)['ACCOUNT']==accounts,'lossless accounting fixture expansion differs')
            legacy=C.reduce_workload(expanded,'wake-churn',cpus,True,wake_batches)
            expected=copy.deepcopy(positive);expected['session']['schema']=1
            expected['session'].pop('references',None);expected['session'].pop('reference_capacity',None)
            expected['clock_references']={'status':'UNAVAILABLE','reason':'Historical recorder did not retain periodic reference attempts.'}
            E.require(legacy==expected,'packed/plain reduction differs')
            segment=expanded
    for name,mutate in cases.items():
        text=segment.copy();mutate(text);reason=None
        try:C.reduce_workload(text,'wake-churn',cpus,True,wake_batches)
        except (ValueError,KeyError,TypeError,IndexError) as error:reason=str(error)
        E.require(reason,'negative workload fixture accepted: '+name)
        E.write(output/(name+'.json'),{'mutation':name,'status':'REJECTED','reason':reason})
        result.append(name)
    events=C.records(segment)['EVENT'];wake_events={};handoffs={};endpoint=None
    def event_identity(event):
        return tuple(event[key] for key in ('task_id','lifecycle','wait_generation','wake_sequence'))
    for event in events:
        identity=event_identity(event)
        if event['kind']==1:wake_events[identity]=event
        elif event['kind']==2 and identity in wake_events:
            handoffs.setdefault(identity,event)
        elif event['kind']==3 and identity in handoffs and endpoint is None:
            handoff=handoffs[identity]
            # A pending wake can legitimately be reduced without a handoff.
            # Both inversions below need a witness for which the first handoff
            # is mandatory. The deferred-control case sets that bit separately.
            wake=wake_events[identity]
            if not (wake['aux'] >> 8) and handoff['ns']>wake['ns']:
                endpoint=(handoff,event)
    E.require(endpoint is not None,'fixture lacks a non-deferred wake/handoff/resume interval')
    handoff,resume=endpoint
    for name,reverse_order in [('resume-before-handoff',True),('resume-clock-before-handoff',False)]:
        text=segment.copy()
        if reverse_order:
            indices={event['sequence']:next(i for i,line in enumerate(text) if line.startswith(
                '[CONCURRENCY][EVENT] sequence='+str(event['sequence'])+' ')) for event in endpoint}
            for original,replacement in ((handoff,resume),(resume,handoff)):
                changed=dict(replacement,sequence=original['sequence'])
                text[indices[original['sequence']]]='[CONCURRENCY][EVENT] '+' '.join(
                    key+'='+str(changed[key]) for key in C.FIELDS['EVENT'].split())
        else:
            substitute(text,'EVENT','ns',handoff['ns']-1,'sequence='+str(resume['sequence'])+' ')
        reason=None
        try:C.reduce_workload(text,'wake-churn',cpus,True,wake_batches)
        except ValueError as error:reason=str(error)
        E.require(reason and 'first completed handoff' in reason,'causal endpoint mutation accepted: '+name)
        E.write(output/(name+'.json'),{'mutation':name,'status':'REJECTED','reason':reason});result.append(name)
    text=segment.copy()
    for event in handoffs.values():
        wake=wake_events[event_identity(event)]
        substitute(text,'EVENT','slot',wake['slot'],'sequence='+str(event['sequence'])+' ')
    proof=C.reduce_workload(text,'wake-churn',cpus,True,wake_batches)
    E.require(proof['metrics']['wake_to_handoff_remote']['samples']==0 and
              proof['metrics']['wake_to_resume_remote']['samples']>0 and
              proof['coverage_status']=='INCONCLUSIVE_COVERAGE',
              'later remote resume substituted for first remote execution')
    name='late-remote-resume-without-remote-handoff'
    E.write(output/(name+'.json'),{'mutation':name,'status':'REJECTED',
        'reason':'INCONCLUSIVE_COVERAGE: later remote resume cannot establish a remote first execution.'})
    result.append(name)
    text=segment.copy()
    indices={event['sequence']:next(i for i,line in enumerate(text) if line.startswith(
        '[CONCURRENCY][EVENT] sequence='+str(event['sequence'])+' ')) for event in endpoint}
    for original,replacement in ((handoff,resume),(resume,handoff)):
        changed=dict(replacement,sequence=original['sequence'],ns=original['ns'])
        text[indices[original['sequence']]]='[CONCURRENCY][EVENT] '+' '.join(
            key+'='+str(changed[key]) for key in C.FIELDS['EVENT'].split())
    wake=wake_events[event_identity(resume)]
    substitute(text,'EVENT','aux',wake['aux']|256,'sequence='+str(wake['sequence'])+' ')
    proof=C.reduce_workload(text,'wake-churn',cpus,True,wake_batches)
    before=sum(positive['metrics']['wake_to_handoff_'+scope]['samples'] for scope in ('local','remote'))
    after=sum(proof['metrics']['wake_to_handoff_'+scope]['samples'] for scope in ('local','remote'))
    E.require(after==before-1 and proof['wake_reconciliation']['deferred_ready']==
              positive['wake_reconciliation']['deferred_ready']+1,
              'post-resume handoff substituted for a deferred wake first execution')
    name='deferred-resume-followed-by-later-handoff'
    E.write(output/(name+'.json'),{'mutation':name,'status':'REJECTED',
        'reason':'The later handoff is excluded from wake latency; the deferred resume remains explicit.'})
    result.append(name)
    cpu_row=next(item for item in commands if item['payload']=='concurrency cpu-batch')
    cpu_lines=V.FOUNDATION.transaction_segment(lines,cpu_row)
    first=C.records(cpu_lines)['WORKER'][0]
    altered=[];event_count=0
    for line in cpu_lines:
        if line.startswith('[CONCURRENCY][EVENT] '):
            fields=dict(value.split('=') for value in line.split(' ',1)[1].split())
            if fields['kind']=='2' and int(fields['task_id'])==first['task_id']:continue
            line=line.replace('sequence='+fields['sequence']+' ','sequence='+str(event_count)+' ',1)
            event_count+=1
        altered.append(line)
    substitute(altered,'SESSION','events',event_count)
    reason=None
    try:C.reduce_workload(altered,'cpu-batch',cpus,True,wake_batches)
    except ValueError as error:reason=str(error)
    E.require(reason=='missing completed-handoff history for a registered worker',
              'missing worker history did not reach the causal coverage boundary')
    name='missing-completed-worker-history'
    E.write(output/(name+'.json'),{'mutation':name,'status':'REJECTED','reason':reason});result.append(name)
    profile={'name':row['profile_id'],'vm_id':row['vm_id'],'smp':str(cpus)}
    E.require(not V.FOUNDATION.validate_transaction(row,lines,ends,profile,row['candidate_sha256'],directory),'authentic native frame rejected')
    for name,key,value in [('wrong-candidate','candidate_sha256','0'*64),('wrong-profile','profile_id','q35-kvm-smp1'),
            ('wrong-checksum','crc32','00000000'),('wrong-handler-status','handler_status',127),
            ('missing-framed-end','end_count',0),('duplicate-framed-begin','begin_count',2),('paused-live-transport','debugger_pauses',1)]:
        bad=copy.deepcopy(row);bad[key]=value
        failures=V.FOUNDATION.validate_transaction(bad,lines,ends,profile,row['candidate_sha256'],directory)
        E.require(failures,'negative native frame fixture accepted: '+name)
        E.write(output/(name+'.json'),{'mutation':name,'status':'REJECTED','reason':failures});result.append(name)
    runner=load('concurrency-baseline')
    import concurrency_current as current
    def rejected(name,operation):
        reason=None
        try:operation()
        except (ValueError,KeyError,TypeError,IndexError,OSError) as error:reason=str(error)
        E.require(reason,'negative provenance fixture accepted: '+name)
        E.write(output/(name+'.json'),{'mutation':name,'status':'REJECTED','reason':reason})
        result.append(name)
    candidate=candidate or E.ROOT/'backups/concurrency-baseline/campaign/candidates/measurement'
    identity=json.loads((candidate/'candidate.json').read_text())
    receipt=json.loads((candidate/'build-receipt.json').read_text())
    E.verify_candidate(identity,receipt)
    for name,change in [
        ('wrong-source-manifest',lambda c,r:c.update(source_sha256='0'*64)),
        ('wrong-build-profile',lambda c,r:c.update(profile=['SELFTEST=0'])),
        ('missing-payload',lambda c,r:r['payload']['files'].pop('logo.bmp')),
        ('wrong-payload',lambda c,r:r['payload']['files']['logo.bmp'].update(sha256='0'*64))]:
        bad=copy.deepcopy(identity);proof=copy.deepcopy(receipt);change(bad,proof)
        # Rebind the receipt so rejection reaches the semantic payload/profile
        # predicate, not merely an unchanged outer receipt digest.
        bad['build_receipt_sha256']=E.identity(proof)
        rejected(name,lambda:E.verify_candidate(bad,proof))
    current.scope('fixture-positive')
    original=current.subprocess.check_output
    def wrong_branch(argv,**kwargs):
        if argv==['git','branch','--show-current']:return 'unrelated-branch\n'
        return original(argv,**kwargs)
    with mock.patch.object(current.subprocess,'check_output',side_effect=wrong_branch):
        rejected('wrong-work-branch',lambda:current.scope('fixture-wrong-branch'))
    with mock.patch.dict(os.environ,{'CONCURRENCY_BASE_COMMIT':'0'*40}):
        rejected('stale-base-presented-as-current',current.expected_branch)
    actual_sha=E.sha
    def changed_anchor(path):
        return '0'*64 if Path(path)==E.ROOT/'kernel/src/core/interrupts.c' else actual_sha(path)
    with mock.patch.object(E,'sha',side_effect=changed_anchor):
        rejected('unrelated-runtime-source-drift',current.contract)
    clock_source=(E.ROOT/'kernel/src/core/clock.c').read_text()
    current.verify_clock_hot_path(clock_source)
    for token,replacement in [('irq_save()','removed_save()'),
            ('irq_restore(entry_flags)','removed_restore(entry_flags)'),
            ('clocksource_read_local','removed_sample'),('after_slot!=index','after_slot==index')]:
        rejected('clock-reader-'+replacement.split('(')[0].replace('==','-'),
                 lambda token=token,replacement=replacement:current.verify_clock_hot_path(
                     clock_source.replace(token,replacement)))
    for name,label in [('makefile','build'),('kernel/src/core/scheduler.c','runtime'),
                       ('scripts/verify-libc-format-evidence.py','harness')]:
        rejected('unbound-capture-predecessor-'+label,
                 lambda name=name:E.require(current.formatter_capture_predecessor(name,'0'*64),
                                             'unrecognized captured predecessor'))
    with mock.patch.object(current,'source_continuity',side_effect=ValueError('historical proof unavailable')) as history:
        E.require(not current.formatter_capture_predecessor('makefile',E.sha(E.ROOT/'makefile')),
                  'Current identical input was mislabeled as a historical predecessor')
        history.assert_not_called()
        rejected('changed-formatting-input-without-continuity',
                 lambda:current.formatter_capture_predecessor('makefile','0'*64))
        E.require(history.call_count==1,'Changed input bypassed historical validation')
    native=load('memory-current-regression');inventory=native.inventory()
    source=E.identity(E.manifest())
    # Policy fixtures do not claim raw execution or bypass verify_ledger.
    ledger={'schema':1,'inventory_sha256':E.sha(native.REQUIREMENTS),
            'historical_unavailable':inventory['historical_unavailable'],'rows':[
        {'key':r['key'],'requirement':r,'status':'PASS','exit_status':0,
         'build_input_sha256':source,'raw':['synthetic'],'commands':['synthetic'],
         'replay':{'family':r['key']}} for r in inventory['requirements']]}
    native.ledger_policy(ledger,source)
    bad=copy.deepcopy(ledger);bad['rows'][0]['build_input_sha256']='0'*64
    rejected('stale-native-ledger-source',lambda:native.ledger_policy(bad,source))
    bad=copy.deepcopy(ledger);bad['rows'][0]['status']='FAIL'
    rejected('native-failure-hidden-by-ledger',lambda:native.ledger_policy(bad,source))
    panic=load('verify-panic-evidence')
    names=sorted(panic.CURRENT_RUNS-{'production-simple-tcg-smp1'})
    native.panic_current_inventory(names)
    rejected('missing-native-panic-scenario',lambda:native.panic_current_inventory(names[1:]))
    rejected('duplicate-native-panic-scenario',lambda:native.panic_current_inventory(names+[names[0]]))
    rejected('missing-panic-production-policy',lambda:E.require(not V.FOUNDATION.verify_production(
        output/'absent-production-policy',scope='panic-command-policy'),'Missing production evidence'))
    captured={'argv':['python3','scripts/native.py','--evidence',str(E.ROOT/'backups/concurrency-baseline/fixture')],
              'environment':{'PYTHONPATH':str(E.ROOT/'scripts'),'SELFTEST':'1',
                             'HOBBYOS_EXPECTED_BRANCH':current.BRANCH}}
    relocated=output/'independent-source-root'
    def relocate(value):
        return str(relocated)+value[len(str(E.ROOT)):] if value.startswith(str(E.ROOT)+'/') else value
    argv=[relocate(value) for value in captured['argv']]
    environment={key:relocate(value) for key,value in captured['environment'].items()}
    with mock.patch.object(native,'ROOT',relocated):
        native.verify_native_command_identity(captured,argv,environment)
        for name,field,value in [('relocated-native-wrong-profile','SELFTEST','0'),
                ('relocated-native-wrong-branch','HOBBYOS_EXPECTED_BRANCH','unrelated-branch'),
                ('relocated-native-multiple-helper-roots','PYTHONPATH',str(E.ROOT/'scripts')+':/untrusted/scripts')]:
            bad=copy.deepcopy(captured);bad['environment'][field]=value
            rejected(name,lambda:native.verify_native_command_identity(bad,argv,environment))
        bad=copy.deepcopy(captured);bad['argv'][-1]+='-other'
        rejected('relocated-native-wrong-evidence',lambda:native.verify_native_command_identity(bad,argv,environment))
    campaign=candidate.parent.parent
    native_artifact=campaign/'regression-attempts/fixture-native-role/evidence'
    for role,other in [('selftest','production'),('production','selftest')]:
        digest=E.sha(campaign/'candidates'/role/'kernel.elf')
        current.native_role_binary(native_artifact,role,digest)
        rejected('native-final-role-substitution-'+role,
                 lambda other=other,digest=digest:current.native_role_binary(native_artifact,other,digest))
    rejected('duplicate-boot-repetition',lambda:runner.unique_runs(
        [{'boot_id':'one','vm_id':'one'},{'boot_id':'one','vm_id':'one'}],2))
    rejected('production-laboratory-status-zero',lambda:V.production_absence_transaction(
        {'payload':'irq check','handler_status':0},directory,[],[],{},'0'*64))
    for token in (b'cmd_concurrency',b'concurrency_measurement',b'[CONCURRENCY]'):
        rejected('production-leak-'+token.decode().strip('[]'),
                 lambda token=token:runner.production_absence(b'ELF synthetic fixture '+token,'production'))
    C.serial_capture(directory/'qemu-serial.log',cpus,True,wake_batches)
    raw=(directory/'qemu-serial.log').read_text()
    mutations={
        'serial-missing-end':lambda text:text.replace('[HARNESS][END]','[REMOVED][END]',1),
        'serial-duplicate-begin':lambda text:text+'\n'+next(line for line in text.splitlines() if '[HARNESS][BEGIN]' in line)+'\n',
        'serial-interleaved-fault':lambda text:text+'\n[PANIC] synthetic negative fault\n',
        'serial-truncated-tail':lambda text:text.rstrip('\n'),
    }
    for name,mutate in mutations.items():
        path=output/(name+'.log');path.write_text(mutate(raw))
        rejected(name,lambda:C.serial_capture(path,cpus,True,wake_batches))
    rejected('missing-raw-evidence',lambda:C.serial_capture(output/'absent-serial.log',cpus,True,wake_batches))
    campaign=candidate.parent.parent
    stack_candidate=campaign/'candidates/production'
    stack=json.loads((stack_candidate/'stack-usage.json').read_text())
    runner.verify_stack_usage(campaign,stack_candidate,stack)
    for name in ('missing-unit','malformed-record','excessive-frame','wrong-elf','wrong-role'):
        changed=copy.deepcopy(stack)
        unit=next(key for key,text in changed['files'].items() if text.strip())
        if name=='missing-unit':changed['files'].pop(unit)
        elif name=='malformed-record':changed['files'][unit]='invalid compiler record\n'
        elif name=='excessive-frame':
            lines=changed['files'][unit].splitlines();fields=lines[0].split('\t');fields[1]='2049'
            lines[0]='\t'.join(fields);changed['files'][unit]='\n'.join(lines)+'\n'
        elif name=='wrong-elf':changed['elf_sha256']='0'*64
        else:
            other=json.loads((campaign/'candidates/selftest/stack-usage.json').read_text())
            changed['command_receipt']=other['command_receipt'];changed['command_sha256']=other['command_sha256']
        rejected('stack-'+name,lambda changed=changed:runner.verify_stack_usage(campaign,stack_candidate,changed))
    result.extend('modal-'+name for name in modal_fixtures(output/'modal'))
    E.write(output/'results.json',{'status':'PASS','rejected':result,'count':len(result),'positive_coverage':positive['coverage_status']})
    return len(result)


def replay(directory,output,candidate):
    continuation=output/'continuation.json'
    if continuation.exists():
        value=json.loads(continuation.read_text())
        E.require(value.get('schema')==1 and
                  value.get('original_failure')=='negative provenance fixture accepted: stale-base-presented-as-current' and
                  value.get('selected')=='validated-continuation', 'fixture continuation identity')
        E.require(not (output/'results.json').exists(), 'fixture continuation hides completed origin')
        E.require(value.get('consumer_sha256')==E.sha(Path(__file__)), 'fixture continuation consumer')
        original={p.relative_to(output).as_posix():E.sha(p) for p in output.rglob('*')
                  if p.is_file() and p!=continuation and
                  p.relative_to(output).parts[0]!=value['selected']}
        E.require(original==value.get('original_files') and 'origin.json' in original,
                  'fixture continuation original bytes')
        selected=output/value['selected']
        E.require(E.sha(selected/'results.json')==value.get('result_sha256'),
                  'fixture continuation result')
        E.require((selected/'origin.json').read_bytes()==(output/'origin.json').read_bytes(),
                  'fixture continuation capture')
        output=selected
    origin=json.loads((output/'origin.json').read_text())
    E.require(origin['serial_sha256']==E.sha(directory/'qemu-serial.log') and
        origin['framed_sha256']==E.sha(directory/'framed.jsonl') and
        origin['verifier_sha256']==E.sha(Path(__file__).with_name('verify-concurrency-baseline.py')),
        'fixture origin/verifier identity differs')
    with tempfile.TemporaryDirectory(prefix='concurrency-fixtures-replay-') as temporary:
        target=Path(temporary)/'cases';run(directory,target,candidate)
        result=json.loads((target/'results.json').read_text())
        E.require(result==json.loads((output/'results.json').read_text()),'fixture replay coverage differs')
    return result

if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('--run',type=Path,required=True);parser.add_argument('--output',type=Path,required=True)
    parser.add_argument('--candidate',type=Path)
    args=parser.parse_args();print(json.dumps({'negative_cases':run(args.run,args.output,args.candidate),'status':'PASS'}))
