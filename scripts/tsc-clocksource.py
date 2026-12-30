#!/usr/bin/env python3
"""Native-time obligations composed with the existing functional collectors."""
import argparse
import json
import os
from pathlib import Path
import subprocess
os.environ.update(TSC_CLOCKSOURCE_CONTRACT='native-tsc-timekeeping',
    LOCK_VALIDATOR_CONTRACT='lock-validation',PER_CPU_PREEMPTION_CONTRACT='per-cpu-preemption',
    HOBBYOS_VALIDATION_CONTRACT='guarded-kernel-stacks')
import memory_evidence as E
import per_cpu_evidence as V
import tsc_current as C
import tsc_evidence as T

COMMANDS=['clockdiag check','accounttest clock-smp 32 1000000','irq check',
          'cpulocal preemption','lockdiag check','clockdiag check']
FAULTS=('counter-regression','configuration','recursive','reference-drift')

def read(path):return json.loads(Path(path).read_text())
def inherited():return V.module('lock-validator')


def plan(evidence):
    C.scope('native-clock-plan');C.audit_sites();C.source_guard()
    base=inherited().plan(evidence)
    value={'schema':1,'contract':C.NAME,'base':C.BASE,'tree':C.TREE,'branch':C.BRANCH,
        'build_input_sha256':E.identity(E.manifest()),'build_inputs':E.manifest(),
        'harness_inputs':E.manifest(harness=True),'maintainer_approved':4,'total':13,
        'selection':[4,2,1],'provider_epochs':{'1':1,'2':2,'3':'historical 3 or native failure 5','4':4},
        'limits':{'points':4,'point_interval_ns':20000000,'polls':1000000,'poll_deadline_ns':100000000,
            'rate_ppm':1000,'relative_ppm':2003,'offset_ns':50000,'worst_pair_ns':100000,
            'rounds':8,'reference_ns':1000000000,'reference_attempts':4,'bracket_ns':100000},
        'native_positive':{'machine':'q35','accel':'kvm','cpus':4,'clock_profile':'native-tsc',
            'ram':'2G','boots':3,'commands':COMMANDS},
        'smp_capacity_control':{'cpus':8,'boots':1,'clock_profile':'native-tsc',
            'result':'Native qualification or explicit refusal; no forced selection or reduced participant set.'},
        'fallbacks':[{'profile':'kvm-clock','selected':2},{'profile':'hpet-clock','selected':1}],
        'qualification_faults':{'rate':1,'offset':2,'clock_profile':'native-hpet','cpus':4,'boots_each':1},
        'diagnostic_roles':{'pause':{'boots':1,'seconds':2,'cpus':4},'readback':{'boots':1,'cpus':4}},
        'runtime_faults':{'commands':['clockdiag '+name for name in FAULTS],'cpus':4,'boots_each':1},
        'native_statistics':{'boots':1,'cpus':8,'clock_profile':'native-tsc',
            'candidate':'lock-observed-workloads','workloads':base['statistics_baseline']['workloads'],
            'population':'The original three workloads, six snapshots and two timing controls; no retry.',
            'purpose':'Exercise actual native reference exports and lock timing, separate from inherited normal profiles.'},
        'repeat_policy':'Finite slots; no automatic replacement for a rejected calibration or failed VM.',
        'timeouts':'Unchanged native launcher, transport and consumer budgets.',
        'inherited':{'ordinary_boots':39,'ordinary_commands':1014,'families':17,
                     'local_profiles':base['positive_profiles']},
        'comparison':'OPTIONAL_NOT_MEASURED','physical':'PENDING_PHYSICAL_CAPTURE'}
    path=evidence/'native-clock-plan.json'
    if path.exists():
        previous=read(path);same=lambda x:{k:v for k,v in x.items() if k!='harness_inputs'}
        E.require(same(previous)==same(value),'TSC_FINITE_PLAN_CHANGED');return previous
    E.write(path,value);return value


def host(evidence):
    V.module('image-snapshot-gate').host(evidence)
    module=V.module('tsc-host');path=evidence/'native-clock-host'
    module.verify(path) if (path/'result.json').exists() else module.run(path)
    inherited().host(evidence)
    dependency_controls(evidence,True)
    subprocess.run(['python3','-B','scripts/test-validation-storage.py'],check=True)


def dependency_controls(evidence,collect=False):
    dependency=V.module('ticket_release_dependency')
    value=(dependency.controls(evidence) if (evidence/'local-host/ticket-release-successor.json').exists()
           else dependency.current_controls(evidence))
    path=evidence/'local-host/ticket-release-dependency-controls.json'
    if collect and not path.exists():E.write(path,value)
    E.require(read(path)==value,'TSC_RELEASE_DEPENDENCY_CONTROLS')
    return value


def build(evidence):
    inherited().build(evidence)
    gate=V.module('memory-observation-gate')
    for name,value in (('rate',1),('offset',2)):
        role='native-clock-'+name;candidate=evidence/'candidates'/role
        flags=['DEBUG_ASSERT=1','SELFTEST=1','LOCK_VALIDATOR=1','SELFTEST_AUTORUN=0',
               'CONCURRENCY_MEASURE=0','TSC_CLOCK_TEST='+str(value)]
        if not candidate.exists():
            before=E.identity(E.manifest())
            attempts=[gate.run(evidence,role+'-'+target,['make',target,'JOBS=4',*flags])
                      for target in ('kernel-check','image')]
            gate.save_candidate(candidate,flags,before,attempts)
            gate.run(evidence,role+'-stack',['make','stack-check','JOBS=4',*flags])
        gate.verify_local_candidate(candidate)
    return codegen(evidence,True)


def codegen(evidence,collect=False):
    module=V.module('tsc-codegen');return module.verify(evidence) if not collect else module.run(evidence)


def collect(evidence,name,candidate,cpus,profile,commands,fatal=False,extra=()):
    directory=evidence/'native-clock-boots'/name
    if not directory.exists():
        argv=['python3','-B','scripts/memory-qemu.py','--evidence',str(directory),
              '--candidate',str(candidate),'--machine','q35','--accel','kvm','--smp',str(cpus),
              '--clock-profile',profile,'--serial-backend','file']
        argv+=list(extra)
        if fatal:argv+=['--fault-trace']
        for command in commands:argv+=['--command',command]
        try:V.module('memory-observation-gate').run(evidence,'native-clock-'+name,argv)
        except RuntimeError:
            E.require((fatal or '--native-clock-pause' in extra) and (directory/'result.json').exists(),
                      'TSC_COLLECTOR_FAILED: '+name)
    return directory


def positive(directory,cpus,commands,expected=None,native_pause=False):
    envelope=V.module('verify-device-mapping-cache').envelope(directory,commands,cpus,native_pause=native_pause)
    selection=__import__('clocksource_evidence').boot(envelope['serial'],cpus,expected)
    rows=[];foundation=V.module('verify-memory-observation').FOUNDATION
    for row in envelope['commands']:
        if row['payload']=='clockdiag check':
            rows.append(T.runtime(foundation.transaction_segment(envelope['serial'].splitlines(),row),selection))
    E.require(rows,'TSC_RUNTIME_RECORD_MISSING')
    result=read(directory/'result.json')
    return {'status':'PASS','selection':selection,'runtime':rows,'vm_id':result['vm_id'],
            'boot_id':result['boot_id'],'candidate_id':result['candidate_id'],
            'commands':len(commands),'ordinary_boot_credit':0}


def native_boot_successor(evidence, declaration):
    """Authenticate one finite successor without crediting a refused provider."""
    if declaration.get('schema')==2:
        return native_boot_prefix_successor(evidence,declaration)
    import registry_accounting_current as current
    E.require(current.enabled(), 'TSC_BOOT_SUCCESSOR_SCOPE')
    names=['native-calibration-successor-'+str(i) for i in range(1,4)]
    E.require(declaration['schema']==1 and declaration['original']=='native-1' and
              declaration['roles']==names and declaration['boots']==3 and
              declaration['required_source']==4 and declaration['cpus']==4 and
              declaration['commands']==COMMANDS and declaration['automatic_retry'] is False,
              'TSC_BOOT_SUCCESSOR_FINITE_PLAN')
    original=evidence/'native-clock-boots/native-1'
    E.require(declaration['build_input_sha256']==E.identity(E.manifest()) and
              declaration['consumer_sha256']==E.sha(E.ROOT/'scripts/tsc-clocksource.py') and
              declaration['inputs']=={name:E.sha(original/name) for name in
                ('qemu-serial.log','framed.jsonl','result.json','launch.json',
                 'host-before.raw.json','host-after.raw.json')},
              'TSC_BOOT_SUCCESSOR_INPUTS')
    raw=read(original/'result.json')
    E.require(raw['status']=='COLLECTED' and raw['cleanup'] and
              declaration['identity']=={key:raw[key] for key in
                ('vm_id','boot_id','candidate_id')},'TSC_BOOT_SUCCESSOR_IDENTITY')
    proof=positive(original,4,COMMANDS,2)
    native=proof['selection']['native']
    E.require(native['status']=='REJECTED_NATIVE_SOURCE' and native['reason']==1 and
              native['selected']==2 and native['rejections'] and
              all(row['reason']==5 and row['replay']=='FULL_REPLAY' and not row['fixture']
                  for row in native['rejections']), 'TSC_BOOT_SUCCESSOR_REFUSAL')
    return names,dict(path='native-clock-boots/native-1',outcome='NATIVE_QUALIFICATION_REFUSED',
                      required_source=4,native_boot_credit=0,proof=proof)


def native_boot_prefix_successor(evidence,declaration):
    """Retain the complete attempted prefix before one bounded replacement series."""
    import task_state_current as current
    E.require(current.enabled(),'TSC_BOOT_PREFIX_SUCCESSOR_SCOPE')
    names=['native-calibration-successor-'+str(i) for i in range(1,4)]
    prefix=declaration['original_prefix']
    E.require(2<=len(prefix)<=3 and prefix==['native-'+str(i) for i in range(1,len(prefix)+1)] and
              declaration['original']==prefix[-1] and declaration['roles']==names and
              declaration['boots']==3 and declaration['required_source']==4 and
              declaration['cpus']==4 and declaration['commands']==COMMANDS and
              declaration['automatic_retry'] is False and declaration['maximum_successor_populations']==1,
              'TSC_BOOT_PREFIX_SUCCESSOR_FINITE_PLAN')
    E.require(declaration['build_input_sha256']==E.identity(E.manifest()) and
              declaration['consumer_sha256']==E.sha(E.ROOT/'scripts/tsc-clocksource.py') and
              declaration['native_decoder_sha256']==E.sha(E.ROOT/'scripts/tsc_evidence.py'),
              'TSC_BOOT_PREFIX_SUCCESSOR_SOURCE')
    expected_inputs={};identities={};prior=[]
    for index,name in enumerate(prefix):
        original=evidence/'native-clock-boots'/name
        expected_inputs[name]={key:E.sha(original/key) for key in
            ('qemu-serial.log','framed.jsonl','result.json','launch.json',
             'host-before.raw.json','host-after.raw.json')}
        raw=read(original/'result.json')
        E.require(raw['status']=='COLLECTED' and raw['cleanup'],'TSC_BOOT_PREFIX_SUCCESSOR_CLOSED')
        identities[name]={key:raw[key] for key in ('vm_id','boot_id','candidate_id')}
        proof=positive(original,4,COMMANDS,4 if index<len(prefix)-1 else None)
        prior.append(dict(path='native-clock-boots/'+name,proof=proof,native_boot_credit=0))
    E.require(declaration['inputs']==expected_inputs and declaration['identities']==identities,
              'TSC_BOOT_PREFIX_SUCCESSOR_INPUTS')
    E.require(len({r['candidate_id'] for r in identities.values()})==1 and
              len({r['vm_id'] for r in identities.values()})==len(prefix) and
              len({r['boot_id'] for r in identities.values()})==len(prefix),
              'TSC_BOOT_PREFIX_SUCCESSOR_IDENTITIES')
    refused=prior[-1]['proof'];native=refused['selection']['native']
    E.require(native['status']=='REJECTED_NATIVE_SOURCE' and native['reason'] in (1,5) and
              native['selected'] in (1,2) and native['rejections'] and
              all(row['reason']==5 and row['replay']=='FULL_REPLAY' and not row['fixture']
                  for row in native['rejections']),'TSC_BOOT_PREFIX_SUCCESSOR_REFUSAL')
    return names,dict(path=prior[-1]['path'],outcome='NATIVE_QUALIFICATION_REFUSED',
        required_source=4,native_boot_credit=0,proof=refused,attempted_prefix=prior,
        actual_prior_vm_launches=len(prefix))


def boot(evidence,collecting=True):
    results=[];history=[];names=['native-'+str(i) for i in range(1,4)]
    successor=evidence/'native-boot-successor.json'
    if successor.exists():
        names,refusal=native_boot_successor(evidence,read(successor));history.append(refusal)
    for name in names:
        path=evidence/'native-clock-boots'/name
        if collecting:path=collect(evidence,name,evidence/'candidates/selftest',4,'native-tsc',COMMANDS)
        results.append(positive(path,4,COMMANDS,4))
    E.require(len({(r['vm_id'],r['boot_id']) for r in results})==3,'TSC_DUPLICATE_NATIVE_BOOT')
    if history:
        original=history[0]['proof']
        E.require(all(row['candidate_id']==original['candidate_id'] and
                      row['vm_id']!=original['vm_id'] and row['boot_id']!=original['boot_id']
                      for row in results),'TSC_BOOT_SUCCESSOR_CANDIDATE')
        return {'status':'PASS','boots':3,'actual_vm_launches':3+history[0].get('actual_prior_vm_launches',1),
                'proofs':results,'history':history}
    return {'status':'PASS','boots':3,'proofs':results}


def smp(evidence,collecting=True):
    name='smp-capacity';path=evidence/'native-clock-boots'/name
    if collecting:path=collect(evidence,name,evidence/'candidates/selftest',8,'native-tsc',COMMANDS)
    return positive(path,8,COMMANDS)


def wide_kvm_reference(selection):
    """Authenticate an explicit bootstrap refusal without giving it KVM credit."""
    import clocksource_evidence as clock
    E.require(selection['source']==selection['epoch']==1 and selection['functional_fallback'] and
              selection['native']['status']=='REJECTED_NATIVE_SOURCE' and
              selection['native']['selected']==1, 'KVM_REFERENCE_FALLBACK')
    refused=[row for row in selection['cpus'] if row['status']!=3]
    E.require(len(selection['cpus'])==4 and len(refused)==1 and refused[0]['status']==4 and
              refused[0]['reason']==6 and int(refused[0]['preparation']['registered'])==0 and
              len(refused[0]['points'])==1, 'KVM_REFERENCE_REFUSAL')
    point=refused[0]['points'][0]
    clock.point(point)
    width=int(point['ns1'])-int(point['ns0'])
    E.require(width>100000, 'KVM_REFERENCE_WIDTH')
    return dict(cpu=refused[0]['cpu'],point=0,width_ns=width,limit_ns=100000,kvm_credit=0)


def kvm_reference_plan(evidence,declare=False):
    path=evidence/'kvm-reference-successor.json'
    if not declare and not path.exists():
        return None
    E.require(__import__('task_lifecycle_current').enabled(), 'KVM_REFERENCE_SCOPE')
    directory=evidence/'native-clock-boots/kvm-fallback'
    raw=read(directory/'result.json')
    proof=positive(directory,4,COMMANDS,1)
    refusal=wide_kvm_reference(proof['selection'])
    header,=T.records((directory/'qemu-serial.log').read_text().splitlines(),'[TSC_SOURCE]')
    candidate=evidence/'candidates/selftest'
    selected=E.verify_candidate(read(candidate/'candidate.json'),read(candidate/'build-receipt.json'))
    E.require(raw['clock_profile']=='kvm-clock' and raw['profile']=='q35-kvm-smp4-kvm-clock' and
              not header['fixture'] and raw['candidate_id']==selected and len(proof['runtime'])==2,
              'KVM_REFERENCE_ORIGINAL')
    plan=dict(schema=1,original=directory.name,original_plan=E.sha(evidence/'native-clock-plan.json'),
              identity={k:raw[k] for k in ('boot_id','vm_id','launch_id','candidate_id')},
              refusal=refusal,profile=raw['clock_profile'],commands=COMMANDS,cpus=4,
              successor='kvm-fallback-reference',required_source=2,boots=1,automatic_retries=0,
              inputs={k:E.sha(directory/k) for k in ('qemu-serial.log','result.json','launch.json',
                      'boot-receipt.json','framed.jsonl','host-before.raw.json','host-after.raw.json')})
    if declare:
        E.require(not path.exists() and not (directory.parent/plan['successor']).exists(),
                  'KVM_REFERENCE_ALREADY_STARTED')
        E.write(path,plan)
    E.require(read(path)==plan,'KVM_REFERENCE_DECLARATION')
    return plan


def qualification(evidence,collecting=True):
    results=[]
    reference=kvm_reference_plan(evidence)
    for name,profile,role,expected,fixture in [('kvm-fallback','kvm-clock','selftest',2,0),
        ('hpet-fallback','hpet-clock','selftest',1,0),('rate-rejection','native-hpet','native-clock-rate',1,1),
        ('offset-rejection','native-hpet','native-clock-offset',1,2)]:
        if reference and name=='kvm-fallback':
            name=reference['successor']
        path=evidence/'native-clock-boots'/name
        if collecting:path=collect(evidence,name,evidence/'candidates'/role,4,profile,COMMANDS)
        proof=positive(path,4,COMMANDS,expected)
        header=T.records((path/'qemu-serial.log').read_text().splitlines(),'[TSC_SOURCE]')[0]
        E.require(header['fixture']==fixture,'TSC_QUALIFICATION_FIXTURE_IDENTITY')
        results.append(proof)
    if reference:
        original=reference['identity']
        valid=read(evidence/'native-clock-boots'/reference['successor']/'result.json')
        E.require(valid['clock_profile']==reference['profile'] and valid['profile']=='q35-kvm-smp4-kvm-clock'
                  and valid['candidate_id']==original['candidate_id'] and
                  all(valid[k]!=original[k] for k in ('vm_id','boot_id','launch_id')) and
                  results[0]['selection']['source']==reference['required_source'],
                  'KVM_REFERENCE_SUCCESSOR_IDENTITY')
        return dict(status='PASS',boots=4,proofs=results,history=[reference],actual_vm_launches=5)
    return {'status':'PASS','boots':4,'proofs':results}


def watchdog(evidence,collecting=True):
    results=[];history=[];replacement=None
    successor=evidence/'native-fault-capture-successor.json'
    if successor.exists():
        replacement=read(successor);original=evidence/'native-clock-boots/counter-regression'
        E.require(replacement['original']=='counter-regression' and
                  replacement['successor']=='counter-regression-quiet' and replacement['boots']==1 and
                  replacement['build_input_sha256']==E.identity(E.manifest()) and
                  replacement['result_sha256']==E.sha(original/'result.json') and
                  replacement['serial_sha256']==E.sha(original/'qemu-serial.log'),
                  'TSC_FAULT_SUCCESSOR_IDENTITY')
        refusal=__import__('clocksource_evidence').boot((original/'qemu-serial.log').read_text(),4,2)
        E.require(refusal['native']['status']=='REJECTED_NATIVE_SOURCE' and
                  refusal['native']['selected']==2,'TSC_FAULT_SUCCESSOR_NOT_REFUSED')
        boot(evidence,False)
        history.append({'path':str(original.relative_to(evidence)),'native_fault_credit':0,
                        'outcome':'NATIVE_QUALIFICATION_REFUSED','selection':refusal})
    repair=evidence/'native-readback-repair.json'
    if repair.exists():
        declaration=read(repair);original=evidence/'native-clock-boots/counter-regression-quiet'
        E.require(replacement and declaration['original']=='counter-regression-quiet' and
                  declaration['successor']=='counter-regression-readback' and declaration['boots']==1 and
                  declaration['build_input_sha256']==E.identity(E.manifest()) and
                  declaration['result_sha256']==E.sha(original/'result.json') and
                  declaration['script_sha256']==E.sha(original/'native-clock-readback.gdb') and
                  read(original/'result.json')['native_clock_fault_readback_error']=='native-clock-readback: exit 1',
                  'TSC_READBACK_REPAIR_IDENTITY')
        selection=__import__('clocksource_evidence').boot((original/'qemu-serial.log').read_text(),4,4)
        history.append({'path':str(original.relative_to(evidence)),'native_fault_credit':0,
                        'outcome':'GDB_FILENAME_CAPTURE_FAILED','selection':selection})
        replacement=dict(replacement,successor=declaration['successor'])
    counter,refused=__import__('tsc_diagnostic_successor').counter_capture(evidence)
    if refused:history.append(refused)
    recursive,refusal=__import__('tsc_diagnostic_successor').recursive_capture(evidence)
    if refusal:history.append(refusal)
    for name in FAULTS:
        capture=replacement['successor'] if replacement and name==replacement['original'] else name
        if refused and name=='counter-regression':capture=counter
        if name=='recursive':capture=recursive
        path=evidence/'native-clock-boots'/capture
        if collecting:path=collect(evidence,capture,evidence/'candidates/selftest',4,'native-tsc',['clockdiag '+name],True)
        results.append(V.module('verify-memory-observation').verify_run(path/'qemu-serial.log',
            failure_experiment='native-clock-'+name))
        if refused and name=='counter-regression':
            first=refused['declaration']['predecessor']['identity']
            E.require(results[-1]['candidate_id']==first['candidate_id'] and
                      all(results[-1][k]!=first[k] for k in ('vm_id','boot_id')),
                      'TSC_COUNTER_SUCCESSOR_IDENTITY')
    diagnostics=[]
    for name,option in (('pause','--native-clock-pause'),('readback','--native-clock-readback')):
        capture=name
        if __import__('runqueue_current').enabled():
            capture,refusal=__import__('tsc_diagnostic_successor').capture(evidence,name)
            if refusal:history.append(refusal)
        if name=='pause' and (evidence/'native-pause-capture-repair.json').exists():
            repair=read(evidence/'native-pause-capture-repair.json');original=evidence/'native-clock-boots/pause'
            E.require(repair['successor']=='pause-retained' and repair['boots']==1 and
                      repair['build_input_sha256']==E.identity(E.manifest()) and
                      repair['result_sha256']==E.sha(original/'result.json'),'TSC_PAUSE_REPAIR_IDENTITY')
            history.append({'path':'native-clock-boots/pause','outcome':'RESTART_REPLACED_DIAGNOSTIC_STATE',
                            'ordinary_boot_credit':0,'additional_guest_restarts':repair['additional_guest_restarts']})
            capture=repair['successor']
        path=evidence/'native-clock-boots'/capture
        commands=['clockdiag check','clockdiag check','accounttest clock-smp 32 1000000','irq check']
        extra=[option]+(['--fault-trace'] if name=='pause' else [])
        if collecting:path=collect(evidence,capture,evidence/'candidates/selftest',4,'native-tsc',commands,extra=extra)
        if name=='pause' and read(path/'result.json')['status']=='FAIL':
            diagnostics.append(V.module('verify-memory-observation').verify_run(path/'qemu-serial.log',
                failure_experiment='native-clock-pause'));continue
        proof=positive(path,4,commands,4,native_pause=name=='pause')
        if name=='pause':proof['diagnostic']=T.pause(path,proof)
        else:proof['diagnostic']=__import__('tsc_readback').verify(path,proof['selection'])
        diagnostics.append(proof)
    launches=len(FAULTS)+len(diagnostics)+len(history)
    return {'status':'PASS','boots':len(FAULTS)+len(diagnostics),'actual_vm_launches':launches,
            'actual_boots':launches+sum(r.get('additional_guest_restarts',0) for r in history),
            'history':history,'proofs':results,'diagnostics':diagnostics}


def snapshot(evidence):
    return V.module('image-snapshot-gate').guest(evidence)


def regression(evidence):
    inherited().graph(evidence);inherited().irq(evidence)
    inherited().inherited().regression(evidence);inherited().statistics(evidence)


def observation(evidence,collecting=True):
    if (evidence/'history/native-statistics-placement.json').exists():
        import tsc_statistics_successor as successor
        declaration=successor.declaration(evidence,collecting)
        controls=successor.controls(declaration)
        target=evidence/'native-statistics-successor-controls.json'
        if collecting and not target.exists():E.write(target,controls)
        E.require(read(target)==controls,'TSC_SUCCESSOR_CONTROLS_CHANGED')
        result=inherited().statistics(evidence,collecting,native_clock=True)
        raw=read(evidence/declaration['directory']/'result.json')
        E.require(raw['candidate_id']==declaration['candidate_id'] and
                  'host_placement' not in raw and raw['vm_id']!=declaration['predecessor']['vm_id'] and
                  raw['boot_id']!=declaration['predecessor']['boot_id'],'TSC_SUCCESSOR_RUNTIME_IDENTITY')
        return {'status':'PASS','declaration':declaration,'functional':result,'controls':controls,
                'predecessor':'REJECTED_INCOMPLETE_CLOSED','timing_acceptance':False}
    if (evidence/'native-statistics-placement.json').exists():
        return V.module('tsc-placement-evidence').verify(evidence)
    return inherited().statistics(evidence,collecting,native_clock=True)


def production_proof(evidence):
    path=evidence/'native-clock-boots/production';raw=read(path/'result.json')
    envelope=V.module('verify-device-mapping-cache').envelope(path,[],4,native_boot=True)
    contract=V.module('memory-observation-gate').absent(evidence/'candidates/production')
    selection=__import__('clocksource_evidence').boot((path/'qemu-serial.log').read_text(),4,4)
    return {'status':'PASS_NATIVE_PRODUCTION','vm_id':raw['vm_id'],'boot_id':raw['boot_id'],
            'candidate_id':raw['candidate_id'],'production':contract,
            'commands':0,'role':'Native production boot and independent state; full registry/payload command roles are separate.',
            'selection':selection,'readback':__import__('tsc_readback').verify(path,selection),
            'ordinary_boot_credit':0,'timing_acceptance':False}


def production(evidence):
    inherited().inherited().production(evidence)
    commands=[]
    plan={'schema':1,'role':'native-production-readback','candidate':'production','cpus':4,
          'profile':'native-tsc','boots':1,'commands':commands,'new_build':False,
          'reason':'Production must execute native TSC. Invasive debugger-dispatched registry/payload checks retain their full inherited roles; this separate native role stops after real boot/worker retirement and reads state without resuming the paused clock.',
          'stop':'One owned boot/readback; no injected calls, reset, replacement or timeout extension.'}
    target=evidence/'native-production-plan.json'
    if target.exists():E.require(read(target)==plan,'TSC_PRODUCTION_PLAN_CHANGED')
    else:E.write(target,plan)
    collect(evidence,'production',evidence/'candidates/production',4,'native-tsc',commands,
            extra=['--production','--native-clock-boot-readback'])
    return production_proof(evidence)
def fixtures(evidence):
    inherited().fixtures(evidence)
    values={}
    for name in ('tsc-fixtures','tsc-readback-fixtures'):
        module=V.module(name)
        marker='native-clock-readback-fixtures.json' if name=='tsc-readback-fixtures' else 'native-clock-fixtures.json'
        values[name]=module.verify(evidence) if (evidence/marker).exists() else module.run(evidence)
    for name,marker in (
        ('cpu-control-identity-fixtures','native-control-identity-fixtures.json'),
        ('tsc-source-binding-fixtures','native-source-binding-fixtures.json'),
        ('tsc-ordering-evidence','native-counter-ordering.json'),
        ('tsc-observer-fixtures','native-observer-fixtures/result.json')):
        module=V.module(name)
        values[name]=module.verify(evidence) if (evidence/marker).exists() else module.run(evidence)
    return {'status':'PASS','proofs':values}


def report(evidence):
    rows=[]
    def check(name,fn):
        try:value=fn();status='PASS';reason=None
        except (ValueError,KeyError,OSError,AssertionError,RuntimeError,subprocess.SubprocessError) as error:
            value=None;status='INCOMPLETE';reason=str(error)
        rows.append({'obligation':name,'status':status,'reason':reason,'proof':value,
                     'replay':'FULL_REPLAY' if status=='PASS' else 'NOT_REPLAYED'})
    check('native-actual-c',lambda:V.module('tsc-host').verify(evidence/'native-clock-host'))
    check('ticket-release-current-or-dependency-controls',lambda:dependency_controls(evidence))
    check('native-codegen-and-production',lambda:codegen(evidence))
    check('native-production-execution',lambda:production_proof(evidence))
    check('image-snapshot-consistency',lambda:V.module('image-snapshot-gate').verify(evidence))
    for name in ('boot','qualification','smp','watchdog','observation'):check(name,lambda name=name:globals()[name](evidence,False))
    check('native-decoder-negatives',lambda:V.module('tsc-fixtures').verify(evidence))
    check('native-byte-readback-negatives',lambda:V.module('tsc-readback-fixtures').verify(evidence))
    check('control-identity-compatibility',lambda:V.module('cpu-control-identity-fixtures').verify(evidence))
    check('native-source-binding-compatibility',lambda:V.module('tsc-source-binding-fixtures').verify(evidence))
    check('native-counter-ordering',lambda:V.module('tsc-ordering-evidence').verify(evidence))
    check('native-observer-compatibility',lambda:V.module('tsc-observer-fixtures').verify(evidence))
    prior=inherited().report(evidence)
    complete=all(r['status']=='PASS' for r in rows) and prior['status']=='READY_FOR_QEMU_REVIEW'
    return {'schema':1,'status':'READY_FOR_QEMU_REVIEW' if complete else 'INCOMPLETE_FUNCTIONAL_VALIDATION',
        'branch':C.BRANCH,'base':C.BASE,'build_input_sha256':E.identity(E.manifest()),
        'obligations':rows,'inherited':prior,'maintainer_approved':4,'total':13,
        'comparison':'OPTIONAL_NOT_MEASURED','physical':'PENDING_PHYSICAL_CAPTURE',
        'independent_reviewer_approval_claimed':False}


def verify(evidence):
    value=report(evidence);E.require(value['status']=='READY_FOR_QEMU_REVIEW','Native clock obligations incomplete');return value


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode',choices=('plan','host','build','qualification','boot','smp','watchdog','observation',
                                      'snapshot','regression','production','fixtures','verify','report','all'))
    parser.add_argument('--evidence',required=True,type=Path);parser.add_argument('--scratch-parent',type=Path)
    args=parser.parse_args();inherited().inherited().environment()
    if args.scratch_parent:__import__('validation_resources').configure_scratch(args.scratch_parent)
    evidence=args.evidence.resolve();evidence.relative_to(E.ROOT/'backups');evidence.mkdir(parents=True,exist_ok=True)
    if args.mode=='all':
        plan(evidence);native=V.module('concurrency-baseline')
        for name in ('host','build','snapshot','qualification','boot','smp','watchdog','observation','regression','production','fixtures'):
            error=native.attempt(evidence,'native-clock-'+name,lambda name=name:globals()[name](evidence))
            if error:break
        value=report(evidence)
    else:value=globals()[args.mode](evidence)
    if args.mode in ('report','verify','all'):
        E.write(evidence/('native-clock-'+args.mode+'-'+__import__('validation_resources').stamp()+'.json'),value)
    print(json.dumps({'mode':args.mode,'status':value.get('status','PASS') if isinstance(value,dict) else 'PASS'}))


if __name__=='__main__':main()
