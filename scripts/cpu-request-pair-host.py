#!/usr/bin/env python3
"""Real paired admission/fixture C on the existing hosted evidence runner."""
import argparse
import importlib.util
import json
from pathlib import Path
import signal

ROOT=Path(__file__).resolve().parent.parent
PAIR='kernel/src/smp/cpu_request_pair.c'
REQUEST='kernel/src/smp/cpu_request.c'
FIXTURE='kernel/src/memory/tlb_fixture.c'
PAIR_MUTANTS={'missing-busy-generation': ('active_generation != __atomic_load_n(&pair->owner_generation, __ATOMIC_ACQUIRE)', 'false', '!cpu_request_pair_busy(&subject, 1, 1, 8, 1)'), 'accept-zero-spins': ('if (!pair || member >= 2 || !active_generation || !admission_spins) return false;', '(void)admission_spins;\n    if (!pair || member >= 2 || !active_generation) return false;', '!cpu_request_pair_busy(&subject, 1, 1, 7, 0)'), 'release-before-busy': ('return state & PAIR_CONTENDED ? CPU_REQUEST_PAIR_READY : CPU_REQUEST_PAIR_WAIT;', 'return CPU_REQUEST_PAIR_READY;', 'cpu_request_pair_wait(&subject, 1, 0) == CPU_REQUEST_PAIR_WAIT'), 'rearm-live-pair': ('if (state && (!(state & PAIR_CLOSED) || epoch <= (state >> 32))) return false;', 'if (state && epoch <= (state >> 32)) return false;', '!cpu_request_pair_prepare(&subject, 2)'), 'accept-stale-epoch': ('epoch && (state >> 32) == epoch && (state & PAIR_ARMED)', 'epoch && (state & PAIR_ARMED)', '!cpu_request_pair_enter(&subject, 2, 0)')}
RUNTIME_MUTANTS={'omit-busy-observation': ('if (pair) (void)cpu_request_pair_busy', 'if (false && pair) (void)cpu_request_pair_busy', 'pair', 'cpu_request_pair_close(&pair, 1, &snapshot)'), 'suppress-admission-counter': ('if (result.admission_spins != UINT32_MAX) ++result.admission_spins;', '(void)result.admission_spins;', 'pair', 'cpu_request_pair_close(&pair, 1, &snapshot)'), 'remove-pair-deadline': ('now >= deadline ||\n            *stalled', '((void)deadline, false) ||\n            *stalled', 'missing-peer', 'clock_reads <= 12u'), 'remove-pair-stall-budget': ('*stalled >= REQUEST_STALLED_SAMPLE_LIMIT) return CPU_REQUEST_TIMEOUT;', 'false) return CPU_REQUEST_TIMEOUT;', 'stalled-clock', 'clock_reads <= 1000003u'), 'ignore-pair-clock-regression': ('now < *previous || now >= deadline', 'now >= deadline', 'regressed-clock', 'clock_reads == (fault == CLOCK_OVERFLOW')}
FIXTURE_MUTANTS={'bypass-paired-request': ('op->result=cpu_request_run_observed_pair(CPU_REQUEST_INVALIDATE,\n            interval,op->cpus,HOBBYOS_MAX_CPUS,&g_admission_pair,(uint32_t)g_invocation,window);', 'op->result=cpu_request_run_observed(CPU_REQUEST_INVALIDATE,\n            interval,op->cpus,HOBBYOS_MAX_CPUS);', 'cpu_request_pair_close(&g_admission_pair,1,&snapshot)'), 'reuse-first-request-token': ('if (phase!=0) return false;\n        g_admission_pending[window]=false;', 'if (phase!=0) return false;\n        (void)g_admission_pending[window];', '!g_admission_pending[window]')}
CASES=['pair', 'migration', 'unrelated-owner', 'missing-peer', 'stalled-clock', 'regressed-clock', 'unavailable-clock', 'overflow-clock', 'stale-epoch', 'invalid-inputs', 'unarmed']


def producer():
    spec=importlib.util.spec_from_file_location('pair_actual_host',ROOT/'scripts/task-state-locks-host.py')
    native=importlib.util.module_from_spec(spec);spec.loader.exec_module(native)
    native.HARNESS={'pair':'scripts/cpu-request-pair-host.c',
        'runtime':'scripts/cpu-request-pair-runtime-host.c','fixture':'scripts/tlb-admission-fixture-host.c'}
    native.MARKERS={'pair':'PAIR_HOST status=PASS','runtime':'PAIR_RUNTIME_HOST status=PASS',
        'fixture':'TLB_FIXTURE_PAIR_HOST status=PASS'}
    native.MUTANTS=[]
    for name,(before,after,cause) in PAIR_MUTANTS.items():
        native.MUTANTS.append((name,PAIR,before,after,'pair',(),-signal.SIGABRT,'PAIR_HOST assertion='+cause))
    for name,(before,after,case,cause) in RUNTIME_MUTANTS.items():
        native.MUTANTS.append((name,REQUEST,before,after,'runtime',(case,),-signal.SIGABRT,'RUNTIME_HOST assertion='+cause))
    for name,(before,after,cause) in FIXTURE_MUTANTS.items():
        native.MUTANTS.append((name,FIXTURE,before,after,'fixture',(),-signal.SIGABRT,'RUNTIME_HOST assertion='+cause))
    prior_inputs=native.inputs
    units=['kernel/src/smp/cpu_request_state.c','kernel/src/memory/tlb_interval.c',
           'kernel/src/apic/lapic_delivery.c']
    def inputs():
        rows=prior_inputs()
        for p in [PAIR,REQUEST,FIXTURE,*units,'scripts/tlb-runtime-host.c',
                  'scripts/cpu-request-pair-host.py']:
            rows[p]=native.sha(ROOT/p)
        return dict(sorted(rows.items()))
    def compile_arguments(target,mode,binary,mutation=None,source_root=ROOT):
        assert target in native.HARNESS
        args=['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-pthread',
            '-fno-pie','-no-pie','-ffunction-sections','-fdata-sections',
            '-DHOBBYOS_SELFTEST=1','-DHOBBYOS_DEBUG_ASSERT=0',
            '-iquote',str(Path(source_root)/'kernel/src/smp'),
            '-iquote',str(Path(source_root)/'kernel/src/memory'),*native.MODES[mode]]
        sources=[native.HARNESS[target],PAIR,*units]
        if target!='pair':sources.append(REQUEST)
        if mutation:
            if mutation[0]==FIXTURE:
                assert target=='fixture'
                args+=['-DTLB_FIXTURE_IMPLEMENTATION="'+str(mutation[1])+'"']
            else:
                assert mutation[0] in (PAIR,REQUEST)
                sources=[str(mutation[1]) if p==mutation[0] else p for p in sources]
        return args+sources+['-Wl,--gc-sections','-o',str(binary)]
    def population():
        rows=[]
        for mode in native.MODES:
            rows.extend((target+'-'+mode,target,mode,(),0,None,None) for target in ('pair','fixture'))
            rows.extend(('runtime-'+case+'-'+mode,'runtime',mode,(case,),0,None,None) for case in CASES)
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
