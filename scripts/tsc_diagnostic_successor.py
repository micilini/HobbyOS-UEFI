"""One declared diagnostic successor after a replayable rate refusal."""
import copy
import json
from pathlib import Path
import memory_evidence as E

COMMANDS = ['clockdiag check', 'clockdiag check',
            'accounttest clock-smp 32 1000000', 'irq check']
DECLARATION = 'native-pause-qualified-diagnostic.json'


def expected(evidence, role='pause'):
    import per_cpu_evidence as V
    import runqueue_current as current
    E.require(current.enabled(), 'TSC_PAUSE_SUCCESSOR_SCOPE')
    E.require(role in ('pause', 'readback'), 'TSC_DIAGNOSTIC_SUCCESSOR_ROLE')
    original = Path(evidence) / 'native-clock-boots' / role
    raw = json.loads((original / 'result.json').read_text())
    envelope = V.module('verify-device-mapping-cache').envelope(
        original, COMMANDS, 4, native_pause=role == 'pause')
    selection = __import__('clocksource_evidence').boot(envelope['serial'], 4)
    native = selection['native']
    E.require(raw['status'] == 'COLLECTED' and raw['cleanup'] and
        selection['source'] in (1, 2) and native['status'] == 'REJECTED_NATIVE_SOURCE' and
        native['reason'] == 1 and native['rejections'] and
        all(row['reason'] == 5 and row['replay'] == 'FULL_REPLAY' and
            not row['fixture'] for row in native['rejections']),
        'TSC_PAUSE_SUCCESSOR_REFUSAL')
    candidate = V.module('memory-observation-gate').verify_local_candidate(
        Path(evidence) / 'candidates/selftest')
    E.require(raw['candidate_id'] == candidate, 'TSC_PAUSE_SUCCESSOR_CANDIDATE')
    value = dict(schema=1, original='native-clock-boots/pause',
        directory='native-clock-boots/pause-calibration-successor',
        boots=1, retries=0, cpus=4, required_source=4, commands=COMMANDS,
        machine='q35', accel='kvm', ram='2G', clock_profile='native-tsc',
        fault_trace=True, native_clock_pause=True, host_tuning=False,
        concurrent_executor_build_or_compression=False,
        build_input_sha256=E.identity(E.manifest()),
        consumers={name: E.sha(E.ROOT / 'scripts' / name) for name in
                   ('tsc_diagnostic_successor.py', 'tsc-clocksource.py')},
        inputs={name: E.sha(original / name) for name in
                ('qemu-serial.log', 'framed.jsonl', 'result.json', 'launch.json',
                 'host-before.raw.json', 'host-after.raw.json', 'native-clock-' + role + '.json')},
        predecessor=dict(identity={key: raw[key] for key in ('vm_id', 'boot_id', 'candidate_id')},
                         selected=selection['source'], native_diagnostic_credit=0,
                         rejections=native['rejections']),
        stop='One unchanged diagnostic successor. Any refusal remains incomplete; no automatic retry or further successor.')
    if role == 'readback':
        import tsc_readback as R
        facts, data, receipt = R.load(original)
        E.require(not raw.get('native_clock_pause') and raw['native_clock_readback'] and
            not raw['trace_enabled'] and receipt['end'] == 'disconnect' and
            receipt['resumed'] is False and
            int.from_bytes(data['g_tsc_decided'], 'little') == 1 and
            int.from_bytes(data['g_tsc_qualified'], 'little') == 0 and
            int.from_bytes(data['g_source'], 'little') == selection['source'] and
            int.from_bytes(data['g_source_epoch'], 'little') == selection['source'] and
            not any(data['g_tsc_conversion']) and not any(data['g_tsc_conversion_guard']),
            'TSC_READBACK_SUCCESSOR_REFUSED_STATE')
        for row in native['cpus']:
            start = row['cpu'] * facts['cpu']['size']
            blob = data['g_tsc_cpu'][start:start + facts['cpu']['size']]
            E.require(all(R.value(blob, facts['cpu'][key]) == row[key]
                          for key in ('status', 'reason')) and
                      all(R.value(blob, facts['cpu'][key]) == 0
                          for key in ('busy', 'reads', 'references')),
                      'TSC_READBACK_SUCCESSOR_CPU_STATE')
        value.update(schema=2, role=role, original='native-clock-boots/readback',
            directory='native-clock-boots/readback-calibration-successor',
            fault_trace=False, native_clock_pause=False, native_clock_readback=True)
        value['consumers'].update({name: E.sha(E.ROOT / 'scripts' / name) for name in
                                  ('tsc_readback.py', 'tsc-readback-fixtures.py')})
        names = ('qemu-serial.log', 'framed.jsonl', 'result.json', 'launch.json',
                 'host-before.raw.json', 'host-after.raw.json', 'native-clock-readback.json',
                 'native-clock-readback.gdb', 'native-clock-stopped.jsonl', 'commands.jsonl',
                 'symbols.txt', 'elf-facts.json')
        value['inputs'] = {name: E.sha(original / name) for name in names}
        value['inputs'].update({row['file']: E.sha(original / row['file'])
                                for row in receipt['captures']})
    # Native interval helpers return tuples; the declaration uses JSON arrays.
    return json.loads(E.canonical(value))


def validate(row, wanted):
    E.require(row == wanted, 'TSC_PAUSE_SUCCESSOR_DECLARATION_CHANGED')


def controls(wanted):
    validate(wanted, wanted)
    validate(json.loads(E.canonical(wanted)), wanted)
    cases = []
    changes = [('schema', wanted['schema'] + 1), ('directory', wanted['original']), ('boots', 2),
        ('retries', 1), ('cpus', 8), ('required_source', 2), ('commands', COMMANDS[:-1]),
        ('clock_profile', 'normal'), ('fault_trace', not wanted['fault_trace']), ('host_tuning', True),
        ('build_input_sha256', 'foreign'), ('consumers', {}), ('inputs', {}),
        ('predecessor', None), ('concurrent_executor_build_or_compression', True)]
    if wanted['schema'] == 2:
        changes += [('role', 'pause'), ('native_clock_pause', True),
                    ('native_clock_readback', False), ('original', 'native-clock-boots/pause')]
    if wanted['schema'] == 3:
        changes += [('role', 'counter-regression'), ('maximum_successor_populations', 2),
                    ('native_clock_pause', True), ('native_clock_readback', True)]
    if wanted['schema'] == 4:
        changes += [('role', 'recursive'), ('maximum_successor_populations', 2),
                    ('native_clock_fault_readback', False), ('original', wanted['directory'])]
        for key, value in (('selected', 4), ('native_fault_credit', 1), ('kvm_window_ns', 100000),
                           ('tsc_interval_hz', [1, 2]), ('identity', {})):
            changes.append(('predecessor', dict(wanted['predecessor'], **{key:value})))
    for key, value in changes:
        row = copy.deepcopy(wanted)
        row[key] = value
        try:
            validate(row, wanted)
        except ValueError as error:
            E.require(str(error) == 'TSC_PAUSE_SUCCESSOR_DECLARATION_CHANGED',
                      'TSC_PAUSE_SUCCESSOR_CONTROL_CAUSE')
        else:
            raise ValueError('TSC_PAUSE_SUCCESSOR_FALSE_ACCEPTANCE')
        cases.append(dict(field=key, status='EXPECTED_REJECTION'))
    return dict(status='PASS', positives=2, negatives=cases, new_guest_boots=0)


def capture(evidence, role='pause'):
    evidence = Path(evidence)
    E.require(role in ('pause', 'readback'), 'TSC_DIAGNOSTIC_SUCCESSOR_ROLE')
    path = evidence / ('native-' + role + '-qualified-diagnostic.json')
    if not path.exists():
        return role, None
    E.require(role != 'pause' or not (evidence / 'native-pause-capture-repair.json').exists(),
              'TSC_PAUSE_SUCCESSOR_AMBIGUOUS_ROLE')
    wanted = expected(evidence, role)
    validate(json.loads(path.read_text()), wanted)
    control = controls(wanted)
    E.require(json.loads((evidence / ('native-' + role + '-qualified-controls.json')).read_text()) == control,
              'TSC_PAUSE_SUCCESSOR_CONTROL_DRIFT')
    return Path(wanted['directory']).name, dict(path=wanted['original'],
        outcome='NATIVE_QUALIFICATION_REFUSED', native_fault_credit=0,
        ordinary_boot_credit=0, declaration=wanted, controls=control)


def expected_recursive(evidence):
    """One unchanged recursive control after an authenticated rate refusal."""
    import per_cpu_evidence as V
    E.require(__import__('wake_current').enabled(), 'TSC_RECURSIVE_SUCCESSOR_SCOPE')
    evidence=Path(evidence);original=evidence/'native-clock-boots/recursive'
    raw=json.loads((original/'result.json').read_text())
    refusal=V.module('verify-memory-observation').verify_run(original/'qemu-serial.log',
        failure_experiment='native-clock-recursive',native_preparation_refusal=True)
    E.require(refusal['status']=='REJECTED_NATIVE_CLOCK_PREPARATION' and
              refusal['native_fault_credit']==0,'TSC_RECURSIVE_SUCCESSOR_NOT_REFUSED')
    candidate=V.module('memory-observation-gate').verify_local_candidate(evidence/'candidates/selftest')
    E.require(raw['candidate_id']==candidate,'TSC_RECURSIVE_SUCCESSOR_CANDIDATE')
    names=('qemu-serial.log','framed.jsonl','result.json','launch.json','host-before.raw.json',
           'host-after.raw.json','symbols.txt','elf-facts.json')
    value=dict(schema=3,role='recursive',original='native-clock-boots/recursive',
        directory='native-clock-boots/recursive-calibration-successor',boots=1,retries=0,
        maximum_successor_populations=1,cpus=4,required_source=4,commands=['clockdiag recursive'],
        machine='q35',accel='kvm',ram='2G',clock_profile='native-tsc',fault_trace=True,
        native_clock_pause=False,native_clock_readback=False,host_tuning=False,
        concurrent_executor_build_or_compression=False,build_input_sha256=E.identity(E.manifest()),
        consumers={name:E.sha(E.ROOT/'scripts'/name) for name in
            ('tsc_diagnostic_successor.py','tsc-clocksource.py','tsc_evidence.py','verify-memory-observation.py')},
        inputs={name:E.sha(original/name) for name in names},
        predecessor=dict(identity={k:raw[k] for k in ('vm_id','boot_id','candidate_id')},
                         native_fault_credit=0,validation=refusal),
        stop='One unchanged recursive control; source 4 and the original permanent-failure readback remain mandatory. Any refusal or wrong cause stops without another successor.')
    return json.loads(E.canonical(value))


def recursive_capture(evidence):
    evidence=Path(evidence);path=evidence/'native-recursive-qualified-fault.json'
    if not path.exists():return 'recursive',None
    wanted=expected_recursive(evidence);validate(json.loads(path.read_text()),wanted)
    control=controls(wanted)
    E.require(json.loads((evidence/'native-recursive-qualified-controls.json').read_text())==control,
              'TSC_RECURSIVE_SUCCESSOR_CONTROL_DRIFT')
    return Path(wanted['directory']).name,dict(path=wanted['original'],
        outcome='NATIVE_QUALIFICATION_REFUSED',native_fault_credit=0,ordinary_boot_credit=0,
        declaration=wanted,controls=control)


def expected_counter(evidence):
    """A terminal non-detection on HPET cannot exercise a permanent TSC fault."""
    import per_cpu_evidence as V
    import tsc_evidence as T
    import tsc_readback as R
    import clocksource_evidence as C
    E.require(__import__('remote_wake_current').enabled(), 'TSC_COUNTER_SCOPE')
    original = Path(evidence)/'native-clock-boots/counter-regression'
    log = original/'qemu-serial.log'
    verifier = V.module('verify-memory-observation')
    try:
        verifier.verify_run(log, failure_experiment='native-clock-counter-regression')
    except ValueError as error:
        E.require(str(error) == 'irq latency clocksource required provider unavailable',
                  'TSC_COUNTER_OTHER_REJECTION')
    else:
        raise ValueError('TSC_COUNTER_ORIGINAL_ALREADY_ACCEPTED')
    verifier.timing(original, log.read_bytes())
    raw = json.loads((original/'result.json').read_text())
    candidate = V.module('memory-observation-gate').verify_local_candidate(Path(evidence)/'candidates/selftest')
    E.require(raw['status'] == 'FAIL' and raw['cleanup'] and raw['candidate_id'] == candidate,
              'TSC_COUNTER_ORIGIN')
    text = log.read_text()
    selection = C.boot(text, 4, 1)
    native = selection['native']
    E.require(native['status'] == 'REJECTED_NATIVE_SOURCE' and native['reason'] == 1 and
              native['calibration_revision'] == 2 and len(native['rejections']) == 1,
              'TSC_COUNTER_DECISION')
    refused = native['rejections'][0]
    E.require(refused['reason'] == 5 and refused['replay'] == 'FULL_REPLAY' and
              not refused['fixture'] and len(refused['intervals']) == 3, 'TSC_COUNTER_RATE')
    lower, upper = T.candidate_range(refused['intervals'], 2)
    rejected = [r for r in selection['cpus'] if r['status'] != 3]
    E.require(lower > upper and len(rejected) == 1 and rejected[0]['status'] == 4 and
              rejected[0]['reason'] == 6 and len(rejected[0]['points']) == 2, 'TSC_COUNTER_PREPARATION')
    a, b = rejected[0]['points']
    C.drift(a, b)
    window = int(b['ns1']) - int(b['ns0'])
    E.require(window > 100000, 'TSC_COUNTER_PVCLOCK_WINDOW')
    lines = text.splitlines()
    arm, = T.records(lines, '[TSC_FAULT_ARM]')
    E.require(arm['cpu'] in range(4) and arm == dict(version=1, kind=1, cpu=arm['cpu'], source=1, epoch=1)
              and T.records(lines, '[TSC_FAULT]') == [dict(version=1, kind=1, cpu=arm['cpu'],
                  before_source=1, source=1, epoch=1, reason=0, unchanged=0, permanent=0)]
              and [s for s in lines if s.startswith('[PANIC][REASON]')] ==
                  ['[PANIC][REASON] text=TSC: fixture did not prove rejection']
              and lines.count('[PANIC][DUMP_END] status=complete channel=serial') == 1,
              'TSC_COUNTER_NONDETECTION')
    facts, data, receipt = R.load(original, True)
    E.require(receipt['end'] == 'disconnect' and receipt['resumed'] is False and
              all(int.from_bytes(data[k], 'little') == 1 for k in ('g_source','g_source_epoch','g_tsc_decided'))
              and all(not any(data[k]) for k in ('g_tsc_conversion','g_tsc_conversion_guard',
                                                 'g_tsc_qualified','g_tsc_fault_record')), 'TSC_COUNTER_READBACK')
    for cpu in native['cpus']:
        start = facts['cpu']['size'] * cpu['cpu']
        blob = data['g_tsc_cpu'][start:start+facts['cpu']['size']]
        E.require(all(R.value(blob, facts['cpu'][k]) == cpu[k] for k in ('status','reason')) and
                  all(R.value(blob, facts['cpu'][k]) == 0 for k in ('busy','reads','references')),
                  'TSC_COUNTER_CPU_READBACK')
    files = ('qemu-serial.log','framed.jsonl','result.json','launch.json','host-before.raw.json',
             'host-after.raw.json','symbols.txt','elf-facts.json','native-clock-readback.json',
             'native-clock-readback.gdb','native-clock-stopped.jsonl','commands.jsonl')
    return dict(schema=4, role='counter-regression', original='native-clock-boots/counter-regression',
        directory='native-clock-boots/counter-regression-calibration-successor', boots=1, retries=0,
        maximum_successor_populations=1, cpus=4, required_source=4, commands=['clockdiag counter-regression'],
        machine='q35', accel='kvm', ram='2G', clock_profile='native-tsc', fault_trace=True,
        native_clock_fault_readback=True, host_tuning=False, concurrent_executor_build_or_compression=False,
        build_input_sha256=E.identity(E.manifest()),
        consumers={n:E.sha(E.ROOT/'scripts'/n) for n in ('tsc_diagnostic_successor.py','tsc-clocksource.py',
            'tsc_evidence.py','clocksource_evidence.py','verify-memory-observation.py','tsc_readback.py',
            'tsc-readback-fixtures.py')},
        inputs={n:E.sha(original/n) for n in files + tuple(r['file'] for r in receipt['captures'])},
        predecessor=dict(identity={k:raw[k] for k in ('vm_id','boot_id','candidate_id')}, selected=1,
            native_fault_credit=0, tsc_cpu=refused['cpu'], tsc_interval_hz=[lower,upper],
            kvm_cpu=rejected[0]['cpu'], kvm_window_ns=window),
        stop='One unchanged counter control. Require the original permanent TSC fault and stopped readback.')


def counter_capture(evidence):
    path = Path(evidence)/'native-counter-qualified-fault.json'
    if not path.exists():
        return 'counter-regression', None
    E.require(not any((path.parent/n).exists() for n in
              ('native-fault-capture-successor.json','native-readback-repair.json')), 'TSC_COUNTER_AMBIGUOUS')
    wanted = expected_counter(evidence)
    validate(json.loads(path.read_text()), wanted)
    control = controls(wanted)
    E.require(json.loads((path.parent/'native-counter-qualified-controls.json').read_text()) == control,
              'TSC_COUNTER_CONTROL_DRIFT')
    return Path(wanted['directory']).name, dict(path=wanted['original'],
        outcome='NATIVE_QUALIFICATION_REFUSED', native_fault_credit=0, ordinary_boot_credit=0,
        declaration=wanted, controls=control)
