#!/usr/bin/env python3
"""Bounded stale-intent and storage-retirement controls using actual C."""
import argparse
import importlib.util
import json
from pathlib import Path
import signal

ROOT=Path(__file__).resolve().parent.parent


def producer():
    spec=importlib.util.spec_from_file_location('wake_lifetime_native',ROOT/'scripts/per-cpu-runqueue-host.py')
    module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
    native=module.producer('integration');previous_inputs=native.inputs
    native.HARNESS['scheduler']='scripts/scheduler-wake-lifetime-host.c'
    native.MARKERS['scheduler']='SCHEDULER_WAKE_LIFETIME PASS'
    checks=[('task','intent->owner.id==task->id'),
            ('lifecycle','intent->owner.lifecycle_generation==task->lifecycle_generation'),
            ('wait','intent->wait_generation==task->wait_generation'),
            ('sequence','intent->sequence==task->wake_count'),
            ('queue_generation','intent->source_generation==task->runqueue_generation'),
            ('reason','intent->reason==task->wake_reason')]
    native.MUTANTS=[('intent-'+name+'-unchecked',native.SCHEDULER,before,'true',
        'scheduler',('stale-intent',),-signal.SIGABRT,
        'TASK_SCHED_ASSERT stale_intent_'+name+'_rejected') for name,before in checks]

    def inputs():
        value=previous_inputs()
        for name in ('scripts/scheduler-wake-lifetime-host.py','scripts/scheduler-wake-lifetime-host.c',
                     'scripts/per-cpu-runqueue-scheduler-host.c'):
            value[name]=native.sha(ROOT/name)
        return dict(sorted(value.items()))

    def population():
        rows=[]
        for mode in native.MODES:
            rows += [(case+'-'+mode,'scheduler',mode,(case,),0,None,None)
                     for case in ('stale-intent','retired-identity')]
            rows += [(name+'-'+mode,target,mode,args,status,reason,(source,name+'.c'))
                     for name,source,before,after,target,args,status,reason in native.MUTANTS]
        return rows
    native.inputs=inputs;native.population=population
    return native


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode',choices=('run','verify'))
    parser.add_argument('--evidence',type=Path,required=True)
    args=parser.parse_args();print(json.dumps(getattr(producer(),args.mode)(args.evidence),sort_keys=True))
