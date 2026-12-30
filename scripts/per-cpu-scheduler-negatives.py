#!/usr/bin/env python3
"""Run the original TASKMAN negative bodies with current immutable candidates."""
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import time
import memory_evidence as E
import per_cpu_evidence as V
import scheduler_negative_build as B
import scheduler_accounting_evidence as A
import scheduler_fault_build as F

SOURCE='scripts/test-taskman-v1-negatives.sh'


def read(path):return json.loads(Path(path).read_text())


def extra_flags(macro):
    return F.extra_flags(macro) if macro in F.PROFILES else B.extra_flags(macro)


def catalog():
    text=(E.ROOT/SOURCE).read_text();flat=text.replace('\\\n',' ')
    ids=re.search(r'^negative_ids=\(\n(.*?)\n\)',text,re.M|re.S)[1].split()
    rows={}
    for name in ids:
        match=re.search(r'^    '+re.escape(name)+r'\)\s*negative_one (.*?);;',flat,re.M)
        if match:
            args=shlex.split(match[1]);E.require(args[0]=='$1' and len(args)==8,'SCHEDULER_NEGATIVE_ARGUMENTS')
            rows[name]={'macro':args[1],'cpus':int(args[2]),'command':args[3],
                'marker':args[4],'positive_command':args[5],'positive_marker':args[6],
                'timeout':int(args[7]),'function':'negative_one'}
    rows['scheduler-stale-slot']={'macro':'HOBBYOS_SCHED_NEGATIVE_STALE_SLOT_CAPTURE','cpus':4,
        'marker':'[SCHED][NEGATIVE] STALE_SLOT_DETECTED','positive_marker':'[SCHED][CPU_PIN] PASS',
        'function':'negative_scheduler_stale_slot'}
    rows['hpet-torn-read']={'macro':'HOBBYOS_HPET_NEGATIVE_TORN_COUNTER_READ','cpus':1,
        'marker':'[CLOCK][NEGATIVE] TORN_64BIT_COUNTER_READ_DETECTED',
        'positive_marker':'[CLOCK][SELFTEST] HPET_COUNTER_ACCESS_OK','function':'negative_boot_one'}
    rows['clock-sleep-late-diagnostic']={'macro':None,'cpus':1,
        'marker':'[SELFTEST][PASS] accounting.sleep.late_is_diagnostic severity=P0',
        'positive_marker':'[SELFTEST][PASS] accounting.sleep.late_is_diagnostic severity=P0',
        'function':'negative_clock_sleep_diagnostic'}
    E.require(set(ids)==set(rows) and len(ids)==22,'SCHEDULER_NEGATIVE_CATALOG')
    return {name:rows[name] for name in ids}


def identity(name):
    parts=name.split(':');E.require(len(parts)==3 and parts[0]=='negative' and
        parts[2] in ('fault','control'),'SCHEDULER_NEGATIVE_ROLE')
    E.require(parts[1] in catalog(),'SCHEDULER_NEGATIVE_NAME')
    return parts[1],parts[2],catalog()[parts[1]]


def role(name,candidate,smp,accel):
    key,part,case=identity(name);flags=dict(s.split('=',1) for s in candidate['profile'])
    expected_keys={'DEBUG_ASSERT','SELFTEST','SELFTEST_AUTORUN'}
    if part=='fault' and case['macro']:expected_keys.add('KERNEL_EXTRA_CFLAGS')
    E.require(len(flags)==len(candidate['profile']) and set(flags)==expected_keys,
              'SCHEDULER_NEGATIVE_PROFILE_OPTIONS')
    autorun='1' if part=='control' or not case['macro'] else '0'
    E.require((smp,accel)==(case['cpus'],'tcg') and flags.get('DEBUG_ASSERT')=='1' and
        flags.get('SELFTEST')=='1' and flags.get('SELFTEST_AUTORUN')==autorun,
        'SCHEDULER_NEGATIVE_BUILD_PROFILE')
    expected=extra_flags(case['macro']) if part=='fault' and case['macro'] else ''
    E.require(flags.get('KERNEL_EXTRA_CFLAGS','')==expected,'SCHEDULER_NEGATIVE_MACRO')
    return '[BOOT][TEST_READY] PASS autorun='+autorun


def generated(name,artifact,runtime):
    key,part,case=identity(name);source=E.ROOT/SOURCE;original=source.read_text()
    # Keep the original helpers, run_case dispatch and assertions. Split only
    # at the two native VM boundaries; build and identity now belong to the
    # current collector. Every original command remains in its original half.
    text=original.split('negative_ids=(')[0]
    function=case['function'];pattern=r'^'+function+r'\(\)\{\n(.*?)^\}\n'
    match=re.search(pattern,text,re.M|re.S);E.require(match is not None,'SCHEDULER_NEGATIVE_BODY')
    body=match[1]
    if function=='negative_clock_sleep_diagnostic':
        E.require(part=='fault','SCHEDULER_DIAGNOSTIC_DUPLICATE_CONTROL')
        selected=body[:body.index('  checkpoint_negative')]
    else:
        header=body[:body.index('  echo ')]
        starts=list(re.finditer(r'^  start_qemu .*\n',body,re.M))
        E.require(len(starts)==2,'SCHEDULER_NEGATIVE_VM_BOUNDARIES')
        start=starts[0 if part=='fault' else 1].end()
        end=body.index('  stop_qemu\n',start)+len('  stop_qemu\n')
        selected=header+body[start:end]
    replacement=function+'(){\n'+selected+'}\n'
    text=text[:match.start()]+replacement+text[match.end():]
    anchor='root=$(cd "$(dirname "$0")/.." && pwd)'
    E.require(text.count(anchor)==1,'SCHEDULER_NEGATIVE_ROOT_ANCHOR')
    text=text.replace(anchor,'root='+shlex.quote(str(E.ROOT)))
    relative=artifact.relative_to(E.ROOT).as_posix()
    E.require(not any(c.isspace() for c in relative),'SCHEDULER_NEGATIVE_OUTPUT_PATH')
    text=text.replace('artifacts/build',relative)
    text+=V.module('per-cpu-scheduler').bridge(runtime,artifact,status_authority=(key==A.KEY))
    if key==A.KEY:text+=A.bridge()
    text+='\nrun_case '+shlex.quote(key)+"\necho '[CPU_LOCAL_SCHEDULER_NEGATIVE] PASS native_body=1'\n"
    return original,text


def drive(name,evidence,runtime):
    key,part,case=identity(name);artifact=evidence/'scheduler';artifact.mkdir()
    original,text=generated(name,artifact,runtime)
    script=artifact/'current-scenario.sh';script.write_text(text)
    (artifact/'original-scenario.sh').write_text(original)
    subprocess.run(['bash','-n',str(script)],check=True)
    env=dict(os.environ,PER_CPU_SCENARIO_SMP=str(case['cpus']),PER_CPU_SCENARIO_ACCEL='tcg')
    started=time.monotonic_ns();proc=subprocess.run(['bash',str(script)],env=env,cwd=E.ROOT)
    E.write(artifact/'driver.json',{'schema':1,'scenario':name,'exit_status':proc.returncode,
        'source_sha256':E.sha(E.ROOT/SOURCE),'generated_sha256':E.sha(script),
        'build_input_sha256':E.identity(E.manifest()),'started_ns':started,
        'finished_ns':time.monotonic_ns(),'artifact':str(artifact),'runtime':str(runtime),
        'scope':'Original negative/control command body, native deadlines, predicates and transport.'})
    E.require(proc.returncode==0,'SCHEDULER_NEGATIVE_NATIVE_BODY_FAILED')


def verify_run(path,name):
    key,part,case=identity(name);candidate=read(path/'candidate.json')
    role(name,candidate,case['cpus'],'tcg')
    if part=='fault' and case['macro']==B.MACRO:
        B.verify(path.parents[1]/'candidates'/('scheduler-negative-'+key))
    if part=='fault' and case['macro'] in F.PROFILES:
        F.verify(path.parents[1]/'candidates'/('scheduler-negative-'+key),case['macro'])
    envelope=V.module('verify-device-mapping-cache').envelope(path,['cpulocal check'],case['cpus'],'normal','tcg')
    driver=read(path/'scheduler/driver.json')
    E.require(driver['exit_status']==0 and driver['scenario']==name and
        driver['source_sha256']==E.sha(E.ROOT/SOURCE) and
        driver['build_input_sha256']==E.identity(E.manifest()),'SCHEDULER_NEGATIVE_DRIVER_IDENTITY')
    original,text=generated(name,Path(driver['artifact']),Path(driver['runtime']))
    E.require(original==(path/'scheduler/original-scenario.sh').read_text() and
        text==(path/'scheduler/current-scenario.sh').read_text() and
        driver['generated_sha256']==E.sha(path/'scheduler/current-scenario.sh'),
        'SCHEDULER_NEGATIVE_ADAPTER_SCOPE')
    serial=envelope['serial'];lines=serial.splitlines()
    frames=V.module('per-cpu-scheduler').frames(path/'scheduler',lines)
    asynchronous=V.module('per-cpu-scheduler').async_records(path/'scheduler',lines,frames)
    marker=case['marker'] if part=='fault' else case['positive_marker']
    E.require(marker in serial and 'MISSED' not in serial and
        not re.search(r'PANIC|#PF|#GP|FATAL|STRUCTURAL_FAULT|FINISH_FAULT|QEMU exited',serial),
        'SCHEDULER_NEGATIVE_EXPECTED_DIAGNOSIS')
    if part=='control' or not case['macro']:
        # Original autorun validator is consumed again, independently of the
        # recorded shell exit status. Its criteria are not replaced by PASS totals.
        V.module('per-cpu-scheduler').autorun(serial)
    proof={'status':'EXPECTED_REJECTION' if part=='fault' and case['macro'] else 'PASS',
        'scenario':name,'marker':marker,'identity':envelope['identity'],'frames':frames,'async':asynchronous,
        'serial_sha256':E.sha(path/'qemu-serial.log')}
    if key==A.KEY:proof['accounting_preparation']=A.proof(frames,lines,part)
    if key=='scheduler-stale-slot' and part=='fault' and __import__('wake_current').enabled():
        proof['entry_preparation']=__import__('scheduler_entry_evidence').proof(
            frames,lines,envelope['topology'])
    return proof


def run(evidence):
    gate=V.module('memory-observation-gate');cases=catalog();rows=[]
    controls=evidence/'scheduler-negative-build-controls'
    if not controls.exists():B.controls(controls)
    B.verify_controls(controls)
    fault_controls=evidence/'scheduler-fault-build-controls'
    if not fault_controls.exists():F.controls(fault_controls)
    F.verify_controls(fault_controls)
    A.plan(evidence)
    plan={'schema':1,'source_sha256':E.sha(E.ROOT/SOURCE),
        'cases':cases,'build_input_sha256':E.identity(E.manifest()),'roles':43,
        'note':'21 negative candidates with distinct positive-control boots; one nonmutating diagnostic boot.'}
    plan_path=evidence/'scheduler-negative-plan.json'
    if plan_path.exists():E.require(read(plan_path)==plan,'SCHEDULER_NEGATIVE_PLAN_CHANGED')
    else:E.write(plan_path,plan)
    for key,case in cases.items():
        for part in (('fault','control') if case['macro'] else ('fault',)):
            candidate=evidence/'candidates'/('scheduler-negative-'+key if part=='fault' and case['macro'] else 'scheduler-autorun')
            if not candidate.exists():
                flags=['DEBUG_ASSERT=1','SELFTEST=1','SELFTEST_AUTORUN=0','KERNEL_EXTRA_CFLAGS='+extra_flags(case['macro'])]
                before=E.identity(E.manifest())
                attempts=[gate.run(evidence,candidate.name+'-'+target,['make',target,'JOBS=4',*flags])
                          for target in ('kernel-check','image')]
                gate.save_candidate(candidate,flags,before,attempts)
            V.module('per-cpu-scheduler').candidate_stack(gate,evidence,candidate)
            if part=='fault' and case['macro']==B.MACRO:B.verify(candidate)
            if part=='fault' and case['macro'] in F.PROFILES:F.verify(candidate,case['macro'])
            gate.verify_local_candidate(candidate)
            path=A.path(evidence,key,part);name='negative:'+key+':'+part
            if not path.exists():gate.run(evidence,'scheduler-'+key+'-'+part,
                ['python3','-B','scripts/memory-qemu.py','--candidate',str(candidate),'--evidence',str(path),
                 '--machine','q35','--accel','tcg','--smp',str(case['cpus']),'--serial-backend','file',
                 '--command','cpulocal check','--scheduler-scenario',name])
            proof=verify_run(path,name)
            if (path/'scheduler-proof.json').exists():E.require(proof==read(path/'scheduler-proof.json'),'SCHEDULER_NEGATIVE_REPLAY_CHANGED')
            else:E.write(path/'scheduler-proof.json',proof)
            rows.append({'scenario':name,'path':path.relative_to(evidence).as_posix()})
    index=evidence/'scheduler-negative-runs.json';value={'runs':rows}
    if index.exists():E.require(read(index)==value,'SCHEDULER_NEGATIVE_RUN_INDEX_CHANGED')
    else:E.write(index,value)
    return verify(evidence)


def verify(evidence):
    build_controls=B.verify_controls(evidence/'scheduler-negative-build-controls')
    fault_controls=F.verify_controls(evidence/'scheduler-fault-build-controls')
    accounting_plan=A.plan(evidence)
    rows=read(evidence/'scheduler-negative-runs.json')['runs'];seen=set();names=set();proofs=[]
    expected={'negative:'+key+':'+part for key,case in catalog().items()
              for part in (('fault','control') if case['macro'] else ('fault',))}
    E.require({r['scenario'] for r in rows}==expected and len(rows)==43,'SCHEDULER_NEGATIVE_COVERAGE')
    for row in rows:
        key,part,case=identity(row['scenario'])
        candidate=evidence/'candidates'/('scheduler-negative-'+key if part=='fault' and
                                        case['macro'] else 'scheduler-autorun')
        V.module('per-cpu-scheduler').verify_candidate_stack(candidate)
        E.require(evidence/row['path']==A.path(evidence,key,part),'SCHEDULER_NEGATIVE_SELECTED_PATH')
        proof=verify_run(evidence/row['path'],row['scenario']);boot_identity=proof['identity']
        key=(boot_identity['vm_id'],boot_identity['boot_id']);E.require(key not in seen,'SCHEDULER_NEGATIVE_DUPLICATED_BOOT')
        seen.add(key);proofs.append(proof)
        E.require(proof==read(evidence/row['path']/'scheduler-proof.json'),'SCHEDULER_NEGATIVE_REPLAY_CHANGED')
    return {'status':'PASS','boots':43,'negative_cases':22,'positive_controls':21,
            'build_controls':build_controls,'fault_build_controls':fault_controls,'proofs':proofs,
            'accounting_preparation':accounting_plan,
            'rejected_boots':[row for row in (accounting_plan['original_rejection'],
                                             accounting_plan['rejected_preparation']) if row]}
