"""Replay exact live timer populations and preserve the quiet check contract."""
import json
import re
import subprocess
import tempfile
from pathlib import Path
import memory_evidence as E
import per_cpu_evidence as V

COMMANDS=['cpulocal migration','synctest check','smpstress 8 0 10000',
          'synctest check-live','synctest check-live','synctest check-live',
          'killtest smpstress-sweep','synctest check','cpulocal check']


def progress(lines):
    records=[];summaries=[]
    for line in lines:
        match=re.fullmatch(r'\[SYNC\]\[LIVE_TIMER\] state=(claimed|absent) index=(\d+) id=(\d+) generation=(\d+)',line)
        if match:records.append((match[1],*map(int,match.groups()[1:])))
        match=re.fullmatch(r'\[SYNC\]\[CHECK_LIVE\] PASS sampled=(\d+) retired=(\d+) polls_before=(\d+) polls_after=(\d+)',line)
        if match:summaries.append(tuple(map(int,match.groups())))
    E.require(len(summaries)==1,'LIVE_TIMER_SUMMARY_COUNT')
    sampled,retired,before,after=summaries[0]
    E.require(0<=sampled<=64 and sampled==retired and after>before,'LIVE_TIMER_PROGRESS')
    claimed=[r[1:] for r in records if r[0]=='claimed'];absent=[r[1:] for r in records if r[0]=='absent']
    E.require(len(claimed)==len(absent)==sampled and [r[0] for r in claimed]==list(range(sampled)) and
              len({r[1:] for r in claimed})==sampled and all(r[1]>0 and r[2]>0 for r in claimed),
              'LIVE_TIMER_POPULATION')
    E.require(sorted(absent)==claimed and len(set(absent))==sampled,'LIVE_TIMER_IDENTITY_RETIREMENT')
    E.require(all(records.index(('claimed',*r))<records.index(('absent',*r)) for r in claimed),
              'LIVE_TIMER_EVENT_ORDER')
    return dict(sampled=sampled,retired=retired,polls_before=before,polls_after=after,identities=claimed)


def controls():
    lines=['[SYNC][LIVE_TIMER] state=claimed index=0 id=7 generation=13',
           '[SYNC][LIVE_TIMER] state=claimed index=1 id=8 generation=14',
           '[SYNC][LIVE_TIMER] state=absent index=1 id=8 generation=14',
           '[SYNC][LIVE_TIMER] state=absent index=0 id=7 generation=13',
           '[SYNC][CHECK_LIVE] PASS sampled=2 retired=2 polls_before=30 polls_after=35']
    progress(lines)
    mutations=[('wrong-generation',lines[:2]+[lines[2].replace('generation=14','generation=15')]+lines[3:],'LIVE_TIMER_IDENTITY_RETIREMENT'),
        ('missing-retirement',lines[:2]+lines[3:],'LIVE_TIMER_POPULATION'),
        ('duplicate-retirement',lines[:3]+[lines[2]]+lines[3:],'LIVE_TIMER_POPULATION'),
        ('no-poll',lines[:-1]+[lines[-1].replace('polls_after=35','polls_after=30')],'LIVE_TIMER_PROGRESS'),
        ('wrong-population',lines[:-1]+[lines[-1].replace('sampled=2','sampled=3')],'LIVE_TIMER_PROGRESS'),
        ('retire-before-claim',[lines[3],*lines[:3],lines[-1]],'LIVE_TIMER_EVENT_ORDER')]
    rejected=[]
    for name,changed,expected in mutations:
        try:progress(changed)
        except ValueError as error:E.require(str(error)==expected,'LIVE_TIMER_WRONG_REJECTION');rejected.append(name)
        else:raise ValueError('LIVE_TIMER_MUTATION_ACCEPTED: '+name)
    source=(E.ROOT/'scripts/test-taskman-v1-soak.sh').read_text()
    adapted=V.module('per-cpu-scheduler').live_timer_adapter(source)
    start=adapted.index('live_timer_workload=0\nchecks(){');end=adapted.index('\n}\n',start)+3
    with tempfile.TemporaryDirectory(prefix='live-timer-adapter-') as temporary:
        script=Path(temporary)/'checks.sh'
        script.write_text('set -eu\nsend_status(){ printf "%s\\n" "$1"; }\ntransport_check(){ :; }\n'+
            adapted[start:end]+'\nchecks\nlive_timer_workload=1\nchecks\nlive_timer_workload=0\nchecks\n')
        proc=subprocess.run(['bash',str(script)],capture_output=True,text=True)
        E.require(proc.returncode==0,'LIVE_TIMER_ADAPTER_EXECUTION')
        observed=[line for line in proc.stdout.splitlines() if line.startswith('synctest ')]
        E.require(observed==['synctest check','synctest check-live','synctest check'],'LIVE_TIMER_ADAPTER_STATES')
    E.require(adapted.count('live_timer_workload=1\nframed_send_launch "smpstress')==1 and
        adapted.count('"[SMP][KILL_SWEEP] PASS workers=$workers"\nlive_timer_workload=0\nchecks\n')==1,
        'LIVE_TIMER_ADAPTER_LIFETIME')
    return dict(status='PASS',record_negatives=rejected,adapter_states=observed,
        original_soak_sha256=E.sha(E.ROOT/'scripts/test-taskman-v1-soak.sh'))


def hosted(output):
    row=json.loads((output/'result.json').read_text())
    E.require(json.loads((output/'source-before.json').read_text())==row['source'],'LIVE_TIMER_HOST_FROZEN_SOURCE')
    E.require(row['status']=='PASS' and row['executions']==3 and row['negative_executions']==6,'LIVE_TIMER_HOST_POPULATION')
    for name,digest in row['source'].items():E.require(E.sha(E.ROOT/name)==digest,'LIVE_TIMER_HOST_SOURCE')
    for command in row['commands']:
        E.require(E.sha(output/command['log'])==command['sha256'],'LIVE_TIMER_HOST_LOG')
        negative=command['name'] not in ('normal','ubsan','asan') and command['kind']=='execute'
        E.require(command['exit_status']==(-6 if negative else 0),'LIVE_TIMER_HOST_STATUS')
    return row


def run(evidence,collect=True):
    area=evidence/'live-timers';area.mkdir(exist_ok=True);host=area/'host'
    successor=None;selection=area/'host-successor.json'
    if selection.exists():
        successor=json.loads(selection.read_text())
        E.require(successor['reason']=='EXECUTOR_HARNESS_SOURCE_OVERLAP' and
            successor['path']=='host-stable' and
            successor['original_host_result_sha256']==E.sha(host/'result.json') and
            successor['original_summary_sha256']==E.sha(area/'result.json') and
            successor['rejection_sha256']==E.sha(area/'host-overlap.json'),
            'LIVE_TIMER_HOST_SUCCESSOR_IDENTITY')
        rejection=json.loads((area/'host-overlap.json').read_text())
        E.require(rejection['original_host_execution_credit']==0 and
                  not rejection['guest_execution_invalidation'],'LIVE_TIMER_HOST_SUCCESSOR_SCOPE')
        host=area/successor['path']
    if not (host/'result.json').exists():
        E.require(collect,'LIVE_TIMER_HOST_MISSING');V.module('test-timer-live-check').run(host)
    host_proof=hosted(host);fixture=controls()
    plan=dict(schema=1,build_inputs=E.identity(E.manifest()),profiles=[['tcg',4],['kvm',8]],
        commands=COMMANDS,boots=2,ordinary_boot_credit=0,progress_deadline_ms=5000,
        authority='Live timer identity progress, strict quiet checks, original dispatch policy.')
    plan_path=area/'plan.json'
    if plan_path.exists():E.require(json.loads(plan_path.read_text())==plan,'LIVE_TIMER_FROZEN_PLAN')
    else:E.require(collect,'LIVE_TIMER_PLAN_MISSING');E.write(plan_path,plan)
    gate=V.module('memory-observation-gate');proofs=[]
    for accel,cpus in plan['profiles']:
        path=area/f'q35-{accel}-smp{cpus}'
        if not path.exists():
            E.require(collect,'LIVE_TIMER_BOOT_MISSING')
            argv=['python3','-B','scripts/memory-qemu.py','--candidate',str(evidence/'candidates/selftest'),
                '--evidence',str(path),'--machine','q35','--accel',accel,'--smp',str(cpus),'--serial-backend','file']
            for command in COMMANDS:argv+=['--command',command]
            gate.run(evidence,'live-timer-'+path.name,argv)
        envelope=V.module('verify-device-mapping-cache').envelope(path,COMMANDS,cpus,'normal',accel)
        foundation=V.module('verify-memory-observation').FOUNDATION;observations=[]
        for row in envelope['commands']:
            segment=foundation.transaction_segment(envelope['serial'].splitlines(),row)
            if row['payload']=='synctest check-live':observations.append(dict(sequence=row['sequence'],**progress(segment)))
            elif row['payload']=='synctest check':
                E.require(any(line.startswith('[SYNC][CHECK] PASS ') and 'timers_claimed=0 ' in line for line in segment),'LIVE_TIMER_QUIET_CHECK')
        E.require(len(observations)==3,'LIVE_TIMER_BOOT_REPETITIONS')
        proofs.append(dict(identity=envelope['identity'],observations=observations,serial_sha256=E.sha(path/'qemu-serial.log')))
    result=dict(status='PASS',boots=2,commands=18,host=host_proof,fixtures=fixture,proofs=proofs,ordinary_boot_credit=0)
    if successor:result['host_successor']=successor
    result=json.loads(E.canonical(result));path=area/('result-stable.json' if successor else 'result.json')
    if path.exists():E.require(json.loads(path.read_text())==result,'LIVE_TIMER_REPLAY_CHANGED')
    else:E.require(collect,'LIVE_TIMER_RESULT_MISSING');E.write(path,result)
    return result
