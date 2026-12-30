"""One normal functional successor, with the closed placement failure retained."""
import copy
import json
from pathlib import Path
import memory_evidence as E

HISTORY = {
    'history/native-statistics-placement.json': 'a49bf7d1ba00c158e361d24c23ba2e8154ffacca14195d42848ffd7099d65fa1',
    'history/native-statistics-placement/native-clock-statistics/q35-kvm-smp8-1/result.json':
        '7549df59638304f170987194d52d1f31c20a7c02432b51cb9825ebb62fed04e6',
}


def expected(evidence):
    import per_cpu_evidence as V
    native=V.module('concurrency-baseline');spec=native.workload_spec()
    commands=['lockdiag timing-on']
    for command in spec['command_order']:commands+=['lockdiag stats',command,'lockdiag stats']
    commands+=['lockdiag timing-off']
    candidate=evidence/'candidates'/spec['measurement_candidate']
    identity=V.module('memory-observation-gate').verify_local_candidate(candidate)
    for name,digest in HISTORY.items():E.require(E.sha(evidence/name)==digest,'TSC_SUCCESSOR_HISTORY_BYTES')
    previous=json.loads((evidence/list(HISTORY)[1]).read_text())
    E.require(previous['status']=='FAIL' and previous['error']=='THREAD_AFFINITY_MISMATCH',
              'TSC_SUCCESSOR_HISTORY_STATUS')
    return {'schema':1,'role':'normal-native-statistics','build_input_sha256':E.identity(E.manifest()),
        'candidate_id':identity,'candidate':spec['measurement_candidate'],
        'machine':'q35','accel':'kvm','cpus':8,'ram':'2G','clock_profile':'native-tsc',
        'directory':'native-clock-statistics/q35-kvm-smp8-1','boots':1,'commands':commands,
        'host_tuning':False,'retries':0,'timing_acceptance':False,
        'predecessor':{'status':'REJECTED_INCOMPLETE_CLOSED','inputs':HISTORY,
            'vm_id':previous['vm_id'],'boot_id':previous['boot_id'],
            'candidate_id':previous['candidate_id'],'completed_commands':2,'planned_commands':11}}


def validate(row, wanted):
    E.require(row==wanted,'TSC_SUCCESSOR_DECLARATION_CHANGED')
    return True


def declaration(evidence,collect):
    evidence=Path(evidence);wanted=expected(evidence);path=evidence/'native-statistics-successor.json'
    if not path.exists():
        E.require(collect,'TSC_SUCCESSOR_DECLARATION_MISSING');E.write(path,wanted)
    row=json.loads(path.read_text());validate(row,wanted)
    return row


def controls(wanted):
    validate(wanted,wanted);rows=[]
    for key,value in [('candidate_id','foreign'),('build_input_sha256','foreign'),('cpus',4),
                      ('clock_profile','hpet-clock'),('host_tuning',True),('retries',1),
                      ('commands',wanted['commands'][:-1]),('predecessor',None)]:
        row=copy.deepcopy(wanted);row[key]=value
        try:validate(row,wanted)
        except ValueError as error:E.require(str(error)=='TSC_SUCCESSOR_DECLARATION_CHANGED','TSC_SUCCESSOR_CONTROL_CAUSE')
        else:raise ValueError('TSC_SUCCESSOR_FALSE_ACCEPTANCE')
        rows.append({'field':key,'status':'EXPECTED_REJECTION'})
    return {'status':'PASS','positive':1,'negative':rows,'new_boots':0}


def calibration_expected(evidence, commands):
    """One unchanged workload control after a raw native qualification refusal."""
    import per_cpu_evidence as V
    import registry_accounting_current as current
    E.require(current.enabled(), 'TSC_STATISTICS_CALIBRATION_SCOPE')
    original=evidence/'native-clock-statistics/q35-kvm-smp8-1'
    raw=json.loads((original/'result.json').read_text())
    envelope=V.module('verify-device-mapping-cache').envelope(original,commands,8,'normal','kvm')
    selection=__import__('clocksource_evidence').boot(envelope['serial'],8)
    native=selection['native']
    E.require(raw['status']=='COLLECTED' and raw['cleanup'] and selection['source'] in (1,2) and
              native['status']=='REJECTED_NATIVE_SOURCE' and native['reason']==1 and
              native['rejections'] and all(row['reason']==5 and row['replay']=='FULL_REPLAY' and
                  not row['fixture'] for row in native['rejections']),
              'TSC_STATISTICS_CALIBRATION_REFUSAL')
    return dict(schema=1,original='native-clock-statistics/q35-kvm-smp8-1',
        directory='native-clock-statistics/q35-kvm-smp8-calibration-successor',
        boots=1,retries=0,cpus=8,required_source=4,commands=commands,
        machine='q35',accel='kvm',ram='2G',clock_profile='native-tsc',
        host_tuning=False,concurrent_executor_build_or_compression=False,
        build_input_sha256=E.identity(E.manifest()),
        consumers={name:E.sha(E.ROOT/'scripts'/name) for name in
            ('tsc_statistics_successor.py','lock-validator.py')},
        inputs={name:E.sha(original/name) for name in
            ('qemu-serial.log','framed.jsonl','result.json','launch.json',
             'host-before.raw.json','host-after.raw.json')},
        predecessor=dict(identity={key:raw[key] for key in ('vm_id','boot_id','candidate_id')},
                         selected=selection['source'],native_workload_credit=0),
        stop='One normal unchanged successor. Any failure remains incomplete; no further population or retry.')


def calibration_capture(evidence, commands=None):
    evidence=Path(evidence);path=evidence/'native-statistics-calibration-successor.json'
    if not path.exists():return 'native-clock-statistics/q35-kvm-smp8-1',None
    import per_cpu_evidence as V
    if commands is None:
        commands=['lockdiag timing-on']
        for name in V.module('concurrency-baseline').workload_spec()['command_order']:
            commands+=['lockdiag stats',name,'lockdiag stats']
        commands+=['lockdiag timing-off']
    E.require(not (evidence/'history/native-statistics-placement.json').exists() and
              not (evidence/'native-statistics-placement.json').exists(),
              'TSC_STATISTICS_CALIBRATION_AMBIGUOUS_ROLE')
    wanted=calibration_expected(evidence,commands);value=json.loads(path.read_text())
    if value != wanted:
        __import__('workload_consumer_revision').verify(evidence,value,wanted)
    else:
        validate(value,wanted)
    return value['directory'],value
