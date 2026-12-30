#!/usr/bin/env python3
"""Recompile actual scheduler async producers and wait with causal mutations."""
import argparse
import importlib.util
import json
from pathlib import Path
import signal

ROOT=Path(__file__).resolve().parent.parent
SOURCE='kernel/src/shell/commands/cmd_schedtest.c'


def producer():
    spec=importlib.util.spec_from_file_location('async_completion_runner',ROOT/'scripts/task-state-locks-host.py')
    native=importlib.util.module_from_spec(spec);spec.loader.exec_module(native)
    native.MARKERS['async']='SCHEDULER_ASYNC_COMPLETION PASS guest_boots=0'
    native.MUTANTS=[
        ('running-as-complete',SOURCE,'if (snapshot.state == SCHEDTEST_ASYNC_PASS)',
         'if (snapshot.state == SCHEDTEST_ASYNC_PASS || snapshot.state == SCHEDTEST_ASYNC_RUNNING)',
         'async',('incomplete-run',),-signal.SIGABRT,'ASYNC_COMPLETION_ASSERT incomplete_run_rejected'),
        ('stale-run-accepted',SOURCE,'if (snapshot.run != run)','if (false)',
         'async',('stale-run',),-signal.SIGABRT,'ASYNC_COMPLETION_ASSERT stale_run_rejected'),
        ('failed-as-complete',SOURCE,'if (snapshot.state == SCHEDTEST_ASYNC_PASS)',
         'if (snapshot.state == SCHEDTEST_ASYNC_PASS || snapshot.state == SCHEDTEST_ASYNC_FAIL)',
         'async',('failed-run',),-signal.SIGABRT,'ASYNC_COMPLETION_ASSERT failed_run_rejected'),
        ('publication-after-marker',SOURCE,
         'async_publish_final(run, true, 0);\n        serial_write_all("[SCHED][STRESS] YIELD_COMPLETE run=");',
         'serial_write_all("[SCHED][STRESS] YIELD_COMPLETE run=");\n        async_publish_final(run, true, 0);',
         'async',('before-marker',),-signal.SIGABRT,'ASYNC_COMPLETION_ASSERT completed_wait'),
        ('load-on-receiver',SOURCE,'smp_bsp_cpu_slot() + 2u + (worker & 1u)','smp_bsp_cpu_slot() + 1u + (worker & 1u)',
         'async',('ipi-bound-load',),-signal.SIGABRT,'ASYNC_COMPLETION_ASSERT load_workers_exclude_sender_and_receiver'),
        ('ignore-load-residency',SOURCE,'if (slot != ipi_load_slot(i)) return 1;','(void)slot;',
         'async',('ipi-bound-load',),-signal.SIGABRT,'ASYNC_COMPLETION_ASSERT load_rejects_wrong_residency'),
        ('drop-load-partner',SOURCE,'!__atomic_load_n(&g_ipi_load_finished[context->worker ^ 2u],__ATOMIC_ACQUIRE)',
         'false','async',('ipi-bound-load',),-signal.SIGABRT,
         'ASYNC_COMPLETION_ASSERT early_worker_remains_available_to_partner')]

    def inputs():
        paths=[SOURCE,'scripts/scheduler-async-host.c','scripts/scheduler-async-host.py',
               'scripts/task-state-locks-host.py']
        paths += [p.relative_to(ROOT).as_posix() for base in ('kernel','shared') for p in (ROOT/base).rglob('*.h')]
        return {p:native.sha(ROOT/p) for p in sorted(set(paths))}

    def compile_arguments(target,mode,binary,mutation=None,source_root=ROOT):
        assert target=='async'
        return ['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-pthread','-no-pie',
                '-ffunction-sections','-fdata-sections','-Wl,--gc-sections','-DHOBBYOS_SELFTEST=1',
                '-iquote',str(Path(source_root)/'kernel/src/shell/commands'),*native.MODES[mode],
                *(['-DASYNC_SOURCE="'+str(mutation[1])+'"'] if mutation else []),
                'scripts/scheduler-async-host.c','-o',str(binary)]

    def population():
        cases=('concurrent-yield','before-marker','stale-run','failed-run','incomplete-run','invalid-budget','ipi-bound-load')
        rows=[]
        for mode in native.MODES:
            rows += [(case+'-'+mode,'async',mode,(case,),0,None,None) for case in cases]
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
