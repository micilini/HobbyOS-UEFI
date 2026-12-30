#!/usr/bin/env python3
"""Subject-specific wait witness, using the existing actual-C evidence runner."""
import argparse
import importlib.util
import json
from pathlib import Path
import signal

ROOT=Path(__file__).resolve().parent.parent
COMMAND='kernel/src/shell/commands/cmd_cpulocal.c'
SCENARIOS=('control','peer','own-prepare','semaphore-result','timer-result',
           'snapshot-identity','snapshot-partial','snapshot-refused','first-cause')


def producer():
    spec=importlib.util.spec_from_file_location('local_wait_queue_host',ROOT/'scripts/per-cpu-runqueue-host.py')
    queue=importlib.util.module_from_spec(spec);spec.loader.exec_module(queue)
    native=queue.producer('integration')
    prior_inputs,prior_compile=native.inputs,native.compile_arguments
    native.HARNESS['scheduler']='scripts/cpu-local-locks-host.c'
    native.MARKERS['local-locks']='CPU_LOCAL_LOCKS_HOST PASS'
    units=['kernel/src/core/semaphore.c','kernel/src/core/timers.c',
           'kernel/src/core/task_lifecycle.c','kernel/src/libc/string.c']
    replacements=[
        ('own-generation-ignored','before.wait_generation==after.wait_generation','true','own-prepare'),
        ('semaphore-result-ignored','semaphore_result==TASK_WAIT_RESULT_ERROR','true','semaphore-result'),
        ('timer-result-ignored','timer_result==TASK_WAIT_RESULT_ERROR','true','timer-result'),
        ('snapshot-identity-ignored','value->lifecycle_generation==subject.lifecycle_generation','true','snapshot-identity'),
        ('partial-wait-ignored','!value->wait_active','true','snapshot-partial'),
        ('refusal-ignored','after_valid && locks_running_subject(&after,subject)',
         'locks_running_subject(&after,subject)','snapshot-refused'),
        ('first-cause-overwritten','if (!valid && !*first_failure) *first_failure=stage;',
         'if (!valid) *first_failure=stage;','first-cause'),
    ]
    native.MUTANTS=[(name,COMMAND,before,after,'local-locks',(scenario,),-signal.SIGABRT,
        'TASK_SCHED_ASSERT '+('first_subject_failure_preserved' if name in
        ('first-cause-overwritten','refusal-ignored') else 'local_command_rejects_only_own_admission'))
        for name,before,after,scenario in replacements]

    def inputs():
        rows=prior_inputs()
        for path in [COMMAND,*units,'scripts/cpu-local-locks-host.py',
                     'scripts/per-cpu-runqueue-scheduler-host.c']:
            rows[path]=native.sha(ROOT/path)
        return dict(sorted(rows.items()))

    def compile_arguments(target,mode,binary,mutation=None,source_root=ROOT):
        if target!='local-locks':raise ValueError('LOCAL_LOCK_HOST_TARGET')
        args=prior_compile('scheduler',mode,binary,None,source_root)
        args[1:1]=['-iquote',str(Path(source_root)/'kernel/src/shell/commands')]
        if mutation:
            if mutation[0]!=COMMAND:raise ValueError('LOCAL_LOCK_MUTATION_SUBJECT')
            args[1:1]=['-DLOCAL_COMMAND_IMPLEMENTATION="'+str(mutation[1])+'"']
        index=args.index('-Wl,--gc-sections');args[index:index]=units
        return args

    def population():
        rows=[]
        for mode in native.MODES:
            rows.extend(('local-lock-'+scenario+'-'+mode,'local-locks',mode,(scenario,),0,None,None)
                        for scenario in SCENARIOS)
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
