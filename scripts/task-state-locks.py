#!/usr/bin/env python3
"""Task-state serialization composed with the existing native validation gates."""
import argparse
import json
import os
from pathlib import Path
os.environ.update(TASK_STATE_CONTRACT='task-state-serialization',
    SCHEDULER_REGISTRY_ACCOUNTING_CONTRACT='task-registry-accounting',
    CPU_TOPOLOGY_CONTRACT='descriptive-cpu-topology',TSC_CLOCKSOURCE_CONTRACT='native-tsc-timekeeping',
    LOCK_VALIDATOR_CONTRACT='lock-validation',PER_CPU_PREEMPTION_CONTRACT='per-cpu-preemption',
    HOBBYOS_VALIDATION_CONTRACT='guarded-kernel-stacks')
import memory_evidence as E
import per_cpu_evidence as V
import task_state_current as C
import task_state_evidence as O
import task_state_codegen as G

COMMANDS=['cpulocal migration','cpulocal check','lockdiag check','taskdiag task-state',
          'cpu topology','ps','clockdiag check','lockdiag stats']


def inherited():return V.module('scheduler-registry-accounting')
def read(path):return json.loads(Path(path).read_text())


def host_producer():
    if __import__('runqueue_current').enabled():
        return V.module('per-cpu-runqueue-retained-host').producer()
    return V.module('task-state-locks-host')


def roles():
    return [dict(name=f'{accel}-smp{cpus}-{repeat}',accel=accel,cpus=cpus,repeat=repeat,
                 kind='focal',commands=COMMANDS)
            for accel,cpus in (('kvm',8),('tcg',4)) for repeat in range(1,4)]+[
        dict(name='kvm-smp8-'+kind,accel='kvm',cpus=8,repeat=1,kind='fault',fault=kind,
             commands=['taskdiag task-state-fault '+kind]) for kind in O.FAULTS]


def plan(evidence):
    C.scope('task-state-plan');C.source_guard()
    value=dict(schema=1,contract=C.NAME,base=C.BASE,tree=C.TREE,branch=C.BRANCH,
        build_inputs=E.manifest(),build_input_sha256=E.identity(E.manifest()),roles=roles(),
        maintainer_approved=6,total=13,scope='Task state only; global class queues and CPU-local accounting remain in place.',
        blocking_order='object -> immutable-identity ordered task states -> global scheduler -> registry',
        selection=dict(acquisitions=3,strict_rank_promotions=2,irq_pair_attempts=1,
            failed_irq='No queue, state, tick debt or pending request consumed.'),
        transfer=dict(task_locks=2,queue_locks=1,registry_locks=0,
            identity='Exact task/lifecycle, lock generation, CPU/APIC and sequence set; physical finish consumes once.'),
        bounds=dict(local_ticks=8,remote_hold_ns=3000000000,lifetime_rounds=8,
                    yields_per_round=128,before_kill_yields=32,lifetime_ns=5000000000,
                    probe_preparation_returns=128,accounting_reader_attempts=4,
                    duplicate_finish_drain_ns=1000000000),
        storage=dict(scratch_floor_bytes=4*1024**3,working_floor_bytes=512*1024**2,
                     durable_receipt_floor_bytes=64*1024**2),
        stop='Each named role once. Preserve any failure; diagnose and declare a finite successor before collecting again.',
        ordinary_boots=39,ordinary_conditions=13,ordinary_commands=1014,native_families=17,
        scheduler_positive_roles=11,scheduler_negative_control_roles=43,
        native_provider='Q35/KVM/SMP8 with selected qualified TSC and the unchanged eleven commands.',
        comparison='OPTIONAL_NOT_MEASURED',physical='PENDING_PHYSICAL_CAPTURE')
    if __import__('runqueue_current').enabled():
        value.update(scope='Retained task-state obligations on the CPU-owned queue candidate.',
            blocking_order='object -> identity ordered task states -> slot ordered queues -> class/lifecycle coordination -> registry',
            selection=dict(acquisitions='3 * online CPUs + 1 queue probes',
                class_passes=2,interactive_revalidation_passes=1,irq_pair_attempts=1,
                failed_irq='No membership, uncharged debt or pending request consumed.'))
    target=evidence/'task-state-plan.json'
    if target.exists():E.require(read(target)==value,'TASK_STATE_PLAN_CHANGED')
    else:E.write(target,value)
    inherited().plan(evidence)
    return dict(status='PASS',**value)


def host(evidence):
    module=host_producer();directory=evidence/'task-state-host-current'
    if not directory.exists():module.run(directory)
    result=module.verify(directory)
    recorder=V.module('concurrency-recorder-host');capacity=evidence/'concurrency-recorder-host-current'
    if not capacity.exists():recorder.run(capacity)
    recorder.verify(capacity)
    inherited().host(evidence)
    return result


def build(evidence):
    inherited().build(evidence)
    return G.verify(evidence) if (evidence/'task-state-codegen.json').exists() else G.run(evidence)


def focal(evidence,collecting=True,selected=None):
    E.require(read(evidence/'task-state-plan.json')['roles']==roles(),'TASK_STATE_ROLE_PLAN')
    E.require(selected is None or selected in {r['name'] for r in roles()},'TASK_STATE_UNKNOWN_ROLE')
    rows=[];identities=set()
    for role in roles():
        if selected and role['name']!=selected:continue
        directory=evidence/'task-state-boots'/role['name']
        if collecting and not directory.exists():
            argv=['python3','-B','scripts/memory-qemu.py','--evidence',str(directory),
                '--candidate',str(evidence/'candidates/selftest'),'--machine','q35','--accel',role['accel'],
                '--smp',str(role['cpus']),'--serial-backend','file','--settle-serial']
            if role['kind']=='fault':argv+=['--fault-trace']
            for command in role['commands']:argv+=['--command',command]
            try:V.module('memory-observation-gate').run(evidence,'task-state-'+role['name'],argv)
            except RuntimeError:
                E.require(role['kind']=='fault' and (directory/'result.json').exists(),'TASK_STATE_COLLECTOR_FAILURE')
        if role['kind']=='fault':
            proof=V.module('verify-memory-observation').verify_run(directory/'qemu-serial.log',
                  require_repeated=False,failure_experiment='task-state-'+role['fault'])
            identity={key:proof[key] for key in ('vm_id','boot_id','candidate_id')}
        else:proof=O.positive(directory,role);identity=proof['identity']
        key=identity['vm_id'],identity['boot_id']
        E.require(all(key[i] not in {old[i] for old in identities} for i in (0,1)),'TASK_STATE_BOOT_REUSE')
        identities.add(key);rows.append(dict(role=role,proof=proof,identity=identity))
    return dict(status='PASS_SELECTED_ROLE' if selected else 'PASS',boots=len(rows),roles=rows,
                ordinary_boot_credit=0)


def regression(evidence):
    inherited().focal(evidence)
    return inherited().regression(evidence)


def production(evidence):return inherited().production(evidence)


def fixture_controls(evidence):
    role=roles()[0];directory=evidence/'task-state-boots'/role['name']
    raw=(directory/'qemu-serial.log').read_text().splitlines()
    seed=[line for line in raw if line.startswith(('[TASK_STATE]','[SCHED_REGISTRY][LIFETIME]'))]
    proof=O.positive(directory,role)['proof'];owner=proof['lifetime_and_local']['clockevent_slot']
    def change(kind,key,value):
        lines=seed.copy();index=next(i for i,line in enumerate(lines) if '['+kind+'] ' in line)
        words=lines[index].split();position=next(i for i,t in enumerate(words) if t.startswith(key+'='))
        words[position]=key+'='+str(value);lines[index]=' '.join(words);return lines
    local=proof['lifetime_and_local']['raw']['LOCAL'][0];locks=proof['locks']
    trials={
        'sleeping-contender':change('CONTENTION','ready',0),
        'missing-ticket-waiter':change('CONTENTION','observed_waiter',0),
        'serial-contender':change('CONTENTION','contender_cpu',local['holder_cpu']),
        'stale-contention-task':change('CONTENTION','life',local['life']+1),
        'unfinished-contender':change('CONTENTION','released',0),
        'no-state-try-failure':change('LOCAL','misses_after',local['misses_before']),
        'accounting-blocked':change('LOCAL','accounted_after',local['accounted_before']),
        'premature-debt-charge':change('LOCAL','charged_after',local['charged_before']+1),
        'registry-blocked':change('LOCAL','identities',0),
        'external-reference-ignored':change('LIFETIME','retained',0),
        'reference-leak':change('SUMMARY','inflight',proof['lifetime_and_local']['raw']['SUMMARY'][0]['inflight']+1),
        'no-migrations':change('SUMMARY','migrations',0),
        'unbalanced-acquisition':change('LOCKS','acquired',locks['acquired']+1),
        'unbalanced-release':change('LOCKS','released',locks['released']+1),
        'no-contention':change('LOCKS','contended',0),
        'missing-record':seed[:-1],
        'duplicate-record':seed+seed[-1:]}
    rejected=[]
    for name,lines in trials.items():
        try:O.reconcile(lines,role['cpus'],owner)
        except ValueError as error:rejected.append(dict(name=name,reason=str(error)))
        else:raise ValueError('TASK_STATE_CONTROL_ACCEPTED: '+name)
    return dict(status='PASS',positive=proof,negative_controls=rejected,seed_sha256=E.sha(directory/'qemu-serial.log'),new_guest_boots=0)


def fixtures(evidence):
    inherited().fixtures(evidence)
    harness_controls(evidence)
    result=fixture_controls(evidence);path=evidence/'task-state-fixtures.json'
    if path.exists():E.require(read(path)==result,'TASK_STATE_FIXTURE_DRIFT')
    else:E.write(path,result)
    return result


def harness_controls(evidence):
    ast_format=V.module('test-workload-ast-format')
    cases={
        'consumer-boundaries':V.module('task-state-consumer-fixtures').run(),
        'readback':V.module('task-state-readback-fixtures').run(),
        'panic-boundary':V.module('test-boot-panic-boundary').run(),
        'ast-format':ast_format.run(evidence)}
    paths=('scripts/task-state-readback-fixtures.py','scripts/task_state_readback.py',
           'scripts/task-state-layout.c','scripts/test-boot-panic-boundary.py',
           'scripts/foundation-qemu.py','scripts/test-workload-ast-format.py',
           'scripts/workload_consumer_revision.py','scripts/task-state-consumer-fixtures.py',
           'scripts/task_state_evidence.py','scripts/memory-observation-gate.py',
           'scripts/task_state_history.py','scripts/verify-concurrency-baseline.py')
    result=dict(schema=1,status='PASS',cases=cases,sources={p:E.sha(E.ROOT/p) for p in paths},guest_boots=0)
    path=evidence/'task-state-harness-controls.json'
    if not path.exists():E.write(path,result)
    provenance=ast_format.compare_harness_receipts(read(path),result)
    return dict(schema=2,status='PASS',receipt_sha256=E.sha(path),
                recomputed=result,provenance=provenance)


def report(evidence):
    obligations=[]
    def check(name,fn):
        try:proof=fn();status='PASS';reason=None
        except (ValueError,KeyError,OSError,AssertionError,RuntimeError) as error:
            proof=None;status='INCOMPLETE';reason=str(error)
        obligations.append(dict(obligation=name,status=status,reason=reason,proof=proof))
    check('task-state-source',lambda:C.scope('task-state-report'))
    check('task-state-plan',lambda:plan(evidence))
    check('task-state-actual-c',lambda:host_producer().verify(evidence/'task-state-host-current'))
    check('concurrency-recorder-capacity',lambda:V.module('concurrency-recorder-host').verify(evidence/'concurrency-recorder-host-current'))
    check('task-state-compiled-callers',lambda:G.verify(evidence))
    check('task-state-guest',lambda:focal(evidence,False))
    def controls():
        value=fixture_controls(evidence)
        E.require(read(evidence/'task-state-fixtures.json')==value,'TASK_STATE_FIXTURE_REPLAY');return value
    check('task-state-oracle-controls',controls)
    def harness():
        E.require((evidence/'task-state-harness-controls.json').is_file(),'TASK_STATE_HARNESS_CONTROLS_MISSING')
        return harness_controls(evidence)
    check('task-state-harness-controls',harness)
    check('task-state-production-readback',lambda:__import__('task_state_readback').verify(evidence/'native-clock-boots/production'))
    prior=inherited().report(evidence)
    complete=all(row['status']=='PASS' for row in obligations) and prior['status']=='READY_FOR_QEMU_REVIEW'
    return dict(schema=1,status='READY_FOR_QEMU_REVIEW' if complete else 'INCOMPLETE_FUNCTIONAL_VALIDATION',
        contract=C.NAME,branch=C.BRANCH,base=C.BASE,build_input_sha256=E.identity(E.manifest()),
        obligations=obligations,inherited=prior,maintainer_approved=6,total=13,
        whole_scheduler_split_complete=False,next_implementation_authorized=False,
        comparison='OPTIONAL_NOT_MEASURED',physical='PENDING_PHYSICAL_CAPTURE')


def verify(evidence):
    value=report(evidence);E.require(value['status']=='READY_FOR_QEMU_REVIEW','TASK_STATE_OBLIGATIONS_INCOMPLETE');return value


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode',choices=('plan','host','build','focal','regression','production','fixtures','verify','report','all'))
    parser.add_argument('--evidence',required=True,type=Path);parser.add_argument('--scratch-parent',type=Path)
    parser.add_argument('--role',choices=[r['name'] for r in roles()])
    args=parser.parse_args();E.require(not args.role or args.mode=='focal','TASK_STATE_ROLE_MODE')
    V.module('per-cpu-area').environment()
    if args.scratch_parent:__import__('validation_resources').configure_scratch(args.scratch_parent)
    evidence=args.evidence.resolve();evidence.relative_to(E.ROOT/'backups');evidence.mkdir(parents=True,exist_ok=True)
    if args.mode=='all':
        plan(evidence)
        for name in ('host','build','focal','regression','production','fixtures'):
            error=V.module('concurrency-baseline').attempt(evidence,'task-state-'+name,lambda name=name:globals()[name](evidence))
            if error:break
        value=report(evidence)
    elif args.mode=='focal':value=focal(evidence,selected=args.role)
    else:value=globals()[args.mode](evidence)
    if args.mode in ('report','verify','all'):
        E.write(evidence/('task-state-'+args.mode+'-'+__import__('validation_resources').stamp()+'.json'),value)
    print(json.dumps(dict(mode=args.mode,status=value.get('status','PASS'))))


if __name__=='__main__':main()
