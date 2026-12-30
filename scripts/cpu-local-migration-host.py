#!/usr/bin/env python3
"""Actual migration command with controlled dispatch and real host threads.

The separate queue scheduler tests prove remote selection and handoff. These
controls prove the command's causal witness, original budget and lifetime.
"""
import argparse
import importlib.util
import json
from pathlib import Path
import signal

ROOT=Path(__file__).resolve().parent.parent


def producer():
    spec=importlib.util.spec_from_file_location('migration_command_native',ROOT/'scripts/task-state-locks-host.py')
    native=importlib.util.module_from_spec(spec);spec.loader.exec_module(native)
    subject=(ROOT/'kernel/src/shell/commands/cmd_cpulocal.c').relative_to(ROOT).as_posix()
    native.HARNESS={'migration-command':(ROOT/'scripts/cpu-local-migration-host.c').relative_to(ROOT).as_posix()}
    native.MARKERS={'migration-command':'CPU_LOCAL_MIGRATION_COMMAND PASS'}
    cases=('smp','up','worker-create','pressure-create','pressure-never','holder-wrong-cpu',
           'holder-identity','pressure-timeout','stale-subject-identity','holder-incomplete',
           'worker-incomplete','origin-resume','release-witness','first-cause',
           'alarm-refused','alarm-claimed','late-completion')
    changes=[
     ('sleeping-pressure-supervisor','bool signaled=armed && sem_wait_interruptible(',
      'timer_sleep(1);bool signaled=armed && sem_wait_interruptible(','smp','supervisor_cannot_sleep_behind_pressure'),
     ('runnable-supervisor','bool signaled=armed && sem_wait_interruptible(',
      'schedule_voluntary();bool signaled=armed && sem_wait_interruptible(','smp','supervisor_withdraws_from_class_selection'),
     ('accept-claimed-alarm','bool complete=signaled && cancelled &&',
      'bool complete=signaled && (cancelled || true) &&','alarm-claimed','ambiguous_completion_quarantines_workspace'),
     ('finish-before-signal','        (void)sem_signal(&g_migration_complete);\n    __atomic_store_n(&worker->done,1,__ATOMIC_RELEASE);',
      '    { __atomic_store_n(&worker->done,1,__ATOMIC_RELEASE); (void)sem_signal(&g_migration_complete); }\n    __atomic_store_n(&worker->done,1,__ATOMIC_RELEASE);',
      'smp','last_sampler_owns_signal_until_return'),
     ('late-success','complete=clock_monotonic_ms()<deadline;',
      'complete=true;','late-completion','ambiguous_completion_quarantines_workspace'),
     ('pressure-creation-omitted','(!ok || !migration_pressure_begin(independent,worker->handle))',
      '(!ok || ((void)migration_pressure_begin,false))','smp','command_accepts_only_complete_valid_population'),
     ('origin-witness-accepted',' && slot!=pressure->origin &&',' && true &&',
      'origin-resume','origin_slot_cannot_be_a_remote_resumption_witness'),
     ('worker-identity-omitted','current.id==worker->handle.id && current.lifecycle_generation==worker->handle.lifecycle_generation &&',
      'true &&','stale-subject-identity','command_accepts_only_complete_valid_population'),
     ('holder-identity-omitted','scheduler_current_task_handle(&current) && current.id==pressure->handle.id &&\n        current.lifecycle_generation==pressure->handle.lifecycle_generation &&',
      'scheduler_current_task_handle(&current) &&','holder-identity','command_accepts_only_complete_valid_population'),
     ('unfinished-holder-not-quarantined','if (!complete || done!=made || !holder_finished) {',
      'if (!complete || done!=made) {','holder-incomplete','unfinished_population_quarantines_workspace'),
     ('pressure-deadline-restarted','    pressure->origin=origin;pressure->subject=subject;',
      '    pressure->deadline_ms=clock_monotonic_ms()+LOCAL_TEST_TIMEOUT_MS;\n    pressure->origin=origin;pressure->subject=subject;',
      'smp','original_deadline_is_not_restarted'),
     ('witness-release-omitted','    __atomic_store_n(&pressure->released,1,__ATOMIC_RELEASE);\n    return valid;',
      '    return valid;','release-witness','valid_witness_releases_origin_pressure'),
     ('pressure-first-cause-overwritten','    uint32_t expected=0;\n    (void)__atomic_compare_exchange_n(&g_migration_pressure.error,&expected,error,false,\n                                     __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);',
      '    __atomic_store_n(&g_migration_pressure.error,error,__ATOMIC_RELEASE);',
      'first-cause','first_pressure_failure_is_preserved'),
    ]
    native.MUTANTS=[(name,subject,before,after,'migration-command',(case,),-signal.SIGABRT,
                    'MIGRATION_COMMAND_ASSERT '+reason) for name,before,after,case,reason in changes]
    previous_inputs=native.inputs

    def inputs():
        rows=previous_inputs()
        for path in [subject,Path(__file__).relative_to(ROOT).as_posix(),
                     'kernel/src/shell/commands/cmd_cpulocal.c']:
            rows[path]=native.sha(ROOT/path)
        return dict(sorted(rows.items()))

    def compile_arguments(target,mode,binary,mutation=None,source_root=ROOT):
        assert target=='migration-command'
        arguments=['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror',
            '-pthread','-no-pie','-ffunction-sections','-fdata-sections',
            '-DHOBBYOS_SELFTEST=1','-DHOBBYOS_LOCK_VALIDATOR=0',
            '-iquote',str(Path(source_root)/'kernel/src/shell/commands'),*native.MODES[mode]]
        if mutation:
            assert mutation[0]==subject
            arguments+=['-DLOCAL_COMMAND_IMPLEMENTATION="'+str(mutation[1])+'"']
        return arguments+[native.HARNESS[target],'-Wl,--gc-sections','-o',str(binary)]

    def population():
        rows=[]
        for mode in native.MODES:
            rows.extend((case+'-'+mode,'migration-command',mode,(case,),0,None,None) for case in cases)
            rows.extend((name+'-'+mode,target,mode,args,status,reason,(path,name+'.c'))
                        for name,path,before,after,target,args,status,reason in native.MUTANTS)
        return rows

    native.inputs,native.compile_arguments,native.population=inputs,compile_arguments,population
    return native


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode',choices=('run','verify'))
    parser.add_argument('--evidence',type=Path,required=True)
    args=parser.parse_args();native=producer()
    if args.mode=='run':native.run(args.evidence)
    print(json.dumps(native.verify(args.evidence),sort_keys=True))
