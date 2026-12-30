#!/usr/bin/env python3
"""Task registry and CPU-local accounting with the existing native collectors."""
import argparse
import ast
import copy
import json
import os
import subprocess
from pathlib import Path
os.environ.update(SCHEDULER_REGISTRY_ACCOUNTING_CONTRACT='task-registry-accounting',
    CPU_TOPOLOGY_CONTRACT='descriptive-cpu-topology', TSC_CLOCKSOURCE_CONTRACT='native-tsc-timekeeping',
    LOCK_VALIDATOR_CONTRACT='lock-validation', PER_CPU_PREEMPTION_CONTRACT='per-cpu-preemption',
    HOBBYOS_VALIDATION_CONTRACT='guarded-kernel-stacks')
import memory_evidence as E
import per_cpu_evidence as V
import registry_accounting_current as C
import registry_accounting_evidence as O
import registry_accounting_codegen as G

COMMANDS=['cpulocal migration','cpulocal check','lockdiag check','taskdiag registry-accounting',
          'cpu topology','ps','clockdiag check','lockdiag stats']


def inherited(): return V.module('cpu-topology')
def read(path): return json.loads(Path(path).read_text())


def host_producer():
    if __import__('runqueue_current').enabled():
        return __import__('runqueue_accounting_host').producer()
    return V.module('scheduler-registry-accounting-host')


def roles():
    rows=[]
    for accel,cpus in (('kvm',8),('tcg',4)):
        for repeat in range(1,4):
            rows.append(dict(name=f'{accel}-smp{cpus}-{repeat}',accel=accel,cpus=cpus,
                             repeat=repeat,kind='focal',commands=COMMANDS))
        rows.append(dict(name=f'{accel}-smp{cpus}-control',accel=accel,cpus=cpus,repeat=1,
                         kind='control',commands=COMMANDS))
        rows.append(dict(name=f'{accel}-smp{cpus}-inverse',accel=accel,cpus=cpus,repeat=1,
                         kind='fault',commands=['taskdiag registry-order-fault']))
    return rows


def plan(evidence):
    C.scope('registry-accounting-plan');C.source_guard()
    value=dict(schema=1,contract=C.NAME,base=C.BASE,tree=C.TREE,branch=C.BRANCH,
        build_inputs=E.manifest(),build_input_sha256=E.identity(E.manifest()),roles=roles(),
        maintainer_approved=6,total=13,scope='Registry and accounting preparation only; global queues and wait order preserved.',
        order='object -> scheduler -> task registry; reference acquisition may precede S after dropping R.',
        bounds=dict(accounting_reader_attempts=4,local_ticks=8,remote_hold_ns=3000000000,
                    lifetime_rounds=8,yields_per_round=128,before_kill_yields=32,lifetime_ns=5000000000,
                    probe_preparation_returns=128),
        probe_role='Observed AP, pinned only for preparation; BSP timer wake work may still require the global queue lock. No task affinity or placement change.',
        stop='Finite named roles. Preserve every failed role; a diagnosed successor requires its own explicit plan.',
        ordinary_boots=39,ordinary_conditions=13,ordinary_commands=1014,native_families=17,
        scheduler_positive_roles=11,scheduler_negative_control_roles=43,
        native_provider='One Q35/KVM/SMP8 role with selected qualified TSC and the unchanged eleven commands.',
        comparison='OPTIONAL_NOT_MEASURED',physical='PENDING_PHYSICAL_CAPTURE')
    if __import__('runqueue_current').enabled():
        value.update(scope='Retained registry/accounting obligations on the CPU-owned queue candidate.',
            order='object -> identity ordered task states -> slot ordered queues -> class/lifecycle coordination -> registry; references precede state only after dropping registry.',
            probe_role='Observed AP with its actual owner queue held by a different CPU. Local accounting and identity lookup progress independently; BSP clockevent ownership is unchanged.')
    target=evidence/'scheduler-registry-accounting-plan.json'
    if target.exists(): E.require(read(target)==value,'REGISTRY_ACCOUNTING_PLAN_CHANGED')
    else: E.write(target,value)
    inherited().plan(evidence)
    return dict(status='PASS',**value)


def host(evidence):
    module=host_producer();directory=evidence/'registry-accounting-host-current'
    if not directory.exists(): module.run(directory)
    result=module.verify(directory)
    inherited().host(evidence)
    return result


def build(evidence):
    inherited().build(evidence)
    return G.verify(evidence) if (evidence/'registry-accounting-codegen.json').exists() else G.run(evidence)


def terminal_successor(evidence):
    path=evidence/'registry-terminal-input-successor.json'
    if not path.exists():return None
    value=read(path);original=value['original'];successor=value['successor']
    E.require(value['schema']==1 and value['boots']==1 and original in
              {r['name'] for r in roles() if r['kind']=='fault'} and
              successor==original+'-terminal-input','REGISTRY_TERMINAL_SUCCESSOR_PLAN')
    directory=evidence/'registry-accounting-boots'/original
    E.require(value['inputs']=={name:E.sha(directory/name) for name in
              ('qemu-serial.log','framed.jsonl','result.json')} and
              value['collector_sha256']==E.sha(E.ROOT/'scripts/concurrency_current.py') and
              value['build_input_sha256']==E.identity(E.manifest()),'REGISTRY_TERMINAL_SUCCESSOR_INPUTS')
    result=read(directory/'result.json');frame=read(directory/'framed.jsonl')
    E.require(result['status']=='FAIL' and result['candidate_id']==value['candidate_id'] and
              frame['schema']==26 and frame['classification']=='INPUT_OBSERVER_FAILURE' and
              frame['payload']=='taskdiag registry-order-fault' and
              frame['input_delivery_status']=='COMPLETE','REGISTRY_TERMINAL_PREDECESSOR')
    return value


def focal(evidence,collecting=True):
    E.require(read(evidence/'scheduler-registry-accounting-plan.json')['roles']==roles(),'REGISTRY_ACCOUNTING_ROLE_PLAN')
    rows=[];ids=set();successor=terminal_successor(evidence)
    for role in roles():
        capture=(successor['successor'] if successor and role['name']==successor['original'] else role['name'])
        directory=evidence/'registry-accounting-boots'/capture
        if collecting and not directory.exists():
            argv=['python3','-B','scripts/memory-qemu.py','--evidence',str(directory),
                '--candidate',str(evidence/'candidates/selftest'),'--machine','q35','--accel',role['accel'],
                '--smp',str(role['cpus']),'--serial-backend','file','--settle-serial']
            if role['kind']=='fault': argv+=['--fault-trace']
            for command in role['commands']: argv+=['--command',command]
            try: V.module('memory-observation-gate').run(evidence,'registry-'+capture,argv)
            except RuntimeError:
                E.require(role['kind']=='fault' and (directory/'result.json').exists(),'REGISTRY_ACCOUNTING_COLLECTOR_FAILURE')
        if role['kind']=='fault':
            proof=V.module('verify-memory-observation').verify_run(directory/'qemu-serial.log',
                        require_repeated=False,failure_experiment='registry-lock-order')
            identity={key:proof[key] for key in ('vm_id','boot_id','candidate_id')}
        else:
            proof=O.positive(directory,role);identity=proof['identity']
        key=identity['vm_id'],identity['boot_id']
        E.require(all(key[i] not in {old[i] for old in ids} for i in (0,1)),'REGISTRY_ACCOUNTING_BOOT_REUSE')
        ids.add(key);rows.append(dict(role=role,capture=capture,identity=identity,proof=proof))
    return dict(status='PASS',focal_boots=6,control_boots=2,fault_boots=2,
                commands=sum(len(r['commands']) for r in roles()),roles=rows,
                rejected_predecessors=[successor] if successor else [])


def regression(evidence):
    for name in ('enumeration','domains','fallback','regression'):getattr(inherited(),name)(evidence)
    return dict(status='PASS')


def production(evidence):
    inherited().production(evidence)
    return __import__('registry_accounting_readback').verify(evidence/'native-clock-boots/production')


def native_schema_controls(evidence):
    directory=evidence/__import__('tsc_statistics_successor').calibration_capture(evidence)[0]
    foundation=V.module('verify-memory-observation').FOUNDATION
    lines=(directory/'qemu-serial.log').read_text().splitlines()
    frame=next(r for r in [json.loads(line) for line in (directory/'framed.jsonl').read_text().splitlines()]
               if r['payload']=='concurrency cpu-batch')
    rows=V.module('verify-concurrency-baseline').records(foundation.transaction_segment(lines,frame))
    session=rows['SESSION'][0];E.require(session['schema']==5 and session['source']==4,'REGISTRY_NATIVE_SCHEMA_SEED')
    native=__import__('tsc_evidence');headers=rows['TSCREFERENCE'];points=rows['TSCPOINT']
    current=native.reference_population(headers,points,session,8)
    legacy=dict(session,schema=4)
    original=subprocess.check_output(['git','show',C.BASE+':scripts/tsc_evidence.py'],cwd=E.ROOT,text=True)
    node=next(n for n in ast.parse(original).body if isinstance(n,ast.FunctionDef) and n.name=='reference_population')
    body='\n'.join(original.splitlines()[node.lineno-1:node.end_lineno])+'\n'
    namespace=dict(native.__dict__);exec(compile(body,'accepted-native-reference-decoder','exec'),namespace)
    E.require(namespace['reference_population'](headers,points,legacy,8)==current==
              native.reference_population(headers,points,legacy,8),'REGISTRY_NATIVE_REFERENCE_COMPATIBILITY')
    rejected=[]
    def reject(name,operation):
        try:operation()
        except ValueError as error:
            E.require(str(error)=='TSC_OBSERVER_DOMAIN','REGISTRY_NATIVE_SCHEMA_CONTROL_BOUNDARY')
            rejected.append(dict(name=name,reason=str(error)))
        else:raise ValueError('REGISTRY_NATIVE_SCHEMA_CONTROL_ACCEPTED: '+name)
    reject('historical-decoder-new-schema',lambda:namespace['reference_population'](headers,points,session,8))
    for name,patch in [('unknown-schema',dict(schema=6)),('wrong-provider',dict(source=2)),('wrong-epoch',dict(epoch=2))]:
        reject(name,lambda patch=patch:native.reference_population(headers,points,dict(session,**patch),8))
    variable='SCHEDULER_REGISTRY_ACCOUNTING_CONTRACT';previous=os.environ.pop(variable,None)
    try:reject('unbound-new-schema',lambda:native.reference_population(headers,points,session,8))
    finally:
        if previous is not None:os.environ[variable]=previous
    return dict(status='PASS',seed_sha256=E.sha(directory/'qemu-serial.log'),positive_controls=3,
                negative_controls=rejected,reference_proof=current,
                authority='Synthetic decoder compatibility copies only; recorded session bytes and candidate identities are unchanged.',new_guest_boots=0)


def fixture_controls(evidence):
    role=roles()[0];directory=evidence/'registry-accounting-boots'/role['name']
    raw=(directory/'qemu-serial.log').read_text().splitlines()
    seed=[line for line in raw if '[SCHED_REGISTRY]' in line];positive=O.positive(directory,role)['proof']
    def change(kind,key,value):
        lines=copy.deepcopy(seed)
        index=next(i for i,line in enumerate(lines) if line.startswith('[SCHED_REGISTRY]['+kind+'] '))
        items=lines[index].split();position=next(i for i,s in enumerate(items) if s.startswith(key+'='))
        items[position]=key+'='+str(value);lines[index]=' '.join(items);return lines
    local=positive['raw']['LOCAL'][0]
    trials={
        'missing-lifetime':seed[:-2]+seed[-1:],
        'same-holder-cpu':change('LOCAL','holder_cpu',local['cpu']),
        'probe-clockevent-dependency':change('LOCAL','cpu',positive['clockevent_slot']),
        'missed-local-tick':change('LOCAL','accounted_after',local['accounted_before']),
        'quantum-charged-under-remote-lock':change('LOCAL','charged_after',local['charged_before']+1),
        'lookup-did-not-progress':change('LOCAL','identities',0),
        'reference-leak':change('LIFETIME','released',0),
        'reaped-while-referenced':change('LIFETIME','retained',0),
        'reference-accounting-corruption':change('LIFETIME','observed_references',0),
        'lost-migration-evidence':change('SUMMARY','migrations',0),
        'registry-generation-drift':change('SUMMARY','generation',0),
        'hidden-first-failure':change('SUMMARY','first_failure',1)}
    rejected=[]
    for name,lines in trials.items():
        try: O.reconcile(lines,role['cpus'],positive['clockevent_slot'])
        except ValueError as error: rejected.append(dict(name=name,reason=str(error)))
        else: raise ValueError('REGISTRY_ACCOUNTING_FIXTURE_ACCEPTED: '+name)
    ps=[line for line in raw if '[PS]' in line];ps_positive=O.ps_snapshot(ps,role['cpus'])
    ps_trials={'missing-row':ps[:-1],'duplicate-window':[ps[0]]+ps}
    for name,kind,key,value in (
        ('wrong-page','SNAPSHOT','page',2),('wrong-members','SNAPSHOT','total',0),
        ('missing-generation','SNAPSHOT','generation',0),('wrong-window','WINDOW','delta_ns',1),
        ('invalid-task-id','ROW','id',0)):
        altered=ps.copy();index=next(i for i,line in enumerate(altered) if line.startswith('[PS]['+kind+'] '))
        tokens=altered[index].split();position=next(i for i,t in enumerate(tokens) if t.startswith(key+'='))
        tokens[position]=key+'='+str(value);altered[index]=' '.join(tokens);ps_trials[name]=altered
    ps_rejected=[]
    for name,altered in ps_trials.items():
        try:O.ps_snapshot(altered,role['cpus'])
        except ValueError as error:ps_rejected.append(dict(name=name,reason=str(error)))
        else:raise ValueError('REGISTRY_PS_CONTROL_ACCEPTED: '+name)
    readback=__import__('registry_accounting_readback').controls(evidence/'native-clock-boots/production')
    return dict(status='PASS',seed_sha256=E.sha(directory/'qemu-serial.log'),positive=1,
                negative_controls=rejected,ps=dict(positive=ps_positive,negative_controls=ps_rejected),
                readback=readback,native_schema=native_schema_controls(evidence),new_guest_boots=0)


def focal_plan_controls(evidence, collect=False):
    value=V.module('test-focal-plan-continuity').run(E.ROOT/'scripts/focal_plan_continuity.py')
    path=evidence/'focal-plan-continuity-fixtures.json'
    if collect and not path.exists():E.write(path,value)
    E.require(read(path)==value,'FOCAL_PLAN_CONTINUITY_CONTROL_REPLAY')
    return value


def current_workload_consumer(evidence):
    """Bind current workloads to their own precollection consumer bytes."""
    import copy
    import hashlib
    import workload_consumer_revision as revision
    import wake_current
    E.require(wake_current.enabled(), 'CURRENT_WORKLOAD_CONSUMER_SCOPE')
    area=Path(evidence)/'harness-revisions/current-workload'
    checkpoint=read(area/'collection-checkpoint.json')
    E.require(set(checkpoint)=={'schema','head','tree','recorded_utc','build_input_sha256','files'} and
              checkpoint['head']==wake_current.selected_contract().BASE and
              checkpoint['tree']==wake_current.selected_contract().TREE and
              checkpoint['build_input_sha256']==E.identity(E.manifest()),
              'CURRENT_WORKLOAD_COLLECTION_IDENTITY')
    rows={r['path']:r for r in checkpoint['files']}
    E.require(len(rows)==len(checkpoint['files']), 'CURRENT_WORKLOAD_COLLECTION_DUPLICATE')
    before={name:(area/'source'/name).read_bytes() for name in revision.FUNCTIONS}
    after={name:(E.ROOT/'scripts'/name).read_bytes() for name in revision.FUNCTIONS}
    for name,data in before.items():
        row=rows['scripts/'+name]
        E.require(hashlib.sha256(data).hexdigest()==row['sha256'] and len(data)==row['size'] and
                  data==after[name], 'CURRENT_WORKLOAD_CONSUMER_CHANGED: '+name)
    native=V.module('concurrency-baseline');plan=native.plan(evidence)
    current=dict(schema=1,build_input_sha256=checkpoint['build_input_sha256'],
        workload_spec=plan['workload_spec'],workload_spec_sha256=plan['workload_spec_sha256'],
        consumers={name:hashlib.sha256(data).hexdigest() for name,data in after.items()})
    proof=revision.check(current,current,before,after)
    negatives=[]
    for name,mutate in (
        ('source-identity',lambda d:d.update(build_input_sha256='foreign')),
        ('commands',lambda d:d['workload_spec'].update(command_order=[])),
        ('flags',lambda d:d['workload_spec']['role_flags']['measurement'].update(LOCK_VALIDATOR=0)),
        ('unknown-field',lambda d:d.update(unknown=1))):
        changed=copy.deepcopy(current);mutate(changed)
        try:revision.check(current,changed,before,after)
        except ValueError as error:E.require(str(error)=='WORKLOAD_REVISION_PLAN_DRIFT','CURRENT_WORKLOAD_CONTROL_CAUSE')
        else:raise ValueError('CURRENT_WORKLOAD_PLAN_MUTATION_ACCEPTED: '+name)
        negatives.append(dict(name=name,reason='WORKLOAD_REVISION_PLAN_DRIFT'))
    altered=dict(after);altered['lock-validator.py']+=b'\nunauthorized_policy = 1\n'
    changed=copy.deepcopy(current)
    changed['consumers']['lock-validator.py']=hashlib.sha256(altered['lock-validator.py']).hexdigest()
    try:revision.check(current,changed,before,altered)
    except ValueError as error:
        E.require(str(error)=='WORKLOAD_REVISION_UNRELATED_SOURCE_CHANGE','CURRENT_WORKLOAD_SOURCE_CONTROL_CAUSE')
    else:raise ValueError('CURRENT_WORKLOAD_SOURCE_MUTATION_ACCEPTED')
    negatives.append(dict(name='unrelated-source',reason='WORKLOAD_REVISION_UNRELATED_SOURCE_CHANGE'))
    workload=V.module('lock-validator').statistics(evidence,False,True)
    E.require(workload['status']=='PASS' and workload['boots']==1,'CURRENT_WORKLOAD_SELECTED_TSC')
    return dict(status='PASS_CURRENT_COLLECTION_CONSUMERS',unchanged_sources=proof,
        collection_checkpoint_sha256=E.sha(area/'collection-checkpoint.json'),
        workload_spec_sha256=current['workload_spec_sha256'],negative_controls=negatives,
        selected_tsc_workload=workload,historical_revision='UNAVAILABLE_OUTSIDE_CURRENT_SCOPE',
        scope='The deleted historical receipt receives no replay or execution credit. Current frozen consumers and the actual selected-TSC workload are verified; all eight baseline workload roles remain independently mandatory.',
        new_guest_boots=0)


def workload_consumer_controls(evidence, collect=False):
    value=V.module('test-workload-consumer-revision').run()
    path=evidence/'workload-consumer-revision-fixtures.json'
    if collect and not path.exists():E.write(path,value)
    E.require(read(path)==value,'WORKLOAD_CONSUMER_CONTROL_REPLAY')
    if __import__('wake_current').enabled():
        return dict(status='PASS',controls=value,current_collection=current_workload_consumer(evidence),
                    new_guest_boots=0)
    if __import__('task_state_current').enabled():
        historical=__import__('task_state_history').verify(evidence)
        return dict(status='PASS',controls=value,historical_revision=historical,new_guest_boots=0)
    import tsc_statistics_successor as successor
    import workload_consumer_revision as revision
    commands=['lockdiag timing-on']
    for name in V.module('concurrency-baseline').workload_spec()['command_order']:
        commands+=['lockdiag stats',name,'lockdiag stats']
    commands+=['lockdiag timing-off']
    original=read(evidence/'native-statistics-calibration-successor.json')
    proof=revision.verify(evidence,original,successor.calibration_expected(evidence,commands))
    return dict(status='PASS',controls=value,revision=proof,new_guest_boots=0)


def fixtures(evidence):
    inherited().fixtures(evidence)
    focal_plan_controls(evidence,True)
    workload_consumer_controls(evidence,True)
    result=fixture_controls(evidence);target=evidence/'registry-accounting-fixtures.json'
    if target.exists():E.require(read(target)==result,'REGISTRY_ACCOUNTING_FIXTURE_DRIFT')
    else:E.write(target,result)
    return result


def report(evidence):
    obligations=[]
    def check(name,fn):
        try: proof=fn();status='PASS';reason=None
        except (ValueError,KeyError,OSError,AssertionError,RuntimeError) as error:
            proof=None;status='INCOMPLETE';reason=str(error)
        obligations.append(dict(obligation=name,status=status,reason=reason,proof=proof))
    check('registry-accounting-source',lambda:C.scope('registry-accounting-report'))
    check('registry-accounting-plan',lambda:plan(evidence))
    check('focal-plan-continuity',lambda:focal_plan_controls(evidence))
    check('native-workload-consumer-revision',lambda:workload_consumer_controls(evidence))
    check('registry-accounting-actual-c',lambda:host_producer().verify(evidence/'registry-accounting-host-current'))
    check('registry-accounting-compiled-callers',lambda:G.verify(evidence))
    check('registry-accounting-guest',lambda:focal(evidence,False))
    check('registry-accounting-production-bytes',lambda:__import__('registry_accounting_readback').verify(evidence/'native-clock-boots/production'))
    def controls():
        value=fixture_controls(evidence)
        E.require(read(evidence/'registry-accounting-fixtures.json')==value,'REGISTRY_ACCOUNTING_FIXTURE_REPLAY')
        return value
    check('registry-accounting-oracle-controls',controls)
    prior=inherited().report(evidence)
    complete=all(row['status']=='PASS' for row in obligations) and prior['status']=='READY_FOR_QEMU_REVIEW'
    return dict(schema=1,status='READY_FOR_QEMU_REVIEW' if complete else 'INCOMPLETE_FUNCTIONAL_VALIDATION',
        contract=C.NAME,branch=C.BRANCH,base=C.BASE,build_input_sha256=E.identity(E.manifest()),
        obligations=obligations,inherited=prior,maintainer_approved=6,total=13,
        whole_scheduler_split_complete=False,next_implementation_authorized=False,
        comparison='OPTIONAL_NOT_MEASURED',physical='PENDING_PHYSICAL_CAPTURE')


def verify(evidence):
    value=report(evidence)
    E.require(value['status']=='READY_FOR_QEMU_REVIEW','REGISTRY_ACCOUNTING_OBLIGATIONS_INCOMPLETE')
    return value


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode',choices=('plan','host','build','focal','regression','production','fixtures','verify','report','all'))
    parser.add_argument('--evidence',required=True,type=Path);parser.add_argument('--scratch-parent',type=Path)
    args=parser.parse_args()
    V.module('per-cpu-area').environment()
    if args.scratch_parent:__import__('validation_resources').configure_scratch(args.scratch_parent)
    evidence=args.evidence.resolve();evidence.relative_to(E.ROOT/'backups');evidence.mkdir(parents=True,exist_ok=True)
    if args.mode=='all':
        plan(evidence)
        for name in ('host','build','focal','regression','production','fixtures'):
            error=V.module('concurrency-baseline').attempt(evidence,'registry-accounting-'+name,
                    lambda name=name:globals()[name](evidence))
            if error:break
        value=report(evidence)
    else:value=globals()[args.mode](evidence)
    if args.mode in ('report','verify','all'):
        E.write(evidence/('registry-accounting-'+args.mode+'-'+__import__('validation_resources').stamp()+'.json'),value)
    print(json.dumps(dict(mode=args.mode,status=value.get('status','PASS'))))


if __name__=='__main__':main()
