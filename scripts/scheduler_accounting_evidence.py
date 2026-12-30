"""Prepare nonperiodic accounting events without changing the native oracle."""
import json
from pathlib import Path
import re
import zlib
import memory_evidence as E

KEY='accounting-irq-ticks'
WORKLOAD='schedtest yield 8 1000000'
COMMANDS=[WORKLOAD,'schedtest async-status 1','accounttest busy 3000',
          'schedtest async-status 1','schedtest async-wait 1 300000']


def bridge():
    return r'''
# The original native async helper owns launch, completion and run chronology.
# Place the unchanged accounting command between its launch and final wait.
accounting_window_active=0
accounting_window_seen=0
accounting_window_args=()
eval "$(declare -f framed_send_complete | sed '1s/framed_send_complete/accounting_native_complete/')"
framed_send_complete(){
  if [[ $1 == 'accounttest busy 3000' && $accounting_window_active == 0 ]]; then
    [[ $accounting_window_seen == 0 ]] || return 1
    accounting_window_seen=1
    accounting_window_active=1
    accounting_window_args=("$@")
    framed_schedtest_async YIELD 'schedtest yield 8 1000000' \
      '[SCHED][STRESS] YIELD_START' '[SCHED][STRESS] YIELD_COMPLETE' 300 stress
    accounting_window_active=0
  elif [[ $1 == 'schedtest async-wait 1 300000' && $accounting_window_active == 1 ]]; then
    accounting_native_complete 'schedtest async-status 1' \
      '[SCHED][ASYNC_STATUS] PASS run=1 kind=YIELD state=RUNNING workers=8 iterations=1000000' 90 stress 0 || return $?
    accounting_native_complete "${accounting_window_args[@]}" || return $?
    accounting_native_complete 'schedtest async-status 1' \
      '[SCHED][ASYNC_STATUS] PASS run=1 kind=YIELD state=RUNNING workers=8 iterations=1000000' 90 stress 0 || return $?
    accounting_native_complete "$@"
  else
    accounting_native_complete "$@"
  fi
}
'''


def read(path):return json.loads(Path(path).read_text())


def original_rejection(path):
    raw=read(path/'result.json');driver=read(path/'scheduler/driver.json')
    serial=(path/'qemu-serial.log').read_text();lines=serial.splitlines()
    journal=[json.loads(line) for line in (path/'scheduler/frames.jsonl').read_text().splitlines()]
    E.require(raw['status']=='FAIL' and raw['cleanup'] and
              raw['error']=='SCHEDULER_NEGATIVE_NATIVE_BODY_FAILED' and
              driver['exit_status']==1 and driver['scenario']=='negative:'+KEY+':fault',
              'ACCOUNTING_ORIGINAL_FAILURE_CLASS')
    E.require(len(journal)==2 and journal[0]['kind']=='before' and journal[1]['kind']=='after' and
              journal[0]['sequence']==journal[1]['sequence']==2 and
              journal[0]['args'][0]=='accounttest busy 3000' and
              journal[1]['value']==1 and journal[1]['args']==['0','GUEST_COMMAND_CONTRACT_FAILURE'],
              'ACCOUNTING_ORIGINAL_REAL_STATUS')
    payload='accounttest busy 3000'
    start='[HARNESS][BEGIN] seq=2';end='[HARNESS][END] seq=2 status=0'
    accept=f'[HARNESS][FRAME] ACCEPT seq=2 crc={zlib.crc32(payload.encode())&0xffffffff:08x} len={len(payload)}'
    E.require(lines.count(accept)==lines.count(start)==lines.count(end)==1 and
              lines.index(accept)<lines.index(start)<lines.index(end),
              'ACCOUNTING_ORIGINAL_FRAME')
    segment='\n'.join(lines[lines.index(start):lines.index(end)+1])
    E.require('[ACCOUNT][BUSY] PASS cpus=1 ' in segment and
              '[ACCOUNT][NEGATIVE] IRQ_TICK_MODEL_DETECTED' not in segment and
              'anomalies=0 finished=1' in segment and
              not re.search(r'PANIC|#PF|#GP|FATAL|MISSED',serial),
              'ACCOUNTING_ORIGINAL_FALSE_NEGATIVE')
    candidate=read(path/'candidate.json')
    E.require(candidate['profile']==['DEBUG_ASSERT=1','SELFTEST=1','SELFTEST_AUTORUN=0',
              'KERNEL_EXTRA_CFLAGS=-DHOBBYOS_ACCOUNT_NEGATIVE_IRQ_TICKS'],
              'ACCOUNTING_ORIGINAL_FAULT_PROFILE')
    return {'path':path.name,'vm_id':raw['vm_id'],'boot_id':raw['boot_id'],
            'candidate_id':raw['candidate_id'],'status':'REJECTED_FALSE_NEGATIVE',
            'handler_status':0,'valid_boot_credit':0,
            'result_sha256':E.sha(path/'result.json'),'serial_sha256':E.sha(path/'qemu-serial.log')}


def path(evidence,key,part):
    suffix='-sustained-switches' if key==KEY else ''
    return evidence/'scheduler-negatives'/(key+'-'+part+suffix)


def completed_preparation_rejection(evidence):
    original=evidence/'scheduler-negatives/accounting-irq-ticks-fault-voluntary-prepared'
    if not original.exists():return None
    raw=read(original/'result.json');serial=(original/'qemu-serial.log').read_text().splitlines()
    rows=[json.loads(line) for line in (original/'scheduler/frames.jsonl').read_text().splitlines()]
    E.require(raw['status']=='FAIL' and raw['cleanup'] and len(rows)==4 and
              [row['args'][0] for row in rows[::2]]==['schedtest yield 8 20000','schedtest async-status 1'] and
              rows[1]['value']==0 and rows[3]['value']==1 and rows[3]['args'][0]=='0',
              'ACCOUNTING_SHORT_PREPARATION_FAILURE')
    complete='[SCHED][STRESS] YIELD_COMPLETE run=1 workers=8 iterations=20000'
    status='[SCHED][ASYNC_STATUS] PASS run=1 kind=YIELD state=PASS workers=8 iterations=20000 remaining=0 migrations=0 mismatches=0 scheduler_violations=0'
    E.require(serial.count(complete)==serial.count(status)==1 and
              serial.index(complete)<serial.index('[HARNESS][BEGIN] seq=3')<serial.index(status) and
              not any('[ACCOUNT][BUSY]' in line for line in serial),
              'ACCOUNTING_SHORT_PREPARATION_CHRONOLOGY')
    return {'path':original.name,'status':'REJECTED_PREPARATION_COMPLETED_BEFORE_PROBE',
            'vm_id':raw['vm_id'],'boot_id':raw['boot_id'],'valid_boot_credit':0,
            'result_sha256':E.sha(original/'result.json'),'serial_sha256':E.sha(original/'qemu-serial.log'),
            'measurement_executed':False}


def plan(evidence):
    original=evidence/'scheduler-negatives'/(KEY+'-fault')
    rejected=original_rejection(original) if original.exists() else None
    value={'schema':1,'build_input_sha256':E.identity(E.manifest()),
           'key':KEY,'macro':'HOBBYOS_ACCOUNT_NEGATIVE_IRQ_TICKS',
           'question':'Fixed 1 ms per accounting event can match elapsed time at a periodic 1 ms cadence. Existing voluntary yields produce nonperiodic events.',
           'native_command':'accounttest busy 3000','native_deadline_seconds':300,
           'native_oracle_changed':False,'preparation_commands':COMMANDS,
           'workers':8,'iterations_per_worker':1000000,'async_deadline_seconds':300,
           'boot_roles':['fault','control'],'maximum_new_boots':2,'retry_count':0,
           'profile':'q35-tcg-smp1','ram':'2G','original_rejection':rejected,
           'producer_sha256':E.sha(Path(__file__)),
           'rejected_preparation':completed_preparation_rejection(evidence),
           'authority':'Functional oracle discrimination. No cadence or speed comparison.'}
    target=evidence/'scheduler-accounting-sustained-switches.json'
    if target.exists():E.require(read(target)==value,'ACCOUNTING_PREPARATION_PLAN_CHANGED')
    else:E.write(target,value)
    return value


def proof(transactions,serial,part):
    E.require([row['payload'] for row in transactions[:5]]==COMMANDS,
              'ACCOUNTING_PREPARATION_SEQUENCE')
    first=transactions[:5]
    E.require([row['handler_status'] for row in first]==[0,0,1 if part=='fault' else 0,0,0],
              'ACCOUNTING_PREPARATION_STATUS')
    segments=[serial[row['begin_line']-1:row['end_line']] for row in first]
    for index in (1,3):
        matches=[line for line in segments[index] if line.startswith('[SCHED][ASYNC_STATUS] ')]
        E.require(len(matches)==1 and re.fullmatch(
            r'\[SCHED\]\[ASYNC_STATUS\] PASS run=1 kind=YIELD state=RUNNING workers=8 iterations=1000000 remaining=[1-8] migrations=0 mismatches=0 scheduler_violations=0',matches[0]),
            'ACCOUNTING_CONCURRENT_POPULATION')
    completed='[SCHED][STRESS] YIELD_COMPLETE run=1 workers=8 iterations=1000000'
    E.require(serial.count(completed)==1 and
              first[2]['end_line']<serial.index(completed)+1<=first[4]['end_line'],
              'ACCOUNTING_WORKER_COMPLETION_ORDER')
    expected='[ACCOUNT][BUSY] '+('FAIL' if part=='fault' else 'PASS')+' cpus=1 '
    E.require(any(line.startswith(expected) for line in segments[2]),
              'ACCOUNTING_NATIVE_RESULT')
    marker='[ACCOUNT][NEGATIVE] IRQ_TICK_MODEL_DETECTED'
    E.require((marker in segments[2])==(part=='fault'),'ACCOUNTING_FAULT_DISCRIMINATION')
    E.require(first[2]['native_timeout_seconds']==300 and first[4]['native_timeout_seconds']==300,
              'ACCOUNTING_NATIVE_DEADLINE')
    return {'status':'PASS','workload':WORKLOAD,'run':1,'workers':8,'iterations':1000000,
            'handler_status':first[2]['handler_status'],'native_oracle_changed':False,
            'completion_line':serial.index(completed)+1,'timing_acceptance':False}
