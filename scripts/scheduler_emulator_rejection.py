"""Retain a terminal native-emulator failure beside one fresh scheduler role.

This classifies a rejected capture. It neither repairs QEMU nor approves a
successor: the unchanged complete scheduler predicate must validate that VM.
"""
import json
from pathlib import Path
import re
import shlex
import zlib
import memory_evidence as E


RAW = ('result.json', 'launch.json', 'boot-receipt.json', 'qemu-serial.log',
       'qemu-trace.log', 'framed.jsonl', 'scheduler/driver.json',
       'scheduler/frames.jsonl', 'failure-gdb.stderr.log')
QUANTUM_RAW = RAW + ('candidate.json', 'commands.jsonl',
                     'scheduler/current-scenario.sh', 'scheduler/original-scenario.sh')
UP_RAW = QUANTUM_RAW + ('build-receipt.json',)


def read(path):
    return json.loads(path.read_text())


def up_inputs(original, companion, declaration, result, launch, driver, apport):
    fields_path = companion/'apport-fields.json'
    E.require(E.sha(fields_path) == declaration['apport_fields_sha256'], 'SCHEDULER_EMULATOR_NATIVE_INPUT')
    fields = read(fields_path)
    candidate = read(original/'candidate.json')
    prefix = ['qemu-system-x86_64', '-machine', 'q35', '-accel', 'tcg,thread=multi', '-cpu', 'max',
              '-smp', '1,sockets=1,cores=1,threads=1', '-m', '2G', '-bios', '/usr/share/ovmf/OVMF.fd']
    reporters = [re.match(r'INFO: apport \(pid ([0-9]+)\) ', line) for line in apport]
    E.require(all(reporters) and len({m[1] for m in reporters}) == 1 and
              fields['ProblemType'] == 'Crash' and fields['Architecture'] == 'amd64' and
              fields['ExecutablePath'] == '/usr/bin/qemu-system-x86_64' and
              fields['Signal'] == '6' and fields['SignalName'] == 'SIGABRT' and
              fields['Package'].split()[-1] in launch['qemu_version'] and
              fields['ProcCmdline'] in apport[1] and shlex.split(fields['ProcCmdline']) == launch['argv'] and
              launch['argv'][:len(prefix)] == prefix and launch['argv'][-2:] == ['-uuid', result['vm_id']] and
              launch['firmware'][0]['sha256'] == declaration['firmware_sha256'] and
              launch['source_sha256'] == declaration['source_sha256'] == driver['build_input_sha256'] and
              candidate['profile'] == ['DEBUG_ASSERT=1', 'SELFTEST=1', 'SELFTEST_AUTORUN=1'] and
              E.identity(candidate) == result['candidate_id'] and
              driver['source'] == 'scripts/test-taskman-v1.sh' and
              E.sha(original/'scheduler/current-scenario.sh') == driver['generated_sha256'] and
              E.sha(original/'scheduler/original-scenario.sh') == driver['source_sha256'] == E.sha(E.ROOT/driver['source']),
              'SCHEDULER_EMULATOR_UP_INPUT')
    E.verify_candidate(candidate, read(original/'build-receipt.json'))


def up_frames(original, serial, frames, result, driver, boundary=None):
    """Bind all completed commands and the interrupted liveness transaction."""
    last = ['accounttest lapic-liveness 500', '[ACCOUNT][LAPIC_LIVENESS] PASS', '180', 'stress', '0', '1', '0']
    E.require(len(frames) == 70 and result['started_ns'] < driver['started_ns'] <
              driver['finished_ns'] < result['finished_ns'], 'SCHEDULER_EMULATOR_UNFINISHED_COMMAND')
    payloads = list(driver['initial_commands'])
    previous = driver['started_ns']
    for index in range(0, len(frames), 2):
        before, after = frames[index:index+2]
        sequence = index//2 + 3
        interrupted = sequence == 37
        E.require(before['kind'] == 'before' and after['kind'] == 'after' and
                  before['sequence'] == after['sequence'] == sequence and
                  previous < before['ns'] < after['ns'] < driver['finished_ns'] and
                  after['value'] == int(interrupted) and
                  after['args'] == (['', 'TASKMAN_GUEST_FAULT'] if interrupted else ['0', '']) and
                  (not interrupted or before['args'] == last), 'SCHEDULER_EMULATOR_UNFINISHED_COMMAND')
        previous = after['ns']
        payloads.append(before['args'][0])
    observed = [s for s in serial if s.startswith(('[HARNESS][FRAME] ACCEPT seq=',
                                                   '[HARNESS][BEGIN] seq=', '[HARNESS][END] seq='))]
    expected = []
    for sequence, payload in enumerate(payloads, 1):
        expected.extend([f'[HARNESS][FRAME] ACCEPT seq={sequence} crc={zlib.crc32(payload.encode()):08x} len={len(payload)}',
                         f'[HARNESS][BEGIN] seq={sequence}'])
        if sequence < 37:
            expected.append(f'[HARNESS][END] seq={sequence} status=0')
    if boundary == 'BEFORE_FRAME_ACCEPT':
        # The controller attempted delivery, but the captured serial ends at
        # the previous successful return. No receipt or status for frame 37.
        E.require(observed == expected[:-2] and serial[-1] == expected[-3] and
                  frames[-2]['value'] == len(serial) and
                  payloads[-2] == 'accounttest lapic-config' and
                  0 <= frames[-4]['value'] < frames[-2]['value'] and
                  serial[frames[-4]['value']] in ('', expected[-5]) and
                  not any(line.startswith(last[1]) for line in serial[frames[-4]['value']:]), 'SCHEDULER_EMULATOR_NO_COMPLETION')
    else:
        E.require(boundary is None and observed == expected and serial[-1].startswith(last[1]+' ') and
                  serial.index(expected[-1]) < len(serial)-1, 'SCHEDULER_EMULATOR_NO_COMPLETION')
    commands = [json.loads(s) for s in (original/'commands.jsonl').read_text().splitlines()]
    E.require([(c['name'], c['exit_status']) for c in commands[-2:]] == [('failure-gdb', 1), ('stop', 0)]
              and 'could not connect to remote: Connection refused.' in (original/'failure-gdb.stderr.log').read_text(),
              'SCHEDULER_EMULATOR_NO_LIVE_DEBUGGER')


def quantum_frames(original, serial, frames, result, suppressed=False):
    """Check the precise last accepted frame and the first unsuccessful delivery."""
    initial = ['cpulocal migration', 'cpulocal check']
    expected = [
        ['accounttest sleep-profile-set', '[ACCOUNT][SLEEP_PROFILE_SET]', '1800', 'stress', '0', '1', '0'],
        ['tasktest scheduler', '[SELFTEST][SUMMARY]', '180', 'stress', '0', '1', '0'],
        ['schedtest yield 2 20000', '[SCHED][STRESS] YIELD_START', '1200', 'stress', '0', '1', '0'],
        ['schedtest async-wait 1 1200000', '[SCHED][ASYNC_WAIT] PASS run=1 kind=YIELD', '1200', 'stress', '0', '0', '1'],
    ]
    E.require(len(frames) == 2 * len(expected), 'SCHEDULER_EMULATOR_UNFINISHED_COMMAND')
    previous_ns = result['started_ns']
    for sequence, args in enumerate(expected, 3):
        before, after = frames[2*(sequence-3):2*(sequence-2)]
        failed = sequence == 6
        E.require(before['kind'] == 'before' and after['kind'] == 'after'
                  and before['sequence'] == after['sequence'] == sequence
                  and before['args'] == args and after['value'] == int(failed)
                  and after['args'] == (['', 'HMP_FRAME_TRANSPORT_FAILURE'] if failed else ['0', ''])
                  and previous_ns < before['ns'] < after['ns'] < result['finished_ns'],
                  'SCHEDULER_EMULATOR_UNFINISHED_COMMAND')
        previous_ns = after['ns']

    observed = [line for line in serial if line.startswith(('[HARNESS][FRAME] ACCEPT seq=',
                                                            '[HARNESS][BEGIN] seq=', '[HARNESS][END] seq='))]
    required = []
    for sequence, payload in enumerate(initial + [row[0] for row in expected[:-1]], 1):
        required.extend([f'[HARNESS][FRAME] ACCEPT seq={sequence} crc={zlib.crc32(payload.encode()):08x} len={len(payload)}',
                         f'[HARNESS][BEGIN] seq={sequence}', f'[HARNESS][END] seq={sequence} status=0'])
    E.require(observed == required, 'SCHEDULER_EMULATOR_NO_COMPLETION')
    commands = [json.loads(line) for line in (original/'commands.jsonl').read_text().splitlines()]
    E.require([(r['name'],r['exit_status']) for r in commands[-2:]] == [('failure-gdb',1),('stop',0)]
              and ('could not connect to remote: Connection refused.' if suppressed else
                   'Target disconnected: error while reading: Connection reset by peer.') in
              (original/'failure-gdb.stderr.log').read_text(), 'SCHEDULER_EMULATOR_NO_LIVE_DEBUGGER')


def suppressed_quantum_inputs(original, companion, declaration, result, launch, driver, apport):
    """Authenticate an explicitly suppressed repeat report from its own process log."""
    import load_balance_current
    manifest = companion/'emulator.json'
    E.require(load_balance_current.enabled() and 'apport_fields_sha256' not in declaration and
              not (companion/'apport-fields.json').exists() and
              E.sha(manifest) == declaration['emulator_sha256'], 'SCHEDULER_EMULATOR_NATIVE_INPUT')
    binary = read(manifest)
    reporters = [re.match(r'(?:INFO|ERROR): apport \(pid ([0-9]+)\) ', s) for s in apport]
    line = re.fullmatch(r'.*executable: /usr/bin/qemu-system-x86_64 \(command line "(.*)"\)', apport[1])
    E.require(all(reporters) and len({m[1] for m in reporters}) == 1 and
              apport[2].startswith('ERROR: apport ') and
              apport[2].endswith(': this executable already crashed 2 times, ignoring') and
              line and shlex.split(line[1]) == launch['argv'] and
              binary['path'] == '/usr/bin/qemu-system-x86_64' and binary['size'] > 0 and
              binary['sha256'] == declaration['qemu_sha256'] and
              binary['version'] == launch['qemu_version'].splitlines()[0] and
              driver['source'] == 'scripts/test-taskman-v1.sh' and
              driver['source_sha256'] == E.sha(E.ROOT/driver['source']) and
              declaration['source_sha256'] == E.identity(E.manifest()),
              'SCHEDULER_EMULATOR_SUPPRESSED_REPORT')
    E.require(E.verify_candidate(read(original/'candidate.json'), read(original/'build-receipt.json')) ==
              result['candidate_id'], 'SCHEDULER_EMULATOR_QUANTUM_INPUT')


def quantum_inputs(original, companion, declaration, result, launch, driver, suppressed=False):
    if not suppressed:
        fields_path = companion/'apport-fields.json'
        E.require(E.sha(fields_path) == declaration['apport_fields_sha256'], 'SCHEDULER_EMULATOR_NATIVE_INPUT')
        fields = read(fields_path)
        E.require(fields['ProblemType'] == 'Crash' and fields['Architecture'] == 'amd64' and
                  fields['ExecutablePath'] == '/usr/bin/qemu-system-x86_64' and
                  fields['Signal'] == '6' and fields['SignalName'] == 'SIGABRT' and
                  fields['Package'].split()[-1] in launch['qemu_version'],
                  'SCHEDULER_EMULATOR_QUANTUM_INPUT')
    prefix = ['qemu-system-x86_64', '-machine', 'q35', '-accel', 'tcg,thread=multi', '-cpu', 'max',
              '-smp', '2,sockets=1,cores=2,threads=1', '-m', '2G', '-bios', '/usr/share/ovmf/OVMF.fd']
    candidate = read(original/'candidate.json')
    E.require(launch['argv'][:len(prefix)] == prefix
              and launch['argv'][-2:] == ['-uuid', result['vm_id']]
              and launch['firmware'][0]['sha256'] == declaration['firmware_sha256']
              and launch['source_sha256'] == declaration['source_sha256'] == driver['build_input_sha256']
              and candidate['profile'] == ['DEBUG_ASSERT=1','SELFTEST=1','SELFTEST_AUTORUN=1',
                                             'KERNEL_EXTRA_CFLAGS=-DHOBBYOS_SCHED_TEST_QUANTUM=1']
              and E.sha(original/'scheduler/current-scenario.sh') == driver['generated_sha256']
              and E.sha(original/'scheduler/original-scenario.sh') == driver['source_sha256'],
              'SCHEDULER_EMULATOR_QUANTUM_INPUT')


def rejection(original, companion, declaration):
    result = read(original/'result.json')
    launch = read(original/'launch.json')
    boot = read(original/'boot-receipt.json')
    driver = read(original/'scheduler/driver.json')
    scenario = declaration.get('scenario', 'smp2-tcg')
    quantum = scenario == 'quantum1'
    up = scenario == 'up-tcg'
    suppressed = quantum and declaration.get('apport_report') == 'REPEAT_SUPPRESSED'
    raw = UP_RAW if up or suppressed else QUANTUM_RAW if quantum else RAW
    cpus = 1 if up else 2
    E.require(scenario in ('smp2-tcg', 'quantum1', 'up-tcg') and declaration.get('reason') == 'HOST_EMULATOR_NATIVE_ABORT' and
              declaration.get('maximum_successors') == 1 and
              set(declaration.get('raw_sha256', {})) == set(raw),
              'SCHEDULER_EMULATOR_DECLARATION')
    for name in raw:
        E.require(E.sha(original/name) == declaration['raw_sha256'][name],
                  'SCHEDULER_EMULATOR_RAW_CHANGED: '+name)
    E.require(result['status'] == 'FAIL' and result['cleanup'] is True and
              result['error'] == 'SCHEDULER_NATIVE_SCENARIO_FAILED' and
              result['profile'] == f'q35-tcg-smp{cpus}' and not result['production'] and
              not result['readback'] and not result['trace_enabled'],
              'SCHEDULER_EMULATOR_FAILURE_CLASS')
    E.require(driver['exit_status'] == 1 and driver['scenario'] == scenario and
              driver['initial_commands'] == ['cpulocal migration', 'cpulocal check'],
              'SCHEDULER_EMULATOR_DRIVER')
    for name in ('vm_id', 'boot_id', 'launch_id', 'candidate_id'):
        E.require(result[name] == boot[name] == launch[name],
                  'SCHEDULER_EMULATOR_IDENTITY')
    E.require(launch['elf']['sha256'] == result['candidate_elf'] and
              launch['image']['sha256'] == result['candidate_image'] and
              result['started_ns'] < boot['observed_ns'] < result['finished_ns'],
              'SCHEDULER_EMULATOR_CANDIDATE_LIFETIME')
    pid = boot['pid']
    E.require(isinstance(pid, int) and pid > 0 and
              boot['process_stat'].split(' ', 1)[0] == str(pid),
              'SCHEDULER_EMULATOR_PID')
    apport_path = companion/'apport-selected.log'
    E.require(E.sha(apport_path) == declaration['apport_sha256'],
              'SCHEDULER_EMULATOR_NATIVE_INPUT')
    apport = apport_path.read_text().splitlines()
    E.require(len(apport) == 3 and
              re.search(r'called for global pid '+str(pid)+r', signal 6,', apport[0]) and
              'executable: /usr/bin/qemu-system-x86_64 ' in apport[1] and
              '-uuid '+result['vm_id']+'"' in apport[1] and
              result['runtime_session'].replace(' ', '\\ ')+'/r/working.img' in apport[1] and
              (apport[2].endswith(': wrote report /var/crash/_usr_bin_qemu-system-x86_64.0.crash') if up or (quantum and not suppressed) else
               'this executable already crashed 2 times, ignoring' in apport[2]),
              'SCHEDULER_EMULATOR_NATIVE_TERMINAL')
    trace = (original/'qemu-trace.log').read_text().splitlines()
    E.require(trace and trace[-1] == '*** stack smashing detected ***: terminated' and
              trace.count(trace[-1]) == 1,
              'SCHEDULER_EMULATOR_STACK_GUARD')
    serial = (original/'qemu-serial.log').read_text().splitlines()
    E.require(sum(f'[BOOT][RUNTIME_READY] PASS cpus={cpus}/{cpus}' in s for s in serial) == 1 and
              not any(re.search(r'PANIC|#PF|#GP|FATAL|STRUCTURAL_FAULT|FINISH_FAULT', s)
                      for s in serial), 'SCHEDULER_EMULATOR_GUEST_TERMINAL')
    initial = [json.loads(s) for s in (original/'framed.jsonl').read_text().splitlines()]
    E.require([r['payload'] for r in initial] == ['cpulocal migration', 'cpulocal check'] and
              all(r['classification'] == 'PASS' and r['handler_status'] == 0 for r in initial),
              'SCHEDULER_EMULATOR_INITIAL_COMMANDS')
    frames = [json.loads(s) for s in (original/'scheduler/frames.jsonl').read_text().splitlines()]
    if up:
        up_inputs(original, companion, declaration, result, launch, driver, apport)
        up_frames(original, serial, frames, result, driver, declaration.get('serial_boundary'))
        return dict(path='scheduler-runs/up-tcg', reason=declaration['reason'], vm_id=result['vm_id'],
                    boot_id=result['boot_id'], valid_boot_credit=0, maximum_successors=1,
                    result_sha256=E.sha(original/'result.json'), raw_sha256=declaration['raw_sha256'],
                    apport_sha256=declaration['apport_sha256'], signal=6, pid=pid,
                    completed_frames=36, rejected_sequence=37, handler_status=None,
                    **({'serial_boundary': declaration['serial_boundary']} if 'serial_boundary' in declaration else {}),
                    cause='Native emulator abort before the final status. The initiating cause is unproved.',
                    emulator_repair_claimed=False)
    if quantum:
        quantum_inputs(original, companion, declaration, result, launch, driver, suppressed)
        if suppressed:
            suppressed_quantum_inputs(original, companion, declaration, result, launch, driver, apport)
        quantum_frames(original, serial, frames, result, suppressed)
        return dict(path='scheduler-runs/quantum1', reason=declaration['reason'], vm_id=result['vm_id'],
                    boot_id=result['boot_id'], valid_boot_credit=0, maximum_successors=1,
                    result_sha256=E.sha(original/'result.json'), raw_sha256=declaration['raw_sha256'],
                    apport_sha256=declaration['apport_sha256'], signal=6, pid=pid,
                    completed_frames=5, rejected_sequence=6, handler_status=None,
                    cause='The emulator terminated on its native stack guard. The initiating cause remains unproved.',
                    emulator_repair_claimed=False)
    E.require(len(frames) == 4 and
              [(r['kind'], r['sequence']) for r in frames[::2]] == [('before', 3), ('before', 4)] and
              [(r['kind'], r['sequence'], r['value']) for r in frames[1::2]] ==
              [('after', 3, 0), ('after', 4, 1)] and
              frames[0]['args'] == ['tasktest all', '[SELFTEST][SUMMARY]', '300', 'stress', '0', '1', '0'] and
              frames[1]['args'] == ['0', ''] and
              frames[2]['args'] == ['accounttest clock', '[ACCOUNT][CLOCK] PASS', '180', 'stress', '0', '1', '0'] and
              frames[3]['args'] == ['', 'TASKMAN_GUEST_FAULT'] and
              result['started_ns'] < frames[0]['ns'] < frames[1]['ns'] <
              frames[2]['ns'] < frames[3]['ns'] < result['finished_ns'],
              'SCHEDULER_EMULATOR_UNFINISHED_COMMAND')
    E.require(serial.count('[HARNESS][END] seq=3 status=0') == 1 and
              serial.count('[HARNESS][BEGIN] seq=4') == 1 and
              not any(s.startswith('[HARNESS][END] seq=4 ') for s in serial),
              'SCHEDULER_EMULATOR_NO_COMPLETION')
    E.require('could not connect to remote: Connection refused.' in
              (original/'failure-gdb.stderr.log').read_text(),
              'SCHEDULER_EMULATOR_NO_LIVE_DEBUGGER')
    return dict(path='scheduler-runs/smp2-tcg', reason=declaration['reason'],
        vm_id=result['vm_id'], boot_id=result['boot_id'], valid_boot_credit=0,
        result_sha256=E.sha(original/'result.json'), raw_sha256=declaration['raw_sha256'],
        apport_sha256=declaration['apport_sha256'], signal=6, pid=pid,
        cause='Native stack-guard termination; initiating write and second native stack not captured.',
        emulator_repair_claimed=False, maximum_successors=1)


def selected(evidence, name, declaration):
    E.require(name in ('smp2-tcg','quantum1','up-tcg') and declaration.get('scenario','smp2-tcg') == name and
              declaration['path'] == 'scheduler-runs/'+name+'-host-successor' and
              declaration['companion'] == 'host-emulator-rejections/'+name,
              'SCHEDULER_EMULATOR_SUCCESSOR_PATH')
    original = evidence/'scheduler-runs'/name
    if name == 'up-tcg':
        import task_lifecycle_current
        plan = read(evidence/declaration['companion']/'diagnostic-plan.json')
        E.require(task_lifecycle_current.enabled() and plan['role'] == name and
                  plan['previous'] == read(original/'result.json') and
                  plan['implementation_sha256'] == declaration['source_sha256'] == E.identity(E.manifest()) and
                  plan['qemu']['sha256'] == declaration['qemu_sha256'] and
                  plan['firmware']['sha256'] == declaration['firmware_sha256'],
                  'SCHEDULER_EMULATOR_UP_PLAN')
    if name == 'quantum1':
        import reschedule_current
        E.require(reschedule_current.enabled(), 'SCHEDULER_EMULATOR_QUANTUM_SCOPE')
        plan = read(evidence/declaration['companion']/'diagnostic-plan.json')
        E.require(plan['role'] == name and plan['previous'] == read(original/'result.json')
                  and plan['implementation_sha256'] == declaration['source_sha256']
                  and plan['qemu']['sha256'] == declaration['qemu_sha256']
                  and plan['firmware']['sha256'] == declaration['firmware_sha256'],
                  'SCHEDULER_EMULATOR_QUANTUM_PLAN')
    proof = rejection(original, evidence/declaration['companion'], declaration)
    return evidence/declaration['path'], proof


def successor(original, current):
    """Require fresh identity and identical frozen runtime after native validation."""
    old, new = read(original/'result.json'), read(current/'result.json')
    E.require(new['status'] == 'COLLECTED' and new['cleanup'] and
              all(new[k] == old[k] for k in ('candidate_id', 'candidate_elf', 'candidate_image')) and
              all(new[k] != old[k] for k in ('vm_id', 'boot_id', 'launch_id')) and
              new['started_ns'] > old['finished_ns'],
              'SCHEDULER_EMULATOR_SUCCESSOR_BINDING')
    if original.name in ('quantum1', 'up-tcg'):
        def launch_shape(folder, result):
            launch = read(folder/'launch.json')
            runtime = str(Path(result['runtime_session'])/'r')+'/'
            argv = [arg.replace(runtime, '<runtime>/').replace(result['vm_id'], '<vm>') for arg in launch['argv']]
            return argv, launch['qemu_version'], launch['firmware'], launch['source_sha256']
        E.require(launch_shape(original,old) == launch_shape(current,new), 'SCHEDULER_EMULATOR_SUCCESSOR_LAUNCH')
