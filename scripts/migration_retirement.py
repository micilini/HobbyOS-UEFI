"""Separate two complete migration populations in one bounded SMP24 identity role."""
import hashlib
import json
from pathlib import Path
import re
import time
import zlib

import memory_evidence as E
import per_cpu_evidence as V

COMMANDS = ['cpulocal migration', 'cpulocal check'] * 2
ROLE = 'q35-kvm-smp24'


def frames(directory):
    return [json.loads(line) for line in (directory/'framed.jsonl').read_text().splitlines()]


def owners(raw, first, *, sequence=1):
    E.require(first['handler_status'] == 0 and first['classification'] == 'PASS' and
              first['payload'] == COMMANDS[0] and first['sequence'] == sequence and sequence in (1, 3) and
              first['deadline_seconds'] == 180 and first['end_byte_count'] <= len(raw),
              'MIGRATION_PREPARATION_FRAME')
    lines = raw[:first['end_byte_count']].decode('ascii').splitlines()
    segment = V.module('verify-memory-observation').FOUNDATION.transaction_segment(lines, first)
    proof = V.segment_proof(segment, COMMANDS[0], range(24), None)
    pressure = proof['pressure']
    tasks = {(r['task'], r['lifecycle']) for r in proof['workers']}
    tasks.add((pressure['holder'], pressure['holder_lifecycle']))
    E.require(len(tasks) == 49, 'MIGRATION_PREPARATION_OWNERS')
    return tasks


def retirements(raw, tasks):
    found = {}
    requests = set()
    for match in re.finditer(rb'^\[STACK_GUARD\]\[RETIRE\] ([^\n\r]+)\r?\n', raw, re.M):
        record = match[0].rstrip(b'\r\n')
        body, sep, crc = record.rpartition(b' crc=')
        E.require(sep and re.fullmatch(b'[a-f0-9]{8}', crc) and zlib.crc32(body) == int(crc, 16),
                  'MIGRATION_RETIRE_CRC')
        fields = body.decode('ascii').split()[1:]
        row = dict(t.split('=', 1) for t in fields)
        E.require(len(row) == len(fields), 'MIGRATION_RETIRE_DUPLICATE_FIELD')
        identity = int(row['task']), int(row['lifecycle'])
        if identity not in tasks:
            continue
        request = int(row['request'])
        E.require(identity not in found and request > 0 and request not in requests and
                  row['status'] == 'COMPLETE' and int(row['bytes']) == 16384 and
                  int(row['requested'], 16) == int(row['acknowledged'], 16) == (1 << 24) - 1,
                  'MIGRATION_RETIRE_ACK')
        requests.add(request)
        found[identity] = match.end()
    return found


def observe(serial_path, directory):
    first, = frames(directory)
    start = time.monotonic()
    limit = first['trigger_monotonic'] + first['deadline_seconds']
    tasks = owners(serial_path.read_bytes(), first)
    while time.monotonic() < limit:
        raw = serial_path.read_bytes()
        done = retirements(raw, tasks)
        now = time.monotonic()
        if set(done) == tasks and now < limit:
            E.write(directory/'migration-retirement.json', dict(schema=1, count=len(done),
                    bytes=len(raw), prefix_sha256=hashlib.sha256(raw).hexdigest(),
                    started=start, completed=now, deadline=limit))
            return
        time.sleep(min(0.05, max(0, limit-now)))
    raise ValueError('MIGRATION_RETIRE_DEADLINE')


def verify(directory):
    row = json.loads((directory/'migration-retirement.json').read_text())
    first, second, third, last = frames(directory)
    raw = (directory/'qemu-serial.log').read_bytes()
    tasks = owners(raw, first)
    E.require(row['schema'] == 1 and row['count'] == len(tasks) and
              first['end_byte_count'] <= row['bytes'] <= second['start_byte_count'] and
              row['prefix_sha256'] == hashlib.sha256(raw[:row['bytes']]).hexdigest() and
              first['completed_monotonic'] <= row['started'] <= row['completed'] <= second['trigger_monotonic'] and
              row['completed'] < row['deadline'] == first['trigger_monotonic'] + first['deadline_seconds'],
              'MIGRATION_RETIRE_BOUNDARY')
    done = retirements(raw, tasks)
    E.require(set(done) == tasks and max(done.values()) <= row['bytes'], 'MIGRATION_RETIRE_INCOMPLETE')
    if __import__('global_class_current').enabled():
        return dict(row, scheduling=migration_counters(directory, False))
    return row


def migration_counters(directory, rejected):
    """Observe the vCPU threads across a whole command, including transport."""
    import irq_latency_scheduling as scheduling
    read = lambda name: json.loads((directory/name).read_text())
    result = read('result.json')
    boot = read('boot-receipt.json')
    commands = frames(directory)
    names = ['host-before', 'host-command-1-before']
    if not rejected:
        names += ['host-command-1-after', 'host-command-3-before', 'host-command-3-after']
    names.append('host-after')
    threads = {r['cpu_index']: r['thread_id'] for r in boot['cpu_identity']}
    E.require(set(threads) == set(range(24)) and len(set(threads.values())) == 24 and
              E.sha(directory/'vm-identity.jsonl') == boot['qmp_sha256'], 'MIGRATION_QMP_THREADS')
    samples = []
    bindings = []
    for name in names:
        path = directory/(name+'.json')
        raw = path.with_suffix('.raw.json')
        receipt = path.with_suffix('.capture.json')
        meta = read(receipt)
        row = read(path)
        ref = meta['binding']
        E.require(meta['status'] == 'ACCEPTED' and meta['schema'] == 1 and
                  meta['accepted'] == path.name and meta['raw'] == raw.name and
                  meta['raw_bytes'] == raw.stat().st_size and raw.read_bytes() == E.canonical(row) and
                  E.sha(raw) == meta['raw_sha256'] == meta['accepted_sha256'] == E.sha(path) and
                  meta['begin_ns'] <= row['collection_begin_ns'] <= row['monotonic_ns'] <=
                  meta['sampled_ns'] <= meta['end_ns'], 'MIGRATION_HOST_CAPTURE')
        E.require(ref['commands'] == COMMANDS and ref['profile'] == ROLE and
                  all(ref[k] == result[k] for k in ('candidate_id','boot_id','vm_id','launch_id','candidate_elf')) and
                  row['vm_pid'] == row['observed_pid'] == boot['pid'] == ref['pid'] and
                  ref['placement_plan_sha256'] is None and not row['placement_changed'] and
                  row['guest_cpus'] == 24 and len(row['usable_cpus']) == 12 and not row['capacity_sufficient'] and
                  row['qmp_identity']['uuid'] == result['vm_id'] and
                  {r['cpu-index']: r['thread-id'] for r in row['qmp_identity']['cpus']} == threads,
                  'MIGRATION_HOST_LIFETIME')
        bindings.append(dict(name=name, capture_sha256=E.sha(receipt)))
        samples.append(row)
    proof = scheduling.verify(samples)
    totals = []
    for index in ([1] if rejected else [1, 3]):
        frame = commands[index-1]
        E.require(frame['sequence'] == index and frame['payload'] == COMMANDS[index-1] and
                  samples[index]['collection_end_ns'] < frame['trigger_monotonic'] * 1e9 <
                  frame['completed_monotonic'] * 1e9 < samples[index+1]['collection_begin_ns'],
                  'MIGRATION_HOST_WINDOW')
        records = proof['intervals'][index]['vcpus']
        E.require(set(records) == set(range(24)) and
                  all(t['execution_ns'] and t['timeslices'] for t in records.values()) and
                  any(t['runqueue_ns'] for t in records.values()), 'MIGRATION_HOST_POPULATION')
        totals.append(dict(sequence=index, threads=[dict(cpu=i, **records[i]) for i in range(24)],
                           **{k:sum(row[k] for row in records.values())
                              for k in ('execution_ns','runqueue_ns','timeslices')}))
    return dict(authority=proof['authority'], events=proof['individual_guest_event_attribution'],
                captures=bindings, totals=totals, timing_credit=0)


def first_timeout(directory, result, launch, candidate):
    """Record the uncompleted first population without inferring the initiating cause."""
    read = lambda name: json.loads((directory/name).read_text())
    boot = read('boot-receipt.json')
    E.require(result['status'] == 'FAIL' and result['error'] == 'command-1: exit 1' and
              result['cleanup'] and result['profile'] == ROLE and result['clock_profile'] == 'normal' and
              result['candidate_id'] == candidate and not result['readback'] and not result['production'] and
              all(result[k] == launch[k] == boot[k] for k in ('candidate_id','vm_id','boot_id','launch_id')),
              'MIGRATION_PREPARATION_IDENTITY')
    rows = frames(directory)
    E.require(len(rows) == 1 and rows[0]['sequence'] == 1 and rows[0]['payload'] == COMMANDS[0] and
              rows[0]['handler_status'] == 1 and rows[0]['classification'] == 'HANDLER_STATUS_REJECTED' and
              rows[0]['deadline_seconds'] == 180, 'MIGRATION_PREPARATION_REJECTION')
    frame = rows[0]
    lines, ends, offset = [], [], 0
    for line in (directory/'qemu-serial.log').read_bytes().splitlines(keepends=True):
        offset += len(line)
        lines.append(line.rstrip(b'\r\n').decode('ascii'))
        ends.append(offset)
    foundation = V.module('verify-memory-observation').FOUNDATION
    profile = dict(name=ROLE, smp='24', vm_id=result['vm_id'], input_profile='framed')
    errors = foundation.validate_transaction(frame, lines, ends, profile, result['candidate_elf'], directory)
    E.require(errors == ['command collector classification is not PASS'], 'MIGRATION_PREPARATION_TRANSPORT')
    segment = foundation.transaction_segment(lines, frame)
    body = lines[frame['begin_line']-1:frame['end_line']]
    timeout = V.rows(body, 'MIGRATION_TIMEOUT')
    creations = [line for line in body if line.startswith('[TASK][CREATE] ')]
    E.require(timeout == [dict(schema=1, made=48, done=0, created=0, entered=0, holder_done=0, error=0)] and
              body[0] == '[HARNESS][BEGIN] seq=1' and body[-1] == '[HARNESS][END] seq=1 status=1' and
              timeout == V.rows(segment, 'MIGRATION_TIMEOUT') and len(creations) == 48 and
              len({line.split()[1] for line in creations}) == 48 and
              all(' name=local-migration ' in line and ' class=NORMAL ' in line for line in creations) and
              not any(line.startswith(('[STACK_GUARD][RETIRE] ', '[CPU_LOCAL][MIGRATION_PRESSURE] '))
                      for line in body), 'MIGRATION_PREPARATION_TIMEOUT')
    E.require([line.split()[2] for line in lines if line.startswith('[CLOCKSOURCE] ')] == ['source=1'] and
              sum(line.startswith('[TSC_SOURCE] version=1 calibration=2 qualified=0 reason=1 ')
                  for line in lines) == 1, 'MIGRATION_PREPARATION_PROVIDER')
    stop = read('failure-diagnostic.json')
    trace = (directory/'failure-gdb.stdout.log').read_text()
    top = re.findall(r'^#0\s+0x[0-9a-f]+ in (\S+) ', trace, re.M)
    E.require(all(stop[k] == result[k] for k in ('candidate_id','boot_id','vm_id')) and
              stop['scope'] == 'POST_FAILURE_INTRUSIVE_TERMINAL_OBSERVATION' and not stop['resumed'] and
              stop['stopped_sha256'] == E.sha(directory/'failure-stopped.jsonl') and
              stop['begin_ns'] > frame['completed_monotonic'] * 1e9 and len(top) == 24 and
              top.count('hpet_counter_sample.part') == 12 and top.count('spin_lock') == 11 and
              top.count('cpu_local_remote') == 1 and trace.count(' in scheduler_coordination_lock ()') == 12 and
              trace.count(' in migration_worker ()') == 12, 'MIGRATION_PREPARATION_TERMINAL')
    names = ('qemu-serial.log','framed.jsonl','result.json','launch.json','boot-receipt.json',
             'vm-identity.jsonl','failure-diagnostic.json','failure-stopped.jsonl','failure-gdb.stdout.log')
    return dict(status='REJECTED_FIRST_MIGRATION_TIMEOUT', valid_boot_credit=0, timeout=timeout[0],
                vm_id=result['vm_id'], boot_id=result['boot_id'], candidate_id=candidate,
                terminal=dict(hpet=12, spinning=11, validator=1, initiating_cause='UNPROVED'),
                scheduling=migration_counters(directory, True), inputs={name:E.sha(directory/name) for name in names})


def diagnosis(directory):
    """Authenticate the rejected handler and actual overlap without attributing cause."""
    read = lambda name: json.loads((directory/name).read_text())
    result = read('result.json')
    launch = read('launch.json')
    candidate = E.verify_candidate(read('candidate.json'), read('build-receipt.json'))
    if result.get('error') == 'command-1: exit 1' and __import__('global_class_current').enabled():
        return first_timeout(directory, result, launch, candidate)
    E.require(result['status'] == 'FAIL' and result['error'] == 'command-3: exit 1' and result['cleanup']
              and result['profile'] == ROLE and candidate == result['candidate_id'] == launch['candidate_id']
              and all(result[k] == launch[k] for k in ('vm_id','boot_id','launch_id')),
              'MIGRATION_ORIGINAL_IDENTITY')
    raw = (directory/'qemu-serial.log').read_bytes()
    lines, ends, offset = [], [], 0
    for line in raw.splitlines(keepends=True):
        offset += len(line)
        lines.append(line.rstrip(b'\r\n').decode('ascii'))
        ends.append(offset)
    rows = frames(directory)
    E.require([r['payload'] for r in rows] == COMMANDS[:3] and
              [r['handler_status'] for r in rows] == [0, 0, 1] and
              rows[-1]['classification'] == 'HANDLER_STATUS_REJECTED', 'MIGRATION_ORIGINAL_COMMANDS')
    foundation = V.module('verify-memory-observation').FOUNDATION
    profile = dict(name=ROLE, smp='24', vm_id=result['vm_id'], input_profile='framed')
    for index, frame in enumerate(rows, 1):
        errors = foundation.validate_transaction(frame, lines, ends, profile, result['candidate_elf'], directory)
        E.require(frame['sequence'] == index and
                  errors == (['command collector classification is not PASS'] if index == 3 else []),
                  'MIGRATION_ORIGINAL_TRANSPORT')
    tasks = owners(raw, rows[0])
    segment = foundation.transaction_segment(lines, rows[-1])
    timeout = V.rows(segment, 'MIGRATION_TIMEOUT')
    E.require(timeout == [dict(schema=1, made=48, done=10, created=1, entered=1, holder_done=1, error=0)],
              'MIGRATION_ORIGINAL_TIMEOUT')
    done = retirements(raw, tasks)
    during = sum(ends[rows[-1]['begin_line']-1] < pos <= rows[-1]['end_byte_count'] for pos in done.values())
    E.require(set(done) == tasks and during == 16 and max(done.values()) > rows[-1]['end_byte_count'],
              'MIGRATION_ORIGINAL_OVERLAP')
    return dict(status='REJECTED_MIGRATION_TIMEOUT', valid_boot_credit=0, timeout=timeout[0], during=during,
                vm_id=result['vm_id'], boot_id=result['boot_id'], candidate_id=candidate,
                inputs={name:E.sha(directory/name) for name in ('qemu-serial.log','framed.jsonl','result.json','launch.json')})


FINAL_ROLE = ROLE + '-complete-retirements'
FINAL_PLAN = 'local-identity-complete-retirements.json'


def populations(raw, commands):
    E.require(len(commands) == 4 and [r['payload'] for r in commands] == COMMANDS and
              [r['sequence'] for r in commands] == [1,2,3,4] and
              all(r['classification'] == 'PASS' and r['handler_status'] == 0 and
                  r['deadline_seconds'] == 180 for r in commands), 'MIGRATION_FULL_COMMANDS')
    first = owners(raw, commands[0])
    second = owners(raw, commands[2], sequence=3)
    E.require(first.isdisjoint(second), 'MIGRATION_REUSED_OWNER')
    return first, second


def truncated_capture(directory):
    """Keep the complete commands and the cut asynchronous suffix at zero credit."""
    read = lambda name: json.loads((directory/name).read_bytes())
    result = read('result.json')
    diagnosis = V.truncated_identity_serial(directory, COMMANDS)
    commands = frames(directory)
    raw = (directory/'qemu-serial.log').read_bytes()
    V.module('verify-memory-observation').timing(directory, raw)
    first, second = populations(raw, commands)
    proof = verify(directory)
    done = retirements(raw, first | second)
    observed = read('serial-completion.json')
    tail = bytes.fromhex(diagnosis['partial_record_hex'])
    cut = re.fullmatch(rb'\[STACK_GUARD\]\[RETIRE\] slot=\d+ generation=\d+ task=(\d+) lifecycle=(\d+) '
                       rb'base=[0-9a-f]{16} physical=[0-9a-f]{16} bytes', tail)
    E.require(cut and tuple(map(int, cut.groups())) in second - set(done) and
              first <= set(done) and len(set(done) & second) == 9 and
              diagnosis['commands'] == 4 and diagnosis['boot_credit'] == 0,
              'MIGRATION_TRUNCATED_SECOND_POPULATION')
    last = commands[-1]
    epoch = observed['completed_monotonic']
    E.require(observed['status'] == 'COMPLETE_QUIET_SUFFIX' and observed['last_sequence'] == 4 and
              observed['bytes'] == observed['last_end_byte_count'] == last['end_byte_count'] and
              last['completed_monotonic'] <= observed['started_monotonic'] < epoch <
              observed['deadline_monotonic'] == last['trigger_monotonic'] + last['deadline_seconds'] and
              observed['quiet_seconds'] >= 0.5 and observed['guest_pauses'] == observed['appended_bytes'] == 0,
              'MIGRATION_TRUNCATED_BOUNDARY')
    events = [json.loads(line) for line in (directory/'serial-observations.jsonl').read_bytes().splitlines()]
    later = [e for e in events if e['offset'] >= observed['bytes']]
    E.require(later and later[0]['offset'] == observed['bytes'] and
              later[0]['monotonic_ns'] > epoch * 1e9 and
              all(done[t] > observed['bytes'] for t in set(done) & second) and
              result['clock_profile'] == 'normal' and result['cleanup'], 'MIGRATION_LATE_RETIREMENT')
    return dict(diagnosis, first=proof, second_complete=9, quiet=observed,
                first_later_ns=later[0]['monotonic_ns'], candidate=result['candidate_id'],
                captures={name:E.sha(directory/name) for name in
                          ('migration-retirement.json','serial-completion.json','serial-observations.jsonl',
                           'vm-identity.jsonl','launch.json','result.json','boot-receipt.json')})


def full_plan(evidence, directory, *, declare=False):
    """A separate collection correction requires all retirement records before shutdown."""
    path = evidence/FINAL_PLAN
    startup = evidence/'local-identity-retirement-plan.json'
    prior = json.loads(startup.read_bytes())
    E.require(__import__('global_class_current').enabled() and
              directory == evidence/'local-identity'/(ROLE+'-after-retirement') and
              prior['rejected']['status'] == 'REJECTED_FIRST_MIGRATION_TIMEOUT' and
              prior['rejected']['valid_boot_credit'] == 0 and
              prior['directory'] == directory.relative_to(evidence).as_posix(),
              'MIGRATION_COMPLETE_SCOPE')
    refused = truncated_capture(directory)
    E.require(prior['rejected']['candidate_id'] == refused['candidate_id'] and
              all(prior['rejected'][k] != refused[k] for k in ('boot_id', 'vm_id')),
              'MIGRATION_COMPLETE_PRIOR')
    target = directory.with_name(FINAL_ROLE)
    plan = dict(schema=1, commands=COMMANDS, role=FINAL_ROLE, previous_plan=E.sha(startup),
                failed_serial=refused, build_input_sha256=E.identity(E.manifest()),
                additional_boots=1, automatic_retry=False, owners=[49,49], deadlines=[180]*4,
                reason='A quiet interval preceded a late second-population retirement stream. '
                       'Wait for all owners before testing the same quiet and complete suffix. '
                       'No timeout or incomplete capture supplies credit.')
    if declare:
        E.require(not path.exists() and not target.exists(), 'MIGRATION_COMPLETE_ALREADY_LAUNCHED')
        E.write(path,plan)
    E.require(json.loads(path.read_bytes()) == plan, 'MIGRATION_COMPLETE_DECLARATION')
    return target, refused


def observe_final(serial_path, directory):
    """Observe the second population inside the fourth original frame budget."""
    commands = frames(directory)
    start = time.monotonic()
    first, second = populations(serial_path.read_bytes(), commands)
    limit = commands[-1]['trigger_monotonic'] + commands[-1]['deadline_seconds']
    tasks = first | second
    while time.monotonic() < limit:
        raw = serial_path.read_bytes()
        done = retirements(raw, tasks)
        now = time.monotonic()
        if set(done) == tasks and now < limit:
            E.write(directory/'migration-final-retirement.json', dict(schema=1, count=len(done),
                    bytes=len(raw), prefix_sha256=hashlib.sha256(raw).hexdigest(),
                    started=start, completed=now, deadline=limit))
            return
        time.sleep(min(0.05, max(0, limit-now)))
    raise ValueError('MIGRATION_FINAL_RETIRE_DEADLINE')


def final_boundary(raw, commands, boundary, quiet):
    first, second = populations(raw, commands)
    last = commands[-1]
    n = boundary['bytes']
    E.require(boundary['schema'] == 1 and boundary['count'] == 98 and
              last['end_byte_count'] <= n <= quiet['bytes'] <= len(raw) and raw.endswith(b'\n') and
              hashlib.sha256(raw[:n]).hexdigest() == boundary['prefix_sha256'] and
              last['completed_monotonic'] <= boundary['started'] <= boundary['completed'] <=
              quiet['started_monotonic'] < quiet['completed_monotonic'] <
              boundary['deadline'] == last['trigger_monotonic'] + last['deadline_seconds'] ==
              quiet['deadline_monotonic'], 'MIGRATION_FINAL_BOUNDARY')
    done = retirements(raw, first | second)
    E.require(set(done) == first | second and max(done.values()) <= n and
              max(done[t] for t in first) <= commands[1]['start_byte_count'] and
              min(done[t] for t in second) > commands[2]['start_byte_count'],
              'MIGRATION_FINAL_ACKS')
    return boundary


def verify_final(directory, refused):
    read = lambda name: json.loads((directory/name).read_bytes())
    row = read('result.json')
    E.require(directory.name == FINAL_ROLE and all(row[k] != refused[k] for k in ('vm_id','boot_id')) and
              row['candidate_id'] == refused['candidate_id'], 'MIGRATION_FINAL_IDENTITY')
    return final_boundary((directory/'qemu-serial.log').read_bytes(), frames(directory),
                          read('migration-final-retirement.json'), read('serial-completion.json'))
