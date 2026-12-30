#!/usr/bin/env python3
"""Actual causal entry fixture with explicit hosted dispatch/IF/APIC seams."""
import argparse
import importlib.util
import json
from pathlib import Path
import signal

ROOT=Path(__file__).resolve().parent.parent
SOURCE='kernel/src/core/scheduler_entry_test.c'


def producer():
    spec=importlib.util.spec_from_file_location('entry_fixture_runner',ROOT/'scripts/task-state-locks-host.py')
    native=importlib.util.module_from_spec(spec);spec.loader.exec_module(native)
    native.MARKERS['entry']='SCHEDULER_ENTRY_FIXTURE PASS guest_boots=0'
    native.MUTANTS=[
        ('sleep-on-holder',SOURCE,
         '            schedule_voluntary();','            timer_sleep(1);',
         'entry',('migration',),-signal.SIGABRT,'ENTRY_FIXTURE_ASSERT no_sleep_before_holder_admission'),
        ('pinned-holder-allocation',SOURCE,
         'preempt_enable_no_resched();\n    if (prepared) prepared=thread_create_ex_handle',
         '/* Incorrectly retain the observation pin across allocation. */\n    if (prepared) prepared=thread_create_ex_handle',
         'entry',('migration',),-signal.SIGABRT,'ENTRY_FIXTURE_ASSERT holder_creation_is_blockable'),
        ('same-slot-accepted',SOURCE,'after!=before','true','entry',('same-slot',),
         -signal.SIGABRT,'ENTRY_FIXTURE_ASSERT output_commit_only'),
        ('holder-lifecycle-ignored',SOURCE,
         'current.lifecycle_generation==g_stale_entry.holder.lifecycle_generation','true',
         'entry',('holder-lifecycle',),-signal.SIGABRT,'ENTRY_FIXTURE_ASSERT causal_result'),
        ('arrival-lifecycle-ignored',SOURCE,
         'current.lifecycle_generation==g_stale_entry.subject.lifecycle_generation &&\n        scheduler_stale_entry_online(after)',
         'true &&\n        scheduler_stale_entry_online(after)',
         'entry',('arrival-lifecycle',),-signal.SIGABRT,'ENTRY_FIXTURE_ASSERT causal_result'),
        ('arrival-apic-ignored',SOURCE,'smp_cpu_by_slot_const(after)->apic_id==lapic_get_id()',
         'true','entry',('arrival-apic',),-signal.SIGABRT,'ENTRY_FIXTURE_ASSERT causal_result')]

    def inputs():
        paths=[SOURCE,'scripts/scheduler-entry-host.c','scripts/scheduler-entry-host.py',
               'scripts/task-state-locks-host.py']
        paths += [p.relative_to(ROOT).as_posix() for base in ('kernel','shared') for p in (ROOT/base).rglob('*.h')]
        return {p:native.sha(ROOT/p) for p in sorted(set(paths))}

    def compile_arguments(target,mode,binary,mutation=None,source_root=ROOT):
        assert target=='entry'
        return ['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-pthread','-no-pie',
                '-DHOBBYOS_SELFTEST=1','-DHOBBYOS_SCHED_NEGATIVE_STALE_SLOT_CAPTURE',
                '-iquote',str(Path(source_root)/'kernel/src/core'),*native.MODES[mode],
                *(['-DENTRY_SOURCE="'+str(mutation[1])+'"'] if mutation else []),
                'scripts/scheduler-entry-host.c','-o',str(binary)]

    def population():
        cases=('migration','creator-moved','same-slot','holder-lifecycle','arrival-lifecycle','arrival-apic',
               'holder-create','holder-never','holder-incomplete','one-online')
        rows=[]
        for mode in native.MODES:
            rows += [(case+'-'+mode,'entry',mode,(case,),0,None,None) for case in cases]
            rows += [(name+'-'+mode,target,mode,args,status,reason,(source,name+'.c'))
                     for name,source,before,after,target,args,status,reason in native.MUTANTS]
        return rows
    native.inputs=inputs;native.compile_arguments=compile_arguments;native.population=population
    return native


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode',choices=('run','verify'))
    parser.add_argument('--evidence',type=Path,required=True)
    args=parser.parse_args()
    print(json.dumps(getattr(producer(),args.mode)(args.evidence),sort_keys=True))
