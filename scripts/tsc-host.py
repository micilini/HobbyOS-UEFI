#!/usr/bin/env python3
"""Actual native-clock C, sanitizers and source mutations with causal oracles."""
import argparse
import json
from pathlib import Path
import subprocess
import memory_evidence as E

TARGETS={
    'qualification':('scripts/tsc-qualification-host.c',['kernel/src/core/tsc_qualification.c'],
                     'TSC_QUALIFICATION PASS'),
    'controller':('scripts/tsc-controller-host.c',['kernel/src/core/tsc_qualification.c','-pthread'],
                  'TSC_CONTROLLER PASS'),
    'hpet-bracket':('scripts/tsc-hpet-bracket-host.c',[], 'TSC_HPET_BRACKET PASS')}

MUTATIONS=[
 ('division-rounding','qualification','tsc_qualification.c','if (ceiling && remainder)',
  'if (false && ceiling && remainder)','value==(uint64_t)expected'),
 ('conversion-rounding','qualification','tsc_qualification.c','elapsed >>= TSC_SCALE_SHIFT;',
  'elapsed >>= TSC_SCALE_SHIFT - 1;','valid==(expected<UINT64_MAX)'),
 ('rate-containment','qualification','tsc_qualification.c','upper <= selected + tolerance;',
  'upper <= selected + tolerance * 10;','!tsc_rate_contains'),
 ('uncertain-accepted','qualification','tsc_qualification.c','return TSC_REFERENCE_UNCERTAIN;',
  'return TSC_REFERENCE_ACCEPTED;','TSC_REFERENCE_UNCERTAIN'),
 ('wrong-apic','qualification','tsc_qualification.c','x->slot != slot || x->apic != apic ||',
  'x->slot != slot || (x->apic != apic && false) ||','!tsc_exchange_bounds(&x,1,7,44'),
 ('stale-ack','qualification','tsc_qualification.c','x->generation != generation || x->ack != generation ||',
  'x->generation != generation || (x->ack != generation && false) ||','!tsc_exchange_bounds(&x,1,7,43'),
 ('future-reference','qualification','tsc_qualification.c','reference_counter < x->bsp_receive ||',
  '(reference_counter < x->bsp_receive && false) ||','!tsc_exchange_bounds(&x,1,7,43,100099'),
 ('offset-drift','qualification','tsc_qualification.c','TSC_RELATIVE_PPM,',
  '0,','lo<=shift'),
 ('offset-bound','qualification','tsc_qualification.c','TSC_OFFSET_NS,',
  'TSC_OFFSET_NS * 10,','!tsc_pair_qualified(-160000'),
 ('invariant-capability','controller','tsc_clocksource.c','(c->invariant_d & (1u << 8));',
  '(c->invariant_d | (1u << 8));','status!=TSC_PREPARED'),
 ('specification-mhz','controller','tsc_clocksource.c','uint64_t frequency = announced ? announced : lower + (upper - lower) / 2;',
  'uint64_t frequency = g_tsc_cpu[bsp].capability.base_mhz * UINT64_C(1000000); (void)announced;',
  'selected && g_tsc_conversion.frequency'),
 ('stopped-counter','controller','tsc_clocksource.c','reason = repeated_counter(cpu->last_counter,&counter);',
  'reason = false ? repeated_counter(cpu->last_counter,&counter) : TSC_REASON_NONE;','!tsc_clocksource_read_local(2,&sample)'),
 ('quantized-counter','controller','tsc_clocksource.c','if (counter < cpu->last_counter)',
  'if (counter <= cpu->last_counter)','tsc_clocksource_read_local(2,&sample)'),
 ('wrong-selector','controller','tsc_clocksource.c','actual != bsp ||',
  '(actual != bsp && false) ||', '!g_tsc_decided'),
 ('recursive-reader','controller','tsc_clocksource.c','if (__atomic_exchange_n(&cpu->busy, 1, __ATOMIC_ACQUIRE))',
  'if (__atomic_exchange_n(&cpu->busy, 1, __ATOMIC_ACQUIRE) && false)', '!tsc_clocksource_read_local(host_cpu,&sample)'),
 ('global-floor','controller','tsc_clocksource.c','global_before - local_ns <= TSC_PAIR_NS;',
  'global_before - local_ns <= TSC_PAIR_NS * 10;', '!tsc_clocksource_global_floor'),
 ('batched-exchanges','controller','tsc_clocksource.c',
  'for (uint32_t round = 1; round <= TSC_SYNC_ROUNDS; ++round)\n        for (cpu_slot_t slot = 0; slot < g_cpu_count; ++slot)',
  'for (cpu_slot_t slot = 0; slot < g_cpu_count; ++slot)\n        for (uint32_t round = 1; round <= TSC_SYNC_ROUNDS; ++round)',
  'selected && g_tsc_conversion.frequency'),
 ('candidate-lower-rounding','qualification','tsc_qualification.c','scale + TSC_RATE_PPM, true, &lo)',
  'scale + TSC_RATE_PPM, false, &lo)','lo==expected_lo && hi==expected_hi'),
 ('candidate-upper-rounding','qualification','tsc_qualification.c','scale - TSC_RATE_PPM, false, &hi)',
  'scale - TSC_RATE_PPM, true, &hi)','lo==expected_lo && hi==expected_hi'),
 ('candidate-empty','qualification','tsc_qualification.c','if (lo > hi) return false;',
  'if (false && lo > hi) return false;','valid==(expected_lo<=expected_hi)'),
 ('local-candidate-center','controller','tsc_clocksource.c',
  'if (!candidate_interval(cpu, &candidate_lower, &candidate_upper))',
  'if (false && !candidate_interval(cpu, &candidate_lower, &candidate_upper))',
  'g_tsc_cpu[i].status==TSC_PREPARED'),
 ('global-candidate-center','controller','tsc_clocksource.c',
  'if (!candidate_interval(&g_tsc_cpu[slot], &lower, &upper))',
  'if (false && !candidate_interval(&g_tsc_cpu[slot], &lower, &upper))',
  'selected && g_tsc_conversion.frequency==2610665767ULL'),
 ('hpet-retry','hpet-bracket','hpet.c','high_before != high_after',
  'high_before != high_after && false','accesses==(mode ? 6 : 3)'),
 ('hpet-endpoint','hpet-bracket','hpet.c','*before = start; *after = end;',
  '*before = start - 10000; *after = end;','before==low_before')]


def run(directory):
    directory=Path(directory).resolve();directory.mkdir(parents=True,exist_ok=False)
    inputs={row['path']:row['sha256'] for row in E.manifest()['files']}
    inputs.update({name:E.sha(E.ROOT/name) for name in ['scripts/tsc-host.py',
        *(v[0] for v in TARGETS.values())]})
    commands=[];mutants=[]
    def execute(name,argv):
        process=subprocess.run(argv,cwd=E.ROOT,capture_output=True,text=True,timeout=180)
        log=directory/(name+'.log');log.write_text(process.stdout+process.stderr)
        row={'name':name,'argv':argv,'exit':process.returncode,'log':log.name,'sha256':E.sha(log)}
        commands.append(row)
        (directory/'commands.json').write_text(json.dumps(commands,indent=2)+'\n')
        return process
    flags=['gcc','-std=gnu11','-O2','-Wall','-Wextra','-Werror','-no-pie',
           '-ffunction-sections','-fdata-sections','-Wl,--gc-sections','-I','kernel/src/core',
           '-I','kernel/src/timer']
    for kind,(source,extra,marker) in TARGETS.items():
        for mode,options in [('normal',[]),('ubsan',['-fsanitize=undefined','-fno-sanitize-recover=all']),
                             ('asan',['-fsanitize=address','-fno-omit-frame-pointer'])]:
            name=kind+'-'+mode;binary=directory/name
            c=execute(name+'-compile',[*flags,*options,source,*extra,'-o',str(binary)])
            E.require(c.returncode==0,'TSC_HOST_COMPILE: '+name)
            result=execute(name+'-execute',[str(binary)])
            E.require(result.returncode==0 and marker in result.stdout,'TSC_HOST_ORACLE: '+name)
    for name,kind,file,before,after,reason in MUTATIONS:
        parent='kernel/src/timer/' if file=='hpet.c' else 'kernel/src/core/'
        original=(E.ROOT/parent/file).read_text();E.require(original.count(before)==1,'TSC_MUTATION_ANCHOR: '+name)
        mutated=directory/(name+'.c');mutated.write_text(original.replace(before,after,1))
        source,extra,_=TARGETS[kind];extra=list(extra)
        if kind=='qualification':target=E.ROOT/source;extra=[str(mutated)]
        else:
            text=(E.ROOT/source).read_text();include='../'+parent+file
            E.require(text.count(include)==1,'TSC_MUTATION_INCLUDE')
            target=directory/(name+'-test.c');target.write_text(text.replace(include,str(mutated),1))
        binary=directory/(name+'-mutant')
        c=execute(name+'-compile',[*flags,str(target),*extra,'-o',str(binary)])
        E.require(c.returncode==0,'TSC_MUTANT_COMPILE: '+name)
        result=execute(name+'-execute',[str(binary)])
        E.require(result.returncode in (-6,1) and reason in result.stderr and 'Assertion' in result.stderr,
                  'TSC_MUTANT_WRONG_ORACLE: '+name)
        mutants.append({'name':name,'source':mutated.name,'sha256':E.sha(mutated),'reason':reason})
        (directory/'mutants.json').write_text(json.dumps(mutants,indent=2)+'\n')
    value={'status':'PASS_ACTUAL_C','inputs':inputs,'executions':9,'mutants':mutants,'commands':commands,
           'authority':'Actual C with privileged/MMIO boundaries substituted; no guest/MSR execution credit.'}
    E.write(directory/'result.json',value);return value


def verify(directory):
    directory=Path(directory);value=json.loads((directory/'result.json').read_text())
    E.require(value['status']=='PASS_ACTUAL_C' and value['executions']==9,'TSC_HOST_POPULATION')
    for name,sha in value['inputs'].items():E.require(E.sha(E.ROOT/name)==sha,'TSC_HOST_INPUT: '+name)
    E.require([r['name'] for r in value['mutants']]==[m[0] for m in MUTATIONS],'TSC_MUTANT_COVERAGE')
    for row in value['commands']:
        path=directory/row['log'];E.require(E.sha(path)==row['sha256'],'TSC_HOST_LOG')
        if row['name'].endswith('-compile'):E.require(row['exit']==0,'TSC_HOST_COMPILE')
        else:
            name=row['name'].removesuffix('-execute');negative=next((m for m in MUTATIONS if m[0]==name),None)
            if negative:E.require(row['exit'] in (-6,1) and negative[-1] in path.read_text() and
                                  'Assertion' in path.read_text(),'TSC_HOST_CAUSAL_REJECTION')
            else:E.require(row['exit']==0 and TARGETS[name.rsplit('-',1)[0]][2] in path.read_text(),'TSC_HOST_POSITIVE')
    return value


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('mode',choices=('run','verify'))
    parser.add_argument('--evidence',type=Path,required=True);args=parser.parse_args()
    result=globals()[args.mode](args.evidence)
    print(json.dumps({'status':result['status'],'executions':result['executions'],'mutants':len(result['mutants'])}))
