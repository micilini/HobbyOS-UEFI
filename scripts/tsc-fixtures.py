#!/usr/bin/env python3
"""Raw native-clock decoder negatives, seeded from an authenticated real boot."""
import json
import copy
from pathlib import Path
import shutil
import tempfile
import memory_evidence as E
import per_cpu_evidence as V
import tsc_evidence as T


def changed(lines,marker,fields,occurrence=0):
    result=list(lines);indices=[i for i,line in enumerate(lines) if line.startswith(marker+' ')]
    index=indices[occurrence];row=dict(v.split('=',1) for v in lines[index].split()[1:])
    row.update({k:str(v) for k,v in fields.items()})
    result[index]=marker+' '+' '.join(k+'='+v for k,v in row.items())
    return result


def controls(lines):
    positive=T.boot(lines,4,4);config=positive['configuration']
    cpus=T.records(lines,'[TSC_CPU]');exchanges=T.records(lines,'[TSC_EXCHANGE]')
    cases=[
        ('unknown-calibration',changed(lines,'[TSC_SOURCE]',{'calibration':3}),'TSC_CALIBRATION_SCHEMA'),
        ('missing-cpu',[l for l in lines if not l.startswith('[TSC_CPU] version=1 cpu=3 ')],'TSC_CPU_COVERAGE'),
        ('duplicate-cpu',lines+[next(l for l in lines if l.startswith('[TSC_CPU] '))],'TSC_DUPLICATE_RECORD'),
        ('reused-apic',changed(lines,'[TSC_CPU]',{'apic':cpus[0]['apic']},1),'TSC_APIC_UNIQUENESS'),
        ('invariant-absent',changed(lines,'[TSC_CPU]',{'invariant_d':0}),'TSC_PREPARED_CAPABILITY'),
        ('counter-endpoint',changed(lines,'[TSC_POINT]',{'before':0}),'TSC_REFERENCE_GEOMETRY'),
        ('hpet-conversion',changed(lines,'[TSC_POINT]',{'ns':T.records(lines,'[TSC_POINT]')[0]['ns']+1}),
         'TSC_REFERENCE_HPET_CONVERSION'),
        ('unsupported-rate',changed(lines,'[TSC_CPU]',{'denominator':1,'numerator':1,'crystal':1}),
         'TSC_CPUID_RATE_AGREEMENT'),
        ('wrong-frequency',changed(lines,'[TSC_SOURCE]',{'frequency':config['frequency']+1}),
         'TSC_COMPLETE_RATE_UNCERTAINTY'),
        ('wrong-multiplier',changed(lines,'[TSC_SOURCE]',{'multiplier':config['multiplier']+1}),'TSC_CONVERSION_ERROR'),
        ('wrong-origin',changed(lines,'[TSC_SOURCE]',{'origin_counter':config['origin_counter']+1}),'TSC_COMMON_ORIGIN'),
        ('changed-tolerance',changed(lines,'[TSC_SOURCE]',{'rate_ppm':1001}),'TSC_FROZEN_LIMITS'),
        ('stale-ack',changed(lines,'[TSC_EXCHANGE]',{'ack':0}),'TSC_EXCHANGE_IDENTITY'),
        ('wrong-vcpu',changed(lines,'[TSC_EXCHANGE]',{'slot':31}),'TSC_EXCHANGE_IDENTITY'),
        ('wrong-apic',changed(lines,'[TSC_EXCHANGE]',{'apic':0xffffffff}),'TSC_EXCHANGE_IDENTITY'),
        ('reversed-ap',changed(lines,'[TSC_EXCHANGE]',{'ap_receive':exchanges[0]['ap_send']+1}),
         'TSC_EXCHANGE_CHRONOLOGY'),
        ('mixed-sync-epoch',changed(lines,'[TSC_SOURCE]',{'sync_reference':1}),'TSC_EXCHANGE_CHRONOLOGY'),
        ('missing-exchange',[l for l in lines if l!=next(x for x in lines if x.startswith('[TSC_EXCHANGE] '))],
         'TSC_ALL_CPU_EXCHANGES'),
        ('fixture-promoted',changed(lines,'[TSC_SOURCE]',{'fixture':1}),'TSC_SELECTION_PARTIAL'),
        ('failure-id-recycled',changed(lines,'[CLOCKSOURCE]',{'source':3,'epoch':3}),'TSC_SELECTION_SCHEMA'),
        ('partial-selected',changed(lines,'[TSC_SOURCE]',{'qualified':0}),'TSC_PROVIDER_PRIORITY')]
    results=[]
    for name,mutated,reason in cases:
        try:T.boot(mutated,4,4)
        except ValueError as error:
            E.require(str(error)==reason,'TSC_FIXTURE_WRONG_CAUSE: '+name+' '+str(error))
        else:raise ValueError('TSC_FIXTURE_ACCEPTED: '+name)
        results.append({'name':name,'reason':reason,'sha256':E.identity(mutated)})
    revision=__import__('tsc_current').contract().get('calibration_revision',1)
    E.require(T.calibration_revision(lines,revision)==revision,'TSC_FIXTURE_CURRENT_CALIBRATION')
    binding=[]
    if revision==2:
        for name,mutated in [('legacy-calibration',changed(lines,'[TSC_SOURCE]',{'calibration':1})),
                             ('missing-calibration',[l.replace(' calibration=2','') for l in lines])]:
            try:T.calibration_revision(mutated,revision)
            except ValueError as error:
                E.require(str(error)=='TSC_CALIBRATION_SOURCE_BINDING','TSC_FIXTURE_BINDING_CAUSE')
            else:raise ValueError('TSC_FIXTURE_BINDING_ACCEPTED: '+name)
            binding.append({'name':name,'reason':'TSC_CALIBRATION_SOURCE_BINDING','sha256':E.identity(mutated)})
    return {'positive':positive,'negatives':results,'calibration_binding_negatives':binding,
            'diagnostic_promoted_to_timing_acceptance':False}


def source_controls():
    codegen=V.module('tsc-codegen');baseline=codegen.source_contract();results=[]
    cases=[('unauthorized-adjustment','tsc_clocksource.c','void tsc_clocksource_report(void)',
            'void injected_writer(void){cpu_write_msr_safe(0x3b,0);}\nvoid tsc_clocksource_report(void)',
            'TSC_UNAUTHORIZED_ADJUSTMENT'),
           ('fast-reader-recursion','tsc_clocksource.c','uint64_t counter = tsc_ordered(), ns = 0;',
            'spin_lock(0); uint64_t counter = tsc_ordered(), ns = 0;','TSC_FAST_PATH_RECURSIVE_SERVICE')]
    with tempfile.TemporaryDirectory(prefix='native-clock-source-negative-') as temporary:
        root=Path(temporary);directory=root/'kernel/src/core';directory.mkdir(parents=True)
        for name,file,before,after,reason in cases:
            for source in ('tsc_clocksource.c','clocksource.c','clock.c'):
                text=(E.ROOT/'kernel/src/core'/source).read_text()
                if source==file:
                    E.require(text.count(before)==1,'TSC_SOURCE_FIXTURE_ANCHOR');text=text.replace(before,after)
                (directory/source).write_text(text)
            try:codegen.source_contract(root)
            except ValueError as error:E.require(str(error)==reason,'TSC_SOURCE_FIXTURE_WRONG_CAUSE')
            else:raise ValueError('TSC_SOURCE_FIXTURE_ACCEPTED: '+name)
            results.append({'name':name,'reason':reason})
    return {'positive':baseline,'negatives':results,'authority':'Static consumer controls; compiled C mutants are separate.'}


def cpu_identity_controls():
    import stack_guard_evidence as S
    actual=[{'cpu_index':0,'apic_id':6,'qom_path':'/machine/cpu0','thread_id':123},
            {'cpu_index':1,'apic_id':9,'qom_path':'/machine/cpu1','thread_id':456}]
    topology={0:6,1:9};expected=copy.deepcopy(actual)
    old=[{key:value for key,value in row.items() if key!='thread_id'} for row in actual]
    E.require(S.verify_cpu_identity(actual,expected,topology)=={0:6,1:9} and
              S.verify_cpu_identity(actual,old,topology)=={0:6,1:9},'TSC_CPU_IDENTITY_POSITIVE')
    cases=[]
    for name,change,reason in (
        ('wrong-thread',lambda a,e:e[0].update(thread_id=789),'stack raw QMP/owner CPU identity differs'),
        ('missing-thread',lambda a,e:a[0].update(thread_id=None),'stack QMP thread identity invalid'),
        ('reused-thread',lambda a,e:a[0].update(thread_id=456),'stack QMP thread identity invalid'),
        ('wrong-apic',lambda a,e:e[0].update(apic_id=9),'stack raw QMP/owner CPU identity differs'),
        ('mixed-schema',lambda a,e:e[0].pop('thread_id'),'stack CPU identity schema differs'),
        ('unknown-field',lambda a,e:[row.update(extra=1) for row in e],'stack CPU identity schema differs')):
        a,e=copy.deepcopy(actual),copy.deepcopy(expected);change(a,e)
        try:S.verify_cpu_identity(a,e,topology)
        except ValueError as error:E.require(str(error)==reason,'TSC_CPU_IDENTITY_WRONG_CAUSE: '+name)
        else:raise ValueError('TSC_CPU_IDENTITY_FALSE_ACCEPTANCE: '+name)
        cases.append({'name':name,'reason':reason})
    return {'positive_schemas':2,'negatives':cases,'new_boots':0}


def successor_controls(evidence):
    path=Path(evidence)/'native-boot-successor.json'
    if not path.exists() or json.loads(path.read_text()).get('schema')!=2:
        return dict(status='NOT_APPLICABLE',new_boots=0)
    declaration=json.loads(path.read_text());gate=V.module('tsc-clocksource')
    names,history=gate.native_boot_successor(evidence,declaration)
    rejected=Path(evidence)/history['path']/'qemu-serial.log'
    lines=rejected.read_text().splitlines()
    decision=T.native_decision(lines,4,history['proof']['selection']['source'],0)
    E.require(decision['reason'] in (1,5) and decision['rejections'] and
              all(r['reason']==5 and r['replay']=='FULL_REPLAY' and not r.get('fixture',False)
                  for r in decision['rejections']), 'TSC_SUCCESSOR_RATE_FIXTURE_SEED')
    stage='TSC_PREPARATION_REJECTION_STAGE' if decision['reason']==1 else 'TSC_GLOBAL_RATE_REJECTION_STAGE'
    decoder_cases=[
        ('partial-frequency-publication',changed(lines,'[TSC_SOURCE]',{'frequency':1}),
         stage),
        ('partial-origin-publication',changed(lines,'[TSC_SOURCE]',{'origin_counter':1}),
         stage),
        ('missing-participant',[l for l in lines if not l.startswith('[TSC_CPU] version=1 cpu=3 ')],
         'TSC_CPU_COVERAGE'),
        ('changed-bound',changed(lines,'[TSC_SOURCE]',{'rate_ppm':1001}),'TSC_FROZEN_LIMITS')]
    good=Path(evidence)/history['attempted_prefix'][0]['path']/'qemu-serial.log'
    feasible=[l for l in good.read_text().splitlines() if not l.startswith('[TSC_EXCHANGE] ')]
    feasible=changed(feasible,'[TSC_SOURCE]',dict(qualified=0,reason=5,frequency=0,multiplier=0,
        origin_counter=0,origin_ns=0,sync_reference=0))
    for cpu in range(4):
        feasible=changed(feasible,'[TSC_CPU]',dict(status=2,rounds=0,offset_lower=0,offset_upper=0),cpu)
    decoder_cases.append(('feasible-frequency-falsely-refused',feasible,'TSC_UNPROVEN_GLOBAL_RATE_REJECTION'))
    if decision['reason']==1:
        local=changed(feasible,'[TSC_SOURCE]',dict(reason=1))
        local=changed(local,'[TSC_CPU]',dict(status=4,reason=5,lower_hz=0,upper_hz=0),1)
        decoder_cases.append(('feasible-cpu-falsely-refused',local,'TSC_UNPROVEN_RATE_REJECTION'))
    results=[]
    for name,mutated,reason in decoder_cases:
        try:T.native_decision(mutated,4,1,0)
        except ValueError as error:E.require(str(error)==reason,'TSC_SUCCESSOR_DECODER_CAUSE: '+name+' '+str(error))
        else:raise ValueError('TSC_SUCCESSOR_DECODER_ACCEPTED: '+name)
        results.append(dict(name=name,reason=reason,sha256=E.identity(mutated)))
    declaration_cases=[
        ('retry-enabled',lambda d:d.update(automatic_retry=True),'TSC_BOOT_PREFIX_SUCCESSOR_FINITE_PLAN'),
        ('extra-population',lambda d:d.update(maximum_successor_populations=2),'TSC_BOOT_PREFIX_SUCCESSOR_FINITE_PLAN'),
        ('short-series',lambda d:d.update(boots=2),'TSC_BOOT_PREFIX_SUCCESSOR_FINITE_PLAN'),
        ('fallback-credit',lambda d:d.update(required_source=1),'TSC_BOOT_PREFIX_SUCCESSOR_FINITE_PLAN'),
        ('different-cpus',lambda d:d.update(cpus=8),'TSC_BOOT_PREFIX_SUCCESSOR_FINITE_PLAN'),
        ('lost-prefix',lambda d:d.update(original_prefix=['native-2']),'TSC_BOOT_PREFIX_SUCCESSOR_FINITE_PLAN'),
        ('changed-commands',lambda d:d.update(commands=d['commands'][:-1]),'TSC_BOOT_PREFIX_SUCCESSOR_FINITE_PLAN'),
        ('different-source',lambda d:d.update(build_input_sha256='0'*64),'TSC_BOOT_PREFIX_SUCCESSOR_SOURCE'),
        ('different-consumer',lambda d:d.update(consumer_sha256='0'*64),'TSC_BOOT_PREFIX_SUCCESSOR_SOURCE'),
        ('different-decoder',lambda d:d.update(native_decoder_sha256='0'*64),'TSC_BOOT_PREFIX_SUCCESSOR_SOURCE'),
        ('changed-raw',lambda d:d['inputs'][d['original']].update({'qemu-serial.log':'0'*64}),'TSC_BOOT_PREFIX_SUCCESSOR_INPUTS'),
        ('changed-identity',lambda d:d['identities'][d['original']].update(vm_id='wrong'),'TSC_BOOT_PREFIX_SUCCESSOR_INPUTS')]
    for name,mutate,reason in declaration_cases:
        value=copy.deepcopy(declaration);mutate(value)
        try:gate.native_boot_successor(evidence,value)
        except ValueError as error:E.require(str(error)==reason,'TSC_SUCCESSOR_PLAN_CAUSE: '+name+' '+str(error))
        else:raise ValueError('TSC_SUCCESSOR_PLAN_ACCEPTED: '+name)
        results.append(dict(name=name,reason=reason,sha256=E.identity(value)))
    # Match the persisted JSON containers without dropping any refusal field.
    return dict(status='PASS',roles=names,refusal=json.loads(E.canonical(decision)),negative_controls=results,
        inputs={str(p.relative_to(evidence)):E.sha(p) for p in (path,rejected,good)},
        scope='Raw decoder and bounded plan controls; no new boot or timing authority.',new_boots=0)


def runtime_controls():
    """Exercise atomic record framing without changing provider authority."""
    prefixes=('', '50', '[REAPER] FREE id=', ' generation=', '35 reason=',
              'KILLED', 'NORMAL stack_bytes=16384',
              '[REAPER] FREE id=50 generation=35 reason=NORMAL stack_bytes=16384')
    header='[TSC_RUNTIME] version=1 cpu=2 source=2 epoch=2 valid=1 native=0'
    state='[TSC_RUNTIME_STATE] version=1 cpu=2 apic=2 counter=100 ns=100 reads=1 windows=0 reference_ns=100 points=0'
    point='[TSC_RUNTIME_POINT] version=1 index=0 result=0 before=10 after=20 ticks=1 ns=10 period=10000000 mode=1 retries=0 valid=1'
    selection=dict(source=4,epoch=4,cpus=[dict(preparation=dict(apic=i)) for i in range(4)],
        native=dict(configuration=dict(origin_ns=1,origin_counter=1,multiplier=1<<32,frequency=10**9)))
    positives=[]
    for source in (1,2,4):
        line=header.replace('source=2',f'source={source}').replace('epoch=2',f'epoch={source}')
        if source==4:line=line.replace('native=0','native=1')
        expected=dict(selection,source=source,epoch=source)
        baseline=T.runtime([line,state] if source==4 else [line],expected)
        for index,prefix in enumerate(prefixes):
            records=[prefix+line,prefix+state] if source==4 else [prefix+line]
            E.require(T.runtime(records,expected)==baseline,'TSC_RUNTIME_CONTROL_POSITIVE')
            positives.append(dict(name=f'provider-{source}-prefix-{index}',sha256=E.identity(records)))
    for prefix in prefixes:
        E.require(T.runtime_atomic_lines([prefix+point])==[point],'TSC_RUNTIME_POINT_PREFIX')
        positives.append(dict(name='reference-prefix-'+str(len(positives)),sha256=E.identity([prefix+point])))
    cases=[
        ('unknown-prefix',['noise'+header],'TSC_RUNTIME_ATOMIC_PREFIX'),
        ('structured-prefix',['[OTHER] '+header],'TSC_RUNTIME_ATOMIC_PREFIX'),
        ('duplicate-atomic-marker',[header+header],'TSC_RUNTIME_ATOMIC_CARDINALITY'),
        ('duplicate-record',[header,header],'TSC_RUNTIME_PROVIDER'),
        ('unknown-kind',[header.replace('[TSC_RUNTIME]','[TSC_RUNTIME_EXTRA]')],'TSC_RUNTIME_ATOMIC_KIND'),
        ('split-record',[header.removesuffix(' native=0'),'native=0'],'TSC_RUNTIME_FIELDS'),
        ('suffix-fragment',[header+' generation=35'],'TSC_RUNTIME_FIELDS'),
        ('suffix-text',[header+' garbage'],'TSC_RECORD_FIELD'),
        ('missing-field',[header.replace(' epoch=2','')],'TSC_RUNTIME_FIELDS'),
        ('extra-field',[header+' unknown=0'],'TSC_RUNTIME_FIELDS'),
        ('duplicate-field',[header+' native=0'],'TSC_RECORD_FIELD'),
        ('overflow',[header.replace('cpu=2','cpu='+str(1<<64))],'TSC_RECORD_RANGE'),
        ('invalid-number',[header.replace('valid=1','valid=yes')],'TSC_RECORD_FIELD'),
        ('wrong-version',[header.replace('version=1','version=2')],'TSC_RECORD_SCHEMA'),
        ('wrong-provider',[header.replace('source=2','source=1')],'TSC_RUNTIME_PROVIDER'),
        ('wrong-epoch',[header.replace('epoch=2','epoch=1')],'TSC_RUNTIME_PROVIDER'),
        ('invalid-sample',[header.replace('valid=1','valid=0')],'TSC_RUNTIME_PROVIDER'),
        ('fallback-native-claim',[header.replace('native=0','native=1')],'TSC_FALLBACK_NATIVE_CLAIM'),
        ('fallback-state',[header,state],'TSC_FALLBACK_NATIVE_CLAIM'),
        ('fallback-reference',[header,point],'TSC_FALLBACK_NATIVE_CLAIM')]
    negatives=[]
    for name,lines,reason in cases:
        try:T.runtime(lines,dict(source=2,epoch=2))
        except ValueError as error:E.require(str(error)==reason,'TSC_RUNTIME_CONTROL_CAUSE: '+name+' '+str(error))
        else:raise ValueError('TSC_RUNTIME_CONTROL_ACCEPTED: '+name)
        negatives.append(dict(name=name,reason=reason,sha256=E.identity(lines)))
    return dict(status='PASS',positives=positives,negatives=negatives,new_boots=0,
        authority='Synthetic framing controls over the real decoder; guest envelopes and native calibration remain independently required.')


def run(evidence,seed=None):
    evidence=Path(evidence);directory=evidence/'native-clock-fixtures';directory.mkdir(exist_ok=False)
    if seed is None and (evidence/'native-boot-successor.json').exists():
        names,_=V.module('tsc-clocksource').native_boot_successor(evidence,
            json.loads((evidence/'native-boot-successor.json').read_text()))
        seed=evidence/'native-clock-boots'/names[0]/'qemu-serial.log'
    seed=Path(seed) if seed else evidence/'native-clock-boots/native-1/qemu-serial.log'
    target=directory/'native-boot.log';shutil.copyfile(seed,target)
    source_names=['scripts/tsc_evidence.py','scripts/tsc-fixtures.py','scripts/tsc-codegen.py','scripts/tsc-clocksource.py',
                  'scripts/stack_guard_evidence.py',
                  'kernel/src/core/tsc_clocksource.c','kernel/src/core/clocksource.c','kernel/src/core/clock.c']
    value={'status':'PASS','seed':target.relative_to(evidence).as_posix(),'seed_sha256':E.sha(target),
           'seed_origin':str(seed),'inputs':{name:E.sha(E.ROOT/name) for name in source_names},
           'decoder':controls(target.read_text().splitlines()),'source':source_controls(),
           'cpu_identity':cpu_identity_controls(),
           'successor':successor_controls(evidence),
           'runtime_framing':runtime_controls(),
           'authority':'Mutations of retained raw bytes/static controls; zero new guest boots.'}
    E.write(evidence/'native-clock-fixtures.json',value);return verify(evidence)


def verify(evidence):
    evidence=Path(evidence);value=json.loads((evidence/'native-clock-fixtures.json').read_text())
    for name,digest in value['inputs'].items():E.require(E.sha(E.ROOT/name)==digest,'TSC_FIXTURE_SOURCE')
    path=evidence/value['seed'];E.require(E.sha(path)==value['seed_sha256'],'TSC_FIXTURE_SEED')
    E.require(controls(path.read_text().splitlines())==value['decoder'] and source_controls()==value['source'] and
              cpu_identity_controls()==value['cpu_identity'] and
              successor_controls(evidence)==value['successor'] and
              runtime_controls()==value['runtime_framing'],
              'TSC_FIXTURE_REPLAY');return value
