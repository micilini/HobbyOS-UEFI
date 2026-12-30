#!/usr/bin/env python3
"""Exercise actual validator/graph/GS/preemption/queued lock C with privileged seams."""
import argparse
import os
from pathlib import Path
import resource
import subprocess
import memory_evidence as E


def run(directory):
    directory=Path(directory).resolve();directory.mkdir(parents=True,exist_ok=False)
    resource.setrlimit(resource.RLIMIT_CORE,(0,0))
    paths=['kernel/src/core/'+p for p in ('spinlock.c','preempt.c','lock_graph.c','lock_validator.c')]
    paths+=['scripts/tests/per_cpu_preemption_test.c','scripts/tests/lock_validator_boundary.c']
    sources={p:E.sha(E.ROOT/p) for p in paths}
    sources.update({p.relative_to(E.ROOT).as_posix():E.sha(p) for p in
                    (E.ROOT/'kernel/src/core').glob('*.h')})
    locks=(E.ROOT/paths[0]).read_text()
    site='    uint32_t desired = SPINLOCK_HELD;'
    E.require(locks.count(site)==1,'LOCK_INTEGRATION_CAS_SITE')
    # Delivery of one competing owner is the only change to the real C lock.
    injected=directory/'spinlock-delivery.c'
    injected.write_text(locks.replace(site,site+'\n    extern void per_cpu_host_before_try_cas(spinlock_t *);\n    per_cpu_host_before_try_cas(lock);'))
    commands=[]
    def command(name,argv,expected=0,reason=None):
        process=subprocess.run(argv,cwd=E.ROOT,capture_output=True,text=True,timeout=180,
            env=dict(os.environ,ASAN_OPTIONS='detect_leaks=1:abort_on_error=1',UBSAN_OPTIONS='halt_on_error=1'))
        log=directory/(name+'.log');log.write_text(process.stdout+process.stderr)
        row={'name':name,'argv':list(map(str,argv)),'exit':process.returncode,'log':log.name,'sha256':E.sha(log)}
        commands.append(row);E.write(directory/(name+'.json'),row)
        E.require(process.returncode==expected and (reason is None or reason in process.stderr),'LOCK_INTEGRATION_COMMAND: '+name+' '+process.stderr[-1500:])
        return process.stdout
    base=['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-fno-pie','-no-pie',
          '-ffunction-sections','-fdata-sections','-pthread','-DHOBBYOS_IRQ_LATENCY=1',
          '-DHOBBYOS_LOCK_VALIDATOR=1','-DHOBBYOS_TEST_CAS_DELIVERY=1',
          '-iquote',str(E.ROOT/'kernel/src/core')]
    for mode,flags in [('normal',[]),('ubsan',['-fsanitize=undefined']),('asan',['-fsanitize=address'])]:
        binary=directory/mode
        command(mode+'-compile',base+flags+[str(injected),*[str(E.ROOT/p) for p in paths[1:]],
                                          '-Wl,--gc-sections','-o',str(binary)])
        output=command(mode+'-execute',[str(binary)])
        E.require(output.count('PASS counter:')==output.count('PASS locks:')==
                  output.count('PASS concurrent actual queued lock:')==1,'LOCK_INTEGRATION_POPULATION')
        E.require(output.count('PASS interrupted try: IRQ owner released once, outer CAS acquired without reference leak')==1,
                  'LOCK_INTEGRATION_INTERRUPTED_TRY')
        E.require(output.count('PASS timing windows: no disabled clock reads, generation, in-flight exclusion, context, continuous counts')==1,
                  'LOCK_INTEGRATION_TIMING_WINDOWS')
    adapter=(E.ROOT/'kernel/src/core/lock_validator.c').read_text()
    guard='geometry.counter_width_bits != 64 ||\n        geometry.read_mode != HPET_COUNTER_READ_SPLIT64_STABLE'
    E.require(adapter.count(guard)==1,'LOCK_CLOCK_GUARD_SITE')
    mutant=directory/'recursive-clock.c';mutant.write_text(adapter.replace(guard,'false'))
    binary=directory/'recursive-clock'
    units=[str(injected),*[str(mutant if p.endswith('/lock_validator.c') else E.ROOT/p) for p in paths[1:]]]
    command('recursive-clock-compile',base+units+['-Wl,--gc-sections','-o',str(binary)])
    command('recursive-clock-execute',[str(binary)],-6,'clock_nonblocking_geometry')
    mutations=[
        ('timing-default', 'static uint64_t g_timing_state = 2;', 'static uint64_t g_timing_state = 3;', 'timing_disabled_initially'),
        ('timing-disabled-read', 'if (!(state&1u)) return (lock_stamp_t){0};',
         'if (false) return (lock_stamp_t){0};', 'timing_disabled_has_no_clock_reads'),
        ('timing-generation', '((state>>1)+1u)*2u+', '(state>>1)*2u+', 'timing_generation_advances'),
        ('timing-midpoint', 'if (__atomic_load_n(&g_timing_state,__ATOMIC_ACQUIRE)!=state) s.valid=false;',
         'if (false) s.valid=false;', 'timing_changed_during_endpoint')]
    negatives=[{'name':'recursive-clock-execute','reason':'clock_nonblocking_geometry'}]
    for name,before,after,reason in mutations:
        E.require(adapter.count(before)==1,'LOCK_TIMING_MUTATION_SITE: '+name)
        mutant=directory/(name+'.c');mutant.write_text(adapter.replace(before,after))
        binary=directory/name
        units=[str(injected),*[str(mutant if p.endswith('/lock_validator.c') else E.ROOT/p) for p in paths[1:]]]
        command(name+'-compile',base+units+['-Wl,--gc-sections','-o',str(binary)])
        command(name+'-execute',[str(binary)],-6,reason)
        negatives.append({'name':name+'-execute','reason':reason})
    # Controlled initial-state exhaustion in the real adapter. No product test
    # knob or counter reset is introduced by this hosted boundary injection.
    exhausted=directory/'timing-exhaustion.c'
    exhausted.write_text(adapter.replace('static uint64_t g_timing_state = 2;',
                                         'static uint64_t g_timing_state = UINT64_MAX-1;'))
    binary=directory/'timing-exhaustion'
    units=[str(injected),*[str(exhausted if p.endswith('/lock_validator.c') else E.ROOT/p) for p in paths[1:]]]
    command('timing-exhaustion-compile',base+['-DHOBBYOS_TEST_TIMING_EXHAUSTION=1']+units+['-Wl,--gc-sections','-o',str(binary)])
    E.require(command('timing-exhaustion-execute',[str(binary)])==
              'PASS timing collection generation exhaustion rejected before publication\n','LOCK_TIMING_EXHAUSTION')
    E.require(all(E.sha(E.ROOT/p)==h for p,h in sources.items()),'LOCK_INTEGRATION_SOURCE_CHANGED')
    result={'schema':1,'status':'PASS_ACTUAL_C','executions':3,'negative_executions':len(negatives),
            'negatives':negatives,'exhaustion_executions':1,'inputs':sources,'commands':commands,
            'scope':'Actual adapter, graph, GS counter, preemption and queued lock; IF, CPU identity, scheduler and timestamps are supplied boundaries. No guest or timing credit.',
            'concurrency':'Four independent GS threads, 20000 attempts each; aggregate acquired/released/contended reconciled after join.'}
    E.write(directory/'result.json',result);return result


if __name__=='__main__':
    parser=argparse.ArgumentParser();parser.add_argument('--evidence',type=Path,required=True)
    args=parser.parse_args();print(run(args.evidence)['status'])
