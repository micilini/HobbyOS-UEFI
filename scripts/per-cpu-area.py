#!/usr/bin/env python3
"""Current CPU-local contract, composed with the original native collectors."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import memory_evidence as E
import per_cpu_current as P
import per_cpu_evidence as V

INPUT_BOUNDARY_COMMANDS=['reaptest normal 16','inputtest begin-boundary',
                         'inputtest end-boundary','inputtest check','cpulocal check']


def read(path):return json.loads(Path(path).read_text())


def modules():return V.module('concurrency-baseline'),V.module('stack-guard-gate')


def environment():
    os.environ['PER_CPU_PREEMPTION_CONTRACT']=P.NAME
    os.environ['HOBBYOS_VALIDATION_CONTRACT']='guarded-kernel-stacks'
    c,_=modules();value=c.controlled_environment()
    os.environ.update(CONCURRENCY_BASE_COMMIT=P.BASE,CONCURRENCY_EXPECTED_BRANCH=P.BRANCH)
    return dict(value,PER_CPU_PREEMPTION_CONTRACT=P.NAME,CONCURRENCY_BASE_COMMIT=P.BASE)


def plan(evidence):
    c,s=modules();P.scope('cpu-local-plan');P.audit_sites();P.source_guard()
    inherited=c.plan(evidence)
    value={'schema':1,'contract':P.NAME,'branch':P.BRANCH,'base':P.BASE,'base_tree':P.TREE,
        'build_inputs':E.manifest(),'harness_inputs':E.manifest(harness=True),
        'maintainer_approved':3 if __import__('lock_validator_current').enabled() else 2,'total':13,'prior_acceptance':'APPROVED_WITH_TIMING_LIMITATION',
        'ordinary_conditions':inherited['conditions'],'ordinary_boots_required':39,
        'ordinary_commands':s.DEVICE.V.COMMANDS,'ordinary_commands_per_boot':26,
        'local_profiles':[{'machine':'q35','accel':a,'cpus':n,'ram':'2G','boots':3}
                          for a,n in [('kvm',8),('tcg',4)]],
        'local_commands':V.focal_commands(evidence),'local_probe_ticks_per_level':8,'nested_levels':3,
        'destructive_commands':['cpulocal underflow','cpulocal overflow','cpulocal late-gdt','cpulocal bad-gs'],
        'native_families':inherited['native_families'],
        'scheduler_contract':'Original TASKMAN V1 scenarios, repetitions, soaks and deadlines; current source identity.',
        'input_boundary_regression':{'profiles':[['tcg',4],['kvm',8]],'boots_per_profile':1,
            'commands':INPUT_BOUNDARY_COMMANDS,'authority':'Focused fixture-order regression; no ordinary matrix credit.'},
        'workloads':c.workload_spec(),'workloads_authority':'Functional predicates required; temporal comparison classified separately.',
        'comparison':{'old_lookup_vs_gs':'OPTIONAL_NOT_MEASURED: no qualified independent nanosecond boundary selected; ELF proof required.',
            'debian':'NOT_APPLICABLE: retained mapping comparator does not implement this CPU-local contract.'},
        'physical':'PENDING_PHYSICAL_CAPTURE','next_implementation':'NOT_AUTHORIZED'}
    path=evidence/'cpu-local-plan.json'
    if path.exists():
        previous=read(path)
        __import__('focal_plan_continuity').verify(previous,value,'local_commands',V.COMMANDS,
            lambda:local_dispatch_plan(evidence))
        return previous
    E.write(path,value);return value


def host(evidence):
    c,s=modules();errors=[]
    fixtures=V.module('per-cpu-fixtures')
    def local(kind):
        path=evidence/'local-host'/kind
        if (path/'result.json').exists():return fixtures.verify_host(path,kind)
        return V.module('per-cpu-'+('binding-' if kind=='binding' else '')+'host').run(path)
    boundary=evidence/'local-host/request-boundaries'
    emergency=evidence/'local-host/emergency'
    panic_identity=evidence/'local-host/panic-identity'
    restore_boundary=V.module('irq_restore_evidence').directory(evidence)
    for name,fn in [('counter',lambda:local('counter')),('binding',lambda:local('binding')),
        ('emergency',lambda:V.module('per-cpu-emergency-host').verify(emergency) if (emergency/'result.json').exists()
         else V.module('per-cpu-emergency-host').run(emergency)),
        ('panic-identity',lambda:V.module('scheduler_panic_evidence').verify(panic_identity)
         if (panic_identity/'result.json').exists() else V.module('scheduler_panic_evidence').run(panic_identity)),
        ('restore-boundary',lambda:V.module('irq_restore_evidence').verify(restore_boundary)
         if (restore_boundary/'result.json').exists() else V.module('irq_restore_evidence').run(restore_boundary)),
        ('request-boundaries',lambda:fixtures.verify_request_boundaries(boundary) if (boundary/'result.json').exists()
         else fixtures.request_boundary_controls(boundary)),
        ('ticket-release',lambda:release_host(evidence)),
        ('inherited-memory',lambda:s.verify_host(evidence) if (s.S.host_base(evidence)/'stack-host.json').exists() else s.host(evidence)),
        ('inherited-concurrency',lambda:c.verify_host(evidence) if (evidence/'host.json').exists() else c.host(evidence))]:
        error=c.attempt(evidence,'host-'+name,fn)
        if error:errors.append({'family':name,'reason':error})
    E.require(not errors,'host obligations incomplete: '+json.dumps(errors))


def build(evidence):
    c,s=modules();c.build(evidence)
    proofs={}
    for role in ('production','debug','selftest','framebuffer-reference',
                 c.workload_spec()['measurement_candidate'],c.workload_spec()['control_candidate']):
        candidate=evidence/'candidates'/role;s.G.verify_local_candidate(candidate)
        proofs[role]=V.module('per-cpu-codegen').run(evidence/'local-codegen'/role,candidate/'kernel.elf')
    E.write(evidence/'local-build.json',proofs)
    V.module('per-cpu-codegen').writer_controls(evidence,evidence/'local-writer-fixtures.json')


def verify_codegen(evidence):
    c,s=modules();recorded=read(evidence/'local-build.json');proofs={}
    roles=('production','debug','selftest','framebuffer-reference',
           c.workload_spec()['measurement_candidate'],c.workload_spec()['control_candidate'])
    E.require(set(recorded)==set(roles),'LOCAL_CODEGEN_ROLE_COVERAGE')
    for role in roles:
        candidate=evidence/'candidates'/role;s.G.verify_local_candidate(candidate)
        proof=V.module('per-cpu-codegen').verify(evidence/'local-codegen'/role,candidate/'kernel.elf')
        E.require(proof==recorded[role],'LOCAL_CODEGEN_RESULT_CHANGED');proofs[role]=proof
    return {'status':'PASS','roles':list(roles),'proofs':proofs}


def verify_release_host(evidence):
    if (evidence/'local-host/ticket-release-successor.json').exists():
        result=V.module('release_host_evidence').verify(evidence)
        controls=V.module('test-release-host-successor').run(evidence)
        E.require(controls==read(evidence/'local-host/ticket-release-successor-controls.json'),
                  'LOCAL_RELEASE_SUCCESSOR_CONTROLS')
        return result
    path=evidence/'local-host/ticket-release';receipt=path/'receipt.json'
    E.require(receipt.is_file(),'Inherited eight-thread ticket-release stress remains unqualified; preserved baseline/current timeout diagnosis is required.')
    result=read(receipt)
    E.require(result['status']=='PASS' and result['actual_executions']==3 and not result['incoming_control'] and
        result['reference']==__import__('ticket_reference').identity() and
        result['source_sha256']==E.sha(E.ROOT/'scripts/lock-reference/spinlock.c'),'LOCAL_RELEASE_HOST_SOURCE')
    commands=read(path/'commands.json')
    for row in commands:E.require(row['exit']==0 and (path/row['log']).is_file(),'LOCAL_RELEASE_HOST_COMMAND')
    for mode in ('normal','ubsan','asan'):
        E.require((path/(mode+'-execute.log')).read_text()==
            'Ticket release actual x86: PASS FIFO=8 acquisitions=160000 publication=CHECKED wrap=CHECKED flags=EXACT\n',
            'LOCAL_RELEASE_HOST_POPULATION')
    return result


def release_host(evidence):
    if (evidence/'local-host/ticket-release-successor.json').exists():
        return verify_release_host(evidence)
    path=evidence/'local-host/ticket-release'
    if (path/'receipt.json').is_file():return verify_release_host(evidence)
    E.require(not path.exists(),
        'Inherited ticket-release attempt is incomplete; preserve its commands and diagnose before any successor.')
    V.module('test-spinlock-release').run(path)
    return verify_release_host(evidence)


def local_dispatch_plan(evidence,collect=False):
    """A rejected first-switch precondition starts a separate prepared series."""
    declaration=evidence/'local-boot-dispatch-plan.json'
    original=sorted((evidence/'local-boots').glob('*/result.json'))
    fresh=evidence/'local-boot-preparation.json'
    if fresh.exists():
        expected={'schema':1,'build_input_sha256':E.identity(E.manifest()),
            'commands':['cpulocal migration',*V.COMMANDS],
            'profiles':[['kvm',8],['tcg',4]],'boots_per_profile':3,'new_boots':6,
            'directory':'local-boots-prepared','original_history':[], 'original_series_credit':0,
            'reason':'Prepare real unpinned task dispatch before the unchanged first-switch oracle in every declared boot.',
            'stop':'Exactly three consecutive valid boots per profile; any failed slot ends this series without retry or deadline change.'}
        E.require(__import__('lock_validator_current').enabled() and not original and read(fresh)==expected,
                  'LOCAL_FRESH_PREPARATION_PLAN')
        if declaration.exists():E.require(read(declaration)==expected,'LOCAL_FOCAL_DISPATCH_PLAN_CHANGED')
        else:
            E.require(collect,'LOCAL_FOCAL_DISPATCH_PLAN_MISSING');E.write(declaration,expected)
        return expected
    failed=[p for p in original if read(p)['status']=='FAIL']
    if not declaration.exists() and not failed:return None
    E.require(__import__('lock_validator_current').enabled() and len(failed)==1,
              'LOCAL_FOCAL_DISPATCH_HISTORY')
    history=[]
    for record in original:
        path=record.parent;raw=read(record)
        if record in failed:proof=V.pending_first_dispatch(path)
        else:proof=V.verify(path)
        history.append({'path':path.relative_to(evidence).as_posix(),'status':raw['status'],
                        'vm_id':raw['vm_id'],'boot_id':raw['boot_id'],
                        'result_sha256':E.sha(record),'proof':proof})
    plan={'schema':1,'build_input_sha256':E.identity(E.manifest()),'original_history':history,
        'commands':['cpulocal migration',*V.COMMANDS],
        'profiles':[['kvm',8],['tcg',4]],'boots_per_profile':3,'new_boots':6,
        'directory':'local-boots-prepared','original_series_credit':0,
        'reason':'Bootstrap idle attachment does not imply a physical task switch on every CPU. Require real unpinned migration work on every CPU before the unchanged first-switch oracle.',
        'stop':'Exactly three new consecutive valid boots per profile. A failed prepared slot stops collection; no automatic retry or deadline change.'}
    if declaration.exists():E.require(read(declaration)==plan,'LOCAL_FOCAL_DISPATCH_PLAN_CHANGED')
    else:
        E.require(collect,'LOCAL_FOCAL_DISPATCH_PLAN_MISSING');E.write(declaration,plan)
    return plan


def local_boots(evidence):
    _,s=modules();candidate=evidence/'candidates/selftest';s.G.verify_local_candidate(candidate)
    index=evidence/'local-boots.json'
    if index.exists():return local_proof(evidence)
    preparation=local_dispatch_plan(evidence,True)
    commands=V.focal_commands(evidence)
    base=evidence/(preparation['directory'] if preparation else 'local-boots')
    runs=[]
    for accel,cpus in [('kvm',8),('tcg',4)]:
        for repetition in range(1,4):
            path=base/f'q35-{accel}-smp{cpus}-{repetition}'
            # A failed slot is retained. A diagnosed successor needs its own
            # plan, not an automatic replacement hidden by this collector.
            exists=path.exists()
            if exists:
                E.require((path/'result.json').is_file() and read(path/'result.json')['status']=='COLLECTED',
                          'CPU-local failed slot requires diagnosis: '+str(path))
            argv=['python3','-B','scripts/memory-qemu.py','--evidence',str(path),
                '--candidate',str(candidate),'--machine','q35','--accel',accel,
                '--smp',str(cpus),'--serial-backend','file']
            for command in commands:argv+=['--command',command]
            if not exists:s.G.run(evidence,'local-'+path.name,argv)
            proof=V.verify(path,commands)
            if (path/'local-proof.json').exists():
                E.require(read(path/'local-proof.json')==proof,'CPU-local saved proof differs')
            else:E.write(path/'local-proof.json',proof)
            runs.append({'path':path.relative_to(evidence).as_posix(),'repetition':repetition,
                         'profile':f'q35-{accel}-smp{cpus}'})
    E.write(index,{'schema':1,'runs':runs});return local_proof(evidence)


def local_proof(evidence):
    preparation=local_dispatch_plan(evidence)
    commands=V.focal_commands(evidence)
    rows=read(evidence/'local-boots.json')['runs'];seen=set();profiles=[];proofs=[]
    for row in rows:
        E.safe(row['path']);path=evidence/row['path'];raw=read(path/'result.json')
        E.require(row['profile']==raw['profile'],'LOCAL_FOCAL_PROFILE_BINDING')
        key=(raw['vm_id'],raw['boot_id']);E.require(key not in seen,'duplicated local VM/boot')
        seen.add(key);profiles.append((row['profile'],row['repetition']))
        E.require(Path(row['path']).parts[0]==(preparation['directory'] if preparation else 'local-boots'),
                  'LOCAL_FOCAL_SERIES_MIXED')
        proof=V.verify(path,commands);E.require(proof==read(path/'local-proof.json'),'local replay differs')
        proofs.append(proof)
    E.require(sorted(profiles)==sorted((p,r) for p in ('q35-kvm-smp8','q35-tcg-smp4')
                                      for r in range(1,4)),'local consecutive profile coverage')
    result={'status':'PASS','boots':6,'commands':6*len(commands),'proofs':proofs}
    if preparation:
        E.require(not seen.intersection((r['vm_id'],r['boot_id']) for r in preparation['original_history']),
                  'LOCAL_FOCAL_HISTORY_REUSED')
        result.update(actual_boots=6+len(preparation['original_history']),
                      original_series_credit=0,preparation=preparation)
    return result


def regression(evidence):
    c,_=modules();errors=[]
    for name,fn in [('identity-populations',lambda:identity_populations(evidence)),
        ('early-panic',lambda:V.module('per-cpu-early-panic').run(evidence)),
        ('input-boundary',lambda:input_boundary_regression(evidence)),
        ('observer-integration',lambda:observer_integration(evidence)),
        ('native',lambda:c.functional(evidence)),('workloads',lambda:c.workloads(evidence)),
        ('scheduler',lambda:V.module('per-cpu-scheduler').run(evidence)),
        ('mapping',lambda:V.module('per-cpu-mapping').run(evidence))]:
        error=c.attempt(evidence,'regression-'+name,fn)
        if error:errors.append({'family':name,'reason':error})
    E.require(not errors,'regression incomplete: '+json.dumps(errors))


def input_boundary_regression(evidence,collect=True):
    _,s=modules();candidate=evidence/'candidates/selftest';s.G.verify_local_candidate(candidate)
    plan={'schema':1,'build_input_sha256':E.identity(E.manifest()),
        'profiles':[['tcg',4],['kvm',8]],'commands':INPUT_BOUNDARY_COMMANDS,
        'boots_per_profile':1,'preparation':'Sixteen ordinary task lifetimes exhaust the eight bootstrap-prepared stacks.',
        'authority':'Functional fixture order and original input oracles; no ordinary or timing credit.'}
    declared=evidence/'input-boundary-plan.json'
    if declared.exists():E.require(read(declared)==plan,'INPUT_BOUNDARY_PLAN_CHANGED')
    else:
        E.require(collect,'INPUT_BOUNDARY_PLAN_MISSING');E.write(declared,plan)
    proofs=[]
    for accel,cpus in plan['profiles']:
        path=evidence/'input-boundary'/f'q35-{accel}-smp{cpus}'
        if not path.exists():
            E.require(collect,'INPUT_BOUNDARY_BOOT_MISSING')
            argv=['python3','-B','scripts/memory-qemu.py','--candidate',str(candidate),
                '--evidence',str(path),'--machine','q35','--accel',accel,'--smp',str(cpus),'--serial-backend','file']
            for command in INPUT_BOUNDARY_COMMANDS:argv+=['--command',command]
            s.G.run(evidence,'input-boundary-'+path.name,argv)
        envelope=V.module('verify-device-mapping-cache').envelope(path,INPUT_BOUNDARY_COMMANDS,cpus,'normal',accel)
        lines=envelope['serial'].splitlines();foundation=V.module('verify-memory-observation').FOUNDATION
        bindings,bases=V.boot_binding(envelope['serial'],envelope['topology'],envelope['root']);observations=[]
        for row in envelope['commands']:
            segment=foundation.transaction_segment(lines,row);payload=row['payload']
            if payload=='reaptest normal 16':
                E.require(segment.count('[REAPTEST][NORMAL] PASS created=16 notified=16 reaped=16')==1,
                          'INPUT_BOUNDARY_STACK_PREPARATION')
            elif payload in ('inputtest begin-boundary','inputtest end-boundary'):
                mode=payload.split()[1].split('-')[0]
                marker='[INPUTTEST][BEGIN_BOUNDARY] PASS typed_ahead_drained=1 producer_modal=1 default_leak=0' if mode=='begin' else \
                       '[INPUTTEST][END_BOUNDARY] PASS modal_tail_drained=1 producer_default=1 modal_leak=0'
                E.require(segment.count(marker)==1,'INPUT_BOUNDARY_ORIGINAL_ORACLE')
                workers=re.findall(r'^\[TASK\]\[CREATE\] id=(\d+) name=(input-boundary-[a-z]+) ', '\n'.join(segment),re.M)
                E.require([name for _,name in workers]==['input-boundary-producer','input-boundary-'+mode] and
                          len({task for task,_ in workers})==2,'INPUT_BOUNDARY_CREATION_ORDER')
                observations.append({'mode':mode,'workers':workers,'sequence':row['sequence']})
            elif payload=='inputtest check':
                checks=[line for line in segment if line.startswith('[INPUTTEST][CHECK] PASS ')]
                E.require(len(checks)==1 and 'phantom=0 route_mismatch=0 violations=0' in checks[0],
                          'INPUT_BOUNDARY_FINAL_INTEGRITY')
            else:V.segment_proof(segment,payload,envelope['topology'],bases)
        proof={'status':'PASS_FUNCTIONAL','identity':envelope['identity'],'bindings':bindings,
            'observations':json.loads(E.canonical(observations)),'serial_sha256':E.sha(path/'qemu-serial.log')}
        receipt=path/'input-boundary-proof.json'
        if receipt.exists():E.require(read(receipt)==proof,'INPUT_BOUNDARY_REPLAY_CHANGED')
        else:
            E.require(collect,'INPUT_BOUNDARY_PROOF_MISSING');E.write(receipt,proof)
        proofs.append(proof)
    return {'status':'PASS','boots':2,'commands':10,'proofs':proofs,'ordinary_boot_credit':0}


def identity_populations(evidence,collect=True):
    _,s=modules();commands=['cpulocal check','cpulocal migration','cpulocal check'];proofs=[]
    plan={'schema':2,'commands':commands,'profiles':[['tcg',1],['kvm',24]],
        'preparation':{'24':['cpulocal migration']},
        'boots_per_profile':1,'build_input_sha256':E.identity(E.manifest()),
        'authority':'Independent post-activity GS readback on UP and the largest ordinary population; no timing authority.'}
    declared=evidence/'local-identity-plan.json'
    if declared.exists():E.require(read(declared)==plan,'LOCAL_IDENTITY_PLAN_CHANGED')
    else:
        E.require(collect,'LOCAL_IDENTITY_PLAN_MISSING');E.write(declared,plan)
    rejected=[];total_commands=0
    for accel,cpus in plan['profiles']:
        path=evidence/'local-identity'/f'q35-{accel}-smp{cpus}'
        selected_commands=plan['preparation'].get(str(cpus),[])+commands
        retirement=evidence/'local-identity-retirement-plan.json'
        separate=cpus==24 and (retirement.exists() or collect and
            (path/'result.json').is_file() and read(path/'result.json').get('error')=='command-3: exit 1')
        if separate:
            import migration_retirement as M
            E.require(__import__('remote_wake_current').enabled() and selected_commands==M.COMMANDS and
                      not (evidence/'local-identity-dispatch-plan.json').exists() and
                      not (evidence/'local-identity-serial-plan.json').exists(),'LOCAL_RETIREMENT_SCOPE')
            original=M.diagnosis(path);rejected.append(original)
            path=path.with_name(path.name+'-after-retirement')
            successor=dict(schema=1,rejected=original,directory=path.relative_to(evidence).as_posix(),
                build_input_sha256=plan['build_input_sha256'],commands=selected_commands,additional_boots=1,
                preparation='Observe retirement of the 48 preparatory workers and holder within the first frame deadline.',
                stop='No change to deadlines, no automatic retry and no further replacement.')
            if retirement.exists():E.require(read(retirement)==successor,'LOCAL_RETIREMENT_PLAN_CHANGED')
            else:
                E.require(collect and not path.exists(),'LOCAL_RETIREMENT_PLAN_MISSING')
                E.write(retirement,successor)
            if (evidence/M.FINAL_PLAN).exists():
                path,serial_failure=M.full_plan(evidence,path)
                rejected.append(serial_failure)
        if cpus==24 and (path/'result.json').is_file() and read(path/'result.json')['status']=='FAIL':
            E.require(not plan['preparation'].get(str(cpus)),
                      'LOCAL_PREPARED_IDENTITY_FAILED_REQUIRES_DIAGNOSIS')
            diagnosis=V.pending_first_dispatch(path);rejected.append(diagnosis)
            successor={'schema':1,'rejected':diagnosis,'commands':['cpulocal migration',*commands],
                'profile':['kvm',24],'additional_boots':1,'build_input_sha256':plan['build_input_sha256'],
                'reason':'Bootstrap may attach an idle stack without dispatching another task. Prepare real unpinned work before the unchanged first-switch check.',
                'stop':'No automatic replacement of a failed successor; preserve both records.'}
            declaration=evidence/'local-identity-dispatch-plan.json'
            if declaration.exists():E.require(read(declaration)==successor,'LOCAL_DISPATCH_PLAN_CHANGED')
            else:
                E.require(collect,'LOCAL_DISPATCH_PLAN_MISSING');E.write(declaration,successor)
            path=path.with_name(path.name+'-after-dispatch');selected_commands=successor['commands']
        settle=separate
        if cpus==24 and not separate and (path/'qemu-serial.log').is_file() and not (path/'qemu-serial.log').read_bytes().endswith(b'\n'):
            diagnosis=V.truncated_identity_serial(path,selected_commands);rejected.append(diagnosis)
            successor={'schema':1,'rejected':diagnosis,'commands':selected_commands,
                'profile':['kvm',24],'additional_boots':1,'build_input_sha256':plan['build_input_sha256'],
                'reason':'Preserve the incomplete suffix; require a quiet complete suffix in one new boot, within the last command original deadline.',
                'serial_completion_quiet_seconds':0.5,'stop':'No automatic replacement of a failed successor.'}
            declaration=evidence/'local-identity-serial-plan.json'
            if declaration.exists():E.require(read(declaration)==successor,'LOCAL_SERIAL_PLAN_CHANGED')
            else:
                E.require(collect,'LOCAL_SERIAL_PLAN_MISSING');E.write(declaration,successor)
            path=path.with_name(path.name+'-serial-complete');settle=True
        if not path.exists():
            E.require(collect,'LOCAL_IDENTITY_BOOT_MISSING')
            argv=['python3','-B','scripts/memory-qemu.py','--candidate',str(evidence/'candidates/selftest'),
                '--evidence',str(path),'--machine','q35','--accel',accel,'--smp',str(cpus),'--serial-backend','file']
            if settle:argv+=['--settle-serial']
            if separate:argv+=['--settle-migration']
            for command in selected_commands:argv+=['--command',command]
            s.G.run(evidence,'local-identity-'+path.name,argv)
        proof=V.verify(path,selected_commands);total_commands+=len(selected_commands)
        if separate:
            current=read(path/'result.json')
            E.require(current['candidate_id']==original['candidate_id'] and current['profile']==M.ROLE and
                      all(current[k]!=original[k] for k in ('boot_id','vm_id')), 'LOCAL_RETIREMENT_IDENTITY')
            proof['retirement']=M.verify(path)
            if (evidence/M.FINAL_PLAN).exists():
                proof['final_retirement']=M.verify_final(path,serial_failure)
        if settle:
            boundary=read(path/'serial-completion.json');frames=[json.loads(line) for line in (path/'framed.jsonl').read_text().splitlines()]
            last=frames[-1]
            E.require(boundary['status']=='COMPLETE_QUIET_SUFFIX' and boundary['last_sequence']==last['sequence'] and
                boundary['last_end_byte_count']==last['end_byte_count'] and boundary['bytes']>=last['end_byte_count'] and
                boundary['deadline_monotonic']==last['trigger_monotonic']+last['deadline_seconds'] and
                boundary['started_monotonic']<=boundary['completed_monotonic']<boundary['deadline_monotonic'] and
                boundary['quiet_seconds']>=0.5 and boundary['appended_bytes']==boundary['guest_pauses']==0,
                'LOCAL_SERIAL_COMPLETION_CONTRACT')
        if (path/'local-proof.json').exists():E.require(read(path/'local-proof.json')==proof,'LOCAL_IDENTITY_REPLAY_CHANGED')
        else:
            E.require(collect,'LOCAL_IDENTITY_PROOF_MISSING');E.write(path/'local-proof.json',proof)
        proofs.append(proof)
    return {'status':'PASS','boots':2,'commands':total_commands,'proofs':proofs,
            'rejected_boots':rejected,'actual_boots':2+len(rejected)}


def ordinary_bindings(evidence,native):
    proofs=[];history=[]
    E.require(len(native['conditions'])==13,'LOCAL_ORDINARY_CONDITION_COVERAGE')
    for condition in native['conditions']:
        streak=[]
        for attempt in condition['attempts']:
            if attempt['status']!='PASS':
                history.extend(streak);streak=[]
                continue
            path=evidence/attempt['path'];serial=(path/'qemu-serial.log').read_text()
            topology={int(s):(int(a),r) for s,a,r in re.findall(
                r'^\[SMP\]\[CPU\] ONLINE slot=(\d+) apic=(\d+) role=(BSP|AP)$',serial,re.M)}
            roots=re.findall(r'^\[LOW_ROOT\] ACTIVE root=([0-9a-f]+) ',serial,re.M)
            E.require(len(roots)==1,'LOCAL_ORDINARY_ROOT')
            bindings,_=V.boot_binding(serial,topology,int(roots[0],16))
            streak.append({'path':attempt['path'],'vm_id':attempt['vm_id'],'boot_id':attempt['boot_id'],
                'bindings':bindings,'serial_sha256':E.sha(path/'qemu-serial.log')})
        E.require(condition['required']==condition['valid_consecutive_boots']==3 and
                  len(streak)>=3,'LOCAL_ORDINARY_FINAL_SERIES')
        # Rejected attempts reset series credit. Earlier valid bindings remain
        # checked and visible, but cannot enlarge the current 39-boot population.
        history.extend(streak[:-3]);proofs.extend(streak[-3:])
    all_proofs=history+proofs
    E.require(len(proofs)==39 and all(len({r[key] for r in all_proofs})==len(all_proofs)
              for key in ('vm_id','boot_id')),'LOCAL_ORDINARY_BINDING_COVERAGE')
    return {'status':'PASS','ordinary_boots':39,'proofs':proofs,
        'historical_valid_boots':len(history),'historical_valid_bindings':history,
        'authority':'Independent boot identity/root/base readback; post-activity checks are separate focused roles. Earlier valid series prefixes are checked without current ordinary credit.'}


def observer_integration(evidence,collect=True):
    _,s=modules();candidate=evidence/'candidates/cpu-local-observer'
    flags=['DEBUG_ASSERT=1','SELFTEST=1','SELFTEST_AUTORUN=0','IRQ_LATENCY=1','IRQ_ENTRY_DIAGNOSTIC=1']
    plan={'schema':1,'profile':'q35-kvm-smp8','ram':'2G','boots':1,'flags':flags,
        'commands':['cpulocal migration',*V.COMMANDS],'build_input_sha256':E.identity(E.manifest()),
        'authority':'Functional CPU-local regression with observer hooks linked; recorder remains inactive.',
        'timing_authority':'NOT_MEASURED; not an observer-qualification or comparison series.'}
    declaration=evidence/'local-observer-plan.json'
    if declaration.exists():E.require(read(declaration)==plan,'LOCAL_OBSERVER_PLAN_CHANGED')
    else:
        E.require(collect,'LOCAL_OBSERVER_PLAN_MISSING');E.write(declaration,plan)
    if not candidate.exists():
        E.require(collect,'LOCAL_OBSERVER_CANDIDATE_MISSING');before=E.identity(E.manifest())
        attempts=[s.G.run(evidence,'local-observer-'+target,['make',target,'JOBS=4',*flags])
                  for target in ('kernel-check','image')]
        s.G.save_candidate(candidate,flags,before,attempts)
        s.G.run(evidence,'local-observer-stack',['make','stack-check','JOBS=4',*flags])
    s.G.verify_local_candidate(candidate)
    E.require(read(candidate/'candidate.json')['profile']==flags,'LOCAL_OBSERVER_BUILD_ROLE')
    code=evidence/'local-codegen/cpu-local-observer'
    if not (code/'result.json').exists():
        E.require(collect,'LOCAL_OBSERVER_CODEGEN_MISSING');V.module('per-cpu-codegen').run(code,candidate/'kernel.elf')
    V.module('per-cpu-codegen').verify(code,candidate/'kernel.elf')
    path=evidence/'local-observer/q35-kvm-smp8'
    selected_commands=plan['commands'];rejected=[]
    if (path/'result.json').is_file() and read(path/'result.json')['status']=='FAIL':
        diagnosis=V.pending_first_dispatch(path);rejected.append(diagnosis)
        successor={'schema':1,'rejected':diagnosis,'commands':['cpulocal migration',*V.COMMANDS],
            'profile':'q35-kvm-smp8','additional_boots':1,'build_input_sha256':plan['build_input_sha256'],
            'reason':'The rejected check sampled an idle CPU before its first task dispatch. Prepare real unpinned work before the unchanged check.',
            'stop':'No replacement after a failed prepared successor; retain the original rejected VM.'}
        declaration=evidence/'local-observer-dispatch-plan.json'
        if declaration.exists():E.require(read(declaration)==successor,'LOCAL_OBSERVER_DISPATCH_PLAN_CHANGED')
        else:
            E.require(collect,'LOCAL_OBSERVER_DISPATCH_PLAN_MISSING');E.write(declaration,successor)
        path=path.with_name(path.name+'-after-dispatch');selected_commands=successor['commands']
    if not path.exists():
        E.require(collect,'LOCAL_OBSERVER_BOOT_MISSING')
        argv=['python3','-B','scripts/memory-qemu.py','--candidate',str(candidate),'--evidence',str(path),
              '--machine','q35','--accel','kvm','--smp','8','--serial-backend','file']
        for command in selected_commands:argv+=['--command',command]
        s.G.run(evidence,'local-observer-functional',argv)
    proof=V.verify(path,selected_commands)
    if (path/'local-proof.json').exists():E.require(read(path/'local-proof.json')==proof,'LOCAL_OBSERVER_REPLAY_CHANGED')
    else:
        E.require(collect,'LOCAL_OBSERVER_PROOF_MISSING');E.write(path/'local-proof.json',proof)
    return {'status':'PASS','boots':1,'commands':len(selected_commands),'proof':proof,
            'rejected_boots':rejected,'actual_boots':1+len(rejected),'authority':plan['authority']}


def production(evidence):
    c,_=modules();c.production(evidence)


def fixtures(evidence):
    c,_=modules();c.fixtures(evidence)
    V.module('per-cpu-fixtures').run(evidence)


def inherited_fixture_proof(evidence):
    c,_=modules();fixture=V.module('concurrency-baseline-fixtures')
    runs=read(evidence/'workloads.json')['runs']
    measured=next(row for row in runs if not row['control'])
    workload=fixture.replay(evidence/measured['path'],evidence/'concurrency-fixtures',
                            c.measurement_candidate(evidence))
    terminal=evidence/'terminal-fixtures.json'
    E.require(terminal.is_file(),'Inherited terminal negative receipt is missing')
    path=read(evidence/'tlb-failure-experiments.json')['context-failure']
    faults=fixture.terminal_fixtures(evidence/path,terminal)
    return {'status':'PASS','workload':workload,'terminal':faults,
            'authority':'Native predicates reexecuted against original captures and causal mutations; no new boots.'}


def report(evidence):
    c,s=modules();rows=[]
    def check(name,fn):
        try:value=fn();status='PASS';reason=None
        except (ValueError,KeyError,OSError,AssertionError,RuntimeError,subprocess.CalledProcessError) as error:
            value=None;status='INCOMPLETE';reason=str(error)
        rows.append({'obligation':name,'status':status,'reason':reason,'proof':value})
    check('counter-host',lambda:V.module('per-cpu-fixtures').verify_host(evidence/'local-host/counter','counter'))
    check('binding-host',lambda:V.module('per-cpu-fixtures').verify_host(evidence/'local-host/binding','binding'))
    check('emergency-host',lambda:V.module('per-cpu-emergency-host').verify(evidence/'local-host/emergency'))
    check('panic-identity-host',lambda:V.module('scheduler_panic_evidence').verify(evidence/'local-host/panic-identity'))
    check('restore-boundary-host',lambda:V.module('irq_restore_evidence').verify(V.module('irq_restore_evidence').directory(evidence)))
    check('early-panic',lambda:V.module('per-cpu-early-panic').verify(evidence))
    check('request-host-boundaries',lambda:V.module('per-cpu-fixtures').verify_request_boundaries(evidence/'local-host/request-boundaries'))
    check('candidate-codegen',lambda:verify_codegen(evidence))
    check('gs-writer-controls',lambda:verify_writer_controls(evidence))
    check('identity-populations',lambda:identity_populations(evidence,False))
    check('input-boundary',lambda:input_boundary_regression(evidence,False))
    check('observer-integration',lambda:observer_integration(evidence,False))
    check('inherited-ticket-release-host',lambda:verify_release_host(evidence))
    check('memory-host',lambda:s.verify_host(evidence))
    check('concurrency-host',lambda:c.verify_host(evidence))
    check('local-boots',lambda:local_proof(evidence))
    check('local-negatives',lambda:V.module('per-cpu-fixtures').verify(evidence))
    check('scheduler-status-controls',lambda:verify_scheduler_status_controls(evidence))
    check('scheduler-stack-controls',lambda:verify_scheduler_stack_controls(evidence))
    check('live-timer-check',lambda:V.module('timer_live_evidence').run(evidence,False))
    check('scheduler',lambda:V.module('per-cpu-scheduler').verify(evidence))
    check('mapping-specialized',lambda:V.module('per-cpu-mapping').verify(evidence))
    check('inherited-fixtures',lambda:inherited_fixture_proof(evidence))
    native=None
    try:native=c.report(evidence)
    except (ValueError,KeyError,OSError,AssertionError) as error:
        rows.append({'obligation':'native-regression','status':'INCOMPLETE','reason':str(error)})
    if native:
        native.update(task=P.NAME,base_branch=P.BRANCH,base_commit=P.BASE,base_tree=P.TREE)
        check('ordinary-cpu-bindings',lambda:ordinary_bindings(evidence,native))
    complete=all(r['status']=='PASS' for r in rows) and native is not None and \
        native['functional_valid_boots']==39 and native['native_families_passed']==17 and \
        all(r['status']=='PASS' for r in native['additional_roles']+native['workload_runs'])
    return {'schema':1,'branch':P.BRANCH,'base':P.BASE,'build_input_sha256':E.identity(E.manifest()),
        'status':'READY_FOR_QEMU_REVIEW' if complete else 'INCOMPLETE_FUNCTIONAL_VALIDATION',
        'obligations':rows,'native':native,'maintainer_approved':3 if __import__('lock_validator_current').enabled() else 2,'total':13,
        'comparison':read(evidence/'cpu-local-plan.json')['comparison'],
        'prior_timing':'BLOCKED_TIMING_AUTHORITY / INCOMPLETE_QUALIFIED_SERIES; maintainer accepted with limitation.',
        'physical':'PENDING_PHYSICAL_CAPTURE','independent_reviewer_approval_claimed':False}


def verify_writer_controls(evidence):
    result=V.module('per-cpu-codegen').writer_controls(evidence)
    E.require(result==read(evidence/'local-writer-fixtures.json'),'GS_WRITER_FIXTURE_REPLAY_CHANGED')
    return result


def verify_scheduler_status_controls(evidence):
    result=V.module('per-cpu-fixtures').async_status_controls(None)
    E.require(result==read(evidence/'local-scheduler-status-fixtures.json'),
              'SCHEDULER_STATUS_FIXTURE_REPLAY_CHANGED')
    return result


def verify_scheduler_stack_controls(evidence):
    result=V.module('per-cpu-fixtures').stack_profile_controls(None)
    E.require(result==read(evidence/'local-scheduler-stack-fixtures.json'),
              'SCHEDULER_STACK_FIXTURE_REPLAY_CHANGED')
    return result


def verify(evidence):
    plan(evidence);result=report(evidence)
    E.require(result['status']=='READY_FOR_QEMU_REVIEW','mandatory CPU-local obligations remain incomplete')
    return result


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('mode',choices=('plan','host','build','boot','preemption','locks','regression',
                                  'production','fixtures','verify','report','all'))
    p.add_argument('--evidence',required=True,type=Path);a=p.parse_args();environment()
    path=a.evidence.resolve();path.relative_to(E.ROOT/'backups');path.mkdir(parents=True,exist_ok=True)
    modes={'boot':local_boots,'preemption':local_boots,'locks':local_boots}
    if a.mode=='all':
        plan(path);c,_=modules()
        for name in ('host','build','boot','regression','production','fixtures'):
            c.attempt(path,'complete-'+name,lambda name=name:modes.get(name,globals().get(name))(path))
        result=verify(path)
    else:result=modes.get(a.mode,globals().get(a.mode))(path)
    if a.mode in ('verify','report','all'):
        _,s=modules();E.write(path/('local-'+a.mode+'-'+s.G.stamp()+'.json'),result)
    print(json.dumps({'mode':a.mode,'status':result.get('status','PASS') if isinstance(result,dict) else 'PASS'}))


if __name__=='__main__':main()
