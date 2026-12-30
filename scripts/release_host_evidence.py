"""Verify an explicitly authorized hosted release successor without replaying it."""
import datetime
import hashlib
import json
from pathlib import Path
import re
import stat
import subprocess
import memory_evidence as E

MARKER = 'Ticket release actual x86: PASS FIFO=8 acquisitions=160000 publication=CHECKED wrap=CHECKED flags=EXACT\n'
ROLES = ('normal', 'ubsan', 'asan')
PROFILES = ('production', 'debug', 'selftest', 'latency')
SOURCES = ('kernel/src/core/preempt.c', 'kernel/src/core/spinlock.c',
           'scripts/per-cpu-host-boundary.c', 'scripts/spinlock-release-host.c',
           'scripts/test-spinlock-release.py')


def read(path):
    return json.loads(Path(path).read_text())


def files(directory):
    result = []
    for path in sorted(directory.rglob('*')):
        if path.is_dir():
            continue
        E.require(stat.S_ISREG(path.lstat().st_mode), 'RELEASE_CONTROL_FILE_TYPE')
        result.append({'path': path.relative_to(directory).as_posix(),
                       'bytes': path.stat().st_size, 'sha256': E.sha(path)})
    return result


def codegen(directory):
    """Reapply the native release predicates to the retained real x86 objects."""
    for profile in PROFILES:
        asm = subprocess.check_output(['objdump', '-dr', str(directory / (profile + '.o'))], text=True)
        body = asm.split('<spin_unlock>:', 1)[1].split('\n\n', 1)[0]
        E.require(len(re.findall(r'lock addw\s+\$0x1,0x4\(%[a-z0-9]+\)', body)) == 1 and
                  not re.search(r'\bcmpxchg\b', body), 'RELEASE_CONTROL_NATIVE_RELEASE')
        E.require(body.count('preempt_enable') == 1 and
                  body.index('lock addw') < body.index('preempt_enable') and
                  not re.search(r'\bj(?!mp\b)[a-z]+\b', body), 'RELEASE_CONTROL_NATIVE_BALANCE')
        if profile == 'latency':
            E.require(body.count('irq_latency_interior_before_unlock') == 1 and
                      body.index('irq_latency_interior_before_unlock') < body.index('lock addw'),
                      'RELEASE_CONTROL_NATIVE_OBSERVER')
        else:
            E.require(not re.search(r'\bcall\b', body), 'RELEASE_CONTROL_NATIVE_CALL')
        symbols = subprocess.check_output(['nm', '-S', str(directory / (profile + '.o'))], text=True)
        if profile in ('production', 'debug'):
            E.require('g_spinlock_test_observer' not in symbols, 'RELEASE_CONTROL_NATIVE_PRODUCTION')


def placement(directory,commands,recorded_native,plan):
    value=read(directory/'placement.json');records=value['records']
    E.require(value['status']=='PASS_EXPLICIT_WORKER_PLACEMENT' and
              value['host_isolation_changed'] is False and value['unchanged_parent_affinity']==[0,1,2,3] and
              plan['host_isolation']['isolated']=='4-11' and plan['placement']['worker_cpus']==list(range(4,12)),
              'RELEASE_PLACEMENT_SCOPE')
    names=['baseline-control','release-normal','release-ubsan','release-asan']
    E.require(len(records)==4 and [Path(r['executable']).name for r in records]==names and
              len({r['pid'] for r in records})==4, 'RELEASE_PLACEMENT_POPULATION')
    all_tids=[]
    for index,record in enumerate(records):
        name=names[index];parent=commands[0 if index==0 else 1]
        expected=recorded_native.parent/name if index==0 else recorded_native/name
        actual=directory/name if index==0 else directory/'current'/name
        E.require(record['executable']==str(expected) and record['executable_sha256']==E.sha(actual),
                  'RELEASE_PLACEMENT_EXECUTABLE')
        workers=record['workers'];main=record['main'];pid=record['pid']
        E.require(record['status']=='PLACED_EIGHT_OWNED_WORKERS' and len(workers)==8 and
                  record['parent_pid']==parent['pid'] and main['tgid']==main['tid']==pid and
                  main['affinity']==list(range(12)) and main['start_ticks']>0 and
                  (pid==parent['pid'] if index==0 else pid!=parent['pid']), 'RELEASE_PLACEMENT_OWNER')
        E.require(parent['started_utc']<=record['utc']<=parent['finished_utc'], 'RELEASE_PLACEMENT_LIFETIME')
        tids=[]
        for cpu,row in zip(range(4,12),workers):
            before,after=row['before'],row['after'];tid=before['tid'];tids.append(tid)
            E.require(before['tgid']==after['tgid']==pid and after['tid']==tid and tid!=pid and
                      before['start_ticks']==after['start_ticks']>=main['start_ticks'], 'RELEASE_PLACEMENT_THREAD')
            E.require(before['affinity']==list(range(12)) and row['target_cpu']==cpu and
                      after['affinity']==[cpu] and after['processor']==cpu, 'RELEASE_PLACEMENT_READBACK')
        E.require(len(set(tids))==8 and tids==sorted(tids) and
                  record['key']==[pid,workers[0]['before']['start_ticks'],tids], 'RELEASE_PLACEMENT_THREAD_SET')
        all_tids.extend(tids)
    E.require(len(set(all_tids))==32, 'RELEASE_PLACEMENT_THREAD_SET')
    E.require(read(directory/'baseline-normal-placement.json')==records[:1] and
              read(directory/'current-native-placement.json')==records[1:], 'RELEASE_PLACEMENT_JOURNAL')


def accepted_baseline(directory, plan):
    """The current control preserves the actual accepted-source timeout bytes.

    It did not run the earlier mask-only experiment. Reusing that experiment's
    schema would invent history, so this variant consumes the native two-row
    command journal and authentic Git blobs instead of a derived receipt.
    """
    history = directory / 'baseline-history'
    E.require(history.is_dir() and files(history) == plan['baseline']['history_files'],
              'RELEASE_BASELINE_HISTORY')
    commands = read(history / 'execution/commands.json')
    E.require(len(commands) == 2 and commands[0]['exit'] == 0 and
              commands[1]['exit'] is None and commands[1]['classification'] == 'HOST_TIMEOUT' and
              commands[1]['timeout_seconds'] == 180 and not (history / 'execution/receipt.json').exists(),
              'RELEASE_BASELINE_TIMEOUT')
    source = read(history / 'source-plan.json')
    commit = '595c682b76d72a0ae004318f670997087c112450'
    E.require(source['base_commit'] == commit and
              source['base_tree'] == '0074c1d8592f59114b4f480e33ed4ef018ce2748',
              'RELEASE_BASELINE_PROVENANCE')
    entries = source['source_files']
    names = [row['path'] for row in entries]
    E.require(len(names) == len(set(names)) and all(name in names for name in SOURCES),
              'RELEASE_BASELINE_PROVENANCE')
    for row in entries:
        path = history / 'source' / str(E.safe(row['path']))
        E.require(path.is_file() and path.stat().st_size == row['bytes'] and E.sha(path) == row['sha256'],
                  'RELEASE_BASELINE_SOURCE')
        blob = subprocess.check_output(['git', '-C', str(E.ROOT), 'rev-parse', commit + ':' + row['path']], text=True).strip()
        actual = hashlib.sha1(b'blob ' + str(path.stat().st_size).encode() + b'\0' + path.read_bytes()).hexdigest()
        E.require(blob == row['git_blob'] == actual, 'RELEASE_BASELINE_PROVENANCE')
    E.require(E.sha(directory / 'baseline-control') == plan['baseline']['binary_sha256'] ==
              E.sha(history / 'execution/release-normal'), 'RELEASE_BASELINE_BINARY')
    launch = read(history / 'launch.json')
    E.require(launch['affinity'] == [0, 1, 2, 3] and
              commands[1]['command'] == [str(Path(launch['argv'][-1]) / 'release-normal')],
              'RELEASE_BASELINE_EXECUTION')
    # These are the exact native compile arguments, not an arbitrary executable
    # which happens to print the expected population marker.
    base = Path(launch['cwd'])
    expected = ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
        '-fno-pie', '-no-pie', '-pthread', '-DHOBBYOS_SELFTEST=1', '-DHOBBYOS_IRQ_LATENCY=0',
        '-DHOBBYOS_PREEMPT_HOST_TEST=1', '-iquote', str(base / 'kernel/src/core'),
        'scripts/spinlock-release-host.c', 'scripts/per-cpu-host-boundary.c',
        'kernel/src/core/preempt.c', '-o', commands[1]['command'][0]]
    E.require(commands[0]['command'] == expected, 'RELEASE_BASELINE_EXECUTION')


def verify(evidence):
    selection = read(evidence / 'local-host/ticket-release-successor.json')
    schema = selection.get('schema')
    original = evidence / 'local-host/ticket-release'
    E.require(schema in (1, 2) and selection['original'] == 'local-host/ticket-release' and
              selection['original_outcome'] == 'HOST_TIMEOUT', 'RELEASE_SUCCESSOR_SELECTION')
    E.require(original.is_dir() and not (original / 'receipt.json').exists() and
              files(original) == selection['original_files'], 'RELEASE_SUCCESSOR_ORIGINAL')
    previous = read(original / 'commands.json')
    E.require(len(previous) == 2 and previous[0]['exit'] == 0 and previous[1]['exit'] is None and
              previous[1]['classification'] == 'HOST_TIMEOUT' and previous[1]['timeout_seconds'] == 180,
              'RELEASE_SUCCESSOR_ORIGINAL_TIMEOUT')
    relative = E.safe(selection['successor'])
    E.require(len(relative.parts) == 2 and relative.parts[0] == 'local-host' and
              relative.parts[1] != 'ticket-release', 'RELEASE_SUCCESSOR_PATH')
    directory = evidence / str(relative)
    result = read(directory / 'result.json')
    E.require(E.sha(directory / 'result.json') == selection['result_sha256'] and
              result['status'] == 'PASS_DECLARED_HOST_PLACEMENT_CONTROL' and
              result['baseline_executions'] == 1 and result['current_executions'] == 3 and
              result['new_vm_boots'] == 0 and result['original_timeouts_preserved'] is True,
              'RELEASE_CONTROL_RESULT')
    if schema == 1:
        # Preserve the historical mask-only experiment and its original oracle.
        mask = evidence / 'local-host/ticket-release-capacity-control'
        E.require(mask.is_dir() and files(mask)==selection['mask_only_files'], 'RELEASE_MASK_HISTORY')
        failure=read(mask/'result.json')
        E.require(failure['status']=='FAIL_PRESERVED' and failure['failed_stage']=='baseline-normal' and
                  len(failure['commands'])==1 and failure['commands'][0]['classification']=='HOST_TIMEOUT' and
                  failure['commands'][0]['timeout_seconds']==180, 'RELEASE_MASK_TIMEOUT')
    manifest = read(directory / 'artifacts.json')
    E.require(E.sha(directory / 'artifacts.json') == result['artifacts_sha256'], 'RELEASE_CONTROL_MANIFEST')
    expected = [{key: row[key] for key in ('path', 'bytes', 'sha256')} for row in manifest['files']]
    for row in expected:
        E.safe(row['path'])
    actual = [row for row in files(directory) if row['path'] not in ('artifacts.json', 'result.json')]
    E.require(actual == expected, 'RELEASE_CONTROL_ARTIFACTS')
    inputs = read(directory / 'build-inputs.json')
    E.require(E.identity(inputs) == result['build_input_sha256'], 'RELEASE_CONTROL_BUILD_INPUTS')
    dependency_reuse = inputs != E.manifest()
    if dependency_reuse:
        import ticket_release_dependency
        import tsc_current
        E.require(tsc_current.enabled() and E.identity(inputs)==ticket_release_dependency.BUILD,
                  'RELEASE_CONTROL_BUILD_INPUTS')
    plan = read(directory / 'plan.json')
    authorization = read(directory / 'authorization.json')
    original_authorization=read(evidence/'local-host/ticket-release-authorization.json')
    original_bytes=bytes.fromhex(original_authorization['original_hex'])
    E.require(authorization['approved'] is True and bool(authorization['user_message']) and
              authorization['proposal_sha256'] == E.sha(directory / 'parent-plan.json') == plan['parent_proposal_sha256'] and
              hashlib.sha256(original_bytes).hexdigest() == original_authorization['sha256'] == plan['parent_authorization_sha256'] and
              json.loads(original_bytes) == authorization and
              authorization['operation'] == read(directory / 'parent-plan.json')['requested_operation'], 'RELEASE_CONTROL_AUTHORIZATION')
    source = {name: E.sha(E.ROOT / name) for name in SOURCES}
    E.require(plan['source_sha256'] == result['source_sha256'] == source, 'RELEASE_CONTROL_SOURCES')
    harness = {row['path']: row['sha256'] for row in read(directory / 'harness-inputs.json')['files']}
    E.require(all(harness.get(name) == source[name] for name in SOURCES if name.startswith('scripts/')),
              'RELEASE_CONTROL_HARNESS')
    expected_population = {'baseline_normal_executions': 1, 'current_executions': 3,
              'current_roles': list(ROLES), 'execution_deadline_seconds': 180,
              'iterations_per_thread': 20000, 'new_vm_boots': 0, 'retry_count': 0, 'threads': 8}
    if schema == 2:
        expected_population['acquisitions'] = 160000
    E.require(plan['population'] == expected_population,
              'RELEASE_CONTROL_POPULATION')
    import irq_latency_host_authority as host_authority
    host = read(directory / 'host-capacity.json')
    usable, capacity = host_authority.effective_capacity(range(12), range(12), host['cgroup']['ancestors'])
    E.require(sorted(usable) == host['proposed_usable_cpus'] == list(range(12)) and capacity >= 8 and
              capacity.numerator == host['capacity_numerator'] and capacity.denominator == host['capacity_denominator'] and
              host['parent_affinity'] == [0, 1, 2, 3], 'RELEASE_CONTROL_CAPACITY')
    preflight = read(directory / 'preflight.json')
    E.require(preflight['campaign_owner_absent'] and preflight['canonical_qemu_pidfile_absent'] and
              preflight['scratch_live_owned_pidfiles'] == 0 and preflight['parent_affinity'] == [0, 1, 2, 3] and
              preflight['no_affinity_change_before_preflight'], 'RELEASE_CONTROL_PREFLIGHT')
    if schema == 1:
        for filename, key in [('spinlock.c', 'source_sha256'), ('test.c', 'test_sha256'),
                              ('receipt.json', 'original_receipt_sha256')]:
            E.require(E.sha(directory / 'baseline-source' / filename) == plan['baseline'][key],
                      'RELEASE_CONTROL_BASELINE_INPUTS')
        E.require(E.sha(directory / 'baseline-control') == plan['baseline']['binary_sha256'] and
                  read(directory / 'baseline-source/receipt.json')['status'] == 'TIMEOUT_180',
                  'RELEASE_CONTROL_BASELINE_HISTORY')
    else:
        accepted_baseline(directory, plan)
    rows = result['commands']
    E.require([row['name'] for row in rows] == ['baseline-normal', 'current-native'],
              'RELEASE_CONTROL_ORDER')
    E.require(rows[0]['timeout_seconds'] == 180 and rows[1]['timeout_seconds'] is None,
              'RELEASE_CONTROL_DEADLINE')
    identities = []
    arguments = []
    for row in rows:
        name = row['name']
        identity = read(directory / (name + '-identity.json'))
        E.require(row == read(directory / (name + '-command.json')) and
                  row['exit_status'] == 0 and row['classification'] == 'COMPLETED' and
                  row['parent_affinity_after'] == [0, 1, 2, 3] and
                  identity['affinity_before'] == [0, 1, 2, 3] and
                  identity['affinity_after'] == list(range(12)), 'RELEASE_CONTROL_EXECUTION')
        process = identity['process_stat']
        E.require(identity['pid'] == row['pid'] == int(process.split(' ', 1)[0]) and
                  int(process.rsplit(')', 1)[1].split()[19]) > 0 and
                  row['argv'][6:] == identity['argv'], 'RELEASE_CONTROL_PROCESS')
        identities.append(identity['pid'])
        arguments.append(identity['argv'])
        E.require(E.sha(directory / (name + '.stdout.log')) == row['stdout_sha256'] and
                  E.sha(directory / (name + '.stderr.log')) == row['stderr_sha256'],
                  'RELEASE_CONTROL_OUTPUT')
    E.require(len(set(identities)) == 2 and
              datetime.datetime.fromisoformat(rows[0]['finished_utc']) <=
              datetime.datetime.fromisoformat(rows[1]['started_utc']) and
              result['parent_affinity_after'] == [0, 1, 2, 3], 'RELEASE_CONTROL_LIFETIME')
    E.require((directory / 'baseline-normal.stdout.log').read_text() == MARKER,
              'RELEASE_CONTROL_BASELINE_RESULT')
    E.require(len(arguments[1]) == 5 and arguments[1][1:4] ==
              ['-B', str(E.ROOT / 'scripts/test-spinlock-release.py'), '--output'],
              'RELEASE_CONTROL_EXECUTOR_ARGV')
    recorded_native = Path(arguments[1][4])
    E.require(recorded_native.is_absolute() and recorded_native.is_relative_to(E.ROOT / 'backups') and
              recorded_native.name == 'current' and
              arguments[0] == [str(recorded_native.parent / 'baseline-control')],
              'RELEASE_CONTROL_EXECUTOR_ARGV')
    # The native subprocess timeout is 180 seconds. Do not derive a new timing
    # acceptance threshold from the parent's elapsed time or process teardown.
    native = directory / 'current'
    receipt = read(native / 'receipt.json')
    E.require(receipt['status'] == 'PASS' and receipt['actual_executions'] == 3 and
              receipt['incoming_control'] is False and receipt['timing_acceptance'] is False and
              receipt['source_sha256'] == source['kernel/src/core/spinlock.c'], 'RELEASE_CONTROL_NATIVE_RESULT')
    commands = read(native / 'commands.json')
    expected_logs = [mode + suffix + '.log' for mode in ROLES for suffix in ('-compile', '-execute')]
    expected_logs += [profile + suffix + '.log' for profile in PROFILES
                      for suffix in ('-codegen-compile', '-codegen', '-symbols')]
    E.require([row['log'] for row in commands] == expected_logs and
              all(row['exit'] == 0 for row in commands), 'RELEASE_CONTROL_NATIVE_COMMANDS')
    base = ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror', '-fno-pie', '-no-pie', '-pthread',
            '-DHOBBYOS_SELFTEST=1', '-DHOBBYOS_IRQ_LATENCY=0', '-DHOBBYOS_PREEMPT_HOST_TEST=1',
            '-iquote', str(E.ROOT / 'kernel/src/core')]
    flags = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
             'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}
    expected_argv = []
    for mode in ROLES:
        binary = str(recorded_native / ('release-' + mode))
        expected_argv += [base + flags[mode] + ['scripts/spinlock-release-host.c',
            'scripts/per-cpu-host-boundary.c', 'kernel/src/core/preempt.c', '-o', binary], [binary]]
    profiles = {'production': ['-DHOBBYOS_IRQ_LATENCY=0', '-DHOBBYOS_DEBUG_ASSERT=0'],
        'debug': ['-DHOBBYOS_IRQ_LATENCY=0', '-DHOBBYOS_DEBUG_ASSERT=1'],
        'selftest': ['-DHOBBYOS_IRQ_LATENCY=0', '-DHOBBYOS_DEBUG_ASSERT=1', '-DHOBBYOS_SELFTEST=1'],
        'latency': ['-DHOBBYOS_IRQ_LATENCY=1', '-DHOBBYOS_DEBUG_ASSERT=1', '-DHOBBYOS_SELFTEST=1',
                    '-DHOBBYOS_IRQ_ENTRY_DIAGNOSTIC=1']}
    for profile in PROFILES:
        obj = str(recorded_native / (profile + '.o'))
        expected_argv += [['gcc', '-std=gnu11', '-O2', '-ffreestanding', '-mno-red-zone', '-mgeneral-regs-only',
            *profiles[profile], '-c', 'kernel/src/core/spinlock.c', '-o', obj],
            ['objdump', '-dr', obj], ['nm', '-S', obj]]
    E.require([row['command'] for row in commands] == expected_argv, 'RELEASE_CONTROL_NATIVE_ARGV')
    for mode in ROLES:
        E.require((native / (mode + '-execute.log')).read_text() == MARKER,
                  'RELEASE_CONTROL_NATIVE_POPULATION')
    placement(directory,rows,recorded_native,plan)
    codegen(native)
    if dependency_reuse:dependency_reuse = ticket_release_dependency.verify(evidence, inputs)
    answer = {'status': 'PASS', 'selection': str(relative), 'original_outcome': 'HOST_TIMEOUT',
            'original_commands_sha256': E.sha(original / 'commands.json'),
            'control_result_sha256': E.sha(directory / 'result.json'),
            'actual_executions': 3, 'baseline_executions': 1, 'new_vm_boots': 0,
            'codegen_profiles': list(PROFILES), 'timing_acceptance': False,
            'authority': 'Original native hosted population with explicit owned-worker placement on isolated CPUs; all original timeouts retained, no guest timing authority.'}
    if dependency_reuse:answer['dependency_reuse'] = dependency_reuse
    return answer
