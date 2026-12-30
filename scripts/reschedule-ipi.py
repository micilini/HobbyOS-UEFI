#!/usr/bin/env python3
"""Current reschedule IPI evidence over the existing native collectors."""
import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import struct
import subprocess

import memory_evidence as E
import per_cpu_evidence as V
import rcu_current as C
import queued_spinlock_records
import timer_base_records
import timer_source_guards
import timer_emulator
import idle_pull_records
import load_balance_records
import global_class_records
import remote_wake_records
import retained_layouts
import wake_current

COMMANDS = list(C.COMMANDS)
FIELDS = ('schema task life wait wake request source source_apic destination apic x2 vector idt irr '
          'entered_before entered_after returned timer_before timer_after accounting_before '
          'accounting_after switch reason next next_life resumed lvt_before lvt_held lvt_restored '
          'drains masks restores rescue qmiss tmiss producer producer_life resident cell generation drain ready received decision error status').split()


def inherited():
    os.environ['RESCHEDULE_IPI_CONTRACT'] = C.REMOTE.IPI.NAME
    os.environ['REMOTE_WAKE_CONTRACT'] = C.REMOTE.NAME
    os.environ['GLOBAL_CLASS_CONTRACT'] = C.CLASSES.NAME
    os.environ['IDLE_PULL_CONTRACT'] = C.IDLE.NAME
    os.environ['TASK_LIFECYCLE_CONTRACT'] = C.LIFETIME.NAME
    os.environ['LOAD_BALANCE_CONTRACT'] = C.PLACEMENT.NAME
    os.environ['TIMER_BASES_CONTRACT'] = C.TIMERS.NAME
    os.environ['QUEUED_SPINLOCK_CONTRACT'] = C.QUEUE.NAME
    os.environ['PER_CPU_ALLOCATOR_CONTRACT'] = C.ALLOCATOR.NAME
    os.environ['RCU_CONTRACT'] = C.NAME
    module = V.module('scheduler-wake')
    module.inherited()
    V.module('per-cpu-area').environment()
    return module


def roles():
    return [(f'{accel}-smp{cpus}-{repeat}', accel, cpus, 'normal')
            for accel, cpus in [('kvm', 8), ('tcg', 4)] for repeat in range(1, 4)] + [
            ('forced-xapic-kvm-smp4', 'kvm', 4, 'reschedule-xapic')]


def read(path):
    return json.loads(path.read_text())


def workload_checkpoint(evidence):
    """Freeze the actual consumer bytes bound by the precollection workload plan."""
    import workload_consumer_revision as revision
    frozen = read(evidence/'reschedule-ipi-workload-plan.json')['harness_inputs']['files']
    files = [row for row in frozen if row['path'].removeprefix('scripts/') in revision.FUNCTIONS]
    E.require({row['path'] for row in files} == {'scripts/'+name for name in revision.FUNCTIONS},
              'RESCHEDULE_WORKLOAD_PLAN_CONSUMERS')
    area = evidence/'harness-revisions/current-workload'
    checkpoint = area/'collection-checkpoint.json'
    if checkpoint.exists():
        E.require(read(checkpoint)['files'] == files, 'RESCHEDULE_WORKLOAD_CHECKPOINT_DRIFT')
        V.module('test-workload-ast-format').current_source_reference(evidence)
        return
    area.mkdir(parents=True, exist_ok=True)
    sources = []
    for row in files:
        source = E.ROOT/row['path']
        E.require(E.sha(source) == row['sha256'] and source.stat().st_size == row['size'],
                  'RESCHEDULE_WORKLOAD_SOURCE_CHANGED_BEFORE_FREEZE')
        for relative in ('source', 'source-before'):
            folder = area/relative
            folder.mkdir(exist_ok=True)
            shutil.copyfile(source, folder/source.name)
        projection = revision.projection(source.read_bytes(), revision.FUNCTIONS[source.name])
        sources.append(dict(path=source.name, source_sha256=row['sha256'],
                            projection_sha256=hashlib.sha256(repr(projection).encode()).hexdigest()))
    E.write(checkpoint, dict(schema=1, head=C.BASE, tree=C.TREE,
            recorded_utc=datetime.now(timezone.utc).isoformat(), build_input_sha256=E.identity(E.manifest()),
            files=files))
    E.write(area/'projection-reference.json', dict(schema=1, domain='CURRENT_COLLECTION',
            parser=platform.python_version(), collection_checkpoint_sha256=E.sha(checkpoint), sources=sources))


def loaded_plan(evidence):
    value=dict(schema=1, build_input_sha256=E.identity(E.manifest()), role='forced-xapic-yield',
               arch='q35-kvm-smp4-xapic', commands=list(C.LOADED_COMMANDS), runs=1,
               scope='Overlapping finite YIELD run and a real no-tick IPI on a distinct VM. The original seven roles and all ordinary populations retain their identity.')
    path=evidence/'reschedule-ipi-loaded-plan.json'
    if path.exists():
        E.require(read(path)==value,'RESCHEDULE_LOADED_PLAN_DRIFT')
    else:
        E.write(path,value)
    return value


def plan(evidence):
    prior = inherited()
    wake_current.scope('reschedule-plan')
    wake_current.source_guard()
    value = dict(schema=1, contract=C.NAME, base=C.BASE, tree=C.TREE,
                 build_input_sha256=E.identity(E.manifest()), commands=COMMANDS, roles=roles(),
                 queue_roles=queued_spinlock_records.roles(),
                 queue_conditions=dict(timeout_seconds=180, ready_ms=10000, retirement_ms=30000,
                     order='First owner holds through pending and local polling. Remaining iterations are free running.',
                     witness='Exact admission distance, physical CPU, generation, CRC, task and stack retirement.'),
                 timer_roles=timer_base_records.roles(),
                 timer_conditions=dict(
                     policy='Observe one owner, eight claims and one dispatch per successful local poll.',
                     sleepers='750 ms per slot concurrently. SMP pauses only BSP software timers for 4000 ms. Two additional 100 ms waits with broad permission and outside-mask arm.',
                     race='60000 ms pending cancellation. 15 ms active callback. Bounded 2000 ms rendezvous. Seventeen callbacks plus the separate eight old and eight new backlog.',
                     limits='45 s command work, 10 s retirement, 180 s framed command. Stop on first failure. Zero automatic retries. SMP24 functional only.'),
                 placement_roles=load_balance_records.roles(),
                 placement_conditions=dict(
                     population='One default, one singleton creator, six CPU batch, six wake-churn and six mixed. SMP adds three residents, an occupied peer, two unique signal waits, four restricted service subjects.',
                     service='Two occupied APs. Four portable tasks from donor 3. Hold its Q against receiver 2 before any transfer. Require two transfers, physical 2:2, eight quiet equal samples without movement, two new portable tasks, one transfer and physical 3:3.',
                     traffic='Six subjects per group with twelve sleeps at 1 to 3 ms plus 3 ms of computation after each. Require execution covering both allowed slots per group. Odd workers are INTERACTIVE only in the mixed group.',
                     bounds='4 seconds each for convergence, stability and coverage by the selected guest clock. Command budget 30 seconds and 6 seconds for reap. UP uses 12 yields and no transfers. SMP24 functional only. No rate comparisons.',
                     refusal='Reject missing APIC, lifetime, CRC, shootdown, class refusal, wake ownership, donor, permission or CPUID authority. Stop on first failure. No automatic retries.'),
                 idle_roles=idle_roles(), idle_probe="Real quiet idle, local NORMAL wake on its last CPU, resident peers including xAPIC load. One shared 3N+1 budget.",
                 class_roles=class_roles(), class_service="One coordinated request per covered slot. READY and pending are disjoint from committed assignment.",
                 deadline='Original command deadline. Startup 5s, IF-clear hold 3s/10M iterations, cleanup 5s.',
                 publication='Exclusive stack lane, release bit, binary notification latch, single owner try-only drain. Two actual publishers must both return inside one held Q interval.',
                 refusal='A failed selection keeps local debt. One pre-trigger retry. Final transport failure is terminal.',
                 credit='Seven independent idle pulls. Seven distinct class boots including one loaded xAPIC. Separate seven remote/IPI and one loaded IPI. No ordinary or predecessor boot credit.',
                 stop='Preserve and diagnose the first failed role before a finite successor.',
                 ordinary=dict(boots=39, conditions=13, commands=1014, ram='2G'),
                 native_families=17, scheduler_positive_roles=11, scheduler_negative_control_roles=43,
                 maintainer_approved=11, total=13, physical='PENDING_MAINTAINER_C12')
    path = evidence/'reschedule-ipi-plan.json'
    if path.exists():
        E.require(E.canonical(read(path)) == E.canonical(value), 'RESCHEDULE_PLAN_DRIFT')
    else:
        E.write(path, value)
    prior.plan(evidence)
    workload_checkpoint(evidence)
    loaded_plan(evidence)
    return value


def decode(lines, topology, profile, accel, *, class_probe=False):
    prefix = '[RESCHEDULE][RESULT] '
    records = [line[len(prefix):] for line in lines if line.startswith(prefix)]
    E.require(len(records) == 1, 'RESCHEDULE_RESULT_POPULATION')
    fields = [word.partition('=') for word in records[0].split()]
    E.require([key for key, _, _ in fields] == FIELDS, 'RESCHEDULE_RESULT_SCHEMA')
    row = {}
    for key, sep, value in fields:
        E.require(sep and (value == 'PASS' if key == 'status' else
                          re.fullmatch('0|[1-9][0-9]*', value) and int(value) < 1 << 64),
                  'RESCHEDULE_RESULT_VALUE')
        row[key] = value if key == 'status' else int(value)
    E.require(row['schema'] == 4 and row['error'] == 0 and row['resident'] == 1 and
              row['task'] != row['producer'] and
              min(row[k] for k in ('task','life','wait','wake','request','switch','producer','producer_life')) > 0,
              'RESCHEDULE_RESULT_IDENTITY')
    E.require(row['cell'] < 1536 and row['generation'] == row['drain'] > 0 and row['ready'] and
              row['decision'] >= row['request'] and row['received'] == row['entered_after'],
              'RESCHEDULE_REMOTE_DRAIN_CAUSALITY')
    source_role = topology.get(row['source'], (None, None))[1] if class_probe else 'BSP'
    E.require(source_role in ('BSP', 'AP') and topology.get(row['source']) == (row['source_apic'], source_role) and
              topology.get(row['destination']) == (row['apic'], 'AP') and
              row['resumed'] == row['destination'] and row['source_apic'] != row['apic'],
              'RESCHEDULE_REMOTE_DESTINATION')
    E.require(row['idt'] == row['irr'] == 1 and row['vector'] == 209 and row['reason'] == 4 and
              row['entered_after'] == row['returned'] == row['entered_before'] + 1 and
              (row['next'], row['next_life']) == (row['task'], row['life']),
              'RESCHEDULE_VECTOR_TO_HANDOFF')
    E.require(row['timer_before'] == row['timer_after'] and
              row['accounting_before'] == row['accounting_after'], 'RESCHEDULE_TICK_INTERVENED')
    E.require(row['lvt_before'] == row['lvt_restored'] == (0x20000 | 34) and
              row['lvt_held'] == (row['lvt_before'] | 0x10000) and row['drains'] <= 8 and
              row['masks'] == row['restores'] == row['drains'] + 1 and not row['rescue'],
              'RESCHEDULE_TIMER_RESTORATION')
    E.require(row['x2'] in (0, 1) and (profile != 'reschedule-xapic' or row['x2'] == 0) and
              (accel != 'kvm' or profile != 'normal' or row['x2'] == 1), 'RESCHEDULE_APIC_MODE')
    return row


def focal(evidence, collect=True, selected=None):
    inherited()
    E.require(read(evidence/'reschedule-ipi-plan.json')['roles'] == [list(r) for r in roles()],
              'RESCHEDULE_FOCAL_PLAN')
    candidate_dir = evidence/'candidates/selftest'
    identity = E.verify_candidate(read(candidate_dir/'candidate.json'), read(candidate_dir/'build-receipt.json'))
    seen_boots, seen_vms, results = set(), set(), []
    for name, accel, cpus, profile in roles():
        if selected and selected != name:
            continue
        directory = evidence/'reschedule-ipi-boots'/name
        if collect and not directory.exists():
            args = ['python3', '-B', 'scripts/memory-qemu.py', '--evidence', str(directory),
                    '--candidate', str(candidate_dir), '--machine', 'q35', '--accel', accel,
                    '--smp', str(cpus), '--serial-backend', 'file', '--settle-serial']
            for command in COMMANDS:
                args += ['--command',command]
            if profile == 'reschedule-xapic':
                args += ['--control-profile', 'xapic']
            V.module('memory-observation-gate').run(evidence, 'reschedule-'+name, args)
        envelope = V.module('verify-device-mapping-cache').envelope(directory, COMMANDS, cpus, profile, accel)
        boot = envelope['identity']
        E.require(boot['candidate_id'] == identity and boot['boot_id'] not in seen_boots and
                  boot['vm_id'] not in seen_vms, 'RESCHEDULE_FOCAL_IDENTITY')
        seen_boots.add(boot['boot_id'])
        seen_vms.add(boot['vm_id'])
        parse = V.module('verify-memory-observation').FOUNDATION.transaction_segment
        first, second = [parse(envelope['serial'].splitlines(), frame) for frame in envelope['commands']]
        remote = remote_wake_records.decode(first, envelope['topology'], profile, accel)
        observation = decode(second, envelope['topology'], profile, accel)
        E.require(remote['hold']['x2'] == observation['x2'], 'REMOTE_WAKE_PROFILE_MISMATCH')
        results.append(dict(role=name, identity=boot, observation=observation, remote=remote,
                            preparation=global_class_records.preparation(second, observation),
                            serial_sha256=E.sha(directory/'qemu-serial.log')))
    E.require(len(results) == (1 if selected else 7), 'RESCHEDULE_FOCAL_COVERAGE')
    return dict(status='PASS', boots=len(results), commands=len(results)*len(COMMANDS), ordinary_boot_credit=0, rows=results)


def class_roles():
    return [dict(name=name, accel=accel, cpus=cpus, profile=profile,
                 commands=list(C.CLASS_LOADED if profile=='reschedule-xapic' else C.CLASS_COMMANDS))
            for name, accel, cpus, profile in roles()]


def class_observation(envelope, profile, accel):
    parse = V.module('verify-memory-observation').FOUNDATION.transaction_segment
    loaded_role = profile == 'reschedule-xapic'
    frames = envelope['commands']
    topology = envelope['topology']
    E.require(len(frames) == (5 if loaded_role else 1) and
              all(frame['handler_status'] == 0 for frame in frames), 'CLASS_HANDLER_POPULATION')
    lines = parse(envelope['serial'].splitlines(), frames[2 if loaded_role else 0])
    event = decode(lines, topology, profile, accel, class_probe=True)
    result = global_class_records.decode(lines, topology, event)
    result['preparation'] = global_class_records.preparation(lines, event)
    if loaded_role:
        result['load'] = loaded_observation(envelope, class_probe=True)
        E.require(result['load']['observation'] == event and
                  {r['task'] for r in result['load']['workers_before']}.isdisjoint(
                      r['task'] for r in result['census']), 'CLASS_LOAD_OWNERSHIP')
    return dict(observation=event, **result)


def class_focal(evidence, collect=True, selected=None):
    inherited()
    spec = read(evidence/'reschedule-ipi-plan.json')
    E.require(spec['class_roles'] == class_roles() and spec['contract'] == C.NAME and
              spec['build_input_sha256'] == E.identity(E.manifest()), 'CLASS_FOCAL_PLAN')
    candidate = evidence/'candidates/selftest'
    identity = E.verify_candidate(read(candidate/'candidate.json'), read(candidate/'build-receipt.json'))
    seen = {'vm_id': set(), 'boot_id': set()}
    rows = []
    for role in class_roles():
        name, profile = role['name'], role['profile']
        if selected and selected != name:
            continue
        directory = evidence/'global-class-boots'/name
        if collect and not directory.exists():
            argv = ['python3', '-B', 'scripts/memory-qemu.py', '--evidence', str(directory),
                    '--candidate', str(candidate), '--machine', 'q35', '--accel', role['accel'],
                    '--smp', str(role['cpus']), '--serial-backend', 'file', '--settle-serial']
            for command in role['commands']:
                argv += ['--command', command]
            if profile == 'reschedule-xapic':
                argv += ['--control-profile', 'xapic']
            V.module('memory-observation-gate').run(evidence, 'global-class-'+name, argv)
        envelope = V.module('verify-device-mapping-cache').envelope(
            directory, role['commands'], role['cpus'], profile, role['accel'])
        boot = envelope['identity']
        E.require(boot['candidate_id'] == identity, 'CLASS_CANDIDATE_IDENTITY')
        for key, values in seen.items():
            E.require(boot[key] and boot[key] not in values, 'CLASS_BOOT_REUSE')
            values.add(boot[key])
        rows.append(dict(role=role, identity=boot, serial_sha256=E.sha(directory/'qemu-serial.log'),
                         **class_observation(envelope, profile, role['accel'])))
    E.require(len(rows) == (1 if selected else 7), 'CLASS_FOCAL_COVERAGE')
    if not collect:
        for path in evidence.rglob('result.json'):
            if path.is_relative_to(evidence/'global-class-boots'):
                continue
            result = read(path)
            if isinstance(result, dict):
                E.require(all(result.get(k) not in used for k, used in seen.items()), 'CLASS_ROLE_COLLISION')
    return dict(status='PASS', boots=len(rows), commands=sum(len(r['role']['commands']) for r in rows),
                ordinary_boot_credit=0, rows=rows)


def idle_roles():
    return [dict(name=name, accel=accel, cpus=cpus, profile=profile,
                 commands=list(C.IDLE_COMMANDS)) for name, accel, cpus, profile in roles()]


def idle_observation(envelope, profile, accel):
    frames = envelope['commands']
    E.require(len(frames) == 1 and frames[0]['handler_status'] == 0, 'PULL_HANDLER')
    parse = V.module('verify-memory-observation').FOUNDATION.transaction_segment
    lines = parse(envelope['serial'].splitlines(), frames[0])
    return idle_pull_records.decode(lines, envelope['topology'], profile, accel)


def idle_focal(evidence, collect=True, selected=None):
    inherited()
    spec = read(evidence/'reschedule-ipi-plan.json')
    E.require(spec['idle_roles'] == idle_roles() and spec['contract'] == C.NAME and
              spec['build_input_sha256'] == E.identity(E.manifest()), 'PULL_FOCAL_PLAN')
    candidate = evidence/'candidates/selftest'
    identity = E.verify_candidate(read(candidate/'candidate.json'), read(candidate/'build-receipt.json'))
    seen = {'vm_id': set(), 'boot_id': set()}
    rows = []
    for role in idle_roles():
        name, profile = role['name'], role['profile']
        if selected and selected != name:
            continue
        directory = evidence/'idle-pull-boots'/name
        if collect and not directory.exists():
            argv = ['python3', '-B', 'scripts/memory-qemu.py', '--evidence', str(directory),
                    '--candidate', str(candidate), '--machine', 'q35', '--accel', role['accel'],
                    '--smp', str(role['cpus']), '--serial-backend', 'file', '--settle-serial']
            for command in role['commands']:
                argv += ['--command', command]
            if profile == 'reschedule-xapic':
                argv += ['--control-profile', 'xapic']
            V.module('memory-observation-gate').run(evidence, 'idle-pull-'+name, argv)
        envelope = V.module('verify-device-mapping-cache').envelope(
            directory, role['commands'], role['cpus'], profile, role['accel'])
        boot = envelope['identity']
        E.require(boot['candidate_id'] == identity, 'PULL_CANDIDATE_IDENTITY')
        for key, values in seen.items():
            E.require(boot[key] and boot[key] not in values, 'PULL_BOOT_REUSE')
            values.add(boot[key])
        rows.append(dict(role=role, identity=boot, serial_sha256=E.sha(directory/'qemu-serial.log'),
                         **idle_observation(envelope, profile, role['accel'])))
    E.require(len(rows) == (1 if selected else 7), 'PULL_FOCAL_COVERAGE')
    if not collect:
        for path in evidence.rglob('result.json'):
            if path.is_relative_to(evidence/'idle-pull-boots'):
                continue
            result = read(path)
            if isinstance(result, dict):
                E.require(all(result.get(k) not in used for k, used in seen.items()), 'PULL_ROLE_COLLISION')
    return dict(status='PASS', boots=len(rows), commands=sum(len(r['role']['commands']) for r in rows),
                ordinary_boot_credit=0, rows=rows)


def queue_focal(evidence, collect=True):
    inherited()
    spec = read(evidence/'reschedule-ipi-plan.json')
    roles = queued_spinlock_records.roles()
    E.require(spec['queue_roles'] == roles and spec['contract'] == C.NAME and
              spec['build_input_sha256'] == E.identity(E.manifest()), 'QUEUED_LOCK_FOCAL_PLAN')
    candidate = evidence/'candidates/selftest'
    identity = E.verify_candidate(read(candidate/'candidate.json'), read(candidate/'build-receipt.json'))
    seen = {'vm_id': set(), 'boot_id': set()}
    runs = set()
    end = 0
    parse = V.module('verify-memory-observation').FOUNDATION.transaction_segment
    rows = []
    folder = evidence/'queue-boots'
    for role in roles:
        directory = folder/role['name']
        if collect:
            E.require(not directory.exists(), 'QUEUED_LOCK_PREEXISTING_ATTEMPT')
            argv = ['python3', '-B', 'scripts/memory-qemu.py', '--evidence', str(directory),
                    '--candidate', str(candidate), '--machine', 'q35', '--accel', role['accel'],
                    '--smp', str(role['cpus']), '--serial-backend', 'file', '--settle-serial']
            if role['profile'] == 'queue-xapic':
                argv += ['--control-profile', 'xapic']
            for command in role['commands']:
                argv += ['--command', command]
            V.module('memory-observation-gate').run(evidence, 'queue-'+role['name'], argv)
        envelope = V.module('verify-device-mapping-cache').envelope(
            directory, role['commands'], role['cpus'], role['profile'], role['accel'])
        boot = envelope['identity']
        E.require(end < envelope['result']['started_ns'], 'QUEUED_LOCK_CHRONOLOGY')
        end = envelope['result']['finished_ns']
        E.require(boot['candidate_id'] == identity, 'QUEUED_LOCK_FOCAL_CANDIDATE')
        for key, values in seen.items():
            E.require(boot[key] and boot[key] not in values, 'QUEUED_LOCK_BOOT_REUSE')
            values.add(boot[key])
        rows.append(dict(role=role, identity=boot, serial_sha256=E.sha(directory/'qemu-serial.log'),
                         **queued_spinlock_records.observation(envelope, role, parse, directory)))
        run = rows[-1]['rows'][-1]['run']
        E.require(run not in runs, 'QUEUED_LOCK_RUN_REUSE')
        runs.add(run)
    E.require({f.name for f in folder.iterdir()} == {r['name'] for r in roles}, 'QUEUED_LOCK_ROLE_SET')
    if not collect:
        for result in evidence.rglob('result.json'):
            if result.is_relative_to(folder):
                continue
            record = read(result)
            if isinstance(record, dict):
                E.require(all(record.get(key) not in values for key, values in seen.items()),
                          'QUEUED_LOCK_ROLE_COLLISION')
    return dict(status='PASS', boots=len(rows), commands=sum(len(r['commands']) for r in roles),
                published=sum(r['rows'][-1]['published'] for r in rows),
                private_waits=sum(r['rows'][-1]['waited'] for r in rows),
                ordinary_boot_credit=0, subjects=sum(len(r['retirement']) for r in rows), rows=rows)


def timer_focal(evidence, collect=True):
    inherited()
    spec = read(evidence/'reschedule-ipi-plan.json')
    roles = timer_base_records.roles()
    E.require(spec['timer_roles'] == roles and spec['contract'] == C.NAME and
              spec['build_input_sha256'] == E.identity(E.manifest()), 'TIMER_BASE_FOCAL_PLAN')
    candidate = evidence/'candidates/selftest'
    identity = E.verify_candidate(read(candidate/'candidate.json'), read(candidate/'build-receipt.json'))
    seen = {'vm_id': set(), 'boot_id': set()}
    runs = set()
    end = 0
    parse = V.module('verify-memory-observation').FOUNDATION.transaction_segment
    rows = []
    folder = evidence/'timer-boots'
    for role in roles:
        directory = folder/role['name']
        if collect:
            E.require(not directory.exists(), 'TIMER_BASE_PREEXISTING_ATTEMPT')
            argv = ['python3', '-B', 'scripts/memory-qemu.py', '--evidence', str(directory),
                    '--candidate', str(candidate), '--machine', 'q35', '--accel', role['accel'],
                    '--smp', str(role['cpus']), '--serial-backend', 'file', '--settle-serial']
            if role['profile'] == 'timer-xapic':
                argv += ['--control-profile', 'xapic']
            for command in role['commands']:
                argv += ['--command', command]
            V.module('memory-observation-gate').run(evidence, 'timer-'+role['name'], argv)
        envelope = V.module('verify-device-mapping-cache').envelope(
            directory, role['commands'], role['cpus'], role['profile'], role['accel'])
        boot = envelope['identity']
        E.require(end < envelope['result']['started_ns'], 'TIMER_BASE_CHRONOLOGY')
        end = envelope['result']['finished_ns']
        E.require(boot['candidate_id'] == identity, 'TIMER_BASE_FOCAL_CANDIDATE')
        for key, values in seen.items():
            E.require(boot[key] and boot[key] not in values, 'TIMER_BASE_BOOT_REUSE')
            values.add(boot[key])
        rows.append(dict(role=role, identity=boot, serial_sha256=E.sha(directory/'qemu-serial.log'),
                         **timer_base_records.observation(envelope, role, parse, directory)))
        run = rows[-1]['records']['RESULT'][0]['run']
        E.require(run not in runs, 'TIMER_BASE_RUN_REUSE')
        runs.add(run)
    E.require({f.name for f in folder.iterdir()} == {r['name'] for r in roles}, 'TIMER_BASE_ROLE_SET')
    if not collect:
        for result in evidence.rglob('result.json'):
            if result.is_relative_to(folder):
                continue
            record = read(result)
            if isinstance(record, dict):
                E.require(all(record.get(key) not in values for key, values in seen.items()),
                          'TIMER_BASE_ROLE_COLLISION')
    return dict(status='PASS', boots=len(rows), commands=sum(len(r['commands']) for r in roles),
                ap_timeouts=sum(r['ap_timeouts'] for r in rows),
                bsp_foreign=sum(r['bsp_foreign'] for r in rows),
                ordinary_boot_credit=0, subjects=sum(len(r['retirement']) for r in rows), rows=rows)


def placement_focal(evidence, collect=True):
    inherited()
    spec = read(evidence/'reschedule-ipi-plan.json')
    roles = load_balance_records.roles()
    E.require(spec['placement_roles'] == roles and spec['contract'] == C.NAME and
              spec['build_input_sha256'] == E.identity(E.manifest()), 'BALANCE_FOCAL_PLAN')
    candidate = evidence/'candidates/selftest'
    identity = E.verify_candidate(read(candidate/'candidate.json'), read(candidate/'build-receipt.json'))
    seen = {'vm_id': set(), 'boot_id': set()}
    parse = V.module('verify-memory-observation').FOUNDATION.transaction_segment
    rows = []
    folder = evidence/'placement-boots'
    for role in roles:
        directory = folder/role['name']
        if collect:
            E.require(not directory.exists(), 'BALANCE_PREEXISTING_ATTEMPT')
            argv = ['python3', '-B', 'scripts/memory-qemu.py', '--evidence', str(directory),
                    '--candidate', str(candidate), '--machine', 'q35', '--accel', role['accel'],
                    '--smp', str(role['cpus']), '--serial-backend', 'file', '--settle-serial']
            if role['geometry']:
                argv += ['--topology-profile', role['geometry']]
            if role['profile'] == 'placement-xapic':
                argv += ['--control-profile', 'xapic']
            for command in role['commands']:
                argv += ['--command', command]
            V.module('memory-observation-gate').run(evidence, 'placement-'+role['name'], argv)
        envelope = V.module('verify-device-mapping-cache').envelope(
            directory, role['commands'], role['cpus'], role['profile'], role['accel'],
            topology_profile=role['geometry'])
        boot = envelope['identity']
        E.require(boot['candidate_id'] == identity, 'BALANCE_FOCAL_CANDIDATE')
        for key, values in seen.items():
            E.require(boot[key] and boot[key] not in values, 'BALANCE_BOOT_REUSE')
            values.add(boot[key])
        rows.append(dict(role=role, identity=boot, serial_sha256=E.sha(directory/'qemu-serial.log'),
                         **load_balance_records.observation(envelope, role, parse)))
    E.require({f.name for f in folder.iterdir()} == {r['name'] for r in roles}, 'BALANCE_ROLE_SET')
    if not collect:
        for result in evidence.rglob('result.json'):
            if result.is_relative_to(folder):
                continue
            record = read(result)
            if isinstance(record, dict):
                E.require(all(record.get(key) not in values for key, values in seen.items()),
                          'BALANCE_ROLE_COLLISION')
    return dict(status='PASS', boots=len(rows), commands=sum(len(r['commands']) for r in roles),
                ordinary_boot_credit=0, subjects=sum(len(r['retirement']) for r in rows), rows=rows)


def active_yield(lines):
    matches=[re.fullmatch(r'\[SCHED\]\[ASYNC_STATUS\] PASS run=1 kind=YIELD state=RUNNING '
                          rf'workers={C.LOADED_WORKERS} iterations={C.LOADED_ITERATIONS} remaining=(4) migrations=0 mismatches=0 '
                          r'scheduler_violations=0',line) for line in lines if '[SCHED][ASYNC_STATUS]' in line]
    E.require(len(matches)==1 and matches[0], 'RESCHEDULE_LOAD_NOT_RUNNING')
    return int(matches[0][1])


def load_progress(lines):
    rows=[]
    for line in lines:
        if '[SCHED][IPI_LOAD]' not in line: continue
        match=re.fullmatch(r'\[SCHED\]\[IPI_LOAD\] run=1 worker=([0-3]) task=([1-9][0-9]*) '
                           r'life=([1-9][0-9]*) slot=([0-3]) runtime_ns=([1-9][0-9]*)',line)
        E.require(match,'RESCHEDULE_LOAD_WORKER_ROW')
        worker,task,life,slot,runtime=map(int,match.groups())
        E.require(worker==len(rows) and max(task,life,runtime)<1<<64,'RESCHEDULE_LOAD_WORKER_IDENTITY')
        rows.append(dict(worker=worker,task=task,life=life,slot=slot,runtime_ns=runtime))
    E.require(len(rows)==len({row['task'] for row in rows})==C.LOADED_WORKERS,'RESCHEDULE_LOAD_WORKERS')
    return rows


def check_load_progress(before, after, observation, topology, *, class_probe=False):
    bsp, = [i for i, (_, role) in topology.items() if role == 'BSP']
    E.require(class_probe or observation['source'] == bsp, 'RESCHEDULE_LOAD_SOURCE')
    for first,last in zip(before,after,strict=True):
        slot=first['slot']
        E.require(slot==(bsp+2+(first['worker']%2))%4 and topology[slot][1]=='AP' and
                  (class_probe or slot!=observation['destination']) and first['task'] not in (observation['task'],observation['producer']) and
                  all(first[k]==last[k] for k in ('worker','task','life','slot')) and
                  last['runtime_ns']>first['runtime_ns'], 'RESCHEDULE_LOAD_WORKER_PROGRESS')


def loaded_timeout(lines, frames, foundation):
    """Require real progress and the interrupt handoff before the failed wait."""
    import clocksource_evidence as clock

    E.require(not foundation.boot_errors({'smp':'4'}, lines), 'LOADED_TIMEOUT_BOOT')
    topology = {}
    for line in lines:
        match = re.fullmatch(r'\[SMP\]\[CPU\] ONLINE slot=(\d+) apic=(\d+) role=(BSP|AP)', line)
        if match:
            slot = int(match[1])
            E.require(slot not in topology, 'LOADED_TIMEOUT_DUPLICATE_CPU')
            topology[slot] = (int(match[2]), match[3])
    E.require(set(topology) == set(range(4)) and len({r[0] for r in topology.values()}) == 4 and
              sum(r[1] == 'BSP' for r in topology.values()) == 1, 'LOADED_TIMEOUT_TOPOLOGY')
    serial = '\n'.join(lines)
    prefix = loaded_progress(dict(serial=serial, commands=frames, topology=topology))
    final = foundation.transaction_segment(lines, frames[-1])
    E.require(prefix['active_before'] == prefix['active_after'] == C.LOADED_WORKERS and
              [s for s in final if s.startswith('[SCHED][ASYNC_WAIT] ')] ==
              [f'[SCHED][ASYNC_WAIT] FAIL reason=timeout run=1 remaining={C.LOADED_WORKERS}'],
              'LOADED_TIMEOUT_WAIT')
    decision = clock.boot(serial, 4, 1)
    rejected = [r for r in decision['cpus'] if r['status'] != 3]
    E.require(len(rejected) == 1 and rejected[0]['status'] == 4 and rejected[0]['reason'] == 6 and
              int(rejected[0]['preparation']['registered']) == 0 and rejected[0]['points'],
              'LOADED_TIMEOUT_CLOCK_REFUSAL')
    widths = []
    for point in rejected[0]['points']:
        clock.point(point)
        widths.append(int(point['ns1']) - int(point['ns0']))
    E.require(all(0 < width <= 100000 for width in widths[:-1]) and widths[-1] > 100000,
              'LOADED_TIMEOUT_REFERENCE_WIDTH')
    return dict(status='REJECTED_YIELD_TIMEOUT', progress=prefix, completion=1,
                clock_source=decision['source'], refused_cpu=rejected[0]['cpu'],
                reference_widths_ns=widths, timeout_cause='UNDETERMINED')


def missed_irq_handoff(row):
    """Classify a terminal refusal only. Request serials also include local and
    coalesced publications. Only vector observations count physical entries."""
    E.require(row['status']=='FAIL' and row['error']==8 and row['schema']==4 and
              row['x2']==row['reason']==row['switch']==row['next']==row['next_life']==0 and
              row['rescue']==row['qmiss']==row['tmiss']==row['drains']==0 and
              row['source']==0 and row['destination']==row['resumed']==row['masks']==row['restores']==1 and
              row['source_apic']!=row['apic'] and row['idt']==row['irr']==row['resident']==1 and
              row['vector']==209 and row['lvt_before']==row['lvt_restored']==0x20022 and
              row['lvt_held']==0x30022 and row['request']==row['decision']>0 and
              row['received']==row['entered_after']==row['returned']==row['entered_before']+1 and
              row['timer_before']==row['timer_after'] and row['accounting_before']==row['accounting_after'] and
              row['generation']==row['drain'] and row['cell']<1536 and row['producer']!=row['task'] and
              min(row['ready'],row['task'],row['life'],row['wait'],row['generation'],row['wake'],
                  row['producer'],row['producer_life'])>0,
              'LOADED_REJECTION_MISSED_IRQ_SWITCH')


def loaded_rejection(directory):
    """Keep handoff and completion failures separate. Neither earns boot credit."""
    result = read(directory/'result.json')
    launch = read(directory/'launch.json')
    boot = read(directory/'boot-receipt.json')
    candidate = E.verify_candidate(read(directory/'candidate.json'), read(directory/'build-receipt.json'))
    timeout = result['error']=='command-5: exit 1'
    count = 5 if timeout else 3
    E.require(result['status']=='FAIL' and result['cleanup'] and result['error']==f'command-{count}: exit 1' and
              result['profile']=='q35-kvm-smp4-xapic' and candidate==result['candidate_id'] and
              all(result[k]==boot[k]==launch[k] for k in ('vm_id','boot_id','candidate_id','launch_id')),
              'LOADED_REJECTION_IDENTITY')
    frames = [json.loads(line) for line in (directory/'framed.jsonl').read_text().splitlines()]
    E.require([r['payload'] for r in frames]==list(C.LOADED_COMMANDS[:count]) and
              [r['handler_status'] for r in frames]==[0]*(count-1)+[1] and
              [r['classification'] for r in frames]==['PASS']*(count-1)+['HANDLER_STATUS_REJECTED'],
              'LOADED_REJECTION_HANDLERS')
    lines, ends, offset = [], [], 0
    for line in (directory/'qemu-serial.log').read_bytes().splitlines(keepends=True):
        offset += len(line)
        lines.append(line.rstrip(b'\r\n').decode('ascii'))
        ends.append(offset)
    foundation=V.module('verify-memory-observation').FOUNDATION
    profile=dict(name=result['profile'],smp='4',vm_id=result['vm_id'],input_profile='framed')
    if timeout:
        profile['command_input_observation']='qmp-stable-physical-atomic-stroke-confirmed-bounded-stopped-detach-observer-gdb'
    for i,frame in enumerate(frames,1):
        errors=foundation.validate_transaction(frame,lines,ends,profile,result['candidate_elf'],directory)
        E.require(frame['sequence']==i and frame['deadline_seconds']==180 and
                  errors==(['command collector classification is not PASS'] if i==count else []),
                  'LOADED_REJECTION_TRANSPORT')
    if timeout:
        return dict(**loaded_timeout(lines, frames, foundation), valid_boot_credit=0,
                    vm_id=result['vm_id'], boot_id=result['boot_id'], candidate_id=candidate,
                    launch_id=result['launch_id'],
                    inputs={k:E.sha(directory/k) for k in ('result.json','launch.json','boot-receipt.json',
                                                          'framed.jsonl','qemu-serial.log')})
    start,live,failed=[foundation.transaction_segment(lines,r) for r in frames]
    E.require(f'[SCHED][STRESS] YIELD_START run=1 workers={C.LOADED_WORKERS} iterations={C.LOADED_ITERATIONS}' in start and
              active_yield(live)==4,'LOADED_REJECTION_START')
    workers=load_progress(live)
    raw,=[line for line in failed if line.startswith('[RESCHEDULE][RESULT] ')]
    fields=[field.split('=',1) for field in raw.split()[1:]]
    E.require([k for k,_ in fields]==FIELDS and
              all(re.fullmatch('0|[1-9][0-9]*',v) and int(v)<1<<64 for k,v in fields if k!='status'),
              'LOADED_REJECTION_FIELDS')
    row={k:v if k=='status' else int(v) for k,v in fields}
    missed_irq_handoff(row)
    return dict(status='REJECTED_MISSING_IRQ_HANDOFF',valid_boot_credit=0,vm_id=result['vm_id'],
                boot_id=result['boot_id'],candidate_id=candidate,observation=row,workers=workers,
                inputs={k:E.sha(directory/k) for k in ('result.json','launch.json','boot-receipt.json',
                                                      'framed.jsonl','qemu-serial.log')})


def loaded_pressure_plan(evidence, declare=False):
    spec=loaded_plan(evidence)
    target=evidence/'reschedule-ipi-loaded-pressure.json'
    if not declare and not target.exists():return None
    role=spec['role']+'-pressure'
    original=evidence/'reschedule-ipi-loaded'/spec['role']
    plan=dict(schema=1,original=E.sha(evidence/'reschedule-ipi-loaded-plan.json'),
              rejected=loaded_rejection(original),role=role,additional_boots=1,automatic_retries=0,
              commands=['lockdiag stats',*spec['commands'],'lockdiag stats'],
              scope='Measure aggregate scheduler contention around the five consecutive commands. '
                    'No timing control change or inference about the earlier lock owner. '
                    'Require the original no-tick interrupt switch and full load on one independent boot.')
    if declare:
        E.require(not target.exists() and not (original.parent/role).exists(),'LOADED_PRESSURE_ALREADY_STARTED')
        E.write(target,plan)
    E.require(read(target)==plan,'LOADED_PRESSURE_PLAN')
    return plan


def loaded_pressure(envelope):
    from lock_validator_evidence import statistics
    parse=V.module('verify-memory-observation').FOUNDATION.transaction_segment
    lines=envelope['serial'].splitlines()
    frames=envelope['commands']
    E.require(len(frames)==7 and [f['payload'] for f in frames[1:-1]]==list(C.LOADED_COMMANDS) and
              all(f['handler_status']==0 for f in frames) and
              frames[0]['payload']==frames[-1]['payload']=='lockdiag stats','LOADED_PRESSURE_SERIES')
    first,last=[statistics(parse(lines,f)) for f in (frames[0],frames[-1])]
    a,b=first['snapshot'],last['snapshot']
    E.require(a['sequence']<b['sequence'] and a['timing']==b['timing'] and a['collection']==b['collection'],
              'LOADED_PRESSURE_COLLECTION')
    before,after=[next(row for row in report['classes'] if row['name']=='scheduler') for report in (first,last)]
    delta={k:after[k]-before[k] for k in ('attempts','acquired','released','contended','try_failed')}
    E.require(min(delta.values())>=0 and delta['acquired'] and delta['released'] and
              delta['contended']+delta['try_failed']>0,'LOADED_PRESSURE_SCHEDULER')
    return dict(first=first,last=last,delta=delta,authority='Aggregate counts only')


def loaded(evidence, collecting):
    inherited()
    spec=read(evidence/'reschedule-ipi-loaded-plan.json')
    E.require(spec==loaded_plan(evidence),'RESCHEDULE_LOADED_DECLARATION')
    pressure=loaded_pressure_plan(evidence)
    if pressure:spec=pressure
    directory=evidence/'reschedule-ipi-loaded'/spec['role']
    candidate=evidence/'candidates/selftest'
    identity=E.verify_candidate(read(candidate/'candidate.json'),read(candidate/'build-receipt.json'))
    if collecting and not directory.exists():
        argv=['python3','-B','scripts/memory-qemu.py','--evidence',str(directory),'--candidate',str(candidate),
              '--machine','q35','--accel','kvm','--smp','4','--control-profile','xapic',
              '--serial-backend','file','--settle-serial']
        for command in spec['commands']:
            argv+=['--command',command]
        V.module('memory-observation-gate').run(evidence,'reschedule-'+spec['role'],argv)
    envelope=V.module('verify-device-mapping-cache').envelope(directory,spec['commands'],4,'reschedule-xapic','kvm')
    run=envelope['identity']
    E.require(run['candidate_id']==identity and all(
        not any(run[key]==read((evidence/'reschedule-ipi-boots'/name/'result.json'))[key] for name,*_ in roles())
        for key in ('vm_id','boot_id')), 'RESCHEDULE_LOADED_BOOT_IDENTITY')
    extra={}
    if pressure:
        previous=pressure['rejected']
        E.require(run['candidate_id']==previous['candidate_id'] and
                  all(run[k]!=previous[k] for k in ('vm_id','boot_id')),'LOADED_PRESSURE_IDENTITY')
        extra=dict(rejected=previous,pressure=loaded_pressure(envelope),actual_boots=2)
        envelope=dict(envelope,commands=envelope['commands'][1:-1])
    return dict(status='PASS',role=spec['role'],identity=run,ordinary_boot_credit=0,
                **loaded_observation(envelope),**extra)


def loaded_progress(envelope, *, class_probe=False):
    foundation=V.module('verify-memory-observation').FOUNDATION
    segments=[foundation.transaction_segment(envelope['serial'].splitlines(),frame)
              for frame in envelope['commands']]
    E.require(f'[SCHED][STRESS] YIELD_START run=1 workers={C.LOADED_WORKERS} iterations={C.LOADED_ITERATIONS}' in segments[0],
              'RESCHEDULE_LOAD_RUN_BINDING')
    before,after=active_yield(segments[1]),active_yield(segments[3])
    E.require(after<=before,'RESCHEDULE_LOAD_REMAINING_INCREASED')
    observation=decode(segments[2],envelope['topology'],'reschedule-xapic','kvm',class_probe=class_probe)
    workers_before,workers_after=load_progress(segments[1]),load_progress(segments[3])
    check_load_progress(workers_before,workers_after,observation,envelope['topology'],class_probe=class_probe)
    return dict(load_run=1,workers=C.LOADED_WORKERS,iterations=C.LOADED_ITERATIONS,
                preparation=global_class_records.preparation(segments[2], observation),
                active_before=before,active_after=after,workers_before=workers_before,workers_after=workers_after,
                observation=observation)


def loaded_observation(envelope, *, class_probe=False):
    progress = loaded_progress(envelope, class_probe=class_probe)
    # The CRC-bound final handler checks this exact run's successful completion.
    E.require(len(envelope['commands'])==5 and envelope['commands'][-1]['handler_status']==0,
              'RESCHEDULE_LOAD_COMPLETION')
    return dict(**progress, completion=0)


def host(evidence):
    queue = V.module('queued-spinlock-host').producer()
    directory = evidence/'queued-spinlock-host-current'
    if not directory.exists():
        queue.run(directory)
    queue.verify(directory)
    timers = V.module('timer-base-host').producer()
    directory = evidence/'timer-base-host-current'
    if not directory.exists():
        timers.run(directory)
    timers.verify(directory)
    placement = V.module('load-balance-host').producer()
    directory = evidence/'load-balance-host-current'
    if not directory.exists():
        placement.run(directory)
    placement.verify(directory)
    lifecycle = V.module('task-lifecycle-host').producer()
    directory = evidence/'task-lifecycle-host-current'
    if not directory.exists():
        lifecycle.run(directory)
    lifecycle.verify(directory)
    idle = V.module('idle-pull-host').producer()
    directory = evidence/'idle-pull-host-current'
    if not directory.exists():
        idle.run(directory)
    idle.verify(directory)
    classes = V.module('global-class-host').producer()
    directory = evidence/'global-class-host-current'
    if not directory.exists():
        classes.run(directory)
    classes.verify(directory)
    remote = V.module('remote-wake-host').producer()
    directory = evidence/'remote-wake-host-current'
    if not directory.exists():
        remote.run(directory)
    remote.verify(directory)
    native = V.module('reschedule-ipi-host').producer()
    directory = evidence/'reschedule-ipi-host-current'
    if not directory.exists():
        native.run(directory)
    proof = native.verify(directory)
    irq = V.module('reschedule-irq-host').producer()
    directory = evidence/'reschedule-irq-host-current'
    if not directory.exists():
        irq.run(directory)
    irq.verify(directory)
    inherited().host(evidence)
    return proof


def compiled(evidence, roles=('selftest','production','lock-observed-workloads')):
    import remote_wake_codegen
    required = {'reschedule_ipi_interrupt','reschedule_ipi_publish','reschedule_ipi_submit','reschedule_ipi_receive',
                'reschedule_ipi_decide','scheduler_reschedule_irq_receive','scheduler_preempt_reschedule_irq',
                'scheduler_idle_wait','irq_vector_209','task_registry_try_enter','g_wake_cells'}
    required.update({'g_timer_bases','g_local_events','timers_poll_at','timers_handle_owner',
                     'timers_cancel','timers_add_callback','timers_arm_task_wake',
                     'timer_clockevent_on_lapic_tick','timer_clockevent_local_snapshot'})
    required.update({'scheduler_creation_slot','scheduler_eligible','g_placement','g_balance',
                     'g_class_excluded','cpu_topology_domain'})
    required.update({'rcu_read_lock','rcu_read_unlock','rcu_worker','rcu_dispatch','rcu_barrier',
        'rcu_quiescent','synchronize_rcu','call_rcu','scheduler_finish_retirement','task_registry_capture'})
    lab = {'rcu_test_readers','rcu_test_kill','rcu_test_report','rcu_test_stall',
           'registry_test_leases','registry_test_contention','timer_bases_test_run','timers_test_pause_bsp','timers_test_remote_arm',
           'timers_test_hold_local','timers_test_sleep','g_bsp_pause_until',
           'scheduler_load_test_run','scheduler_load_refuse','scheduler_load_contend',
           'scheduler_load_offer','scheduler_load_watch','g_balance_trace','scheduler_idle_test_run','scheduler_idle_test_hold','g_idle_pull_observation',
           'scheduler_class_test_run','scheduler_class_test_settled','class_test',
           'scheduler_ipi_test_idle','scheduler_ipi_test_run','scheduler_ipi_test_publication',
           'scheduler_ipi_test_rescue_irq','scheduler_remote_test_hold','scheduler_remote_test_run',
           'scheduler_remote_test_current','g_remote_hold'}
    rows = []
    for role in roles:
        directory = evidence/'candidates'/role
        candidate = read(directory/'candidate.json')
        identity = E.verify_candidate(candidate, read(directory/'build-receipt.json'))
        path = directory/'kernel.elf'
        E.require(E.sha(path) == candidate['artifacts']['kernel.elf']['sha256'], 'RESCHEDULE_ELF_HASH')
        elf = V.module('verify-section-layout').ElfFile.from_path(path)
        names = {sym['name'] for sym in elf.symbols()}
        E.require(required <= names and (names.isdisjoint(lab) if role == 'production' else lab <= names),
                  'RESCHEDULE_COMPILED_SURFACE')
        if role != 'production':
            E.require({'lock_validator_irq_enter','build_profile_record_irq_entry'} <= names,
                      'RESCHEDULE_DEBUG_VALIDATOR_ROLE')
        table = elf.symbol('irq_vector_stub_table')
        section = elf.sections[table['shndx']]
        offset = table['value'] - section['addr']
        stub_table = struct.unpack_from('<224Q', elf.section_data(section), offset)
        E.require(all(elf.symbol('irq_vector_'+str(i))['value'] == target
                      for i, target in enumerate(stub_table, 32)), 'RESCHEDULE_COMPILED_VECTOR_TABLE')
        def assembly(symbol):
            return subprocess.check_output(['objdump', '-d', '-M', 'intel', '--no-show-raw-insn',
                                            '--disassemble='+symbol, str(path)], text=True)
        E.require('<timer_clockevent_on_lapic_tick>' in assembly('irq_lapic_timer_handler_inner')
                  and '<timers_poll_at>' in assembly('timer_clockevent_on_lapic_tick')
                  and '<scheduler_wake_task_by_identity>' in assembly('timers_poll_at')
                  and elf.symbol('g_timer_bases')['size'] >= 32*64
                  and elf.symbol('g_timer_bases')['value'] % 64 == 0
                  and elf.symbol('g_local_events')['value'] % 64 == 0, 'TIMER_BASE_COMPILED_LOCAL_SERVICE')
        entry = assembly('irq_external_common_entry')
        flags_offset = 'a8' if '<irq_latency_interrupt_enter' in entry else '98'
        E.require(re.search(r'mov\s+rdx,QWORD PTR \[rsp\+0x'+flags_offset+r'\]\n[^\n]*call\s+[^\n]*<irq_external_dispatch>', entry)
                  and 'iretq' in entry and re.search(r'\bcld\b', entry), 'RESCHEDULE_COMPILED_FLAGS_ABI')
        stub = assembly('irq_vector_209')
        E.require(re.search(r'\bpush\s+0xd1\n[^\n]*\bjmp\s+[^\n]*<irq_external_common_entry>', stub),
                  'RESCHEDULE_COMPILED_STUB_VECTOR')
        idle = assembly('scheduler_idle_wait')
        E.require(re.search(r'\bsti\n[^\n]*:\s*hlt\b', idle), 'RESCHEDULE_COMPILED_IDLE')
        E.require(re.search(r'\bsti\n[^\n]*:\s*nop\b', idle) and
                  re.search(r'\bmov\s+edi,0x2\n(?:[^\n]*\n){0,6}[^\n]*call\s+[^\n]*<schedule_impl_at>', idle),
                  'PULL_COMPILED_ATTEMPT_AND_RETRY')
        if '<irq_latency_interrupt_enter' in entry:
            E.require(idle.count('<irq_latency_idle_prepare>') == 2,
                      'PULL_COMPILED_MASK_BOUNDARIES')
        signals = [s for s in names if s.split('.')[0] == 'scheduler_class_signal']
        E.require(any('<reschedule_ipi_interrupt>' in assembly(s) and
                      '<reschedule_ipi_submit>' in assembly(s) for s in signals),
                  'CLASS_COMPILED_TRANSPORT')
        E.require(elf.symbol('g_wake_cells')['size'] == 1536 * 80, 'REMOTE_COMPILED_CELL_SIZE')
        delivery = remote_wake_codegen.inspect(path, role == 'production')
        rows.append(dict(role=role, candidate_id=identity, elf_sha256=E.sha(path), idt_table_entries=224,
                         remote_cells=1536, publication_and_claim=True, delivery=delivery))
    return dict(status='PASS', rows=rows)


def command_policy(evidence, collecting=False):
    argv=['python3','-B','scripts/test-command-policy.py']
    attempts=list((evidence/'attempts').glob('*-production-command-policy'))
    if collecting and not attempts:
        attempts=[V.module('memory-observation-gate').run(evidence,'production-command-policy',argv)]
    E.require(len(attempts)==1,'RESCHEDULE_COMMAND_POLICY_CARDINALITY')
    attempt=attempts[0]
    receipt=read(attempt/'command.json')
    output=attempt/'stdout.log'
    E.require(receipt['argv']==argv and receipt['exit_status']==0 and
              receipt['build_input_sha256']==E.identity(E.manifest()) and
              receipt['stdout_sha256']==E.sha(output) and output.read_text().splitlines()[-1]==
              'command-policy: PASS actual_registry_executions=33','RESCHEDULE_COMMAND_POLICY')
    return dict(status='PASS',actual_registry_executions=33,receipt_sha256=E.sha(attempt/'command.json'))


def controls():
    topology = {0:(257,'BSP'), 1:(513,'AP')}
    sample = dict(zip(FIELDS,[4,7,11,3,1,2,0,257,1,513,1,209,1,1,2,3,3,19,19,18,18,8,4,7,11,1,
                             0x20022,0x30022,0x20022,0,1,1,0,0,0,8,12,1,17,81,81,7,3,2,0,'PASS'], strict=True))
    def line(row):
        return '[RESCHEDULE][RESULT] '+' '.join(k+'='+str(v) for k,v in row.items())
    decode([line(sample)], topology, 'normal', 'kvm')
    rejected = []
    for key, value in [('schema',2),('wait',0),('request',0),('source',1),('apic',1),('resumed',0),
                       ('x2',0),('idt',0),('irr',0),('vector',225),('reason',2),('entered_after',4),
                       ('returned',2),('next_life',1),('timer_after',20),('accounting_after',19),
                       ('lvt_before',34),('lvt_held',0x20022),('lvt_restored',0x30022),
                       ('drains',9),('masks',2),('restores',0),('rescue',1),
                       ('drain',82),('decision',1),('ready',0),('received',4),('cell',1536),
                       ('producer',7),('producer_life',0),('resident',0),('error',1),('status','FAIL'),('extra',1)]:
        try:
            decode([line(dict(sample, **{key:value}))], topology, 'normal', 'kvm')
        except ValueError as exc:
            rejected.append(dict(field=key, reason=str(exc)))
        else:
            raise ValueError('RESCHEDULE_ACCEPTED_BAD_RECORD ' + key)
    failed = dict(sample, x2=0, reason=0, switch=0, next=0, next_life=0, request=5,
                  decision=5, error=8, status='FAIL')
    missed_irq_handoff(failed)
    missed_irq_handoff(dict(failed, request=3, decision=3))
    refusal_controls = []
    for key in FIELDS:
        value = 'PASS' if key=='status' else failed[key]+1
        if key in ('life','wait','wake','ready','producer_life'): value=0
        if key=='cell': value=1536
        if key=='producer': value=failed['task']
        if key=='task': value=failed['producer']
        if key=='source_apic': value=failed['apic']
        if key=='apic': value=failed['source_apic']
        try:
            missed_irq_handoff(dict(failed, **{key:value}))
        except ValueError as exc:
            E.require(str(exc)=='LOADED_REJECTION_MISSED_IRQ_SWITCH','LOADED_REJECTION_REASON')
            refusal_controls.append(key)
        else:
            raise ValueError('LOADED_ACCEPTED_BAD_REFUSAL '+key)
    return dict(status='PASS', positive=1, negatives=rejected, guest_boots=0, remote=remote_wake_records.controls(),
                missed_irq_refusal=dict(valid_boot_credit=0, recognized=2, mutations=refusal_controls),
                classes=global_class_records.controls(), idle=idle_pull_records.controls(),
                timers=timer_source_guards.controls())


def verify(evidence):
    parent = inherited().verify(evidence)
    return dict(status='READY_FOR_QEMU_REVIEW', build_input_sha256=E.identity(E.manifest()),
                queue_focal=queue_focal(evidence, False),
                queued_c=V.module('queued-spinlock-host').producer().verify(evidence/'queued-spinlock-host-current'),
                timer_focal=timer_focal(evidence, False),
                emulator=timer_emulator.verify(evidence, V, E),
                timer_c=V.module('timer-base-host').producer().verify(evidence/'timer-base-host-current'),
                placement_focal=placement_focal(evidence, False),
                idle_focal=idle_focal(evidence, False),
                placement_c=V.module('load-balance-host').producer().verify(evidence/'load-balance-host-current'),
                lifecycle_c=V.module('task-lifecycle-host').producer().verify(evidence/'task-lifecycle-host-current'),
                idle_c=V.module('idle-pull-host').producer().verify(evidence/'idle-pull-host-current'),
                class_focal=class_focal(evidence, False),
                class_c=V.module('global-class-host').producer().verify(evidence/'global-class-host-current'),
                focal=focal(evidence, False), loaded_xapic=loaded(evidence, False),
                compiled=compiled(evidence), layouts=retained_layouts.verify(evidence), controls=controls(), command_policy=command_policy(evidence),
                remote_c=V.module('remote-wake-host').producer().verify(evidence/'remote-wake-host-current'),
                actual_c=V.module('reschedule-ipi-host').producer().verify(evidence/'reschedule-ipi-host-current'),
                irq_c=V.module('reschedule-irq-host').producer().verify(evidence/'reschedule-irq-host-current'),
                inherited=parent, maintainer_approved=11, total=13, physical='PENDING_MAINTAINER_C12')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode', choices=('plan','host','build','queue','timers','placement','idle','classes','focal','loaded','regression','production','fixtures','verify','all'))
    parser.add_argument('--evidence', required=True, type=Path)
    parser.add_argument('--role', choices=[r[0] for r in roles()])
    args = parser.parse_args()
    E.require(not args.role or args.mode in ('idle','focal','classes'), 'RESCHEDULE_ROLE_MODE')
    root = args.evidence.resolve()
    root.relative_to(E.ROOT/'backups')
    root.mkdir(parents=True, exist_ok=True)
    prior = inherited()
    if args.mode in ('queue', 'timers', 'placement', 'idle', 'classes', 'focal', 'loaded',
                     'regression', 'production', 'all'):
        directory = root/'guest-processes'
        E.require(not directory.is_symlink(), 'TIMER_PROCESS_DIRECTORY')
        directory.mkdir(exist_ok=True)
        os.environ['TIMER_GUEST_PROCESSES'] = str(directory)
    def build():
        prior.build(root)
        command_policy(root,True)
        result=compiled(root)
        retained_layouts.collect(root)
        return result
    def regression():
        loaded(root, True)
        prior.focal(root)
        return prior.regression(root)
    def fixtures():
        prior.fixtures(root)
        return controls()
    operations = dict(plan=lambda:plan(root), host=lambda:host(root), build=build,
                      queue=lambda:queue_focal(root), timers=lambda:timer_focal(root), placement=lambda:placement_focal(root),
                      idle=lambda:idle_focal(root, selected=args.role),
                      classes=lambda:class_focal(root, selected=args.role),
                      focal=lambda:focal(root, selected=args.role), loaded=lambda:loaded(root,True), regression=regression,
                      production=lambda:prior.production(root), fixtures=fixtures, verify=lambda:verify(root))
    for mode in operations if args.mode=='all' else (args.mode,):
        result = operations[mode]()
        if mode=='verify':
            E.write(root/('reschedule-ipi-verify-'+__import__('validation_resources').stamp()+'.json'), result)
        print(json.dumps(dict(mode=mode, status=result.get('status','PASS') if isinstance(result,dict) else 'PASS')), flush=True)


if __name__ == '__main__':
    main()
