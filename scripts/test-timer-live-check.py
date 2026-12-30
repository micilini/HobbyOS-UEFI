#!/usr/bin/env python3
"""Compile the real timer/check code and reject causal source mutations."""
import argparse
import json
import os
from pathlib import Path
import resource
import subprocess
import tempfile
import memory_evidence as E


def run(output):
    output=Path(output);output.mkdir(parents=True,exist_ok=False)
    resource.setrlimit(resource.RLIMIT_CORE,(0,0))
    timer=E.ROOT/'kernel/src/core/timers.c'
    handler=E.ROOT/'kernel/src/shell/commands/cmd_synctest.c'
    sources=[str(p.relative_to(E.ROOT)) for p in (timer,handler)] + [
        'kernel/src/core/timers.h','scripts/tests/timer_live_check_test.c','scripts/test-timer-live-check.py',
        'kernel/src/core/spinlock.c','kernel/src/core/preempt.c','scripts/per-cpu-host-boundary.c']
    frozen={p:E.sha(E.ROOT/p) for p in sources}
    E.write(output/'source-before.json',frozen)
    mutations=[
        ('wrong-generation','timer','out[used++] = node->handle;',
         'out[used] = node->handle; out[used++].generation++;','snapshot[i].generation == handles[i + 1].generation'),
        ('truncate-capacity','timer','valid = false;\n            break;',
         'break;','!timers_test_claimed_handles(snapshot, 1, &count) && count == 0'),
        ('skip-retirement','handler','if (absent == *sampled) {','if (true) {','host_sync_check_live() == 0 && callbacks == 8 && freed == 8'),
        ('skip-completion','handler','event.software_timer_polls > absent_poll',
         'event.software_timer_polls >= absent_poll','missing completion poll accepted'),
        ('quiet-queue-relaxed','handler','(!quiescent || timers.claimed_now == 0)',
         '(quiescent || timers.claimed_now == 0)','host_sync_check() == 1'),
        ('skip-test-clean','handler','timers_validate() && test_clean &&',
         'timers_validate() && (test_clean || !quiescent) &&','active laboratory state accepted'),
    ]
    commands=[]
    with tempfile.TemporaryDirectory(prefix='hobbyos-live-timer-') as temporary:
        work=Path(temporary)
        def compile_run(name,flags,mutation=None):
            t=timer.read_text();h=handler.read_text()
            if mutation:
                _,target,old,new,_=mutation
                text=t if target=='timer' else h
                E.require(text.count(old)==1,'LIVE_TIMER_MUTATION_SITE: '+name)
                text=text.replace(old,new)
                if target=='timer':t=text
                else:h=text
            # Includes keep the original quote-include directories. Test-only
            # access exposes state but does not replace the compiled algorithm.
            tp=work/'timers.c';hp=work/'handler.c'
            tp.write_text(t+'\nvoid host_timer_bad_state(bool bad) { timer_node_t *n=list_entry(g_timer_bases[0].claimed.next,timer_node_t,node); n->state=bad?TIMER_NODE_PENDING:TIMER_NODE_CLAIMED; }\n')
            hp.write_text(h+'\nint host_sync_check(void){return run_check();}\nint host_sync_check_live(void){return run_check_live();}\nvoid host_sync_active(bool active){g_any_test_running=active;}\n')
            binary=work/name
            argv=['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-fno-pie','-no-pie','-pthread',
                '-ffunction-sections','-fdata-sections','-Wl,--gc-sections','-DHOBBYOS_SELFTEST=1',
                '-DHOBBYOS_PREEMPT_HOST_TEST=1','-I'+str(E.ROOT/'kernel/src'),
                '-iquote',str(timer.parent),'-iquote',str(handler.parent),*flags,
                str(E.ROOT/'scripts/tests/timer_live_check_test.c'),str(tp),str(hp),
                str(E.ROOT/'kernel/src/core/spinlock.c'),str(E.ROOT/'kernel/src/core/preempt.c'),
                str(E.ROOT/'scripts/per-cpu-host-boundary.c'),'-o',str(binary)]
            for kind,args in [('compile',argv),('execute',[str(binary)])]:
                proc=subprocess.run(args,cwd=E.ROOT,capture_output=True,text=True,timeout=90,
                    env=dict(os.environ,ASAN_OPTIONS='detect_leaks=1:abort_on_error=1',UBSAN_OPTIONS='halt_on_error=1'))
                log=output/(name+'-'+kind+'.log');log.write_text(proc.stdout+proc.stderr)
                row=dict(name=name,kind=kind,argv=args,exit_status=proc.returncode,log=log.name,sha256=E.sha(log))
                commands.append(row);E.write(output/(name+'-'+kind+'.json'),row)
                if mutation and kind=='execute':
                    E.require(proc.returncode==-6 and mutation[-1] in proc.stderr,'LIVE_TIMER_WRONG_NEGATIVE: '+name)
                else:
                    E.require(proc.returncode==0,'LIVE_TIMER_COMMAND_FAILED: '+name+'-'+kind)
                    if kind=='execute':E.require('PASS_ACTUAL_C_LIVE_TIMER_CHECK cases=5' in proc.stdout,'LIVE_TIMER_CASES')
        for name,flags in [('normal',[]),('ubsan',['-fsanitize=undefined','-fno-sanitize-recover=all']),('asan',['-fsanitize=address'])]:
            compile_run(name,flags)
        for row in mutations:compile_run(row[0],[],row)
    E.require(frozen=={p:E.sha(E.ROOT/p) for p in sources},'LIVE_TIMER_HOST_INPUT_CHANGED_DURING_EXECUTION')
    result=dict(schema=1,status='PASS',executions=3,cases_per_execution=5,negative_executions=len(mutations),
        source=frozen,commands=commands,
        authority='Actual timer/check C; allocation, event delivery and scheduler invariant service are hosted. No guest credit.')
    E.write(output/'result.json',result);return result


if __name__=='__main__':
    parser=argparse.ArgumentParser();parser.add_argument('--evidence',type=Path,required=True)
    result=run(parser.parse_args().evidence)
    print(json.dumps({k:result[k] for k in ('status','executions','negative_executions')}))
