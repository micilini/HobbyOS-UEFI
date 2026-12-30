#!/usr/bin/env python3
"""Real wake producers using the existing bounded hosted evidence runner."""
import argparse
import importlib.util
import json
from pathlib import Path
import signal

ROOT=Path(__file__).resolve().parent.parent


def producer():
    spec=importlib.util.spec_from_file_location('wake_producer_runner',ROOT/'scripts/task-state-locks-host.py')
    native=importlib.util.module_from_spec(spec);spec.loader.exec_module(native)
    units=['scripts/scheduler-wake-producers-host.c','kernel/src/core/semaphore.c',
           'kernel/src/core/timers.c','kernel/src/core/spinlock.c','kernel/src/core/preempt.c']
    native.MARKERS['wake-producers']='SCHEDULER_WAKE_PRODUCERS PASS cases=3 guest_boots=0'
    native.MARKERS['wake-fixture']='SCHEDULER_WAKE_FIXTURE PASS resident_peer=1 cases=1 guest_boots=0'
    fixture='kernel/src/core/scheduler_wake_test.c'
    source=(ROOT/fixture).read_text()
    rendezvous=source[source.index('        while (!__atomic_load_n(&fixture.observer_running'):
                      source.index('        scheduler_wait_admission_t admission;')]
    native.MUTANTS=[
        ('semaphore-refusal-as-permit',units[1],
         'wake == SCHED_WAKE_FATAL || wake == SCHED_WAKE_REFUSED','wake == SCHED_WAKE_FATAL',
         'wake-producers',('semaphore',),-signal.SIGABRT,
         'WAKE_PRODUCER_ASSERT semaphore_refusal_cannot_add_permit'),
        ('timer-refusal-as-stale',units[2],
         'wake==SCHED_WAKE_REFUSED || wake==SCHED_WAKE_FATAL','wake==SCHED_WAKE_FATAL',
         'wake-producers',('timer',),-signal.SIGABRT,
         'WAKE_PRODUCER_ASSERT timer_refusal_keeps_dispatch_reference'),
        ('fixture-pinned-timer',fixture,rendezvous,rendezvous.replace('schedule_voluntary();','timer_sleep(1);'),
         'wake-fixture',(),-signal.SIGABRT,
         'WAKE_FIXTURE_ASSERT rendezvous_cannot_require_pinned_timer_consumer'),
        ('fixture-sleeping-observer',fixture,rendezvous,'',
         'wake-fixture',(),-signal.SIGABRT,
         'WAKE_FIXTURE_ASSERT resident_observer_before_clockevent_hold')]

    def inputs():
        paths=units+[fixture,'scripts/scheduler-wake-fixture-host.c',
                     'scripts/per-cpu-host-boundary.c','scripts/scheduler-wake-producers-host.py',
                     'scripts/task-state-locks-host.py']
        paths += [p.relative_to(ROOT).as_posix() for base in ('kernel','shared') for p in (ROOT/base).rglob('*.h')]
        return {p:native.sha(ROOT/p) for p in sorted(set(paths))}

    def compile_arguments(target,mode,binary,mutation=None,source_root=ROOT):
        if target=='wake-fixture':
            return ['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-pthread','-no-pie',
                    '-ffunction-sections','-fdata-sections','-DHOBBYOS_SELFTEST=1',
                    '-iquote',str(Path(source_root)/'kernel/src/core'),*native.MODES[mode],
                    *(['-DFIXTURE_SOURCE="'+str(mutation[1])+'"'] if mutation else []),
                    'scripts/scheduler-wake-fixture-host.c','-Wl,--gc-sections','-o',str(binary)]
        assert target=='wake-producers'
        sources=[str(mutation[1]) if mutation and p==mutation[0] else p for p in units]
        return ['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-pthread','-no-pie',
                '-ffunction-sections','-fdata-sections','-DHOBBYOS_PREEMPT_HOST_TEST=1',
                # Avoid interposing the kernel API on libc's POSIX symbols.
                '-Dsem_wait=host_kernel_sem_wait','-Dsem_init=host_kernel_sem_init',
                '-iquote',str(Path(source_root)/'kernel/src/core'),*native.MODES[mode],
                *sources,'-Wl,--gc-sections','-o',str(binary)]

    def population():
        rows=[]
        for mode in native.MODES:
            rows += [('producer-'+case+'-'+mode,'wake-producers',mode,(case,),0,None,None)
                     for case in ('semaphore','timer')]
            rows.append(('fixture-rendezvous-'+mode,'wake-fixture',mode,(),0,None,None))
            rows += [(name+'-'+mode,target,mode,args,status,reason,(path,name+'.c'))
                     for name,path,before,after,target,args,status,reason in native.MUTANTS]
        return rows
    native.inputs=inputs;native.compile_arguments=compile_arguments;native.population=population
    return native


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode',choices=('run','verify'))
    parser.add_argument('--evidence',required=True,type=Path)
    args=parser.parse_args();result=getattr(producer(),args.mode)(args.evidence)
    print(json.dumps(result,sort_keys=True))
