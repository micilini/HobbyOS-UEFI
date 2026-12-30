"""Actual-C scheduler identity failure handling, including panic publication."""
import argparse
import json
import os
from pathlib import Path
import resource
import subprocess
import memory_evidence as E
import tlb_current as T

SOURCE='kernel/src/core/scheduler.c'
TEST='scripts/tests/scheduler_panic_identity_test.c'
FUNCTION='current_cpu_slot_pinned_or_panic'
EXPECTED='SCHEDULER_PANIC_IDENTITY: PASS cases=6 peer=QUIET late_publication=HALTED unknown=REJECTED pin=REQUIRED\n'
MUTATIONS=[
    ('miss-panic','if (__atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE))',
     'if (0)', 'outcome == 2'),
    ('invert-panic','if (__atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE))',
     'if (!__atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE))', 'invoke() == 1 && serial_calls == 2'),
    ('diagnostic-before-halt','            panic_halt_secondary();',
     '            { serial_write_all("unexpected peer output"); panic_halt_secondary(); }', 'serial_calls == 0'),
    ('apic-before-halt','            panic_halt_secondary();',
     '            { (void)lapic_get_id(); panic_halt_secondary(); }', 'apic_reads == 0'),
    ('unknown-cpu-accepted','        kpanic("SCHED: current CPU has no logical slot");',
     '        return 0;', 'invoke() == 1 && serial_calls == 2'),
    ('unpinned-access','    if (irq_is_enabled()) kpanic("SCHED: CPU-local access without pin");',
     '    (void)irq_is_enabled();', 'lookups == 0'),
]


def run(output, original_source=None):
    output=Path(output).resolve();output.mkdir(parents=True,exist_ok=False)
    resource.setrlimit(resource.RLIMIT_CORE,(0,0))
    source=Path(original_source) if original_source else E.ROOT/SOURCE
    body=T.functions(source.read_text())[FUNCTION]
    actual=output/'actual-function.c';actual.write_text(body+'\n')
    commands=[]
    def execute(name,argv,expected=None):
        result=subprocess.run(argv,cwd=E.ROOT,capture_output=True,text=True,timeout=90,
            env=dict(os.environ,ASAN_OPTIONS='detect_leaks=1:abort_on_error=1',UBSAN_OPTIONS='halt_on_error=1'))
        log=output/(name+'.log');log.write_text(result.stdout+result.stderr)
        row={'name':name,'argv':list(map(str,argv)),'exit':result.returncode,'log':log.name,
             'sha256':E.sha(log),'expected_rejection':expected}
        E.write(output/(name+'.json'),row);commands.append(row)
        E.require((result.returncode==-6 and expected in result.stderr) if expected else result.returncode==0,
                  'PANIC_IDENTITY_HOST_UNRELATED_FAILURE: '+name)
        if not expected and name.endswith('-execute'):
            E.require(result.stdout==EXPECTED,'PANIC_IDENTITY_HOST_POPULATION')
    base=['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-fno-pie','-no-pie',
          '-I'+str(E.ROOT/'kernel/src')]
    def role(name,definition,flags=(),expected=None):
        path=output/(name+'-function.c');path.write_text(definition+'\n')
        binary=output/(name+'-test')
        execute(name+'-compile',base+list(flags)+['-DSCHEDULER_IDENTITY_SOURCE="'+str(path)+'"',
                TEST,'-o',str(binary)])
        execute(name+'-execute',[str(binary)],expected)
    if original_source:
        role('original',body,expected='outcome == 2')
    else:
        for mode,flags in [('normal',()),('ubsan',('-fsanitize=undefined',)),('asan',('-fsanitize=address',))]:
            role(mode,body,flags)
        for name,old,new,reason in MUTATIONS:
            E.require(body.count(old)==1,'PANIC_IDENTITY_MUTATION_DRIFT: '+name)
            role(name,body.replace(old,new),expected=reason)
    result={'schema':1,'status':'EXPECTED_ORIGINAL_REJECTION' if original_source else 'PASS',
        'executions':1 if original_source else 3,'negative_executions':0 if original_source else len(MUTATIONS),
        'cases_per_execution':6,'source_sha256':E.sha(source),'test_sha256':E.sha(E.ROOT/TEST),
        'producer_sha256':E.sha(Path(__file__)),'function_sha256':E.sha(actual),'commands':commands,
        'authority':'Real scheduler helper C; only flags, CPU lookup publication, serial, LAPIC and terminal delivery are substituted. No VM or timing credit.'}
    E.write(output/'result.json',result)
    return result


def verify(output):
    output=Path(output);result=json.loads((output/'result.json').read_text())
    E.require(result['status']=='PASS' and result['executions']==3 and
        result['negative_executions']==len(MUTATIONS) and result['cases_per_execution']==6,
        'PANIC_IDENTITY_HOST_COVERAGE')
    E.require(result['source_sha256']==E.sha(E.ROOT/SOURCE) and result['test_sha256']==E.sha(E.ROOT/TEST) and
        result['producer_sha256']==E.sha(Path(__file__)) and result['function_sha256']==E.sha(output/'actual-function.c'),
        'PANIC_IDENTITY_HOST_INPUTS')
    E.require((output/'actual-function.c').read_text()==T.functions((E.ROOT/SOURCE).read_text())[FUNCTION]+'\n',
              'PANIC_IDENTITY_ACTUAL_FUNCTION')
    E.require(len(result['commands'])==2*(3+len(MUTATIONS)),'PANIC_IDENTITY_HOST_COMMANDS')
    for row in result['commands']:
        reason=row['expected_rejection'];log=output/row['log'];E.safe(row['log'])
        E.require(E.sha(log)==row['sha256'] and row['exit']==(-6 if reason else 0) and
                  (not reason or reason in log.read_text()),'PANIC_IDENTITY_HOST_RESULT')
        if not reason and row['name'].endswith('-execute'):
            E.require(log.read_text()==EXPECTED,'PANIC_IDENTITY_HOST_POPULATION')
    return result


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--evidence',type=Path,required=True)
    p.add_argument('--original-source',type=Path);p.add_argument('--verify',action='store_true');a=p.parse_args()
    r=verify(a.evidence) if a.verify else run(a.evidence,a.original_source)
    print(json.dumps({k:r[k] for k in ('status','executions','negative_executions')}))
