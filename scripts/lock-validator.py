#!/usr/bin/env python3
"""Debug lock obligations composed with the current native validation gates."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

os.environ['LOCK_VALIDATOR_CONTRACT']='lock-validation'
os.environ['PER_CPU_PREEMPTION_CONTRACT']='per-cpu-preemption'
os.environ['HOBBYOS_VALIDATION_CONTRACT']='guarded-kernel-stacks'
import memory_evidence as E
import lock_validator_current as C
import lock_validator_evidence as L
import per_cpu_evidence as V


def read(path):return json.loads(Path(path).read_text())
def inherited():return V.module('per-cpu-area')


def plan(evidence):
    base=inherited().plan(evidence)
    task_state=__import__('task_state_current').enabled()
    instances=__import__('task_state_codegen').layout(False)['lock_instances'] if task_state else 1024
    value={'schema':1,'contract':C.NAME,'base':C.BASE,'base_tree':C.TREE,'branch':C.BRANCH,
        'build_inputs':E.manifest(),'harness_inputs':E.manifest(harness=True),
        'classes':len(L.class_names())-1,'limits':{'classes':64,'instances':instances,'local_entries':32,'irq_depth':16,
                              'graph_edges':4032,'chain_cache':'none'},
        'algorithm':('Serialized graph publication before lock admission; task states use immutable ID/lifecycle order, CPU queues use increasing slots, and the selected-pair try window binds the exact local/source queues.' if __import__('runqueue_current').enabled() else
                     'Serialized graph publication before lock admission; task state uses immutable ID/lifecycle order and a closed selected-pair try window; other classes retain increasing uintptr instance keys.' if task_state else
                     'Serialized graph publication before lock admission; increasing uintptr instance key within class.'),
        'candidate_roles':base['workloads']['role_flags'],
        'debug_flags':{'DEBUG_ASSERT':1,'SELFTEST':1,'LOCK_VALIDATOR':1},
        'production_flags':{'DEBUG_ASSERT':0,'SELFTEST':0,'LOCK_VALIDATOR':0},
        'positive_profiles':base['local_profiles'],'positive_commands':V.focal_commands(evidence),
        'ordinary_boots':39,'ordinary_commands':1014,'native_families':17,
        'destructive':{'profile':'q35-kvm-smp8','ram':'2G','commands':['lockdiag '+n for n in L.FAULTS],
                       'boots':len(L.FAULTS),'timeout_seconds':180,'ordinary_credit':0},
        'statistics_baseline':{'profile':'q35-kvm-smp8','ram':'2G','boots':3,
            'workloads':base['workloads']['command_order'],'snapshots':'Before and after each workload; no resets.',
            'timing_window':'Explicit timing-on before workloads and timing-off after; generation-bound endpoints, validation and counts always enabled.',
            'role':'lock-observed-workloads','comparison':'NOT_AUTHORITATIVE; inherited finite observer-off controls remain separate.',
            'deadline':'Original native launcher/command deadlines; no retry or timeout extension.'},
        'comparison':'OPTIONAL_NOT_MEASURED: no compatible Linux API benchmark; no speedup inferred from diagnostic statistics.',
        'physical':'PENDING_PHYSICAL_CAPTURE','maintainer_approved':3,'total':13,
        'next_implementation':'NOT_AUTHORIZED'}
    path=evidence/'lock-validation-plan.json'
    if path.exists():
        previous=read(path)
        __import__('focal_plan_continuity').verify(previous,value,'positive_commands',V.COMMANDS,
            lambda:inherited().local_dispatch_plan(evidence))
        return previous
    E.write(path,value);return value


def host_proof(directory,kind):
    result=read(directory/'result.json')
    E.require(result['status']=='PASS_ACTUAL_C' and result['executions']==3,'LOCK_HOST_RESULT')
    for p,h in result['inputs'].items():E.require(E.sha(E.ROOT/p)==h,'LOCK_HOST_SOURCE: '+p)
    for row in result['commands']:
        E.require(E.sha(directory/row['log'])==row['sha256'],'LOCK_HOST_COMMAND_BYTES')
        name=row['name'];text=(directory/row['log']).read_text()
        if name.endswith('compile'):E.require(row['exit']==0,'LOCK_HOST_COMPILE')
        elif kind=='graph' and name.split('-execute')[0] in ('normal','ubsan','asan'):
            E.require(row['exit']==0 and text=='PASS actual-C cases=47 exhaustive_graphs=4096 concurrent_threads=8 acquisitions=8000\n',
                      'LOCK_HOST_GRAPH_POPULATION')
        elif kind=='graph':
            case=next(m for m in result['mutants'] if m['name']+'-execute'==name)
            E.require(row['exit']==1 and text.startswith('REJECT '+case['reason']+' line=') and
                      E.sha(directory/case['source'])==case['sha256'],'LOCK_HOST_MUTANT_REASON')
        elif name in {n['name'] for n in result['negatives']}:
            negative=next(n for n in result['negatives'] if n['name']==name)
            E.require(row['exit']==-6 and negative['reason'] in text,'LOCK_HOST_ADAPTER_REJECTION')
        elif name=='timing-exhaustion-execute':
            E.require(row['exit']==0 and text=='PASS timing collection generation exhaustion rejected before publication\n',
                      'LOCK_HOST_TIMING_EXHAUSTION')
        else:
            E.require(row['exit']==0 and text.count('PASS counter:')==text.count('PASS locks:')==
                      text.count('PASS concurrent actual queued lock:')==1,'LOCK_HOST_ADAPTER_POPULATION')
            E.require(text.count('PASS interrupted try: IRQ owner released once, outer CAS acquired without reference leak')==1,
                      'LOCK_HOST_INTERRUPTED_TRY')
            E.require(text.count('PASS timing windows: no disabled clock reads, generation, in-flight exclusion, context, continuous counts')==1,
                      'LOCK_HOST_TIMING_WINDOWS')
    return result


def host(evidence):
    for kind,module in [('graph','lock-graph-tests'),('integration','lock-integration-host')]:
        path=evidence/'lock-host'/kind
        if not path.exists():V.module(module).run(path)
        host_proof(path,kind)
    path=evidence/'lock-host/concurrent-lifetime'
    lifetime=V.module('lock-lifetime-tests')
    lifetime.verify(path) if path.exists() else lifetime.run(path)
    path=evidence/'lock-host/emergency-context'
    boundary=V.module('lock-context-tests')
    boundary.verify(path) if path.exists() else boundary.run(path)
    inherited().host(evidence)


def codegen(evidence,collect=False):
    module=V.module('lock-validator-codegen');results={}
    for role in ('production','debug','selftest','framebuffer-reference','lock-observed-workloads','lock-control-workloads'):
        path=evidence/'lock-codegen'/role;candidate=evidence/'candidates'/role
        if collect and not path.exists():module.run(path,candidate,role!='production')
        results[role]=module.verify(path,candidate,role!='production')
    controls=module.controls();target=evidence/'lock-source-fixtures.json'
    if collect and not target.exists():E.write(target,controls)
    E.require(read(target)==controls,'LOCK_SOURCE_CONTROL_REPLAY')
    return {'status':'PASS','roles':results,'controls':controls}


def build(evidence):
    inherited().build(evidence);return codegen(evidence,True)


def graph(evidence):
    inherited().local_boots(evidence);return inherited().local_proof(evidence)


def irq(evidence,collect=True):
    gate=V.module('memory-observation-gate');verifier=V.module('verify-memory-observation')
    candidate=evidence/'candidates/selftest';results=[];seen=set()
    for kind in L.FAULTS:
        path=evidence/'lock-destructive'/kind
        if not path.exists():
            E.require(collect,'LOCK_DESTRUCTIVE_MISSING: '+kind)
            argv=['python3','-B','scripts/memory-qemu.py','--candidate',str(candidate),'--evidence',str(path),
                  '--machine','q35','--accel','kvm','--smp','8','--serial-backend','file',
                  '--fault-trace','--command','lockdiag '+kind]
            try:gate.run(evidence,'lock-negative-'+kind,argv)
            except RuntimeError:E.require((path/'result.json').exists(),'LOCK_TERMINAL_TRANSPORT')
        raw=read(path/'result.json');key=(raw['vm_id'],raw['boot_id'])
        E.require(key not in seen and raw['cleanup'],'LOCK_TERMINAL_UNIQUE_CLEANUP');seen.add(key)
        proof=verifier.verify_run(path/'qemu-serial.log',failure_experiment='lock-validator-'+kind)
        target=path/'lock-proof.json'
        if collect and not target.exists():E.write(target,proof)
        E.require(read(target)==proof,'LOCK_TERMINAL_REPLAY_CHANGED');results.append(proof)
    return {'status':'PASS','boots':len(results),'proofs':results}


def statistics(evidence,collect=True,native_clock=False):
    native=V.module('concurrency-baseline');gate=V.module('memory-observation-gate')
    candidate=native.measurement_candidate(evidence);commands=['lockdiag timing-on']
    for command in native.workload_spec()['command_order']:
        commands+=['lockdiag stats',command,'lockdiag stats']
    commands+=['lockdiag timing-off']
    if native_clock:E.require(__import__('tsc_current').enabled(),'LOCK_NATIVE_CLOCK_CONTRACT')
    repetitions=1 if native_clock else 3
    results=[];seen=set();calibration_history=None
    if native_clock:
        native_directory,calibration_history=__import__('tsc_statistics_successor').calibration_capture(evidence,commands)
    for repetition in range(1,repetitions+1):
        path=evidence/native_directory if native_clock else evidence/'lock-statistics'/f'q35-kvm-smp8-{repetition}'
        if not path.exists():
            E.require(collect,'LOCK_STATISTICS_BOOT_MISSING')
            argv=['python3','-B','scripts/memory-qemu.py','--candidate',str(candidate),'--evidence',str(path),
                  '--machine','q35','--accel','kvm','--smp','8','--serial-backend','file']
            if native_clock:argv+=['--clock-profile','native-tsc']
            for command in commands:argv+=['--command',command]
            gate.run(evidence,'lock-statistics-'+str(repetition),argv)
        envelope=V.module('verify-device-mapping-cache').envelope(path,commands,8,'normal','kvm')
        if native_clock:__import__('clocksource_evidence').boot(envelope['serial'],8,4)
        raw=read(path/'result.json');key=(raw['vm_id'],raw['boot_id'])
        if calibration_history:
            previous=calibration_history['predecessor']['identity']
            E.require(raw['candidate_id']==previous['candidate_id'] and
                      raw['vm_id']!=previous['vm_id'] and raw['boot_id']!=previous['boot_id'] and
                      'host_placement' not in raw,'TSC_STATISTICS_CALIBRATION_CANDIDATE')
        E.require(key not in seen,'LOCK_STATISTICS_DUPLICATE_BOOT');seen.add(key)
        lines=envelope['serial'].splitlines();observations=[];controls=[]
        foundation=V.module('verify-memory-observation').FOUNDATION
        for row in envelope['commands']:
            segment=foundation.transaction_segment(lines,row)
            if row['payload'] in ('lockdiag timing-on','lockdiag timing-off'):
                controls.append(L.timing_control(segment,row['payload'].endswith('-on')))
            elif row['payload']=='lockdiag stats':observations.append(L.statistics(segment))
            else:
                result=V.module('verify-concurrency-baseline').reduce_workload(segment,row['payload'].split()[1],8,True,
                                                                            native.workload_spec()['wake_batches'])
                E.require(result['coverage_status']=='PASS','LOCK_STATISTICS_WORKLOAD_COVERAGE');observations.append(result)
        E.require(len(controls)==2 and controls[0]['enabled']==1 and controls[0]['collection']==2 and
                  controls[1]['enabled']==0 and controls[1]['collection']==3,'LOCK_STATISTICS_WINDOW')
        for i in range(0,9,3):
            before=observations[i];after=observations[i+2]
            E.require(before['snapshot']['timing']==after['snapshot']['timing']=='enabled' and
                      before['snapshot']['collection']==after['snapshot']['collection']==controls[0]['collection'],
                      'LOCK_STATISTICS_COLLECTION')
            E.require(after['snapshot']['sequence']>before['snapshot']['sequence'],'LOCK_STATISTICS_EPOCH')
            old={r['id']:r for r in before['classes']}
            for row in after['classes']:
                E.require(all(row[k]>=old[row['id']][k] for k in ('attempts','acquired','released','contended',
                          'try_failed','wait_total','wait_max','hold_max')),'LOCK_STATISTICS_RESET')
        proof={'status':'PASS','candidate_id':raw['candidate_id'],'vm_id':raw['vm_id'],'boot_id':raw['boot_id'],
               'observations':observations,'controls':controls,'comparison':'NOT_AUTHORITATIVE','reset':'none; boot epoch',
               'scope':'Whole-boot counts, timing only in the explicit generation-bound window; snapshots bracket workloads and include background/export activity.'}
        target=path/'lock-proof.json'
        if collect and not target.exists():E.write(target,proof)
        E.require(read(target)==proof,'LOCK_STATISTICS_REPLAY_CHANGED');results.append(proof)
    if calibration_history:
        return {'status':'PASS','boots':repetitions,'actual_vm_launches':2,'proofs':results,
                'calibration_history':calibration_history}
    return {'status':'PASS','boots':repetitions,'proofs':results}


def fixtures(evidence):
    inherited().fixtures(evidence)
    result=V.module('lock-validator-fixtures').run(evidence)
    E.write(evidence/'lock-fixtures.json',result);return result


def report(evidence):
    rows=[]
    def check(name,fn):
        try:value=fn();status='PASS';reason=None
        except (ValueError,KeyError,OSError,AssertionError,RuntimeError,subprocess.SubprocessError) as error:
            value=None;status='INCOMPLETE';reason=str(error)
        rows.append({'obligation':name,'status':status,'reason':reason,'proof':value,
                     'replay':'FULL_REPLAY' if status=='PASS' else 'NOT_REPLAYED'})
    check('actual-graph-c',lambda:host_proof(evidence/'lock-host/graph','graph'))
    check('actual-adapter-c',lambda:host_proof(evidence/'lock-host/integration','integration'))
    check('concurrent-lifetime-and-snapshots',lambda:V.module('lock-lifetime-tests').verify(evidence/'lock-host/concurrent-lifetime'))
    check('emergency-context-identity',lambda:V.module('lock-context-tests').verify(evidence/'lock-host/emergency-context'))
    check('debug-and-production-codegen',lambda:codegen(evidence))
    check('terminal-irq-and-order',lambda:irq(evidence,False))
    check('statistics-baseline',lambda:statistics(evidence,False))
    check('causal-decoder-controls',lambda:V.module('lock-validator-fixtures').verify(evidence))
    inherited_report=inherited().report(evidence)
    complete=all(row['status']=='PASS' for row in rows) and inherited_report['status']=='READY_FOR_QEMU_REVIEW'
    return {'schema':1,'status':'READY_FOR_QEMU_REVIEW' if complete else 'INCOMPLETE_FUNCTIONAL_VALIDATION',
            'branch':C.BRANCH,'base':C.BASE,'build_input_sha256':E.identity(E.manifest()),
            'obligations':rows,'inherited':inherited_report,'maintainer_approved':3,'total':13,
            'comparison':'NOT_AUTHORITATIVE','physical':'PENDING_PHYSICAL_CAPTURE',
            'independent_reviewer_approval_claimed':False}


def verify(evidence):
    result=report(evidence);E.require(result['status']=='READY_FOR_QEMU_REVIEW','Lock obligations incomplete');return result


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode',choices=('plan','host','build','graph','irq','handoff','statistics','regression',
                                        'production','fixtures','verify','report','all'))
    parser.add_argument('--evidence',required=True,type=Path);parser.add_argument('--scratch-parent',type=Path)
    args=parser.parse_args();inherited().environment()
    if args.scratch_parent:
        import validation_resources as R
        R.configure_scratch(args.scratch_parent)
    evidence=args.evidence.resolve();evidence.relative_to(E.ROOT/'backups');evidence.mkdir(parents=True,exist_ok=True)
    modes={'handoff':graph,'regression':inherited().regression,'production':inherited().production}
    if args.mode=='all':
        plan(evidence);native=V.module('concurrency-baseline')
        for name in ('host','build','graph','irq','regression','statistics','production','fixtures'):
            error=native.attempt(evidence,'lock-complete-'+name,lambda name=name:modes.get(name,globals().get(name))(evidence))
            if error:break
        result=report(evidence)
    else:result=modes.get(args.mode,globals().get(args.mode))(evidence)
    if args.mode in ('report','verify','all'):
        import validation_resources as R
        E.write(evidence/('lock-'+args.mode+'-'+R.stamp()+'.json'),result)
    print(json.dumps({'mode':args.mode,'status':result.get('status','PASS') if isinstance(result,dict) else 'PASS'}))


if __name__=='__main__':main()
