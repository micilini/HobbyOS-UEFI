"""Actual-C and decoder compatibility for native counter tick witnesses."""
import ast
import collections
import copy
import hashlib
import json
import os
from pathlib import Path
import subprocess
import memory_evidence as E
import per_cpu_evidence as V
import irq_latency_interior as I

BASE='0797bbbf1232528d6265d37a1150e81ede463afe'
SOURCE='scripts/irq_latency_interior.py'
TEST='scripts/tsc-observer-host.c'
MARKER='TSC_OBSERVER PASS positive=3 negative=11 actual_c=irq_latency_tick_valid\n'
MUTANTS=(
    ('native-epoch','w->sample_source==4 && w->source_epoch==4',
     'w->sample_source==4 && (w->source_epoch==4 || true)','TSC_OBSERVER_REJECT native-epoch\n'),
    ('native-retries','!w->sample_mode && !w->sample_retries',
     '!w->sample_mode && w->sample_retries<4','TSC_OBSERVER_REJECT native-retries\n'))


def read(path):return json.loads(Path(path).read_text())


def decoder_controls(directory):
    inherited=directory/'inherited-fixtures'
    # The original record parser supplies empty lists for unobserved kinds.
    # JSON preserves the observed records but not that container behavior.
    raw=collections.defaultdict(list,read(inherited/'raw.json'))
    fixture=V.module('irq-latency-interior-fixtures')
    E.require(I.verify(raw,2)==read(inherited/'positive.json'),'TSC_OBSERVER_INTERIOR_REGRESSION')
    clock_cases,clock,clock_proof=fixture.clock_cases(raw)
    E.require(clock==read(inherited/'clock-raw.json') and
              clock_proof==read(inherited/'clock-positive.json'),'TSC_OBSERVER_CLOCK_REGRESSION')
    tick_cases,hpet,hpet_proof=fixture.tick_cases(clock)
    E.require(hpet==read(inherited/'tick-raw.json') and
              hpet_proof==read(inherited/'tick-positive.json'),'TSC_OBSERVER_HPET_REGRESSION')
    kvm=copy.deepcopy(hpet)
    for row in kvm['TICK_SAMPLE']:
        body=next(r for r in kvm['TICK_BODY'] if r['cpu']==row['cpu'])
        row.update(source='2',source_epoch='2',mode='0',retries='0',
                   ticks=str(int(body['sample_begin'])+1))
    kvm_proof=I.verify_tick(kvm,2)
    native=copy.deepcopy(kvm)
    for row in native['TICK_SAMPLE']:row.update(source='4',source_epoch='4')
    original=subprocess.check_output(['git','show',BASE+':'+SOURCE],cwd=E.ROOT,text=True)
    node=next(n for n in ast.parse(original).body if isinstance(n,ast.FunctionDef) and n.name=='verify_tick')
    body='\n'.join(original.splitlines()[node.lineno-1:node.end_lineno])+'\n'
    namespace=dict(I.__dict__);exec(compile(body,'authenticated-original-tick-consumer','exec'),namespace)
    E.require(namespace['verify_tick'](hpet,2)==hpet_proof and
              namespace['verify_tick'](kvm,2)==kvm_proof,'TSC_OBSERVER_HISTORICAL_SCHEMA_CHANGED')
    try:namespace['verify_tick'](native,2)
    except ValueError as error:E.require(str(error)=='irq latency tick actual counter validity/mode',
                                        'TSC_OBSERVER_ORIGINAL_REJECTION')
    else:raise ValueError('TSC_OBSERVER_ORIGINAL_NOT_REPRODUCED')
    positive=I.verify_tick(native,2)
    E.require(not positive['implementation_acceptance'] and not positive['below_budget_acceptance'],
              'TSC_OBSERVER_AUTHORITY_CHANGED')
    cases=[]
    for name,field,value in (
        ('failed-source','source','3'),('wrong-epoch','source_epoch','2'),
        ('wrong-mode','mode','1'),('nonzero-retries','retries','1'),
        ('lower-endpoint','ticks',native['TICK_BODY'][0]['sample_begin']),
        ('upper-endpoint','ticks',native['TICK_SAMPLE'][0]['counter_end'])):
        changed=copy.deepcopy(native);changed['TICK_SAMPLE'][0][field]=value
        try:I.verify_tick(changed,2)
        except ValueError as error:E.require(str(error)=='irq latency tick actual counter validity/mode',
                                            'TSC_OBSERVER_NEGATIVE_CAUSE: '+name)
        else:raise ValueError('TSC_OBSERVER_FALSE_ACCEPTANCE: '+name)
        cases.append({'name':name,'reason':'irq latency tick actual counter validity/mode'})
    previous=os.environ.pop('TSC_CLOCKSOURCE_CONTRACT',None)
    try:
        try:I.verify_tick(native,2)
        except ValueError as error:E.require(str(error)=='irq latency native tick schema requires its source-bound successor',
                                            'TSC_OBSERVER_SCOPE_CAUSE')
        else:raise ValueError('TSC_OBSERVER_UNBOUND_NATIVE')
    finally:
        if previous is not None:os.environ['TSC_CLOCKSOURCE_CONTRACT']=previous
    cases.append({'name':'historical-contract','reason':'irq latency native tick schema requires its source-bound successor'})
    changed=copy.deepcopy(native);changed['TICK_BODY'][0]['below_budget']='PASS'
    try:I.verify_tick(changed,2)
    except ValueError as error:E.require(str(error)=='irq latency tick method/authority','TSC_OBSERVER_PROMOTION_CAUSE')
    else:raise ValueError('TSC_OBSERVER_TIMING_PROMOTION')
    cases.append({'name':'timing-promotion','reason':'irq latency tick method/authority'})
    return {'status':'PASS','original_commit':BASE,
        'original_source_sha256':hashlib.sha256(original.encode()).hexdigest(),
        'original_function_sha256':hashlib.sha256(body.encode()).hexdigest(),
        'original_rejection':'irq latency tick actual counter validity/mode',
        'inherited_replayed_cases':len(clock_cases)+len(tick_cases),
        'positive_schemas':['HPET','KVM','TSC'],'native':positive,'negatives':cases,
        'native_raw_sha256':E.identity(native),'timing_acceptance':False}


def run(evidence):
    directory=Path(evidence)/'native-observer-fixtures';directory.mkdir(parents=True,exist_ok=False)
    inputs={r['path']:r['sha256'] for r in E.manifest()['files']}
    for name in (SOURCE,TEST,'scripts/tsc-observer-fixtures.py',
                 'scripts/irq-latency-collector-host.c','scripts/irq-latency-interior-fixtures.py',
                 'scripts/irq_latency_evidence.py','scripts/irq_latency_pairs.py'):
        inputs[name]=E.sha(E.ROOT/name)
    commands=[]
    def command(name,argv):
        proc=subprocess.run(argv,cwd=E.ROOT,capture_output=True,text=True,timeout=180)
        stdout=directory/(name+'.stdout.log');stderr=directory/(name+'.stderr.log')
        stdout.write_text(proc.stdout);stderr.write_text(proc.stderr)
        commands.append({'name':name,'argv':argv,'exit':proc.returncode,
            'stdout':stdout.name,'stderr':stderr.name,'stdout_sha256':E.sha(stdout),'stderr_sha256':E.sha(stderr)})
        E.write(directory/(name+'.command.json'),commands[-1]);return proc
    flags=['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-fno-pie','-no-pie',
           '-ffunction-sections','-fdata-sections','-Wl,--gc-sections','-Ikernel/src/core']
    core='kernel/src/core/irq_latency_interior.c';time='kernel/src/core/irq_latency_time.c'
    for mode,options in (('normal',[]),('ubsan',['-fsanitize=undefined','-fno-sanitize-recover=all']),
                         ('asan',['-fsanitize=address','-fno-omit-frame-pointer'])):
        binary=directory/('observer-'+mode)
        built=command(mode+'-compile',[*flags,*options,TEST,core,time,'-o',str(binary)])
        E.require(built.returncode==0,'TSC_OBSERVER_C_COMPILE: '+mode)
        ran=command(mode+'-execute',[str(binary)])
        E.require(ran.returncode==0 and ran.stdout==MARKER and not ran.stderr,'TSC_OBSERVER_C_ORACLE: '+mode)
    for name,before,after,reason in MUTANTS:
        source=(E.ROOT/core).read_text();E.require(source.count(before)==1,'TSC_OBSERVER_MUTATION_ANCHOR')
        changed=directory/(name+'.c');changed.write_text(source.replace(before,after,1))
        binary=directory/(name+'-mutant')
        built=command(name+'-compile',[*flags,TEST,str(changed),time,'-o',str(binary)])
        E.require(built.returncode==0,'TSC_OBSERVER_MUTANT_COMPILE')
        ran=command(name+'-execute',[str(binary)])
        E.require(ran.returncode==1 and ran.stderr==reason and not ran.stdout,'TSC_OBSERVER_MUTANT_CAUSE')
    helper=V.module('irq-latency-host');collector=directory/'collector-normal'
    built=command('collector-compile',[*flags,*helper.subject_flags('collector'),
        *helper.SUBJECTS['collector'],'-o',str(collector)])
    E.require(built.returncode==0,'TSC_OBSERVER_COLLECTOR_COMPILE')
    # Original collector and all original controls execute unchanged. Their
    # synthetic CPU clocks provide decoder inputs, not runtime timing evidence.
    result=V.module('irq-latency-interior-fixtures').run(collector,directory/'inherited-fixtures')
    E.require(result['status']=='PASS','TSC_OBSERVER_INHERITED_FIXTURES')
    value={'status':'PASS','inputs':inputs,'commands':commands,
        'binaries':{name:E.sha(directory/name) for name in ('observer-normal','observer-ubsan','observer-asan',
                    'native-epoch-mutant','native-retries-mutant','collector-normal')},
        'actual_c_executions':3,'collector_executions':1,'actual_c_mutants':2,
        'inherited_cases':len(result['cases']),'decoder':decoder_controls(directory),
        'new_vm_boots':0,'new_kernel_builds':0,
        'authority':'Actual kernel C predicate and original synthetic collector; decoder compatibility only, no native guest observer or timing qualification claim.'}
    E.write(directory/'commands.json',commands)
    E.write(directory/'result.json',value);return verify(evidence)


def verify(evidence):
    directory=Path(evidence)/'native-observer-fixtures';value=read(directory/'result.json')
    E.require(value['actual_c_executions']==3 and value['actual_c_mutants']==2 and
              value['collector_executions']==1,'TSC_OBSERVER_POPULATION')
    for name,digest in value['inputs'].items():E.require(E.sha(E.ROOT/name)==digest,'TSC_OBSERVER_INPUT: '+name)
    expected={name+'-'+suffix for name in ('normal','ubsan','asan',*[m[0] for m in MUTANTS])
              for suffix in ('compile','execute')}|{'collector-compile'}
    E.require(len(value['commands'])==len(expected) and {r['name'] for r in value['commands']}==expected,
              'TSC_OBSERVER_COMMAND_COVERAGE')
    E.require(value['commands']==read(directory/'commands.json'),'TSC_OBSERVER_COMMAND_JOURNAL')
    for row in value['commands']:
        E.require(row==read(directory/(row['name']+'.command.json')),'TSC_OBSERVER_COMMAND_RECORD')
        out=directory/row['stdout'];err=directory/row['stderr']
        E.require(E.sha(out)==row['stdout_sha256'] and E.sha(err)==row['stderr_sha256'],'TSC_OBSERVER_LOG_BYTES')
        if row['name'].endswith('-compile'):E.require(row['exit']==0,'TSC_OBSERVER_COMPILE_RESULT')
        else:
            negative=next((m for m in MUTANTS if row['name']==m[0]+'-execute'),None)
            E.require(row['exit']==(1 if negative else 0) and
                      out.read_text()==('' if negative else MARKER) and
                      err.read_text()==(negative[3] if negative else ''),'TSC_OBSERVER_EXECUTION_RESULT')
    binaries={'observer-normal','observer-ubsan','observer-asan',
              'native-epoch-mutant','native-retries-mutant','collector-normal'}
    E.require(set(value['binaries'])==binaries,'TSC_OBSERVER_BINARY_COVERAGE')
    for name,digest in value['binaries'].items():
        E.require(E.sha(directory/name)==digest,'TSC_OBSERVER_BINARY_IDENTITY')
    commands={r['name']:r for r in value['commands']}
    flags=['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-fno-pie','-no-pie',
           '-ffunction-sections','-fdata-sections','-Wl,--gc-sections','-Ikernel/src/core']
    core='kernel/src/core/irq_latency_interior.c';time='kernel/src/core/irq_latency_time.c'
    for mode,options in (('normal',[]),('ubsan',['-fsanitize=undefined','-fno-sanitize-recover=all']),
                         ('asan',['-fsanitize=address','-fno-omit-frame-pointer'])):
        binary=directory/('observer-'+mode)
        E.require(commands[mode+'-compile']['argv']==[*flags,*options,TEST,core,time,'-o',str(binary)] and
                  commands[mode+'-execute']['argv']==[str(binary)],'TSC_OBSERVER_POSITIVE_COMMAND')
    for name,_,_,_ in MUTANTS:
        binary=directory/(name+'-mutant')
        E.require(commands[name+'-compile']['argv']==[*flags,TEST,str(directory/(name+'.c')),time,'-o',str(binary)] and
                  commands[name+'-execute']['argv']==[str(binary)],'TSC_OBSERVER_MUTANT_COMMAND')
    helper=V.module('irq-latency-host')
    E.require(commands['collector-compile']['argv']==[*flags,*helper.subject_flags('collector'),
        *helper.SUBJECTS['collector'],'-o',str(directory/'collector-normal')],'TSC_OBSERVER_COLLECTOR_COMMAND')
    original=(E.ROOT/'kernel/src/core/irq_latency_interior.c').read_text()
    for name,before,after,_ in MUTANTS:
        E.require((directory/(name+'.c')).read_text()==original.replace(before,after,1),
                  'TSC_OBSERVER_MUTANT_SOURCE')
    E.require(decoder_controls(directory)==value['decoder'],'TSC_OBSERVER_DECODER_REPLAY')
    return value
