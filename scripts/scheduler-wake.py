#!/usr/bin/env python3
"""Wake publication gate composed over the existing native collectors."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess

os.environ['SCHEDULER_WAKE_CONTRACT']='scheduler-wake-publication'
import memory_evidence as E
import per_cpu_evidence as V
import wake_current as C


def inherited():
    return V.module('per-cpu-runqueue')

def notification_scope():
    return ('RESCHEDULE_IPI_SUCCESSOR' if __import__('reschedule_current').enabled()
            else 'NOT_IMPLEMENTED_TICK_PROGRESS_REQUIRED')


def read(path):
    return json.loads(Path(path).read_text())


def roles():
    return [dict(name=f'{accel}-smp{cpus}-{repeat}',accel=accel,cpus=cpus,
                 repeat=repeat,commands=['taskdiag wake',*inherited().COMMANDS])
            for accel,cpus in (('kvm',8),('tcg',4)) for repeat in range(1,4)]


def plan(evidence):
    inherited()
    C.scope('wake-plan');C.source_guard()
    value=dict(schema=1,contract=C.NAME,base=C.BASE,tree=C.TREE,branch=C.BRANCH,
        build_input_sha256=E.identity(E.manifest()),roles=roles(),
        destination='Online last execution slot; a current INTERACTIVE there selects the valid waker. Never dispatched or invalid last slot selects the valid waker. No runtime identity is refused before consumption.',
        linearization='One winner under referenced T, one local Q and short S. READY publication is the sole selection authority.',
        deferred='Pointer-free departure intent; the winner pins before admission. Physical finish releases the exact local Q/two T before local publication or remote delivery.',
        counters='Admitted winner attempts only. Queue migration counters count READY transfers, not blocked-domain changes. Completion references and pending INTERACTIVE authority balance at publication.',
        boundaries=dict(maximum_wake_queues=1,snapshot_attempts=4,
            selection_probes='3 * online CPUs + 1',fixture_attempts=10000000,
            fixture_deadline_ns=3000000000,fixture_cleanup_ns=5000000000),
        inherited=dict(ordinary_boots=39,conditions=13,commands=1014,native_families=17,
                       scheduler_positive_roles=11,scheduler_negative_control_roles=43),
        stop='One collection per role; failure is preserved and requires diagnosis before an explicitly bounded successor.',
        deleted_archive='Outside current replay scope by maintainer instruction on 2026-11-01; no historical raw or tool availability is asserted.',
        notification=notification_scope(),comparison='OPTIONAL_NOT_MEASURED',
        maintainer_approved=6,total=13,physical='NOT_AUTHORIZED')
    if __import__('global_class_current').enabled():
        value['destination']='INTERACTIVE prefers uncovered last, waker, then another usable online slot. A stale arrival is consumed at the admitted destination before coordinated selection. NORMAL is unchanged.'
    path=evidence/'scheduler-wake-plan.json'
    if path.exists():E.require(read(path)==value,'WAKE_PLAN_CHANGED')
    else:E.write(path,value)
    inherited().plan(evidence)
    return value


def host(evidence):
    native=V.module('scheduler-wake-host').producer()
    directory=evidence/'scheduler-wake-host-current'
    if not directory.exists():native.run(directory)
    proof=native.verify(directory)
    consumers=V.module('scheduler-wake-producers-host').producer()
    directory=evidence/'scheduler-wake-producers-current'
    if not directory.exists():consumers.run(directory)
    consumers.verify(directory)
    lifetime=V.module('scheduler-wake-lifetime-host').producer()
    directory=evidence/'scheduler-wake-lifetime-current'
    if not directory.exists():lifetime.run(directory)
    lifetime.verify(directory)
    entry=V.module('scheduler-entry-host').producer()
    directory=evidence/'scheduler-entry-host-current'
    if not directory.exists():entry.run(directory)
    entry.verify(directory)
    completion=V.module('scheduler-async-host').producer()
    directory=evidence/'async-completion-host-current'
    if not directory.exists():completion.run(directory)
    completion.verify(directory)
    inherited().host(evidence)
    return proof


def build(evidence):
    inherited().build(evidence)
    return compiled(evidence)


def compiled(evidence):
    import tlb_current as T
    functions=T.functions((E.ROOT/'kernel/src/core/scheduler.c').read_text())
    enter=functions['scheduler_wake_enter']
    finish=functions['scheduler_finish_switch']
    E.require(enter.index('task_state_enter(')<enter.index('scheduler_runqueue_enter(')<
              enter.index('scheduler_observe_before_write(')<enter.index('scheduler_coordination_lock('),
              'WAKE_TRANSACTION_ORDER')
    E.require(enter.count('scheduler_runqueue_enter(')==1 and
              'uint32_t local=scheduler_wake_runtime_slot();' in enter and
              '&g_scheduler_cpus[local].runqueue,false,&transaction.queue' in enter and
              'scheduler_runqueue_pair_enter' not in enter, 'WAKE_ONLY_LOCAL_QUEUE')
    winner=functions['scheduler_wake_task_locked']
    E.require(winner.index('scheduler_runqueue_wake_preflight(')<winner.index('remote_wake_reserve(')<
              winner.index('task_registry_get(')<winner.index('t->wake_reason = reason')<
              winner.index('queue_detach_locked(')<winner.index('scheduler_wake_stage_remote('),
              'WAKE_ADMISSION_BEFORE_WITHDRAWAL')
    E.require(finish.index('prev->on_cpu = 0')<finish.index('wake_completion=(task_registry_reference_t)')<
              finish.index('TASK_WAKE_INTENT_COMPLETION')<finish.rindex('scheduler_runqueue_leave(')<
              finish.rindex('task_state_pair_leave(')<finish.index('scheduler_wake_complete('),
              'WAKE_COMPLETION_AFTER_PHYSICAL_RELEASE')
    rows=[]
    for role in ('selftest','production','lock-observed-workloads'):
        directory=evidence/'candidates'/role
        candidate=read(directory/'candidate.json');receipt=read(directory/'build-receipt.json')
        identity=E.verify_candidate(candidate,receipt)
        E.require(E.sha(directory/'kernel.elf')==candidate['artifacts']['kernel.elf']['sha256'],
                  'WAKE_COMPILED_CANDIDATE')
        symbols=subprocess.check_output(['nm','-a',str(directory/'kernel.elf')],text=True)
        names={line.split()[-1] for line in symbols.splitlines() if line.split()}
        required={'scheduler_runqueue_wake','scheduler_wake_task_by_identity','scheduler_wake_stats_snapshot'}
        labs={'scheduler_wake_test_arm','scheduler_wake_test_phase','scheduler_wake_test_error','scheduler_wake_test_release',
              'scheduler_wake_test_disarm','scheduler_wake_test_run'}
        E.require(required<=names,'WAKE_COMPILED_MECHANISM')
        E.require(not names&labs if role=='production' else labs<=names,'WAKE_LABORATORY_ROLE')
        E.require(not any('stale_entry' in name or 'scheduler_test_stale_slot' in name for name in names),
                  'WAKE_NEGATIVE_FIXTURE_IN_ORDINARY_ROLE')
        rows.append(dict(role=role,candidate_id=identity,required=sorted(required),
                         laboratory=sorted(names&labs)))
    return dict(schema=1,status='PASS',roles=rows,snapshot_schema=5,compiled_layout_schema=6)


FIELDS='schema task life wait sequence source destination waker winner duplicate departure_on_cpu completion_on_cpu completion_stage resumed_slot consumed terminal observer_ready boundary_error error status'.split()


def wake_record(lines):
    found=[line for line in lines if line.startswith('[WAKE][RESULT]')]
    E.require(len(found)==1,'WAKE_RESULT_POPULATION')
    pairs=[part.split('=',1) for part in found[0].split()[1:]]
    E.require(all(len(pair)==2 for pair in pairs) and [p[0] for p in pairs]==FIELDS,'WAKE_RESULT_SCHEMA')
    row={}
    for key,value in pairs:
        if key=='status':row[key]=value
        else:
            E.require(re.fullmatch('0|[1-9][0-9]*',value) and int(value)<1<<64,'WAKE_RESULT_NUMBER')
            row[key]=int(value)
    return row


def decode(lines,cpus):
    row=wake_record(lines)
    E.require(row['status']=='PASS' and row['schema']==2 and min(row[k] for k in
        ('task','life','wait','sequence'))>0,'WAKE_RESULT_IDENTITY')
    E.require(all(row[k]<cpus for k in ('source','destination','waker','resumed_slot')) and
              row['source']!=row['destination']==row['waker'],'WAKE_RESULT_DESTINATION')
    E.require([row[k] for k in ('winner','duplicate','departure_on_cpu','completion_on_cpu',
        'completion_stage','consumed','terminal','observer_ready','boundary_error','error')]==[1,0,1,0,2,1,1,1,0,0],
        'WAKE_RESULT_COMPLETION')
    return row


def placement_rejection(directory, role):
    """Keep a failed waker-placement assertion distinct from successful wake records."""
    result = read(directory/'result.json')
    launch = read(directory/'launch.json')
    boot = read(directory/'boot-receipt.json')
    candidate = E.verify_candidate(read(directory/'candidate.json'), read(directory/'build-receipt.json'))
    E.require(role['name']=='tcg-smp4-3' and result['profile']=='q35-tcg-smp4' and
              result['status']=='FAIL' and result['cleanup'] and result['error']=='command-1: exit 1' and
              result['candidate_id']==candidate and
              all(result[k] and result[k]==launch[k]==boot[k] for k in ('candidate_id','boot_id','vm_id','launch_id')),
              'WAKE_REJECTION_IDENTITY')
    frames = [json.loads(line) for line in (directory/'framed.jsonl').read_text().splitlines()]
    E.require(len(frames)==1 and frames[0]['payload']==role['commands'][0]=='taskdiag wake' and
              frames[0]['sequence']==1 and frames[0]['deadline_seconds']==180 and
              frames[0]['classification']=='HANDLER_STATUS_REJECTED' and frames[0]['handler_status']==1,
              'WAKE_REJECTION_HANDLER')
    lines, ends, offset = [], [], 0
    for line in (directory/'qemu-serial.log').read_bytes().splitlines(keepends=True):
        offset += len(line)
        lines.append(line.rstrip(b'\r\n').decode('ascii'))
        ends.append(offset)
    foundation = V.module('verify-memory-observation').FOUNDATION
    profile = dict(name=result['profile'], smp='4', vm_id=result['vm_id'], input_profile='framed',
                   command_input_observation='qmp-stable-physical-atomic-stroke-confirmed-bounded-stopped-detach-observer-gdb')
    errors = foundation.validate_transaction(frames[0],lines,ends,profile,result['candidate_elf'],directory)
    E.require(not foundation.boot_errors(profile,lines) and
              errors==['command collector classification is not PASS'], 'WAKE_REJECTION_TRANSPORT')
    row = wake_record(foundation.transaction_segment(lines,frames[0]))
    E.require(row['schema']==2 and row['status']=='FAIL' and
              min(row[k] for k in ('task','life','wait','sequence'))>0 and
              all(row[k]<4 for k in ('source','destination','waker','resumed_slot')) and
              len({row['source'],row['waker'],row['destination']})==3 and
              [row[k] for k in ('winner','duplicate','departure_on_cpu','completion_on_cpu',
                'completion_stage','consumed','terminal','observer_ready','boundary_error','error')]==
              [1,0,1,0,2,1,1,1,0,7], 'WAKE_REJECTION_PLACEMENT')
    return dict(status='REJECTED_WAKER_PLACEMENT',record=row,coverage_at_decision='UNOBSERVED')


def placement_plan(evidence, declare=False):
    path = evidence/'scheduler-wake-placement.json'
    if not declare and not path.exists():
        return None
    import runqueue_evidence
    E.require(__import__('task_lifecycle_current').enabled(), 'WAKE_PLACEMENT_CONTRACT')
    old = evidence/'scheduler-wake-boots'
    original = roles()
    E.require({p.name for p in old.iterdir()}=={r['name'] for r in original}, 'WAKE_ORIGINAL_SET')
    prior = []
    for role in original:
        directory = old/role['name']
        result = read(directory/'result.json')
        if role == original[-1]:
            observation = placement_rejection(directory, role)
        else:
            checked = runqueue_evidence.positive(directory,role)
            E.require(checked['status']=='PASS', 'WAKE_ORIGINAL_PREFIX')
            observation = dict(status='SUPERSEDED_VALID_PREFIX')
        prior.append(dict(role=role['name'],credit=0,observation=observation,
                          identity={k:result[k] for k in ('candidate_id','boot_id','vm_id','launch_id')},
                          inputs={k:E.sha(directory/k) for k in ('result.json','launch.json','boot-receipt.json',
                                                                 'framed.jsonl','qemu-serial.log')}))
    E.require(all(len({p['identity'][k] for p in prior})==6 for k in ('boot_id','vm_id','launch_id')),
              'WAKE_ORIGINAL_COLLISION')
    plan = dict(schema=1, original=E.sha(evidence/'scheduler-wake-plan.json'), history=prior,
                roles=[dict(r,commands=['taskdiag class-rule',*r['commands']]) for r in original],
                directory='scheduler-wake-prepared',new_boots=6,automatic_retries=0,
                scope='Show three-slot class admission before each unchanged waker placement test. '
                      'The earlier command cannot establish simultaneous occupancy at a later wake.')
    if declare:
        E.require(not path.exists() and not (evidence/plan['directory']).exists(), 'WAKE_PLACEMENT_STARTED')
        E.write(path,plan)
    E.require(read(path)==plan,'WAKE_PLACEMENT_PLAN')
    return plan


def focal(evidence,collecting=True,selected=None):
    E.require(read(evidence/'scheduler-wake-plan.json')['roles']==roles(),'WAKE_ROLE_PLAN')
    E.require(selected is None or selected in {r['name'] for r in roles()},'WAKE_UNKNOWN_ROLE')
    directory=evidence/'candidates/selftest'
    candidate=E.verify_candidate(read(directory/'candidate.json'),read(directory/'build-receipt.json'))
    preparation=placement_plan(evidence)
    folder=preparation['directory'] if preparation else 'scheduler-wake-boots'
    rows=[];identities=set()
    if preparation:
        E.require(selected is None,'WAKE_FULL_PLACEMENT_SERIES')
        for old in preparation['history']:
            prior=old['identity']
            E.require(prior['candidate_id']==candidate,'WAKE_PLACEMENT_CANDIDATE')
            identities.add((prior['vm_id'],prior['boot_id'],prior['launch_id']))
    for role in (preparation['roles'] if preparation else roles()):
        if selected and selected!=role['name']:continue
        capture=evidence/folder/role['name']
        if collecting and not capture.exists():
            argv=['python3','-B','scripts/memory-qemu.py','--evidence',str(capture),
                  '--candidate',str(directory),'--machine','q35','--accel',role['accel'],
                  '--smp',str(role['cpus']),'--serial-backend','file','--settle-serial']
            for command in role['commands']:argv+=['--command',command]
            prefix='wake-prepared-' if preparation else 'wake-'
            V.module('memory-observation-gate').run(evidence,prefix+role['name'],argv)
        proof=__import__('runqueue_evidence').positive(capture,role)
        identity=proof['identity'];key=(identity['vm_id'],identity['boot_id'],read(capture/'result.json')['launch_id'])
        E.require(identity['candidate_id']==candidate and
                  all(key[i] and key[i] not in {old[i] for old in identities} for i in (0,1,2)),
                  'WAKE_FRESH_CANDIDATE_BOOT')
        identities.add(key)
        frames=[json.loads(line) for line in (capture/'framed.jsonl').read_text().splitlines()]
        frame=next(row for row in frames if row['payload']=='taskdiag wake')
        foundation=V.module('verify-memory-observation').FOUNDATION
        segment=foundation.transaction_segment((capture/'qemu-serial.log').read_text().splitlines(),frame)
        wake=decode(segment,role['cpus'])
        if preparation:
            service=proof['class_service']
            E.require(frame['sequence']==2 and wake['task'] not in
                      {service['observation']['task'],*(cpu['task'] for cpu in service['census'])},
                      'WAKE_DISTINCT_SUBJECT')
        rows.append(dict(role=role,proof=proof,wake=wake))
    extra={}
    if preparation:
        E.require(len(rows)==6 and len(identities)==12 and
                  {p.name for p in (evidence/folder).iterdir()}=={r['name'] for r in roles()},
                  'WAKE_PREPARED_POPULATION')
        extra=dict(directory=folder,actual_boots=12,original_series_credit=0,history=preparation['history'])
    return dict(schema=1,status='PASS',boots=len(rows),commands=sum(len(r['role']['commands']) for r in rows),
                ordinary_boot_credit=0,**extra,notification=('RESCHEDULE_IPI_SUCCESSOR' if
                    __import__('reschedule_current').enabled() else 'TICK_ONLY'),rows=rows)


def regression(evidence):
    inherited().focal(evidence)
    return inherited().regression(evidence)


def production(evidence):
    return inherited().production(evidence)


def controls():
    row=dict(zip(FIELDS,[2,17,29,3,4,2,1,1,1,0,1,0,2,1,1,1,1,0,0,'PASS']))
    def line(value):return '[WAKE][RESULT] '+' '.join(k+'='+str(v) for k,v in value.items())
    decode([line(row)],4)
    negatives=[]
    for field,value in [('schema',1),('life',0),('wait',0),('sequence',0),('source',4),
        ('destination',2),('waker',3),('winner',0),('duplicate',1),('departure_on_cpu',0),
        ('completion_on_cpu',1),('completion_stage',1),('consumed',0),('terminal',0),
        ('observer_ready',0),('boundary_error',1),('error',1),('status','FAIL'),('invented',1)]:
        changed=dict(row);changed[field]=value
        try:decode([line(changed)],4)
        except ValueError as error:negatives.append(dict(field=field,reason=str(error)))
        else:raise ValueError('WAKE_NEGATIVE_ACCEPTED: '+field)
    return dict(schema=1,status='PASS',positive=1,negative=negatives,
                report_comparison=V.module('test-review-report').run(),
                yield_completion=V.module('per-cpu-fixtures').async_yield_controls(None),
                transport_source_modes=V.module('review-transport-fixtures').compiler_source_modes(),
                entry_preparation=__import__('scheduler_entry_evidence').controls(),guest_boots=0)


def fixtures(evidence):
    value=controls();path=evidence/'scheduler-wake-controls.json'
    if path.exists():E.require(read(path)==value,'WAKE_CONTROLS_DRIFT')
    else:E.write(path,value)
    inherited().fixtures(evidence)
    return value


def report(evidence):
    inherited()
    obligations=[]
    def check(name,operation):
        try:proof=operation();status='PASS';reason=None
        except (ValueError,KeyError,OSError,AssertionError,RuntimeError,subprocess.SubprocessError) as error:
            proof=None;status='INCOMPLETE';reason=str(error)
        obligations.append(dict(obligation=name,status=status,reason=reason,proof=proof))
    check('wake-source',lambda:C.scope('wake-report'))
    check('wake-plan',lambda:plan(evidence))
    check('wake-actual-c',lambda:V.module('scheduler-wake-host').producer().verify(evidence/'scheduler-wake-host-current'))
    check('wake-producer-results',lambda:V.module('scheduler-wake-producers-host').producer().verify(evidence/'scheduler-wake-producers-current'))
    check('wake-stale-intent-and-lifetime',lambda:V.module('scheduler-wake-lifetime-host').producer().verify(evidence/'scheduler-wake-lifetime-current'))
    check('scheduler-entry-causal-preparation',lambda:V.module('scheduler-entry-host').producer().verify(evidence/'scheduler-entry-host-current'))
    check('scheduler-async-completion-authority',lambda:V.module('scheduler-async-host').producer().verify(evidence/'async-completion-host-current'))
    check('wake-compiled-production',lambda:compiled(evidence))
    check('wake-six-focal-boots',lambda:focal(evidence,False))
    def checked():
        value=controls();E.require(read(evidence/'scheduler-wake-controls.json')==value,'WAKE_CONTROLS_REPLAY');return value
    check('wake-oracle-controls',checked)
    prior=inherited().report(evidence)
    complete=all(row['status']=='PASS' for row in obligations) and prior['status']=='READY_FOR_QEMU_REVIEW'
    return dict(schema=1,status='READY_FOR_QEMU_REVIEW' if complete else 'INCOMPLETE_FUNCTIONAL_VALIDATION',
        contract=C.NAME,branch=C.BRANCH,base=C.BASE,build_input_sha256=E.identity(E.manifest()),
        obligations=obligations,inherited=prior,maintainer_approved=6,total=13,
        notification=notification_scope(),comparison='OPTIONAL_NOT_MEASURED',
        physical='NOT_AUTHORIZED',whole_scheduler_split_complete=False,next_implementation_authorized=False)


def verify(evidence):
    value=report(evidence)
    E.require(value['status']=='READY_FOR_QEMU_REVIEW','WAKE_OBLIGATIONS_INCOMPLETE')
    return value


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode',choices=('plan','host','build','focal','regression','production','fixtures','verify','report','all'))
    parser.add_argument('--evidence',type=Path,required=True)
    parser.add_argument('--role',choices=[r['name'] for r in roles()])
    args=parser.parse_args();E.require(not args.role or args.mode=='focal','WAKE_ROLE_MODE')
    V.module('per-cpu-area').environment()
    evidence=args.evidence.resolve();evidence.relative_to(E.ROOT/'backups');evidence.mkdir(parents=True,exist_ok=True)
    if args.mode=='all':
        plan(evidence)
        for mode in ('host','build','focal','regression','production','fixtures'):
            globals()[mode](evidence)
        value=verify(evidence)
    elif args.mode=='focal':value=focal(evidence,selected=args.role)
    else:value=globals()[args.mode](evidence)
    if args.mode in ('verify','report','all'):
        E.write(evidence/('scheduler-wake-'+args.mode+'-'+__import__('validation_resources').stamp()+'.json'),value)
    print(json.dumps(dict(mode=args.mode,status=value.get('status','PASS'))))


if __name__=='__main__':main()
