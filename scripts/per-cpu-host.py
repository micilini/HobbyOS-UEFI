#!/usr/bin/env python3
"""Actual C/GS counter, actual queued lock, sanitizers and causal mutations."""
import argparse
import json
import os
from pathlib import Path
import resource
import subprocess
import tempfile
import memory_evidence as E


def run(directory):
    directory=Path(directory);directory.mkdir(parents=True,exist_ok=False)
    resource.setrlimit(resource.RLIMIT_CORE,(0,0))
    sources=['kernel/src/core/preempt.c','kernel/src/core/spinlock.c',
             'kernel/src/core/preempt.h','kernel/src/core/spinlock.h',
             'kernel/src/core/idt.h','kernel/src/core/interrupts.h',
             'kernel/src/core/interrupt_context.h','kernel/src/core/scheduler.h',
             'kernel/src/core/irq_latency_boundary.h','kernel/src/smp/smp_topology.h',
             'kernel/src/smp/cpu_local.h','scripts/tests/per_cpu_preemption_test.c',
             'scripts/per-cpu-host.py']
    records=[]
    def command(name,argv,expect=0,diagnostic=None):
        proc=subprocess.run(argv,cwd=E.ROOT,capture_output=True,text=True,timeout=90,
            env=dict(os.environ,ASAN_OPTIONS='detect_leaks=1:abort_on_error=1',
                UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1'))
        log=directory/(name+'.log');log.write_text(proc.stdout+proc.stderr)
        row={'name':name,'argv':list(map(str,argv)),'exit_status':proc.returncode,
             'output':log.name,'sha256':E.sha(log),'expected':expect,'diagnostic':diagnostic}
        records.append(row);E.write(directory/(name+'.json'),row)
        if expect=='REJECT':
            E.require(proc.returncode==-6 and diagnostic in proc.stderr,
                      'mutation failed for an unrelated reason: '+name)
        else:E.require(proc.returncode==expect,'actual C command failed: '+name)
        return proc
    base=['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-fno-pie','-no-pie',
          '-DHOBBYOS_IRQ_LATENCY=1','-pthread','-iquote',str(E.ROOT/'kernel/src/core')]
    test=str(E.ROOT/'scripts/tests/per_cpu_preemption_test.c')
    preempt=(E.ROOT/'kernel/src/core/preempt.c').read_text()
    locks=(E.ROOT/'kernel/src/core/spinlock.c').read_text()
    # Inject only a competing word owner between the actual load and CAS. The two
    # original failure branches and counter operations are compiled unchanged.
    key='    uint32_t desired = SPINLOCK_HELD;'
    E.require(locks.count(key)==1,'trylock delivery site')
    delivered=locks.replace(key,key+'\n    extern void per_cpu_host_before_try_cas(spinlock_t *);\n    per_cpu_host_before_try_cas(lock);')
    mutations=[
        ('missing-disable', 'preempt', 'if (replace_count(&count, count + 1u)) return;', 'return;', 'preempt_count()==1'),
        ('missing-underflow','preempt','if (!count) kpanic("Preemption counter underflow");','if (!count) return;','underflow accepted'),
        ('missing-overflow','preempt','if (count == UINT32_MAX) kpanic("Preemption counter overflow");','if (count == UINT32_MAX) return;','overflow accepted'),
        ('intermediate-enable','preempt','bool eligible = !preempt_count()','bool eligible = preempt_count() <= 1u','!mock_if && !area.preempt_count'),
        ('exception-reschedule','preempt',' && !area->exception_depth','', '!area.exception_depth'),
        ('lost-request','preempt','    preempt_enable_no_resched();','    if (preempt_count()>1) cpu_local_self_raw()->need_resched=0;\n    preempt_enable_no_resched();','area.need_resched'),
        ('trylock-leak','locks','        preempt_enable();\n        return 0;','        return 0;','preempt_count()==2'),
        ('early-unlock-enable','locks','    spin_release(lock);\n    preempt_enable();','    preempt_enable();\n    spin_release(lock);','!must_be_unlocked || spinlock_quiescent(must_be_unlocked)'),
        ('double-wrapper','locks','    spin_lock(lock);','    preempt_disable();\n    spin_lock(lock);','preempt_count()==1'),
        ('missing-wait-protection','locks','void spin_lock(spinlock_t *lock)\n{\n#if HOBBYOS_LOCK_VALIDATOR\n    lock_validator_context_guard();\n#endif\n    preempt_disable();','void spin_lock(spinlock_t *lock)\n{','lock && area.preempt_count'),
    ]
    with tempfile.TemporaryDirectory(prefix='hobbyos-per-cpu-c-') as temporary:
        work=Path(temporary);p=work/'preempt.c';l=work/'spinlock.c';p.write_text(preempt);l.write_text(delivered)
        for mode,extra in [('normal',[]),('ubsan',['-fsanitize=undefined']),('asan',['-fsanitize=address'])]:
            binary=work/mode
            command(mode+'-compile',base+extra+['-DHOBBYOS_TEST_CAS_DELIVERY=1',test,str(p),str(l),'-o',str(binary)])
            command(mode+'-execute',[str(binary)])
        for name,source,old,new,reason in mutations:
            text=preempt if source=='preempt' else delivered
            E.require(old in text,'mutation site missing: '+name)
            altered=text.replace(old,new)
            p.write_text(altered if source=='preempt' else preempt)
            l.write_text(altered if source=='locks' else delivered)
            binary=work/name
            command(name+'-compile',base+['-DHOBBYOS_TEST_CAS_DELIVERY=1',test,str(p),str(l),'-o',str(binary)])
            command(name+'-execute',[str(binary)],'REJECT',reason)
    result={'schema':1,'status':'PASS','executions':3,'negative_executions':len(mutations),
        'privilege':'GS set/restored in isolated hosted processes/threads; IF and scheduler delivery substituted',
        'authority':'real counter/lock C and GS instructions; no guest boot or scheduler correctness credit',
        'source':{p:E.sha(E.ROOT/p) for p in sources},'commands':records}
    E.write(directory/'result.json',result)
    return result


if __name__=='__main__':
    parser=argparse.ArgumentParser();parser.add_argument('--evidence',type=Path,required=True)
    args=parser.parse_args();result=run(args.evidence)
    print(json.dumps({k:result[k] for k in ('status','executions','negative_executions')},sort_keys=True))
