#!/usr/bin/env python3
"""Bind unchanged TASKMAN scenario bodies to current native VM/candidate roles."""
import argparse
import copy
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile
import time
import zlib
import memory_evidence as E
import per_cpu_evidence as V

PROFILES={'up-tcg':(1,'tcg'),'smp2-tcg':(2,'tcg'),'smp2-kvm':(2,'kvm'),
          'smp4-tcg':(4,'tcg'),'smp4-kvm':(4,'kvm'),'smp8-tcg':(8,'tcg'),
          'smp8-kvm':(8,'kvm'),'quantum1':(2,'tcg'),'quantum7':(8,'tcg'),
          'soak4':(4,'tcg'),'soak8':(8,'kvm')}


def read(path):return json.loads(Path(path).read_text())


def stack_flags(flags):
    """Carry a test macro through the canonical recursive stack target."""
    values=dict(flag.split('=',1) for flag in flags)
    E.require(len(values)==len(flags),'SCHEDULER_STACK_DUPLICATE_FLAG')
    E.require('KERNEL_C_POLICY_FLAGS' not in values,'SCHEDULER_STACK_POLICY_OVERRIDE')
    extra=values.get('KERNEL_EXTRA_CFLAGS','')
    if not extra:return list(flags)
    allowed={'-DHOBBYOS_SCHED_TEST_QUANTUM='+n for n in ('1','7')}
    allowed.update(V.module('per-cpu-scheduler-negatives').extra_flags(case['macro']) for case in
                   V.module('per-cpu-scheduler-negatives').catalog().values() if case['macro'])
    E.require(extra in allowed,'SCHEDULER_STACK_UNKNOWN_TEST_MACRO')
    policy=re.findall(r'^KERNEL_C_POLICY_FLAGS = (.+)$',(E.ROOT/'makefile').read_text(),re.M)
    E.require(len(policy)==1 and all(re.fullmatch(r'-[A-Za-z0-9=-]+',v)
              for v in policy[0].split()),'SCHEDULER_STACK_NONLITERAL_POLICY')
    # stack-check replaces KERNEL_EXTRA_CFLAGS with -fstack-usage. Preserve its
    # test-only macro through the existing policy variable, retaining every
    # canonical option and all target-specific CFLAGS additions. Acceptance
    # still requires byte-identical ELF output from the frozen candidate.
    return [*flags,'KERNEL_C_POLICY_FLAGS='+policy[0]+' '+extra]


def candidate_stack(gate,evidence,candidate):
    path=candidate/'stack-usage.json'
    if not path.exists():
        flags=stack_flags(read(candidate/'candidate.json')['profile'])
        gate.run(evidence,candidate.name+'-stack',['make','stack-check','JOBS=4',*flags])
    verify_candidate_stack(candidate)


def verify_candidate_stack(candidate):
    path=candidate/'stack-usage.json'
    proof=read(path);receipt=Path(proof['command_receipt']);command=read(receipt)
    E.require(E.sha(receipt)==proof['command_sha256'] and command['exit_status']==0 and
              proof['elf_sha256']==E.sha(candidate/'kernel.elf') and
              E.sha(receipt.with_name('stdout.log'))==command['stdout_sha256'] and
              'stack-check: PASS' in receipt.with_name('stdout.log').read_text(),
              'SCHEDULER_STACK_CANDIDATE_PROOF')


def autorun(serial):
    lines=serial.splitlines();start=lines.index('[SELFTEST][AUTORUN] BEGIN')
    end=lines.index('[SELFTEST][AUTORUN] PASS',start)
    helper=(E.ROOT/'scripts/harness-selftest.sh').read_text()
    required=re.search(r'CL13_SELFTEST_REQUIRED_CASES=\(\n(.*?)\n\)',helper,re.S)[1].split()
    required+=['accounting.sleep.'+name for name in ('minimum_deadline','one_ms_granularity',
                                                    'late_is_diagnostic','wait_result','percentiles')]
    with tempfile.TemporaryDirectory(prefix='cpu-local-autorun-') as temporary:
        path=Path(temporary)/'autorun.log';path.write_text('\n'.join(lines[start:end+1])+'\n')
        result=V.module('parse-selftest-log').parse_log(path)
    E.require(result['autorun']=='PASS' and result['case_count']==result['pass']>0 and
        all(result[key]==0 for key in ('fail','skip','p0_fail','p1_fail','p2_fail',
                                      'framing_repairs','line_boundary_violations')),'SCHEDULER_AUTORUN_FAILED')
    cases={c['name']:c['status'] for c in result['cases']}
    E.require(all(cases.get(name)=='PASS' for name in required),'SCHEDULER_AUTORUN_CASE_MISSING')
    return result


def role(name,candidate,smp,accel):
    if name.startswith('negative:'):
        return V.module('per-cpu-scheduler-negatives').role(name,candidate,smp,accel)
    E.require(name in PROFILES and PROFILES[name]==(smp,accel),'SCHEDULER_SCENARIO_PROFILE')
    flags=dict(s.split('=',1) for s in candidate['profile'])
    E.require(flags.get('SELFTEST')==flags.get('SELFTEST_AUTORUN')=='1' and
              flags.get('DEBUG_ASSERT')=='1','SCHEDULER_SCENARIO_BUILD_ROLE')
    expected='-DHOBBYOS_SCHED_TEST_QUANTUM='+name[-1] if name.startswith('quantum') else ''
    E.require(flags.get('KERNEL_EXTRA_CFLAGS','')==expected,'SCHEDULER_SCENARIO_TEST_POLICY')
    # The native readiness helper accepts a complete token prefix, followed
    # by a space. The numeric selftest population is checked by autorun().
    return '[BOOT][TEST_READY] PASS autorun=1'


def completion_bridge():
    # The exact async-wait handler checks the requested run and published final
    # state. Its multi-write human line is not an independent completion oracle.
    # Keep the original launch/run/worker-completion checks in the native caller.
    return r'''
eval "$(declare -f framed_send_complete | sed '1s/framed_send_complete/native_framed_send_complete/')"
framed_send_complete(){
  local completion_family completion_run completion_marker
  if [[ $1 =~ ^(schedtest|synctest)\ async-wait\ ([1-9][0-9]*)\ ([1-9][0-9]*)$ ]]; then
    completion_family=SCHED
    [[ ${BASH_REMATCH[1]} == schedtest ]] || completion_family=SYNC
    completion_run=${BASH_REMATCH[2]}
    completion_marker="[$completion_family][ASYNC_WAIT] PASS run=$completion_run kind="
    if [[ $# -gt 5 || ${5:-0} != 0 || $2 != "$completion_marker"* ||
          ! ${2#"$completion_marker"} =~ ^[A-Z_]+$ ]]; then
      HARNESS_FRAME_LAST_CLASSIFICATION=ASYNC_WAIT_CONTRACT_MISMATCH
      return 1
    fi
    framed_send_status_complete "$1" "${3:-180}" "${4:-normal}" 0 "$2"
  else
    native_framed_send_complete "$@"
  fi
}
'''


def yield_completion_bridge():
    """Observe final publication at the exact wait return, not a human line."""
    original=(E.ROOT/'scripts/harness-framed.sh').read_text()
    body=original.split('framed_schedtest_async(){\n',1)[1].split(
        '\nframed_schedtest_async_negative(){',1)[0]
    replacements={
        '  framed_send_launch "$payload" "$start_prefix" "$timeout" "$profile" 0':
            '  framed_send_launch "$payload" "$start_prefix" "$timeout" "$profile" 0 || return',
        '    "[SCHED][ASYNC_WAIT] PASS run=$run kind=$kind" "$timeout" "$profile" 0':
            '    "[SCHED][ASYNC_WAIT] PASS run=$run kind=$kind" "$timeout" "$profile" 0 || return',
        '  local launch_status timeout_ms completion_marker start_line end_line completion_line':
            '  local launch_status timeout_ms completion_marker start_line end_line completion_line completion_sequence',
        '  framed_wait_marker_after_end "$completion_marker" "$first_line" "$timeout" "$payload"':
            '  completion_sequence=$HARNESS_FRAME_LAST_SEQUENCE\n'
            '  [[ $HARNESS_FRAME_LAST_STATUS == 0 ]] || return 1',
        '  completion_line=$(framed_marker_line "$serial" "$completion_marker" "$first_line")':
            '  completion_line=$(framed_exact_record_line "$serial" '
            '"^\\\\[HARNESS\\\\]\\\\[END\\\\] seq=$completion_sequence status=0$" "$first_line")',
        '  if ((completion_line < end_line)); then\n'
        '    HARNESS_ASYNC_LAST_ORDER=COMPLETE_BEFORE_END\n'
        '  else\n'
        '    HARNESS_ASYNC_LAST_ORDER=END_BEFORE_COMPLETE\n'
        '  fi':
            '  [[ $completion_sequence -gt $launch_sequence && $completion_line -gt $end_line ]] || return 1\n'
            '  HARNESS_ASYNC_LAST_ORDER=OBSERVED_AT_WAIT_RETURN',
        ' completion_line=$completion_line"':
            ' completion_line=$completion_line completion_authority=WAIT_HANDLER_STATUS wait_sequence=$completion_sequence"',
    }
    for old,new in replacements.items():
        E.require(body.count(old)==1,'SCHEDULER_YIELD_ADAPTER_ANCHOR')
        body=body.replace(old,new)
    return '''
eval "$(declare -f framed_schedtest_async | sed '1s/framed_schedtest_async/native_framed_schedtest_async/')"
framed_schedtest_async(){
  if [[ $1 != YIELD ]]; then native_framed_schedtest_async "$@"; return; fi
  if [[ $# != 6 || ! $2 =~ ^schedtest\\ yield\\ ([1-9][0-9]*)\\ ([1-9][0-9]*)$ ||
        $3 != '[SCHED][STRESS] YIELD_START' || $4 != '[SCHED][STRESS] YIELD_COMPLETE' ||
        ! $5 =~ ^[1-9][0-9]*$ || $6 != stress ]]; then
    HARNESS_FRAME_LAST_CLASSIFICATION=YIELD_COMPLETION_CONTRACT_MISMATCH
    return 1
  fi
  framed_schedtest_yield_status "$@"
}
framed_schedtest_yield_status(){
'''+body


def bridge(runtime,artifact,status_authority=False,initial_sequence=1,yield_status=False):
    # The existing transactional transport and async completion implementation
    # remain intact. Only current runtime paths and a raw invocation journal
    # are supplied by this adapter; the parent owns launch/cleanup/QMP identity.
    result='''
serial=%s
hmp=(python3 scripts/qemu_hmp.py --socket %s)
HARNESS_FRAME_SEQUENCE=1
HARNESS_ASYNC_RECORD_LOG=%s
HARNESS_STATUS_RECORD_LOG=%s
export PER_CPU_SHELL_RECORD=%s
framed_boot_sync(){
  [[ -r %s ]] || return 1
  read -r HARNESS_FRAME_QEMU_PID <%s
  kill -0 "$HARNESS_FRAME_QEMU_PID"
}
framed_qemu_alive(){ kill -0 "$HARNESS_FRAME_QEMU_PID" 2>/dev/null; }
start_qemu(){ [[ $1 == "$PER_CPU_SCENARIO_SMP" && $2 == "$PER_CPU_SCENARIO_ACCEL" ]]; }
stop_qemu(){ :; }
harness_lock(){ :; }
harness_unlock(){ :; }
eval "$(declare -f framed_send_transaction | sed '1s/framed_send_transaction/native_framed_send_transaction/')"
framed_send_transaction(){
  local local_sequence=$((HARNESS_FRAME_SEQUENCE+1)) local_before local_rc
  local_before=$(wc -l <"$serial")
  python3 -B scripts/per-cpu-scheduler.py record before "$local_sequence" "$local_before" "$@"
  if native_framed_send_transaction "$@"; then local_rc=0; else local_rc=$?; fi
  python3 -B scripts/per-cpu-scheduler.py record after "$local_sequence" "$local_rc" "${HARNESS_FRAME_LAST_STATUS:-}" "${HARNESS_FRAME_LAST_CLASSIFICATION:-}"
  return "$local_rc"
}
''' % tuple(shlex.quote(str(p)) for p in (runtime/'qemu-serial.log',runtime/'hmp.sock',
        artifact/'async.log',artifact/'status-authority.log',artifact/'frames.jsonl',runtime/'qemu.pid',runtime/'qemu.pid'))
    E.require(initial_sequence in (1,2),'SCHEDULER_INITIAL_SEQUENCE')
    result=result.replace('HARNESS_FRAME_SEQUENCE=1\n',f'HARNESS_FRAME_SEQUENCE={initial_sequence}\n')
    E.require(not yield_status or status_authority,'SCHEDULER_YIELD_REQUIRES_STATUS')
    return result+(completion_bridge() if status_authority else '')+(yield_completion_bridge() if yield_status else '')


def live_timer_adapter(text):
    """Separate live progress from the unchanged strict quiet-queue boundary."""
    anchors={
        'checks(){\n':'live_timer_workload=0\nchecks(){\n',
        '  send_status "synctest check" 90 stress 0 "[SYNC][CHECK] PASS"':
            '  if ((live_timer_workload)); then\n'
            '    send_status "synctest check-live" 90 stress 0 "[SYNC][CHECK_LIVE] PASS"\n'
            '  else\n'
            '    send_status "synctest check" 90 stress 0 "[SYNC][CHECK] PASS"\n'
            '  fi',
        'framed_send_launch "smpstress $workers 0 $smpstress_period_ms"':
            'live_timer_workload=1\nframed_send_launch "smpstress $workers 0 $smpstress_period_ms"',
        '  "[SMP][KILL_SWEEP] PASS workers=$workers"\nchecks\n':
            '  "[SMP][KILL_SWEEP] PASS workers=$workers"\nlive_timer_workload=0\nchecks\n',
    }
    for old,new in anchors.items():
        E.require(text.count(old)==1,'SCHEDULER_LIVE_TIMER_ADAPTER_ANCHOR')
        text=text.replace(old,new)
    return text


def generated(name,artifact,runtime,status_authority=False,initial_sequence=1,live_timers=False,yield_status=False):
    source=E.ROOT/'scripts'/('test-taskman-v1-soak.sh' if name.startswith('soak') else 'test-taskman-v1.sh')
    original=source.read_text();text=original
    line='root=$(cd "$(dirname "$0")/.." && pwd)'
    E.require(text.count(line)==1,'TASKMAN_ADAPTER_ROOT_ANCHOR')
    text=text.replace(line,'root='+shlex.quote(str(E.ROOT)))
    # Output relocation does not replace frozen source hashes or test results.
    relative=artifact.relative_to(E.ROOT).as_posix()
    E.require(not any(c.isspace() for c in relative),'TASKMAN_ADAPTER_OUTPUT_PATH')
    text=text.replace('artifacts/build',relative)
    if name.startswith('soak'):
        if live_timers:text=live_timer_adapter(text)
        for line in ('make kernel-check JOBS=2 SELFTEST=1 SELFTEST_AUTORUN=1 >/dev/null',
                     'make image SELFTEST=1 SELFTEST_AUTORUN=1 >/dev/null'):
            E.require(text.count(line)==1,'TASKMAN_ADAPTER_BUILD_ANCHOR')
            text=text.replace(line,'# Current immutable candidate already built by the native collector.')
        anchor='source scripts/harness-selftest.sh\n'
        E.require(text.count(anchor)==1,'TASKMAN_ADAPTER_RUNTIME_ANCHOR')
        text=text.replace(anchor,anchor+bridge(runtime,artifact,status_authority,initial_sequence,yield_status))
    else:
        anchor='case ${1:-} in\n'
        E.require(text.count(anchor)==1,'TASKMAN_ADAPTER_ENTRY_ANCHOR')
        text=text.split(anchor)[0]+bridge(runtime,artifact,status_authority,initial_sequence,yield_status)
        smp,accel=PROFILES[name]
        if name.startswith('quantum'):
            for command in ('make kernel-check JOBS=2 SELFTEST=1 SELFTEST_AUTORUN=1',
                            'make image SELFTEST=1 SELFTEST_AUTORUN=1'):
                anchor=command+' \\\n    KERNEL_EXTRA_CFLAGS="-DHOBBYOS_SCHED_TEST_QUANTUM=$quantum" >/dev/null'
                E.require(text.count(anchor)==1,'TASKMAN_QUANTUM_BUILD_ANCHOR')
                text=text.replace(anchor,'# The exact native test-only quantum candidate is already frozen.')
            text+='\nensure_ledger\nquantum_one '+name[-1]+' '+str(smp)+'\n'
        else:
            # Keep the original boot-count, subsystem, clean-log and ledger
            # predicates as well as the workload body. Launch/cleanup alone
            # belong to the native parent, through the bridge above.
            text+='\nensure_ledger\nmatrix_one '+name+' '+str(smp)+' '+accel+'\n'
    return source,original,text


def required_yield_wait(name):
    # Earlier complete runs keep their original generated adapters.
    return ((name=='quantum7' and __import__('timer_bases_current').enabled()) or
            (name in ('smp8-tcg','smp8-kvm','quantum1') and __import__('queued_spinlock_current').enabled()))


def drive(name,evidence,runtime,initial_commands=None):
    if name.startswith('negative:'):
        return V.module('per-cpu-scheduler-negatives').drive(name,evidence,runtime)
    initial_commands=initial_commands or ['cpulocal check']
    E.require(initial_commands in (['cpulocal check'],['cpulocal migration','cpulocal check']),
              'SCHEDULER_INITIAL_COMMANDS')
    artifact=evidence/'scheduler';artifact.mkdir()
    yield_status=name.startswith('soak') or required_yield_wait(name)
    source,original,text=generated(name,artifact,runtime,True,len(initial_commands),True,yield_status)
    generated_path=artifact/'current-scenario.sh';generated_path.write_text(text)
    (artifact/'original-scenario.sh').write_text(original)
    env=dict(os.environ,PER_CPU_SCENARIO_SMP=str(PROFILES[name][0]),
        PER_CPU_SCENARIO_ACCEL=PROFILES[name][1],RUNTIME_MANIFEST_FILE=str(artifact/'runtime.sha256'))
    (artifact/'runtime.sha256').write_text(''.join(f"{r['sha256']}  {r['path']}\n" for r in E.manifest()['files']))
    started=time.monotonic_ns()
    args=['bash',str(generated_path)]+([name[-1]] if name.startswith('soak') else [])
    proc=subprocess.run(args,env=env,cwd=E.ROOT)
    result={'schema':1,'scenario':name,'exit_status':proc.returncode,'started_ns':started,
        'finished_ns':time.monotonic_ns(),'source':source.relative_to(E.ROOT).as_posix(),
        'source_sha256':E.sha(source),'generated_sha256':E.sha(generated_path),
        'build_input_sha256':E.identity(E.manifest()),'argv':args,
        'async_wait_status_authority':True,
        'yield_completion_status_authority':yield_status,
        'live_timer_progress':True,
        'initial_commands':initial_commands,
        'adaptation':'Original workload bodies and deadlines; current runtime/output and candidate, exact async status, live timer identity progress between launch and successful sweep; strict quiet timer check elsewhere.'}
    E.write(artifact/'driver.json',result)
    E.require(proc.returncode==0,'SCHEDULER_NATIVE_SCENARIO_FAILED')


def frames(artifact,serial,initial_sequence=1):
    rows=[json.loads(line) for line in (artifact/'frames.jsonl').read_text().splitlines()]
    E.require(rows and len(rows)%2==0,'SCHEDULER_FRAME_JOURNAL_TRUNCATED')
    proofs=[]
    for index in range(0,len(rows),2):
        begin,end=rows[index:index+2];sequence=index//2+initial_sequence+1
        E.require(begin['kind']=='before' and end['kind']=='after' and
                  begin['sequence']==end['sequence']==sequence and begin['ns']<end['ns'],
                  'SCHEDULER_FRAME_JOURNAL_ORDER')
        payload,marker,*extra=begin['args'];timeout=int(extra[0]) if extra else 180
        allowed=(extra[2] if len(extra)>2 else '0').split()
        marker_required=int(extra[3]) if len(extra)>3 else 1
        E.require(end['value']==0 and end['args'][0] in allowed,'SCHEDULER_FRAME_REAL_HANDLER_FAILED')
        lines=serial[begin['value']:]
        accept=f'[HARNESS][FRAME] ACCEPT seq={sequence} crc={zlib.crc32(payload.encode())&0xffffffff:08x} len={len(payload.encode())}'
        start=f'[HARNESS][BEGIN] seq={sequence}';finish=f'[HARNESS][END] seq={sequence} status={end["args"][0]}'
        E.require(lines.count(accept)==lines.count(start)==lines.count(finish)==1 and
                  lines.index(accept)<lines.index(start)<lines.index(finish),'SCHEDULER_FRAME_CRC_ORDER')
        segment=lines[lines.index(start):lines.index(finish)+1]
        E.require(not marker_required or any(marker in line for line in segment),'SCHEDULER_NATIVE_MARKER')
        proofs.append({'sequence':sequence,'payload':payload,'handler_status':int(end['args'][0]),
                       'marker':marker,'begin_line':begin['value']+lines.index(start)+1,
                       'end_line':begin['value']+lines.index(finish)+1,
                       'native_marker_required':bool(marker_required),'native_timeout_seconds':timeout,
                       'deadline_authority':'Unmodified native Bash transaction deadline; host journal is not guest time.'})
    return proofs


def async_records(artifact,serial,transactions,yield_status=False):
    """Bind native completion journals back to raw launch and wait records."""
    waits=[t for t in transactions if re.match(r'^(schedtest|synctest) async-wait ',t['payload'])]
    rows=[]
    for path in sorted(artifact.glob('*async.log')):
        for line in path.read_text().splitlines():
            match=re.fullmatch(r'\[CL13\]\[(ASYNC|SYNC_ASYNC)\] PASS (.*)',line)
            E.require(match is not None,'SCHEDULER_ASYNC_RECORD_SYNTAX')
            values=dict(re.findall(r'(\w+)=([^ ]+)',match[2]))
            rows.append((match[1],values))
    E.require(len(rows)==len(waits),'SCHEDULER_ASYNC_COMPLETION_COVERAGE')
    consumed=set();proofs=[]
    for family,record in rows:
        command='schedtest' if family=='ASYNC' else 'synctest'
        tag='SCHED' if family=='ASYNC' else 'SYNC';kind=record['kind'];run=int(record['run'])
        status_completion=yield_status and tag=='SCHED' and kind=='YIELD'
        required={'kind','run','marker_order','launch_status','completion_status','elapsed_ms',
                  'start_line','end_line','completion_line'}
        if status_completion:required.update(('completion_authority','wait_sequence'))
        E.require(set(record)==required,'SCHEDULER_ASYNC_RECORD_FIELDS')
        key=(tag,run)
        E.require(run>0 and key not in consumed,'SCHEDULER_ASYNC_DUPLICATED_RUN');consumed.add(key)
        start,end,complete=(int(record[k]) for k in ('start_line','end_line','completion_line'))
        E.require(0<start<end<=len(serial) and start<complete<=len(serial),
                  'SCHEDULER_ASYNC_LINE_ORDER')
        prefix='[SCHED][STRESS] YIELD_' if tag=='SCHED' and kind=='YIELD' else f'[{tag}][{kind}] '
        start_marker=prefix+'START';end_marker=prefix+('COMPLETE' if kind=='YIELD' and tag=='SCHED' else 'PASS')
        for at,marker in ([(start,start_marker)] if status_completion else [(start,start_marker),(complete,end_marker)]):
            E.require(re.match(re.escape(marker)+r' run='+str(run)+r'(?: |$)',serial[at-1]) is not None,
                      'SCHEDULER_ASYNC_RUN_IDENTITY')
        launch=[t for t in transactions if t['begin_line']<start<t['end_line']==end]
        E.require(len(launch)==1 and launch[0]['payload'].startswith(command+' ') and
            launch[0]['marker']==start_marker and
            launch[0]['handler_status']==int(record['launch_status']),
            'SCHEDULER_ASYNC_LAUNCH_IDENTITY')
        wait=[t for t in waits if re.fullmatch(command+r' async-wait '+str(run)+r' [1-9][0-9]*',t['payload'])]
        E.require(len(wait)==1 and wait[0]['sequence']>launch[0]['sequence'] and
            wait[0]['marker']==f'[{tag}][ASYNC_WAIT] PASS run={run} kind={kind}' and
            wait[0]['handler_status']==int(record['completion_status'])==0,
            'SCHEDULER_ASYNC_WAIT_IDENTITY')
        if status_completion:
            E.require(record['completion_authority']=='WAIT_HANDLER_STATUS' and
                int(record['wait_sequence'])==wait[0]['sequence'] and complete==wait[0]['end_line'] and
                complete>end and serial[complete-1]==f'[HARNESS][END] seq={wait[0]["sequence"]} status=0',
                'SCHEDULER_YIELD_WAIT_RETURN')
            match=re.fullmatch(r'schedtest yield ([1-9][0-9]*) ([1-9][0-9]*)',launch[0]['payload'])
            E.require(match is not None and serial[start-1]==
                f'[SCHED][STRESS] YIELD_START run={run} workers={match[1]} iterations={match[2]}',
                'SCHEDULER_YIELD_WORKLOAD_IDENTITY')
            order='OBSERVED_AT_WAIT_RETURN'
        else:order='COMPLETE_BEFORE_END' if complete<end else 'END_BEFORE_COMPLETE'
        E.require(record['marker_order']==order,'SCHEDULER_ASYNC_RECORDED_ORDER')
        proofs.append({'family':tag,'kind':kind,'run':run,'start_line':start,'end_line':end,
            'completion_line':complete,'order':order,'launch_sequence':launch[0]['sequence'],
            'wait_sequence':wait[0]['sequence']})
        if status_completion:proofs[-1]['completion_authority']='WAIT_HANDLER_STATUS'
    return proofs


def verify_run(path,name):
    raw=read(path/'result.json');smp,accel=PROFILES[name]
    role(name,read(path/'candidate.json'),smp,accel)
    driver=read(path/'scheduler/driver.json');source=E.ROOT/driver['source']
    initial=driver.get('initial_commands',['cpulocal check'])
    E.require(initial in (['cpulocal check'],['cpulocal migration','cpulocal check']),
              'SCHEDULER_INITIAL_COMMANDS')
    envelope=V.module('verify-device-mapping-cache').envelope(path,initial,smp,'normal',accel)
    E.require(driver['exit_status']==0 and driver['scenario']==name and
              driver['source_sha256']==E.sha(source) and
              driver['generated_sha256']==E.sha(path/'scheduler/current-scenario.sh') and
              driver['build_input_sha256']==E.identity(E.manifest()),'SCHEDULER_DRIVER_IDENTITY')
    # Reconstruct the exact adapter using its original captured locations.
    command=driver['argv'][1];artifact=Path(command).parent
    policy=driver.get('async_wait_status_authority',False)
    E.require(type(policy) is bool,'SCHEDULER_COMPLETION_POLICY')
    live_timers=driver.get('live_timer_progress',False)
    E.require(type(live_timers) is bool,'SCHEDULER_LIVE_TIMER_POLICY')
    yield_status=driver.get('yield_completion_status_authority',False)
    required_wait=required_yield_wait(name)
    E.require(type(yield_status) is bool and (not yield_status or name.startswith('soak') or required_wait)
              and (not required_wait or yield_status),
              'SCHEDULER_YIELD_COMPLETION_POLICY')
    _,original,generated_text=generated(name,artifact,Path(raw['runtime_session'])/'r',policy,len(initial),live_timers,yield_status)
    E.require(original==(path/'scheduler/original-scenario.sh').read_text() and
              generated_text==(path/'scheduler/current-scenario.sh').read_text(),'SCHEDULER_ADAPTER_SCOPE')
    serial=envelope['serial'].splitlines();transactions=frames(path/'scheduler',serial,len(initial))
    if live_timers and name.startswith('soak'):
        live=[]
        for transaction in transactions:
            if transaction['payload']=='synctest check-live':
                live.append(V.module('timer_live_evidence').progress(
                    serial[transaction['begin_line']-1:transaction['end_line']]))
        E.require(len(live)>=10,'SCHEDULER_LIVE_TIMER_COVERAGE')
    asynchronous=async_records(path/'scheduler',serial,transactions,yield_status)
    if required_wait and name.startswith('quantum'):
        quantum_transactions(transactions,smp)
        checks=['synctest check','killtest check'] if name=='quantum1' else ['accounttest check','taskmantest check']
        E.require(len(asynchronous)==1 and asynchronous[0]['completion_authority']=='WAIT_HANDLER_STATUS'
                  and asynchronous[0]['run']==1 and asynchronous[0]['launch_sequence']==5
                  and asynchronous[0]['wait_sequence']==6 and len(transactions)==6
                  and [v['payload'] for v in transactions[-2:]]==checks
                  and all(v['handler_status']==0 for v in transactions),'SCHEDULER_QUANTUM_CLOSURE')
    elif required_wait:
        matrix_yield_transactions(transactions)
        E.require(len(asynchronous)==1 and asynchronous[0]['completion_authority']=='WAIT_HANDLER_STATUS'
                  and asynchronous[0]['run']==1 and asynchronous[0]['launch_sequence']==20
                  and asynchronous[0]['wait_sequence']==21 and len(transactions)==48
                  and transactions[-1]['payload']=='tasktest transport-status'
                  and all(t['handler_status']==0 for t in transactions),
                  'SCHEDULER_MATRIX_YIELD_CLOSURE')
    observations=[]
    if __import__('runqueue_current').enabled():
        for transaction in transactions:
            if re.match(r'^reaptest (?:concurrent-churn|churn|churn-concurrent)(?: |$)',transaction['payload']):
                observations.append(__import__('reap_snapshot_evidence').observation(
                    serial[transaction['begin_line']-1:transaction['end_line']],transaction['payload']))
    selftests=autorun(envelope['serial'])
    E.require(sum('[BOOT][IDLE] PASS' in line for line in serial)==smp and
              sum('[BOOT][CPU_INIT] PASS' in line for line in serial)==smp and
              any('[BOOT][SHELL_READY] PASS' in line for line in serial),
              'SCHEDULER_BOOT_CPU_COVERAGE')
    if name.startswith('soak'):
        log=path/'scheduler'/f'cl13-soak-smp{smp}-{accel}.log'
        native=V.module('verify-taskman-v1-evidence');summary,_=native.summary_record(log,smp,accel)
        factor=2 if smp==8 else 1
        for key,minimum in dict(duration_ms=180000,switches=1000000*factor,creates=10000*factor,
            reaps=10000*factor,kills=5000*factor,taskman=100,ps=500,modal=500*factor,input=100000*factor).items():
            E.require(int(summary[key])>=minimum,'SCHEDULER_SOAK_REQUIRED_WORK: '+key)
        for key in ('heap_drift','global_heap_drift','invariants','faults'):
            E.require(int(summary[key])==0,'SCHEDULER_SOAK_INTEGRITY: '+key)
        E.require(summary['global_heap_pass']==summary['modal_ownership']=='1','SCHEDULER_SOAK_OWNERSHIP')
    else:summary=None
    proof={'status':'PASS','vm_id':raw['vm_id'],'boot_id':raw['boot_id'],'candidate_id':raw['candidate_id'],
        'scenario':name,'transactions':transactions,'async':asynchronous,'soak':summary,'selftests':selftests,
        'serial_sha256':E.sha(path/'qemu-serial.log')}
    if __import__('runqueue_current').enabled():proof['snapshot_observations']=observations
    if len(initial)>1:
        binding,bases=V.boot_binding(envelope['serial'],envelope['topology'],envelope['root'])
        foundation=V.module('verify-memory-observation').FOUNDATION
        preparation=[V.segment_proof(foundation.transaction_segment(serial,row),row['payload'],envelope['topology'],bases)
                     for row in envelope['commands']]
        proof.update(initial_commands=initial,preparation=preparation,bindings=binding)
    return proof


def selected_run(evidence,name):
    original=evidence/'scheduler-runs'/name
    declaration=evidence/'scheduler-boot-successors.json'
    if not declaration.exists():return original,None
    entries=read(declaration)['runs']
    E.require(len({r['scenario'] for r in entries})==len(entries),'SCHEDULER_SUCCESSOR_DUPLICATE')
    selected=next((r for r in entries if r['scenario']==name),None)
    if selected is None:return original,None
    if selected['reason']=='SMP_YIELD_DIAGNOSTIC_INTERLEAVING':
        E.require(__import__('queued_spinlock_current').enabled() and name=='smp8-tcg' and
                  selected['path']=='scheduler-runs/smp8-tcg-yield-status' and
                  E.sha(original/'result.json')==selected['rejected_result_sha256'] and
                  E.sha(original/'qemu-serial.log')==selected['rejected_serial_sha256'],
                  'SCHEDULER_MATRIX_SUCCESSOR_IDENTITY')
        return evidence/selected['path'],matrix_interleaving_rejection(original)
    if selected['reason']=='QUANTUM_YIELD_DIAGNOSTIC_INTERLEAVING':
        E.require(__import__('timer_bases_current').enabled() and name=='quantum7' and
                  selected['path']=='scheduler-runs/quantum7-completion-status' and
                  E.sha(original/'result.json')==selected['rejected_result_sha256'] and
                  E.sha(original/'qemu-serial.log')==selected['rejected_serial_sha256'],
                  'SCHEDULER_QUANTUM_SUCCESSOR_IDENTITY')
        return evidence/selected['path'],quantum_interleaving_rejection(original)
    if selected['reason']=='YIELD_COMPLETION_DIAGNOSTIC_INTERLEAVING':
        E.require(__import__('wake_current').enabled() and name=='soak4' and
                  selected['path']=='scheduler-runs/soak4-completion-status' and
                  E.sha(original/'result.json')==selected['rejected_result_sha256'] and
                  E.sha(original/'qemu-serial.log')==selected['rejected_serial_sha256'],
                  'SCHEDULER_YIELD_SUCCESSOR_IDENTITY')
        return evidence/selected['path'],yield_interleaving_rejection(original)
    if selected['reason']=='HOST_EMULATOR_NATIVE_ABORT':
        E.require(__import__('registry_accounting_current').enabled(),
                  'SCHEDULER_EMULATOR_SUCCESSOR_SCOPE')
        controls=V.module('test-scheduler-emulator-successor').controls(evidence,name)
        controls_name = 'scheduler-quantum-emulator-controls.json' if name == 'quantum1' else 'scheduler-emulator-controls.json'
        E.require(read(evidence/controls_name)==controls,
                  'SCHEDULER_EMULATOR_CONTROL_REPLAY')
        return __import__('scheduler_emulator_rejection').selected(evidence,name,selected)
    if selected['reason']=='FIRST_DISPATCH_NOT_PREPARED':
        E.require(name=='smp8-kvm' and selected['path']=='scheduler-runs/smp8-kvm-dispatch-prepared' and
                  E.sha(original/'result.json')==selected['rejected_result_sha256'] and
                  E.sha(original/'qemu-serial.log')==selected['rejected_serial_sha256'],
                  'SCHEDULER_DISPATCH_SUCCESSOR_IDENTITY')
        diagnosis=V.pending_first_dispatch(original)
        return evidence/selected['path'],dict(diagnosis,path=original.relative_to(evidence).as_posix())
    if selected['reason']=='ASYNC_WAIT_DIAGNOSTIC_INTERLEAVING':
        E.require(name=='smp8-tcg' and selected['path']=='scheduler-runs/smp8-tcg-status-authority' and
                  E.sha(original/'result.json')==selected['rejected_result_sha256'] and
                  E.sha(original/'qemu-serial.log')==selected['rejected_serial_sha256'],
                  'SCHEDULER_STATUS_SUCCESSOR_IDENTITY')
        rejection=interleaving_rejection(original)
        return evidence/selected['path'],rejection
    E.require(selected['reason']=='READINESS_TOKEN_BOUNDARY' and name=='up-tcg' and
              E.sha(original/'result.json')==selected['rejected_result_sha256'] and
              E.sha(original/'qemu-serial.log')==selected['rejected_serial_sha256'],
              'SCHEDULER_SUCCESSOR_REJECTED_INPUT')
    rejected=read(original/'result.json')
    E.require(rejected['status']=='FAIL' and rejected['cleanup'] and
              rejected['error']=='test-ready: exit -15','SCHEDULER_SUCCESSOR_FAILURE_CLASS')
    commands=[json.loads(line) for line in (original/'commands.jsonl').read_text().splitlines()]
    wait=next(r for r in commands if r['name']=='test-ready');argv=wait['argv']
    E.require(argv[argv.index('--marker')+1]=='[BOOT][TEST_READY] PASS autorun=1 selftests=' and
              argv[argv.index('--timeout')+1]=='180' and wait['exit_status']==-15,
              'SCHEDULER_SUCCESSOR_ORIGINAL_WAIT')
    autorun((original/'qemu-serial.log').read_text())
    E.safe(selected['path'])
    E.require(selected['path']=='scheduler-runs/up-tcg-ready-boundary','SCHEDULER_SUCCESSOR_PATH')
    return evidence/selected['path'],{'path':original.relative_to(evidence).as_posix(),
        'vm_id':rejected['vm_id'],'boot_id':rejected['boot_id'],'valid_boot_credit':0,
        'reason':selected['reason']}


def matrix_yield_transactions(transactions):
    E.require(len(transactions)>=19,'SCHEDULER_MATRIX_YIELD_TRUNCATED')
    launch,wait=transactions[17:19]
    E.require(launch['sequence']==20 and launch['payload']=='schedtest yield 8 20000' and
              wait['sequence']==21 and wait['payload']=='schedtest async-wait 1 1200000' and
              launch['handler_status']==wait['handler_status']==0 and
              launch['native_timeout_seconds']==wait['native_timeout_seconds']==1200 and
              launch['native_marker_required'] and not wait['native_marker_required'] and
              launch['marker']=='[SCHED][STRESS] YIELD_START' and
              wait['marker']=='[SCHED][ASYNC_WAIT] PASS run=1 kind=YIELD','SCHEDULER_MATRIX_YIELD_WORKLOAD')


def matrix_interleaving_rejection(original):
    """Prove the exact successful wait followed by an incomplete original scenario."""
    raw=read(original/'result.json')
    folder=original/'scheduler'
    driver=read(folder/'driver.json')
    E.require(raw['status']=='FAIL' and raw['cleanup'] and driver['scenario']=='smp8-tcg' and
              driver['exit_status']==1 and raw['error']=='SCHEDULER_NATIVE_SCENARIO_FAILED' and
              driver['async_wait_status_authority'] and not driver['yield_completion_status_authority']
              and driver['build_input_sha256']==E.identity(E.manifest()) and
              driver['source_sha256']==E.sha(E.ROOT/'scripts/test-taskman-v1.sh') and
              driver['generated_sha256']==E.sha(folder/'current-scenario.sh'),
              'SCHEDULER_MATRIX_REJECTION_CLASS')
    lines=(original/'qemu-serial.log').read_text().splitlines()
    transactions=frames(folder,lines,2)
    matrix_yield_transactions(transactions)
    wait=transactions[-1]
    segment=lines[wait['begin_line']-1:wait['end_line']]
    journal=[json.loads(row) for row in (folder/'frames.jsonl').read_text().splitlines()]
    E.require(len(transactions)==19 and driver['finished_ns']-journal[-1]['ns']>=1200*10**9 and
              (folder/'status-authority.log').read_text().splitlines()==[
                  '[HMP][FRAME] STATUS_AUTHORITY_PASS command=schedtest async-wait 1 1200000 seq=21 status=0 diagnostic_marker=0'] and
              any('[SCHED][STRESS] YIELD_COMPLETE run=[SCHED][ASYNC_WAIT] PASS run=' in line
                  for line in segment) and
              lines.count('[SCHED][STRESS] YIELD_START run=1 workers=8 iterations=20000')==1 and
              not any('[SCHED][STRESS] YIELD_COMPLETE run=1' in line for line in lines) and
              not re.search(r'PANIC|#PF|#GP|FATAL|STRUCTURAL_FAULT|FINISH_FAULT','\n'.join(lines)),
              'SCHEDULER_MATRIX_INTERLEAVING')
    return dict(path='scheduler-runs/'+original.name,vm_id=raw['vm_id'],boot_id=raw['boot_id'],
        valid_boot_credit=0,reason='SMP_YIELD_DIAGNOSTIC_INTERLEAVING',handler_status=0,
        rejected_sequence=21,serial_sha256=E.sha(original/'qemu-serial.log'),
        authority='The completion and wait messages interleaved. The original scenario is incomplete.')


def quantum_transactions(transactions,smp=8):
    E.require(len(transactions)>=4 and [t['payload'] for t in transactions[:4]]==[
              'accounttest sleep-profile-set','tasktest scheduler',
              f'schedtest yield {smp} 20000','schedtest async-wait 1 1200000'] and
              [t['sequence'] for t in transactions[:4]]==[3,4,5,6] and
              [t['native_timeout_seconds'] for t in transactions[:4]]==[1800,180,1200,1200] and
              all(t['handler_status']==0 for t in transactions[:4]) and
              transactions[2]['native_marker_required'] and not transactions[3]['native_marker_required'] and
              transactions[3]['marker']=='[SCHED][ASYNC_WAIT] PASS run=1 kind=YIELD',
              'SCHEDULER_QUANTUM_WORKLOAD')


def quantum_interleaving_rejection(original):
    """Retain the successful wait and the subsequent failed human marker search separately."""
    raw=read(original/'result.json')
    folder=original/'scheduler'
    driver=read(folder/'driver.json')
    E.require(raw['status']=='FAIL' and raw['cleanup'] and driver['scenario']=='quantum7' and
              driver['exit_status']==1 and raw['error']=='SCHEDULER_NATIVE_SCENARIO_FAILED' and
              driver['async_wait_status_authority'] and not driver['yield_completion_status_authority']
              and driver['build_input_sha256']==E.identity(E.manifest()) and
              driver['source_sha256']==E.sha(E.ROOT/'scripts/test-taskman-v1.sh') and
              driver['generated_sha256']==E.sha(folder/'current-scenario.sh'),
              'SCHEDULER_QUANTUM_REJECTION_CLASS')
    lines=(original/'qemu-serial.log').read_text().splitlines()
    transactions=frames(folder,lines,2)
    quantum_transactions(transactions)
    wait=transactions[-1]
    segment=lines[wait['begin_line']-1:wait['end_line']]
    journal=[json.loads(row) for row in (folder/'frames.jsonl').read_text().splitlines()]
    E.require(len(transactions)==4 and driver['finished_ns']-journal[-1]['ns']>=1200*10**9 and
              any('[SCHED][STRESS] YIELD_COMPLETE run=[SCHED][ASYNC_WAIT] PASS run=' in line
                  for line in segment) and
              lines.count('[SCHED][STRESS] YIELD_START run=1 workers=8 iterations=20000')==1 and
              not any('[SCHED][STRESS] YIELD_COMPLETE run=1' in line for line in lines) and
              not re.search(r'PANIC|#PF|#GP|FATAL|STRUCTURAL_FAULT|FINISH_FAULT','\n'.join(lines)),
              'SCHEDULER_QUANTUM_INTERLEAVING')
    return dict(path='scheduler-runs/'+original.name,vm_id=raw['vm_id'],boot_id=raw['boot_id'],
        valid_boot_credit=0,reason='QUANTUM_YIELD_DIAGNOSTIC_INTERLEAVING',handler_status=0,
        rejected_sequence=6,serial_sha256=E.sha(original/'qemu-serial.log'),
        authority='The completion line interleaved after YIELD publication. The original scenario is incomplete.')


def yield_interleaving_rejection(original):
    """Keep the incomplete soak and prove the precise collector refusal."""
    raw=read(original/'result.json');driver=read(original/'scheduler/driver.json')
    E.require(raw['status']=='FAIL' and raw['cleanup'] and driver['scenario']=='soak4' and
              driver['exit_status']==1 and raw['error']=='SCHEDULER_NATIVE_SCENARIO_FAILED',
              'SCHEDULER_YIELD_REJECTION_CLASS')
    lines=(original/'qemu-serial.log').read_text().splitlines()
    transactions=frames(original/'scheduler',lines,2)
    launch,wait=transactions[-2:]
    E.require(launch['sequence']==20 and launch['payload']=='schedtest yield 4 250000' and
              wait['sequence']==21 and wait['payload']=='schedtest async-wait 1 1800000' and
              launch['handler_status']==wait['handler_status']==0 and
              launch['native_timeout_seconds']==wait['native_timeout_seconds']==1800 and
              not wait['native_marker_required'],'SCHEDULER_YIELD_ORIGINAL_TRANSACTION')
    segment=lines[wait['begin_line']-1:wait['end_line']]
    E.require(any('[SCHED][STRESS] YIELD_COMPLETE run=[SCHED][ASYNC_WAIT] PASS run=' in line
                  for line in segment) and
              not any('[SCHED][STRESS] YIELD_COMPLETE run=1' in line for line in lines) and
              not re.search(r'PANIC|#PF|#GP|FATAL|STRUCTURAL_FAULT|FINISH_FAULT','\n'.join(lines)),
              'SCHEDULER_YIELD_DIAGNOSTIC_INTERLEAVING')
    return dict(path='scheduler-runs/'+original.name,vm_id=raw['vm_id'],boot_id=raw['boot_id'],
        valid_boot_credit=0,reason='YIELD_COMPLETION_DIAGNOSTIC_INTERLEAVING',handler_status=0,
        rejected_sequence=21,serial_sha256=E.sha(original/'qemu-serial.log'),
        authority='The exact wait returned success; the original collector rejected the interleaved independent human marker. No complete soak credit.')


def interleaving_rejection(original):
    """Classify the preserved failed boot without granting a complete scenario."""
    raw=read(original/'result.json')
    E.require(raw['status']=='FAIL' and raw['cleanup'] and
              raw['error']=='SCHEDULER_NATIVE_SCENARIO_FAILED','SCHEDULER_STATUS_REJECTION_CLASS')
    lines=(original/'qemu-serial.log').read_text().splitlines()
    rows=[json.loads(line) for line in (original/'scheduler/frames.jsonl').read_text().splitlines()]
    begin,end=rows[-2:];payload='schedtest async-wait 1 1200000'
    E.require(begin['kind']=='before' and end['kind']=='after' and
              begin['sequence']==end['sequence']==20 and begin['args'][0]==payload and
              begin['args'][1]=='[SCHED][ASYNC_WAIT] PASS run=1 kind=YIELD' and
              begin['args'][2:] == ['1200','stress','0','1','0'] and end['value']==1 and
              end['args']==['0','GUEST_COMMAND_CONTRACT_FAILURE'],
              'SCHEDULER_STATUS_ORIGINAL_TRANSACTION')
    accept=f'[HARNESS][FRAME] ACCEPT seq=20 crc={zlib.crc32(payload.encode())&0xffffffff:08x} len={len(payload)}'
    records=[accept,'[HARNESS][BEGIN] seq=20','[HARNESS][END] seq=20 status=0']
    E.require(all(lines.count(line)==1 for line in records) and
              begin['value']<=lines.index(accept)<lines.index(records[1])<lines.index(records[2]),
              'SCHEDULER_STATUS_ORIGINAL_FRAME')
    segment='\n'.join(lines[lines.index(records[1]):lines.index(records[2])+1])
    E.require(begin['args'][1] not in segment and
              '[SCHED][ASYNC_WAIT] PASS run=[REAPER] FREE id=' in segment and
              '20000 remaining=0' in segment and
              lines.count('[SCHED][STRESS] YIELD_COMPLETE run=1 workers=8 iterations=20000')==1 and
              not re.search(r'PANIC|#PF|#GP|FATAL|STRUCTURAL_FAULT|FINISH_FAULT',segment),
              'SCHEDULER_STATUS_DIAGNOSTIC_INTERLEAVING')
    return {'path':'scheduler-runs/'+original.name,'vm_id':raw['vm_id'],'boot_id':raw['boot_id'],
            'valid_boot_credit':0,'reason':'ASYNC_WAIT_DIAGNOSTIC_INTERLEAVING',
            'handler_status':0,'rejected_sequence':20,'serial_sha256':E.sha(original/'qemu-serial.log')}


def run(evidence):
    gate=V.module('memory-observation-gate');runs=[]
    controls=V.module('per-cpu-fixtures').async_status_controls(None)
    control_path=evidence/'local-scheduler-status-fixtures.json'
    if control_path.exists():
        E.require(read(control_path)==controls,'SCHEDULER_STATUS_FIXTURE_REPLAY_CHANGED')
    else:E.write(control_path,controls)
    stack_controls=V.module('per-cpu-fixtures').stack_profile_controls(None)
    stack_control_path=evidence/'local-scheduler-stack-fixtures.json'
    if stack_control_path.exists():
        E.require(read(stack_control_path)==stack_controls,'SCHEDULER_STACK_FIXTURE_REPLAY_CHANGED')
    else:E.write(stack_control_path,stack_controls)
    plan={'schema':1,'profiles':PROFILES,'build_input_sha256':E.identity(E.manifest()),
        'original_sources':{p:E.sha(E.ROOT/p) for p in
            ('scripts/test-taskman-v1.sh','scripts/test-taskman-v1-soak.sh','scripts/test-taskman-v1-negatives.sh')},
        'ordinary_scenarios':7,'quantum_controls':2,'full_soaks':2,
        'negative_roles':43,'native_repetitions_and_deadlines':'Unchanged original scenario bodies.',
        'matrix_boot_credit':0,'timing_comparison':'Separate, optional authority; functional predicates required.'}
    plan=json.loads(E.canonical(plan));plan_path=evidence/'scheduler-local-plan.json'
    if plan_path.exists():E.require(read(plan_path)==plan,'SCHEDULER_FROZEN_PLAN_CHANGED')
    else:E.write(plan_path,plan)
    for name,(smp,accel) in PROFILES.items():
        candidate=evidence/'candidates'/('scheduler-'+name if name.startswith('quantum') else 'scheduler-autorun')
        if not candidate.exists():
            flags=['DEBUG_ASSERT=1','SELFTEST=1','SELFTEST_AUTORUN=1']
            if name.startswith('quantum'):flags+=['KERNEL_EXTRA_CFLAGS=-DHOBBYOS_SCHED_TEST_QUANTUM='+name[-1]]
            before=E.identity(E.manifest())
            attempts=[gate.run(evidence,candidate.name+'-'+target,['make',target,'JOBS=4',*flags]) for target in ('kernel-check','image')]
            gate.save_candidate(candidate,flags,before,attempts)
        candidate_stack(gate,evidence,candidate)
        gate.verify_local_candidate(candidate)
        path,rejected=selected_run(evidence,name)
        if not path.exists():
            gate.run(evidence,'scheduler-'+name,['python3','-B','scripts/memory-qemu.py','--candidate',str(candidate),
                '--evidence',str(path),'--machine','q35','--accel',accel,'--smp',str(smp),'--serial-backend','file',
                '--command','cpulocal migration','--command','cpulocal check','--scheduler-scenario',name])
        proof=verify_run(path,name)
        if rejected and rejected['reason'] in ('HOST_EMULATOR_NATIVE_ABORT','SMP_YIELD_DIAGNOSTIC_INTERLEAVING'):
            __import__('scheduler_emulator_rejection').successor(evidence/'scheduler-runs'/name,path)
        if (path/'scheduler-proof.json').exists():E.require(proof==read(path/'scheduler-proof.json'),'SCHEDULER_REPLAY_CHANGED')
        else:E.write(path/'scheduler-proof.json',proof)
        runs.append({'scenario':name,'path':path.relative_to(evidence).as_posix()})
    index=evidence/'scheduler-runs.json';value={'runs':runs}
    if index.exists():E.require(read(index)==value,'SCHEDULER_RUN_INDEX_CHANGED')
    else:E.write(index,value)
    # Negative candidates are separate from the successful ordinary scenarios.
    V.module('per-cpu-scheduler-negatives').run(evidence)
    return verify(evidence)


def verify(evidence):
    runs=read(evidence/'scheduler-runs.json')['runs'];seen=set();proofs=[];rejected=[]
    E.require({r['scenario'] for r in runs}==set(PROFILES) and len(runs)==len(PROFILES),'SCHEDULER_SCENARIO_COVERAGE')
    for row in runs:
        candidate=evidence/'candidates'/('scheduler-'+row['scenario'] if
            row['scenario'].startswith('quantum') else 'scheduler-autorun')
        verify_candidate_stack(candidate)
        selected,failed=selected_run(evidence,row['scenario'])
        E.require(evidence/row['path']==selected,'SCHEDULER_SELECTED_RUN_CHANGED')
        if failed:rejected.append(failed)
        proof=verify_run(evidence/row['path'],row['scenario']);key=(proof['vm_id'],proof['boot_id'])
        if failed and failed['reason'] in ('HOST_EMULATOR_NATIVE_ABORT','SMP_YIELD_DIAGNOSTIC_INTERLEAVING'):
            __import__('scheduler_emulator_rejection').successor(
                evidence/'scheduler-runs'/row['scenario'],evidence/row['path'])
        E.require(key not in seen,'SCHEDULER_DUPLICATED_BOOT');seen.add(key);proofs.append(proof)
    negatives=V.module('per-cpu-scheduler-negatives').verify(evidence)
    return {'status':'PASS','boots':len(seen),'proofs':proofs,'negatives':negatives,
            'rejected_boots':rejected}


def main():
    if len(sys.argv)>1 and sys.argv[1]=='record':
        _,_,kind,sequence,value,*args=sys.argv
        row={'kind':kind,'sequence':int(sequence),'value':int(value),'args':args,'ns':time.monotonic_ns()}
        with Path(os.environ['PER_CPU_SHELL_RECORD']).open('a') as stream:stream.write(json.dumps(row)+'\n')
        return
    p=argparse.ArgumentParser();p.add_argument('mode',choices=('run','verify'));p.add_argument('--evidence',type=Path,required=True)
    a=p.parse_args();r=globals()[a.mode](a.evidence.resolve());print(json.dumps({'status':r['status'],'boots':r['boots']}))


if __name__=='__main__':main()
